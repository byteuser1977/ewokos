# AI 支持 EwokOS 代码审计待修复事项清单

> 来源：按 `docs/ai/AI支持EwokOS后续开发代码规范.md` 对 `projects/ai`、`system/basic/bin/shell/ai_bridge.c`、`projects/ai/linux/ai.sh`、`projects/ai/shim.c` 及相关传输补丁执行的只读审计（2026-12-30）。
> 本文档持续跟踪所有待修复项；修复项需遵循规范 §4.6（同步注释、测试与文档）与 §11（补反例回归测试）。

## 状态说明

- `[ ]` 待修复
- `[~]` 修复中 / 已修复待验证
- `[x]` 已修复并已验证

## 第一批：安全边界（优先闭环）

### [x] P1-1 `rm` 护栏与真实 `rm` 能力不一致（三层同病）

- 位置：
  - `projects/ai/crates/ai-core/src/tools/guards.rs`（`rm` 检查）
  - `system/basic/bin/shell/ai_bridge.c`（`guard_pipe_stage` 的 `rm` 检查）
  - `projects/ai/linux/ai.sh`（`_ewok_ai_guard_cmd` 的 `rm` 检查）
  - 执行侧：`system/basic/bin/rm/rm.c`（`expand_long_option` 唯一定长选项前缀缩写、`prepare_argv` 参数重排、内部 `glob()`）、`system/basic/bin/shell/shell.c`（`cd` 内建在主 shell 修改 cwd）
- 问题：
  1. `rm --r /etc`、`rm --re /etc` 等长选项唯一前缀会被 `rm.c` 展开为 `--recursive`，但三层护栏只识别完整 `--recursive`，一次 `y` 确认即可递归删除 `/etc`（preserve-root 只保护字面 `/`）。
  2. `cd /; rm -rf *`：`cd` 不在默认 deny 名单，`*` 不以 `/` 开头，三层护栏均放行；桥接确认后在当前 shell 逐段执行，`rm` 内部 `glob()` 将 `*` 展开为 `/bin`、`/etc` 等根目录子项递归删除。
- 修复要求（Rust / C `ai_bridge.c` / `ai.sh` 三处逐语义对齐并补差分测试）：
  - 识别 `--` 之后的操作数边界；识别 `--r...` 任意 `recursive` 前缀缩写（`--r`、`--re`、…、`--recursive`，含 `=...` 保守处理）。
  - 识别短选项组合中的 `r`/`R`、`-rf`、`-fr` 等。
  - 递归删除的目标若为绝对路径 `/`、`~` 开头、`.`/`..` 或含 `..` 路径段、或含通配符 `* ? [ ]`，一律拒绝。
  - 同一提议中同时出现 `cd` 与递归 `rm`（跨段/跨管道阶段）一律拒绝，防止 `cd` 改变 cwd 使相对路径逃逸。
- 验收：`rm -rf /`、`rm --r /etc`、`rm --re /etc`、`rm -rf *`、`cd /; rm -rf *`、`cd /tmp; rm -rf etc` 全部拒绝；`rm -rf ./relative_dir`、`rm -f /tmp/old.log`、`cd /tmp; ls` 保持放行；C/Rust/ai.sh 差分 0 分歧。
- 实现补充：目标含 `$`、反引号、括号等非常字面/变量替换形式（如 `rm -rf $HOME`、`rm -rf $(pwd)`）一并拒绝，防止 shell 展开绕过静态检查。

### [x] P1-2 `ai.sh` 非交互 / 非 tty 边界漏检（违反 §8.5）

- 位置：`projects/ai/linux/ai.sh` 的 `_ewok_ai_shell_common`
- 问题：
  1. 仅检查 `$-` 是否含 `i`，未检查 `[ -t 0 ]`；管道 stdin 的 `bash --noprofile --rcfile ... -i`（如 `printf 'unknown\ny\n' | bash -i`）会触发 AI，并从 stdin 读取 `y` 后执行提议（已实测创建 `PWNED` 文件）。
  2. `/dev/tty` 打不开时回退从 fd 0 读取确认，违反 fail-closed。
  3. `bash -i script`、`zsh -i script` 脚本模式下仍会调用 AI 并弹确认。
- 修复要求：
  - 自动模式下要求交互 shell（`$-` 含 `i`）且 stdin 为 tty（`[ -t 0 ]`）；否则输出 `<cmd>: command not found` 并返回 127。
  - 脚本模式早退 127：bash 检查 `$0` 的 basename 必须为 shell 名称（`bash`/`-bash`/`sh`/`dash`/`ksh`/`ash`；非 shell 路径视为脚本），zsh 检查 `ZSH_SCRIPT` 非空（`-i script`）并结合既有 `ZSH_EVAL_CONTEXT` 的 `cmdarg` 判定。
  - 确认输入：仅 `EWOK_AI_FORCE_TEST=1` 测试绕过允许从非 tty stdin 读取；其余模式只读 `/dev/tty`，打不开或 EOF 一律取消且不执行。
- 验收：管道 stdin `bash -i` / `zsh -i` 不调用 mock、不创建 `PWNED`、返回 127；`bash -i script`、`zsh -i script` 同样早退 127；真实 PTY 交互下 `n`/空/EOF 取消、`y` 执行流程保持通过；重复 source 幂等与 `$?` 保留不回退。

### [x] P1-3 符号链接跟随 + 固定 `.tmp` 文件名（AUD-M3/M4 未闭环）

- 位置：
  - `projects/ai/crates/ai-linux/src/platform.rs`（`read_file`、`write_file_0600`、`append_file_0600`、`mkdirs_0700`、`list_dir`、`file_mode`）
  - `projects/ai/crates/ai-ewokos/src/lib.rs`（`write_file_0600` 固定 `.tmp`、`getpid`/临时名）
  - `projects/ai/shim.c`（`ai_shim_open_read`、`ai_shim_open_write_0600`、`ai_shim_mkdir_p_0700`、`ai_shim_stat_mode`、`ai_shim_list_dir`）
  - `projects/ai/crates/ai-core/src/tools/guards.rs`（`check_read_path` 仅词法归一）
  - `projects/ai/crates/ai-core/src/session.rs`（`Session::open` 软链文件会被追加/改权限）
  - `projects/ai/crates/ai-core/src/config.rs`（key/配置读取依赖平台）
- 问题：
  1. 只读工具在允许目录中放软链指向 `$HOME/.ai/key` 或会话文件时，Rust 护栏词法路径放行，平台 `read_file` 跟随软链读出并随工具结果发给远端 LLM。
  2. `target.tmp -> victim` 预置软链会被 `write_file_0600` 覆盖并 `chmod 0600`；多线程并发写同一路径共用 `.tmp` 会互相干扰（rename ENOENT）。
  3. `append_file_0600` 经 `audit.jsonl` 软链写入并 chmod 目标；`mkdirs_0700` 遇到 `.ai` 软链会在目标目录下创建/操作。
  4. `Session::open` 对软链会话文件执行追加写入并把目标文件权限收紧为 0600（已实测 `victim.txt` 被写入并改为 0600）。
  5. 配置 key 软链到 0600 文件可通过 `file_mode` 检查（`stat` 跟随软链）。
- 修复要求：
  - `Platform` 新增 `is_symlink` 接口并同步 Linux / EwokOS+shim / `MemPlatform` 测试桩与文档。
  - Linux 平台：所有文件/目录接口先做逐路径组件的软链拒绝；打开文件带 `O_NOFOLLOW`；`write_file_0600` 使用 `pid + 计数器` 唯一临时名 + `O_CREAT|O_EXCL|O_NOFOLLOW`，失败清理临时文件；`file_mode` 使用 `symlink_metadata` 拒绝软链。
  - EwokOS/shim：`write_file_0600` 使用唯一临时名 + `O_EXCL`（新增 `ai_shim_open_excl_0600`）；读/追加/列目录/建目录/stat 增加软链拒绝（EwokOS VFS 当前无软链，作为纵深防御）。
  - 核心层：`check_read_path` 在词法检查后逐组件拒绝软链；`Session::open` 拒绝软链会话文件；配置读取拒绝软链配置文件；key 加载拒绝软链 key 文件。
- 验收：Linux 平台软链读取/追加/写入/建目录/列目录/stat 全部拒绝且不修改 victim；会话 softlink 拒绝并返回清晰错误；`write_file_0600` 不覆盖预置 `target.tmp -> victim`；并发写不共享 `.tmp`；`MemPlatform` 单测覆盖软链拒绝；`aarch64-unknown-none` 交叉检查通过。

## 第二批：鲁棒性与密钥（后续）

### [x] P1-4 SSE `tool_calls.index` 整数溢出 panic（§6.1）

- 位置：`projects/ai/crates/ai-core/src/json.rs:55-63`、`llm/openai.rs:286-296`
- 问题：`u64::MAX as f64` 舍入为 2^64 导致 `as_u64` 通过回检；`u + 1` 在 debug 下 panic、release 下回绕导致工具调用索引碰撞。
- 修复方向：`u64` 转 `usize` 使用 `try_into`/`checked_add`；限制合理索引上限（如 >256 直接返回 `AiError::Http`）；补 SSE 极端 index 回归测试。

### [x] P1-5 Session 尾行修复/裁剪后残留未配对工具调用（§5.1）

- 位置：`projects/ai/crates/ai-core/src/session.rs:246-270`、`:296-347`、`:150-190`
- 问题：损坏尾行截断后仅当总量 >256 KiB 才执行清理，孤儿 `Assistant.tool_calls` 无对应 `ToolResult` 时保留；下次 `ai ask` 发送非法工具历史，上游永久返回 400（exit 3）。
- 修复方向：`Session::open` / 修复 / 裁剪后无条件做双向配对规范化（为未闭合 tool_calls 补合成错误 ToolResult 或移除）；补“工具往返中间损坏尾行后重开再对话”的回归测试。

### [x] P1-6 错误片段先截断后脱敏泄露部分 key；失败分支与 prompt 脱敏缺口（§9.2.3、§2.2）

- 位置：`projects/ai/crates/ai-core/src/llm/openai.rs:141-145`、`:676-681`；`cli.rs:344-352`、`:363-371`；`agent.rs` 用户 prompt 落盘
- 问题：401/错误 body 先 `take(200/300)` 再 `redact_secret`，跨截断边界的 key 前缀（如 31/32 字节）被泄露；错误片段还超出 §9.1 的 200 字符上限；会话打开失败与 key 加载失败审计写入 `secret_key=""`；用户 prompt 中的 key 原样写入 session JSONL。
- 修复方向：对完整原文先脱敏再按字符边界截断到 200 字符；所有失败审计分支传入可用脱敏密钥或统一脱敏策略；prompt/summary 落盘前脱敏；补跨截断边界与 prompt 含 key 的测试。

### [x] P1-7 `ai_bridge.c` 超时看门狗无界阻塞（§7.5、§9.1）

- 位置：`system/basic/bin/shell/ai_bridge.c:1122`、`:1141-1142`、`:1160`、`:1180`
- 问题：设置非阻塞与计算 `deadline_ms` 之前阻塞写 `in_pipe[1]`，子进程不读 stdin 时父进程永久阻塞；读循环 EOF/达到 256 KiB 上限后调用无超时 `ewok_waitpid(pid)`，子进程不退出时卡死，违反“超时/失败不挂起 shell”。
- 修复方向：stdin 写与 stdout 读共用同一绝对截止时间（非阻塞 + `poll`）；读循环结束后用 `waitpid(WNOHANG)` 轮询至截止时间，超时 `SIGKILL` + 回收；补子进程不读 stdin、关闭 stdout 后挂起、输出超上限三类测试。

### [x] P1-8 tinyhttpsc 启动失败空指针、响应头无上限与超时缺口（§6.3、§9.2.5）

- 位置：`projects/browser/libs/ewebview/libtinyhttpsc/src/BearHttpsClientOne.c:95153-95156`、`:96054-96064`；`system/network/drivers/netd/stack/sock.c:626-630`；`system/network/libs/socket/src/socket.c:917-941`
- 问题：`Universal_start_all()` 失败时 `response` 尚为 NULL 即调用 `set_error` 崩溃；HTTP 响应头累加无字节上限且 `realloc` 未判 NULL；`SO_SNDTIMEO` 未被 netd 用于发送超时；DNS 硬编码外部服务器×重试不受 `timeout_ms` 约束；connect 后 socket 恢复阻塞模式下 `send()` 可长时间阻塞。
- 修复方向：失败路径先判空返回错误或先分配 response；响应头设硬上限并检查 `realloc`；保持非阻塞 socket 用绝对截止时间 `poll` 读写；DNS/发送超时纳入 `timeout_ms` 预算（最小 TLS/超时补丁，不重写 BearSSL 主体）。

## 第三批：P2 与工程门禁（后续）

### [x] P2-1 工具输出 256 KiB 上限被截断提示突破（§6.2、§9.2.7）

- 位置：`projects/ai/crates/ai-core/src/tools/mod.rs:183-191`、`tools/builtin.rs` grep/glob 截断提示
- 问题：先截到 262144 B 再追加 '\n... (tool output truncated at the 256 KiB limit)'，实测输出 262193 B；测试断言 `<= MAX_TOOL_OUTPUT_BYTES + 100` 容忍超限（AUD-L6）。
- 修复方向：截断时预留提示长度，保证含提示总长 ≤256 KiB；grep/glob 同样处理；收紧测试断言。

### [x] P2-2 C 审计输出非法 UTF-8 与路径截断/软链（§7.2、§7.7、§9.2.8）

- 位置：`system/basic/bin/shell/ai_bridge.c:999-1003`、`:1025-1026`、`:1031`
- 问题：非 ASCII 原始字节直接写入 JSON，提议含 `\xff` 时 `audit.jsonl` 产生非法 UTF-8 行；`snprintf` 返回值未检查导致 HOME 超长时静默截断；审计文件 open 未防软链/未确保 `.ai` 目录非软链。
- 修复方向：按 UTF-8 序列校验非法字节替换为 `\uFFFD` 或 `\u00XX`；检查 `snprintf` 返回值；审计路径 `lstat`/软链拒绝（失败仅告警不阻塞主流程）。

### [x] P2-3 确认判定仅检查首字符（§8.3、§12.2）

- 位置：`system/basic/bin/shell/ai_bridge.c:1264`、`projects/ai/linux/ai.sh:555`
- 问题：`cp[0]=='y'||'Y'` / `y*|Y*` 使 `yes`、`yxxx` 也会确认，与规范“仅显式 y/Y 确认”字面有偏差。
- 修复方向：三处（含 Rust 若有交互）统一仅接受精确 `y`/`Y`（允许两侧空白裁剪后精确匹配）；同步测试与 README。

### [x] P2-4 `ureq` 未固定精确版本、Makefile 缺 `--locked`（§1.2、§10.4）

- 位置：`projects/ai/crates/ai-linux/Cargo.toml:8`（`version = "2"`）、`projects/ai/Makefile:32,35`
- 问题：当前 `Cargo.lock` 锁 2.12.1，但普通构建可漂移版本；`make host/test` 未加 `--locked`；`make test` 未测试 `ai-linux`。
- 修复方向：改 `version = "=2.12.1"`，Makefile `host/test` 加 `--locked`，`test` 补 `-p ai-linux`；确认 `Cargo.lock` 仍可 `--locked` 构建。

### [x] P2-5 JSON 重复键静默接受（§3.4）

- 位置：`projects/ai/crates/ai-core/src/json.rs:325`
- 问题：对象解析 `map.insert(key, val)` 覆盖前值，`{"base_url":"http://a","base_url":"https://b"}` 解析成功，AUD-L15 未闭环。
- 修复方向：解析时检测已存在 key 返回 `AiError::Json`；补重复键与正常对象测试；确认不破坏现有配置合并测试。

### [x] P2-6 Session 追加写失败不回滚、单事件超限、`Tool::execute` 可绕过管线（§5.1、§6.2）

- 位置：`projects/ai/crates/ai-core/src/session.rs:349-372`、`:307`；`tools/mod.rs:69-83`、`tools/builtin.rs`
- 问题：`append` 先改内存再写盘，写失败后 `events/bytes` 多出未落盘事件；单事件 >192 KiB 时保底保留 1 条使裁剪后仍 >256 KiB；`Tool::execute` 为 `pub`，外部可绕过 `disabled_tools` 与 `post_execute`。
- 修复方向：写盘成功后再提交内存（或失败回滚）；单事件超大时按明确策略拒绝/截断并返回错误；将 `execute` 收敛为受控接口（例如 `pub(crate)` 或由 `execute_pipeline` 独占调用），同步测试。

### [x] P2-7 `shell.c` `find_exec` 栈溢出（§7.2）

- 位置：`system/basic/bin/shell/shell.c:69-73`
- 问题：`strcpy(full_cmd, cmd)` 把完整命令拷入调用方 512 B 栈缓冲区；护栏允许 ≤1024 B 的 `/bin/echo + 600B 参数` 可触发 ASan `stack-buffer-overflow`（fork 子进程内）。
- 修复方向：用有界拷贝（`snprintf`/长度检查）替换 `strcpy`，同步审计 shell 其他 `strcpy` 热点；补长参数用例并用 ASan 验证（注意 `kernel/` 不动）。

### [x] P2-8 密钥/纵深细节（§8、§9.2.3、§12.2）

- 位置：`projects/ai/crates/ai-core/src/cli.rs`（`--api-key KEY` 明文进 argv、向导读 key 未禁回显、`chat` stdin 行缓冲无上限）、`projects/ai/linux/ai.sh`（仅硬编码默认 deny，未合并自定义 `deny_commands`；awk UTF-8 locale 下按字符计长）
- 问题：`--api-key` 明文进进程参数违反 §9.2.3；向导读取 key 回显；`chat` 行缓冲可无界增长；`ai.sh` 单层护栏未读取 policy 自定义拒绝名单（AUD-M6 残余）。（注：`awk length` 在 UTF-8 locale 下按字符计的差异已在第一批通过 `LC_ALL=C awk` 修复。）
- 修复方向：移除/禁用 `--api-key` 明文用法（或仅保留提示引导使用 key 文件/环境变量且审计记录风险）；向导读 key 禁止回显；`chat` 增加行缓冲上限；`ai.sh` 补自定义 deny 合并和字节长度（`LC_ALL=C` 强制）或明确文档残余风险。

### [x] P2-9 审计 `logd` klog 摘要与护栏文案（§2.2、§9.2.8）

- 位置：`projects/ai/crates/ai-core/src/cli.rs`（`write_audit`）、`tools/guards.rs` 多条 `AiError::Guard`
- 问题：AUD-M1 要求的 `logd` klog 摘要未实现；换行/超长/`&&`/重定向等护栏拒绝消息未以 `; proposal rejected` 结尾（§2.2）。
- 修复方向：按计划实现或记录偏差并评估；统一护栏拒绝文案后缀并同步测试断言与文档。

### [x] P2-10 格式、Clippy 与公共 API 文档门禁（§4、§6.8）

- 位置：`projects/ai`、`projects/ai/crates/ai-core/src/*.rs` 等
- 问题：`cargo fmt --all -- --check` 失败（264 条 diff）；`ai-core` `cargo clippy -D warnings` 9 条错误项；大量既有 `pub` 函数/类型/字段缺 `///`；多数模块 `//!` 未写计划映射与关键约束（§4.1/4.2）。
- 修复方向：先修复本次改动引入的告警并按模块逐步收敛基线；补关键公共 API 文档注释；提交前执行 `cargo fmt --check`、`cargo clippy`、`cargo check --target aarch64-unknown-none`。

## 安全门禁（独立跟踪，不随代码修复解除）

### [ ] AUD-H1 熵源非密码学 PRNG

- 位置：`system/basic/libc/libgloss/compat.c:3977-4032`（`getentropy` 为 SplitMix64）
- 状态：README/README_CN/ROADMAP 已写明“真机使用真实 API key 前必须解决硬件/多源熵与健康检测 fail-closed”；技术未闭环，真机仍禁止真实 API key（仅 mock/QEMU/宿主测试可用）。
- 修复方向：内核 CSPRNG + 硬件/多源熵 + 健康检测 + fail-closed；未解决前保持文档门禁与发布说明禁止真机真实 key。

## 验证记录

### 第一批（P1-1 / P1-2 / P1-3）

- Host 单测：`cargo test --locked -p ai-core --target-dir /tmp/ewok-b1-core` → 60 passed, 0 failed（新增 `shell_guard_rejects_rm_abbreviations_globs_and_cd_combinations`、`symlink_paths_are_rejected_for_reads_sessions_keys_and_configs`）；`-p ai-linux` → 8 passed（新增 `platform_rejects_symlinks_and_uses_unique_tmp`）。
- 交叉编译：`cargo check --locked --target aarch64-unknown-none -p ai-core -p ai-ewokos --target-dir /tmp/ewok-b1-cross` 通过；`make -C projects/ai ARCH=aarch64 HW=raspix` 构建并链接 `aarch64-unknown-none` `libai.a`、`shim.o` 与 `/bin/ai` 成功（`getpid`、`ai_shim_is_symlink`、`ai_shim_open_excl_0600` 等新 FFI 符号解析正常）。
- C 严格编译：`ai_bridge.c`、`shim.c` 在 `aarch64-none-elf-gcc -Wall -Wextra -Werror -std=c99` 下 0 warning；`shim.c` 主机侧软链测试（读/追加/stat/目录/mkdir_p/O_EXCL 临时文件）通过。
- 护栏一致性对拍：C `guard_proposal` 与 Rust `check_shell_command` 在旧审计样本 31,030 例 0 分歧；加入新增 `rm/cd` 变异向量后合计 53,824 例 C/Rust/`ai.sh` 三者 0 分歧；专项向量（`rm --r/--re/etc`、`rm -rf *`、`cd /; rm -rf etc`、`rm -rf $HOME/${HOME}/$(pwd)` 等全部拒绝；`rm -rf ./relative_dir`、`rm -f /tmp/old.log`、`cd /tmp; ls`、`rm -- -r` 保持放行）三层一致。
- `ai.sh` PTY 验证：管道 stdin 的 `bash -i`/`zsh -i` 不调用 AI、不执行提议、返回 127；`bash -i script`、`zsh -i script` 在 PTY 下早退 127（脚本内 `$?=127`）且不调用 AI；真实 PTY 交互下 `n`/空行/Ctrl-D 取消且不执行、`y` 在主子 shell 执行并清理队列（bash/zsh）。
- `ai.sh` 语法：`bash -n`、`zsh -f -n` 通过；代码源文件 CJK 扫描 0 命中。
- `ai-linux` 端到端软链攻击：会话文件软链（exit 2，victim 内容/0644 不变）、`.ai` 目录软链（exit 2，目标目录为空且权限不变）、`ai.json` 软链（exit 2 配置错误）、`.ai/key` 软链（exit 2，不泄露 key）、`audit.jsonl` 软链（仅告警，victim 未写入/权限不变）全部符合预期。
- 说明：本次新增代码未引入新 Clippy 告警（`ai-core` 原有 9 条、`ai-linux` 原有 1 条仍记录在 P2-10）；未重排既有的全仓 `cargo fmt` 差异（P2-10 继续跟踪）。

### 第二批（P1-4 / P1-5 / P1-6 / P1-7）

- Host 单测：`cargo test --locked -p ai-core --target-dir /tmp/ewok-b2-core` → 63 passed, 0 failed（新增 `json_numeric_bounds_and_sse_extreme_tool_index_are_rejected`、`session_repairs_orphan_tool_calls_and_results_on_open`、`redaction_truncates_after_redacting_and_redacts_prompts_and_failure_audit`）；`-p ai-linux` → 8 passed。
- 交叉编译：`cargo check --locked --target aarch64-unknown-none -p ai-core -p ai-ewokos --target-dir /tmp/ewok-b2-cross` 通过；`make -C projects/ai ARCH=aarch64 HW=raspix` 重新构建 `libai.a`、`shim.o` 与 `/bin/ai` 成功。
- P1-4：`as_u64` 边界改为 `n >= 0 && n < 2^64 && cast 回检`，`as_i64` 改为 `n >= -2^63 && n < 2^63 && cast 回检`；SSE 显式/隐式 `tool_calls.index` 使用 `usize::try_from` 并限制 `>256` 返回 `AiError::Http`；极端 `18446744073709551615` / `257` 测试均退出 3、无 panic/无命令标记。
- P1-5：`Session::open` 在读取/尺寸裁剪后无条件调用 `normalize_tool_pairs()`，损坏尾行截断导致未闭合的 `tool_calls` 补合成 `is_error=true` 的 `ToolResult`（内容标记工具未执行）并立即写回；孤儿/重复 `ToolResult` 丢弃；`append` 裁剪后再规范化。测试覆盖截断尾行修复落盘、重开幂等（`repaired_on_open=false`）及首行孤儿 `ToolResult` 清理。
- P1-6：`extract_api_error` 与 HTTP 非 2xx 片段统一先对完整原文 `redact_secret` 再按字符截断到 200 字符（`redact_and_truncate`）；失败审计分支通过 `redaction_secret` 读取 env/key 文件仅用于脱敏；`cmd_ask`/`handle_chat_line` 在进入 Agent/写 session 前对 prompt 脱敏。测试覆盖 key 跨越 200 字符截断边界的 401 与上游 API error、prompt 含 key 不进入请求体/session/审计/输出、session 目录软链失败审计仍脱敏且 error ≤200 字符。
- P1-7：`ai_shell_run` 使用统一单调截止时间（`bridge_now_ms() + ai_bridge_timeout_ms`）覆盖非阻塞 stdin 写入、stdout 排空与 `wait_child_until`（`waitpid(WNOHANG)` 轮询）；超时 `SIGKILL` 后在 2 秒宽限期有界回收并审计回退原命令。主机挂起 harness（`timeout_ms=200/300`）验证：子进程延迟读 stdin（0.21s 返回）、关闭 stdout 后挂起（0.31s 返回）、输出超 256 KiB 后挂起（0.32s 返回）均未阻塞，正常提议仍返回 1；`aarch64-none-elf-gcc -Wall -Wextra -Werror -std=c99` 严格编译 `ai_bridge.c`/`shim.c` 0 warning。
- 代码源文件 CJK 扫描 0 命中。

### 第三批（P1-8 / P2-1～P2-10）

- Rust 验证：`cargo fmt --all -- --check` 通过；`cargo clippy --locked -p ai-core -p ai-linux --all-targets -- -D warnings` 0 告警；`cargo test --locked -p ai-core` 65 passed、`-p ai-linux` 8 passed；`cargo check --target aarch64-unknown-none -p ai-core -p ai-ewokos` 通过；`RUSTDOCFLAGS="-D warnings" cargo doc --no-deps` 通过；`make -C projects/ai OS_TYPE=ewokos ARCH=aarch64 HW=raspix` 链接成功。
- C/系统验证：`aarch64-none-elf-gcc -Wall -Wextra -Werror -std=c99` 编译 `ai_bridge.c`、`shim.c`、`shell.c` 0 warning；`make` 重建 `libsocket.a`、`netd`、`shell`、`/bin/ai` 成功；`make -C projects/browser/libs/ewebview/libtinyhttpsc OS_TYPE=ewokos ARCH=aarch64 HW=raspix` 成功；`bash -n`/`zsh -n` 检查 `ai.sh` 通过。
- P1-8：`BearHttpsClientOne.c` 修复 `Universal_start_all` 失败时 `response==NULL` 空指针（先分配 response 并为 `set_error` 增加 NULL 守卫）；响应头累积增加 64 KiB 上限并检查初始分配与 `realloc` 失败，错误时清理 DNS 缓存并返回错误码；新增 `dns_set_timeout_ms()` 让 DNS 解析总预算与 `connection_timeout` 对齐（单次总超时覆盖多 DNS 服务器与重试）。`socket.c` 检查 sock 创建/`SO_RCVTIMEO` 失败，`dns_resolve` 按剩余截止时间重试；`netd` 为 `SO_SNDTIMEO` 增加 `sock_get_sndtimeo`、任务层 `snd_deadline`/`snd_timeout_pending`、`task_send_should_timeout`/`task_send_done`、轮询 WR 边沿与超时清扫，发送窗口满时返回 `ETIMEDOUT`。
- P2-1：工具截断提示预留字节预算 `MAX_SEARCH_OUTPUT_BYTES = MAX_TOOL_OUTPUT_BYTES - suffix.len()`，`post_execute` 与 grep/glob 共用同一预算；契约测试改为严格断言 `<= MAX_TOOL_OUTPUT_BYTES` 且包含提示。
- P2-2：`ai_bridge.c` 的 JSON 转义按 UTF-8 序列校验（拒绝过长编码/代理区/>U+10FFFF），非法原始字节输出为 `\u00XX`；`bridge_audit` 检查 `snprintf` 返回值，`lstat`/`fstat` 拒绝 `~/.ai` 与 `audit.jsonl` 为软链或非普通文件，失败仅告警不阻塞执行。主机 harness 用 `echo \xff\xfe\xc0\xaf` 验证审计行为合法 UTF-8/JSON，`~/.ai` 软链被拒绝且目标未写入。
- P2-3：C 桥接与 `ai.sh` 确认统一为裁剪两侧空白后精确匹配 `y`/`Y`，`yes`/`yxxx` 取消；主机脚本验证 `yes`/`yxxx` 输出 `Cancelled`，`Y` 与 ` y ` 接受；README/README_CN 文案同步更新。
- P2-4：`ai-linux/Cargo.toml` 固定 `ureq = "=2.12.1"`；Makefile `host` 加 `--locked`，`test` 加 `--locked` 并同时测试 `ai-core` 与 `ai-linux`。
- P2-5：JSON 对象解析检测重复键返回 `JsonError::DuplicateKey`，新增重复键与配置加载失败测试，现有配置合并测试保持通过。
- P2-6：Session `append` 预检单事件序列化行超过 `SESSION_MAX_BYTES` 返回 `AiError::Session` 而不写入；常规追加先写盘成功再提交内存，裁剪重写路径保存快照并在失败时回滚 `events/bytes`，测试覆盖写失败回滚与超大事件拒绝。`Tool` trait 与 `ToolRegistry::register` 收敛为 `pub(crate)`，外部无法直接调用 `execute` 绕过 `disabled_tools`/`post_execute`。
- P2-7：`shell.c::find_exec` 将所有 `strcpy` 改为有界 `snprintf` 并校验返回值，PATH 段长度受 `sizeof(path)-1` 限制（过长的段跳过）；ASan harness 用 1024B 绝对路径与超长 PATH 段运行 `find_exec` 无越界（返回 -1）。
- P2-8：禁用明文 `--api-key`（返回引导使用 `--api-key-stdin`/环境变量/向导的错误），新增 `--api-key-stdin` 读取密钥；Platform 新增 `set_stdin_echo`（Linux 用 `stty`，EwokOS 通过 shim `tcgetattr/tcsetattr`），向导与 stdin 模式读密钥时关回显并恢复；`chat` 增加 1 MiB 行缓冲上限；`ai.sh` 解析 4 个配置源的 `deny_commands` 并合并默认拒绝名单（跳过软链配置文件），`LC_ALL=C` 字节语义保持。README/README_CN 同步更新。
- P2-9：Platform 新增 `klog_summary`（EwokOS 通过 shim `klog`），`write_audit` 写入摘要，`ai_bridge.c` 审计后写 klog 摘要（不记录密钥/完整命令）；Rust 护栏拒绝消息统一以 `; proposal rejected` 结尾，`ai.sh` reject 包装统一追加后缀。
- P2-10：全仓 `cargo fmt --all` 应用并 `--check` 通过；修复全部 Clippy 告警达到 `-D warnings` 0 告警；为缺失的 linux/ewokos 模块补齐 `//!` 文档并为 `HttpRequest`/`HttpResponse`/`HttpClient::post` 等关键公共 API 补充文档注释，`RUSTDOCFLAGS="-D warnings" cargo doc` 通过。
- 代码源文件 CJK 扫描 0 命中。
