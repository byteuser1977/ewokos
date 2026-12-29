# AI 支持 EwokOS 项目后续开发代码规范

> 本规范依据 `.trae/documents/AI支持EwokOS内核执行计划.md` 与本次《AI支持EwokOS代码审计报告》编制，适用于 AI 支持 EwokOS 项目后续的代码调整、功能开发与迭代维护。规范中所有条款均为可执行约束；新增代码与修改既有代码均需满足，评审时逐项检查。

## 1. 适用范围与技术栈

### 1.1 适用范围

- Rust 侧：`projects/ai/crates/ai-core`（`no_std + alloc` 核心）、`projects/ai/crates/ai-ewokos`（EwokOS 静态库适配）、`projects/ai/crates/ai-linux`（Linux 用户态实现与测试）。
- C 侧：`projects/ai/shim.c`、`system/basic/bin/shell/ai_bridge.c` 及 shell 钩子相关改动。
- 脚本与配置：`projects/ai/linux/ai.sh`、`projects/ai/Makefile`、`hardwares/raspix/system/etc/basic/ai/{ai.json,policy.json}`。
- 第三方补丁：`projects/browser/libs/ewebview/libtinyhttpsc/` 中本项目新增的 TLS/熵源/时钟补丁（不重写 BearSSL 第三方主体代码）。

### 1.2 固定技术约束

- `ai-core`：`#![no_std]` + `extern crate alloc`，零外部 crate 依赖，`#![forbid(unsafe_code)]`；不引入 `std`，测试代码可用 `#[cfg(test)] extern crate std`。
- `ai-ewokos`：Rust `staticlib`（`[lib] name = "ai"`, `crate-type = ["staticlib"]`），仅做平台抽象/FFI/入口，不承载业务逻辑；不得直接链接或调用 `system()`/`popen()`。
- `ai-linux`：使用 `std` 与 `ureq`（依赖精确版本，保持 `Cargo.lock` 可 `--locked` 构建）。
- 目标架构：`aarch64-unknown-none` 可用于 `ai-ewokos` 交叉编译；不得引入需要运行时支持（如线程、TLS 实现库）的第三方依赖到 `ai-core`/`ai-ewokos`。
- 平台抽象：`Platform` 与 `HttpClient` trait 是核心与平台唯一接口；平台差异（文件权限、rename、stat、getentropy、stdin/stdout/stderr）在平台层实现，核心层不得写 `#[cfg(target_os)]` 分支或直接调用 OS 接口。

## 2. 语言与文案规范

### 2.1 代码内语言

- **所有代码注释、系统提示词、用户可见提示、日志、错误消息、审计说明文字统一使用英文**（ASCII 可打印字符；协议必需的中文关键词用 `\uXXXX`/`\u{...}` 转义表示，并加英文注释说明）。
- **代码源文件中不得出现 CJK 字符**（中文、中文标点、全角符号）；提交前运行 CJK 扫描（见 §12.2）必须 0 命中。
- 代码标识符、协议字段、命令名、环境变量、CLI 标志、JSON 键保持英文原样，不得翻译；例如 `@@EWOK_AI_CMD@@`、`MOCK_OK`、`shell_bridge`、`event/exec/cmd/accepted/ts`、`deny_commands`、`EWOK_AI_SHELL`、`ai`、`ask`、`chat`。
- 设计文档、审计报告、团队沟通使用中文；文档中引用代码位置用 `path:line` 形式。代码与文档语言分离，避免同一文件混用。

### 2.2 文案风格

| 类别 | 要求 | 示例 |
|---|---|---|
| 错误消息 | 英文、明确原因与建议动作；不包含密钥/完整敏感路径内容 | `Command contains &&; the EwokOS shell does not support &&, use ; to separate commands instead` |
| 护栏拒绝 | 以 `...; proposal rejected` 结尾，说明触发规则，不执行副作用 | `Subcommand leading command reboot matches the deny_commands safety guardrail; proposal rejected` |
| 警告日志 | 前缀 `ai: warning:`（Rust）或 `ai bridge: warning:`（C），后果与是否已忽略明确 | `ai: warning: failed to write audit log audit.jsonl` |
| 交互提示 | 简短英文，保持 `[y/N]` 语义 | `AI proposes to execute: <cmd>` / `Execute? [y/N] ` / `Cancelled` |
| 测试断言消息 | 说明预期行为，便于定位失败 | `newly created intermediate directories should also be 0700` |
| 系统提示词 | 英文；明确角色、环境、工具规则、安全规则；要求模型用用户语言作答 | `Role`, `Environment`, `Tool Rules`, `Safety Rules` |

- 禁止在日志/错误/审计/会话中打印 API key 或将其写入文件；错误片段必须经 `redact_secret` 脱敏。
- 面向用户的失败提示应可操作（告诉用户下一步），不得只输出内部错误码或空字符串。

## 3. 命名规范

### 3.1 Rust

| 对象 | 规则 | 示例 |
|---|---|---|
| crate/module/文件 | snake_case；模块职责与计划 §4.2 一致 | `llm/openai.rs`、`tools/guards.rs` |
| 类型/trait/enum | UpperCamelCase | `HttpClient`、`EwokPlatform`、`AiError` |
| 函数/方法/变量 | snake_case；动词开头表达行为 | `execute_pipeline`、`check_shell_command`、`write_audit` |
| 常量/静态 | UPPER_SNAKE_CASE | `MAX_SHELL_CMD_BYTES`、`SESSION_MAX_BYTES` |
| 工具名 | 小写 snake_case，与计划/模型 tool 名一致 | `shell`、`read_file`、`grep`、`glob` |
| 错误变体 | UpperCamelCase；`AiError` 变体只增不改语义 | `InvalidArg`、`Config`、`Key`、`Session`、`Json`、`Io`、`Guard`、`Tool`、`Http` |
| 测试函数 | 语义化 snake_case；回归用例可保留 `host_N_*` / `fix_pN_*` 前缀并写清意图 | `host_1_mock_shell_mode_marker_last_line`、`fix_p1_4_mock_script_text_and_mixed_cycle` |

- 禁止在 `ai-core` 业务代码中使用 `unwrap()`/`expect()`（测试代码除外）；错误必须返回 `Result<_, AiError>`。
- 禁止用单字母变量（循环索引 `i`、坐标 `x/y` 除外）；禁止缩写歧义命名（如 `p` 仅用于局部 `&mut dyn Platform` 时可接受但函数签名应清晰）。

### 3.2 C（EwokOS / 桥接）

| 对象 | 规则 | 示例 |
|---|---|---|
| FFI 函数 | `ai_shim_` 前缀，返回 int/指针遵循 C ABI；与 Rust 声明逐项一致 | `ai_shim_open_read`、`ai_shim_getentropy` |
| 桥接入口/内部函数 | 对外 `ai_shell_*`；static 辅助 `bridge_*`、`guard_*`、`*_bridge` | `ai_shell_enabled`、`ai_shell_should_handle`、`ai_shell_try_handle`、`guard_proposal` |
| 常量/宏 | `AI_` 前缀 + UPPER_SNAKE_CASE | `AI_BRIDGE_MAX_OUT`、`AI_GUARD_MAX_CMD`、`AI_BRIDGE_MARKER` |
| 局部变量 | lower_snake_case；缓冲区带 `buf`/`tmp`/`out` 语义后缀 | `in_pipe`、`out_pipe`、`confirm` |
| 结构体/类型 | 与上游 EwokOS 风格兼容；新增类型加项目前缀 | `ai_bridge_*` |

- 不新增 `static` 全局可变状态（除受控只读配置与测试钩子）；必须使用时注释说明并发/生命周期假设。
- 禁止宏定义中包含隐式副作用；字符串宏如非格式串应使用常量而非函数式宏。

### 3.3 Shell 脚本

| 对象 | 规则 | 示例 |
|---|---|---|
| 内部函数 | `_ewok_ai_` 前缀，snake_case | `_ewok_ai_shell_common`、`_ewok_ai_drain_approved` |
| 环境变量 | `EWOK_AI_` 前缀，语义明确；只读/开关值用 `0`/`1` 精确匹配 | `EWOK_AI_SHELL`、`EWOK_AI_BIN`、`EWOK_AI_API_KEY`、`EWOK_AI_FORCE_TEST` |
| 临时/队列文件 | 固定语义路径 + PID 绑定；命名不随环境变化 | `$HOME/.ai/approved/queue-$$.cmd` |
| 局部变量 | `local` 声明；避免污染用户 shell 变量 | `local proposal=$1 dir qfile` |

### 3.4 配置与 JSON

- JSON 字段一律 snake_case；字段名与计划一致，不随意改名/增删；不允许注释、尾随逗号、重复键。
- 审计 JSONL 两类 schema：Rust 审计行使用 `ts, session, provider, model, prompt_summary, proposal, error`；C 桥接审计行使用 `event, exec, cmd, accepted, ts`。消费方按 `event` 区分，不假设两类字段全集相同。
- 审计/会话文件权限：目录 0700、文件 0600；API key 文件权限 `mode & 0o077 == 0`，否则报错（exit 2）；禁止在默认镜像/配置/脚本中预置任何 key。
- 会话 ID 仅允许 `[A-Za-z0-9_-]{1,64}`；校验函数统一复用，不在各处手写正则。

## 4. 注释与文档要求

1. **模块/文件级**：Rust 每个模块顶部用 `//!` 说明职责、与计划 §4.2 映射关系、关键约束（限长/权限/安全边界）；C 文件顶部说明用途、编译条件、调用关系。
2. **公共 API**：`pub` 函数/类型必须有 `///` 文档注释：做什么、参数、返回值、错误条件、权限/副作用。示例：
   ```rust
   /// 读取文件内容（字节），最多读取 `max_bytes` 字节；文件超过上限或不存在时返回 `Err(AiError::Io)`。
   fn read_file(&self, path: &str, max_bytes: usize) -> Result<Vec<u8>, AiError>;
   ```
3. **复杂逻辑注释**：解释“为什么”和约束来源（如“仅翻转 `"` 以对齐 shell.c find_unquoted_pipe”“固定 64 参以对齐 cmain ARG_MAX”），不要复述代码表面行为。
4. **安全相关注释**：护栏/权限/密钥/TLS/超时/错误映射处必须标明对应计划条款或安全理由（例如“0=continue, non-zero=abort per tinyhttpsc contract”“fail-closed”）。
5. **禁止**：中文注释/CJK、注释掉的死代码、过期 TODO、隐藏的测试开关说明。临时项必须写 `// TODO(<负责人/日期>): <可验证的完成条件>`，并在合并前清理或关联跟踪项。
6. **变更同步**：修改行为或文案时同步更新同文件/同模块注释、测试断言与文档；不得只改代码不改注释/测试。

## 5. 结构与分层规范

### 5.1 Rust 核心分层

- `types.rs`：公共数据结构与 `AiError`（含 `exit_code`）；`http.rs`/`platform.rs` 仅定义 trait 与数据类型。
- `config.rs`：唯一配置合并实现（5 来源按计划顺序、`$HOME` 展开、allowed_roots 边界过滤、deny_commands 并集、key 权限校验、mock_script 校验）；其他模块不得重复读配置/环境变量（平台入口除外）。
- `context.rs`/`plugin.rs`：静态插件注册与 `inject`/`provide` 服务校验；新增能力通过插件注册，不直接改 `Context` 的隐式全局状态。
- `session.rs`：唯一会话 JSONL 读写/修复/裁剪实现；追加写失败/裁剪必须原子写回；测试覆盖损坏尾行、孤儿 tool、裁剪至 ≤192 KiB。
- `llm/`：`LlmAdapter` trait；OpenAI 兼容解析集中在 `openai.rs`（SSE 缓冲、多行 `data:`、半行/UTF-8 跨 chunk、`[DONE]` 截断检测、错误脱敏）；mock 行为保持计划默认规则（含“列出”/`list` 触发，源码用转义保留关键词）。
- `tools/`：管线固定 `pre_execute → guards → execute → post_execute`，外部只能调用 `execute_pipeline`；`execute_inner` 保持私有。新增工具必须实现 `Tool::spec/guard/execute`，并同步 `prompt.rs` 工具规则、`config.rs` 默认 `disabled_tools`、C 侧护栏（如涉及 shell 提议）与测试。
- `agent.rs`：只负责循环编排（最大步数、工具调用回填、终止条件、会话事件落盘），不得混入 HTTP/TLS/平台细节；可选 `AgentObserver` 仅上报生命周期/思考增量事件，不改变执行与输出契约。
- `progress.rs`：CLI 思维链与工具进度 UI 观察器；所有内容仅写 `stderr`，默认仅 `is_stderr_tty()` 开启；只使用 ASCII 标签与 CR 单行刷新，模型文本必须先脱敏再显示/写会话，过滤 ESC/C0/C1 控制字符并限制展示长度，严禁污染 stdout 答案或 `@@EWOK_AI_CMD@@` 标记。
- `prompt.rs`：仅拼接系统提示词分段；环境摘要（cwd/PATH）来自 `Context`，不直接读环境变量。
- `cli.rs`：参数解析、子命令分发、退出码映射、审计写入；业务逻辑不得绕过 `AgentLoop`/`ToolRegistry`。

### 5.2 平台层与 C 桥接

- `ai-ewokos`/`ai-linux` 只实现 `Platform`/`HttpClient` 与 `main` 入口；所有路径/权限/时间/熵/网络细节在平台层完成，Rust 核心不得直接 `stat`/`open`/`socket`。
- 平台层新增方法须同步更新 `platform.rs` trait 文档、两侧实现、测试桩（`MemPlatform` 等）与计划契约说明；保持 `ai_cli_run(args, p, h) -> i32` 签名不变。
- `ai_bridge.c` 只承担：路由/启用判定、子进程管道与超时、输出解析、确认交互、C 侧护栏、执行 `exec_segment`、C 审计；不得重复实现业务/HTTP/会话逻辑。
- **解析一致性**：`ai_bridge.c` 的 `;`/`|`/`>`/`<` 切分与 `cmain.c` argv 归一必须与 `shell.c` 的实际执行解析、`ai-core/tools/guards.rs` 的 Rust 护栏逐字节等价（分号切分严格按 `shell.c find_unquoted_semicolon`：仅 `"` 切换引号状态，`'` 与 `\` 不保护 `;`；空白判空仅含空格/`\t`/`\r`/`\n`；三层统一拒绝除 `\t` 外 C0 控制字符及 `0x7F`，防 NUL 截断与终端欺骗）；Linux `ai.sh` 二次护栏同样对齐。任何 shell 解析逻辑修改必须同步修改各层并增加差分/对拍测试（随机变异 + 白名单 + 相对 `shell.c` 危险执行模型 0 绕过）。
- 新增 shell 配置项或 C 侧护栏名单时，须同时评估 `ai-core` 首层护栏与 C 兜底护栏的一致性，不能只改一层。C 兜底必须从 `/etc/ai/ai.json`、`/etc/ai/policy.json`、`$HOME/.ai/ai.json`、`$HOME/.ai/policy.json` 合并自定义 `deny_commands` 到默认名单（并集）；使用严格有界 JSON 解析（拒绝注释、尾随逗号、非法代理项/NUL、深度 >64、非 UTF-8、NUL 字节），单文件解析失败仅回滚该文件增量并保留默认 fail-closed 名单，输出英文告警。

### 5.3 文件与目录约定

- 用户级文件统一位于 `$HOME/.ai/`：`ai.json`、`policy.json`、`key`、`sessions/<id>.jsonl`、`audit.jsonl`、`approved/`（Linux 队列）；若 `HOME` 未设置，Rust 核心回退 `/home/root`（Linux shell 队列 fallback 规则需与计划同步并在文档注明）。
- 配置模板位于 `hardwares/raspix/system/etc/basic/ai/`，由构建流程拷贝到镜像 `/etc/ai/`；不得在代码中硬编码与模板冲突的默认值（默认值必须与 `config.rs` 常量一致）。
- 构建产物（`target/`、`aarch64/` 下 `.o/.d`）不提交、不留在源码树影响审计；提交前清理。

## 6. Rust 编码规范细化

1. **无 panic 原则**：库代码禁止 `unwrap`/`expect`/`panic!`/切片越界；所有字符串切片/截断必须先检查 `is_char_boundary` 或按字节规则保证 ASCII 边界（如 `guards.rs` 的 `split_pipe_stages`/`parse_cmain_args`）。
2. **算术与长度**：长度比较使用 `checked_*`/`saturating_*`；对上限（命令 1024B、工具输出 256 KiB、文件读取 64 KiB、JSON 深度 64、会话 256 KiB/裁剪 192 KiB、HTTP 响应 16 MiB）必须定义命名常量并集中引用，不得散落魔数。
3. **分配与缓冲**：`no_std+alloc` 下避免无界 `Vec` 增长；解析外部输入（JSON、SSE、工具参数、文件目录）必须设置字节/数量/深度上限，并在达到上限时返回错误或带明确截断标记的结果。
4. **错误处理**：使用 `AiError` 变体；`exit_code()` 映射必须保持：参数/会话/配置/密钥/JSON/IO/护栏/工具错误 → 2；HTTP/TLS/网络错误 → 3；成功/纯文本回答/用户取消（CLI 层面）→ 0（具体按计划 §4.4 与现有测试）。错误消息不得包含密钥；构造 `AiError::Http` 的片段必须 `redact_secret`。
5. **UTF-8/字节**：对外部字节流（SSE、文件内容、审计）使用 `from_utf8_lossy` 或不完整缓冲策略，不得因半字符 panic；所有 `\uXXXX` 转义必须按 Unicode 规则合并码点并拒绝非法代理项（已有实现，新增功能复用）。
6. **资源与状态**：`Session`/`Config`/`ToolRegistry`/`AgentLoop` 保持单一职责；不新增全局可变状态；插件静态注册；不引入线程/异步运行时。
7. **依赖管理**：`ai-core` 不添加任何 `[dependencies]`；`ai-linux` 依赖保持计划固定版本（`ureq 2.x` 及 features），修改依赖需同步 `Cargo.lock` 并说明安全/体积影响；禁止引入 `dsh-rs`/`cordis-rust`/`tokio`。
8. **Clippy/格式**：提交前运行 `cargo fmt --check` 与 `cargo clippy`（若工具链可用）；`no_std` 目标下确保无 `std` 泄漏（`cargo check --target aarch64-unknown-none -p ai-core -p ai-ewokos`）。

## 7. C 编码规范细化

1. **风格**：沿用现有 4 空格缩进、K&R 大括号、`static` 内部函数、每行一条语句；C99 标准（按现有 CFLAGS）；启用 `-Wall -Wextra`，新增代码必须 0 warning。
2. **缓冲与字符串**：所有 `snprintf` 检查返回值与截断（返回值 < 缓冲区大小）；禁止 `strcpy`/`strcat`/`sprintf`/`gets`；固定缓冲区大小用命名宏并做输入长度上限检查（如 `AI_GUARD_MAX_CMD`）；避免栈上超大数组（超过 4 KiB 优先静态/堆并检查分配失败）。
3. **解析与归一**：`tokenize_cmain` 的池大小计算必须覆盖最坏 token 分隔符/终止符，修改规则时用 ASan/UBSan + canary + 模糊差分验证；`find_unquoted_*` 的引号/转义跟踪必须与 `shell.c` 对应函数一致，禁止“看起来等价”的手写第二套规则。
4. **护栏 fail-closed**：解析失败、空 stage、空 argv、token 截断、非法配置一律拒绝并返回原因；新增危险命令/模式必须同时更新 Rust 与 C 两层护栏及测试。重定向目标/复杂 shell 语法要么纳入校验，要么显式拒绝，不得静默放行。
5. **进程/管道/fd**：`fork` 后子进程只调用 async-signal-safe 函数并尽快 `exec`/`_exit`；父子两端每一对 pipe fd 在所有成功/失败路径上都必须关闭；读循环必须处理 `EAGAIN`/`EINTR`、EOF、上限截断与超时；超时或失败必须 `kill` + `waitpid` 回收，避免僵尸进程；不得在持有锁/关闭前未清理 fd 的情况下返回。
6. **权限与原子写**：创建文件/目录显式设置 0600/0700 并 `fchmod`/复核；临时文件使用唯一名称（`O_EXCL`/`O_NOFOLLOW` 防符号链接）；写后 `rename` 原子替换；不得对共享路径假设独占。
7. **日志与审计**：所有 `fprintf`/错误日志使用英文；审计 JSON 转义必须覆盖 `"`、`\`、控制字符并校验/替换非法 UTF-8；审计失败仅告警不阻塞主流程；日志不得打印密钥。
8. **FFI 契约**：`shim.c` 的每个 `ai_shim_*` 函数与 Rust 声明逐项核对（参数类型、返回码、错误语义）；`HttpClient` 流回调严格遵循 `0=continue / 非 0=abort`；任何 FFI 变更必须同步检查 `ai-ewokos/src/lib.rs` 声明与测试。

## 8. Shell 脚本规范（`ai.sh`）

1. **兼容性**：脚本同时被 bash 与 zsh `source`；所有函数体必须两个 shell 下语法正确（`bash -n` 与 `zsh -f -n` 通过）。使用两 shell 通用写法；确需差异时用 `BASH_VERSION`/`ZSH_VERSION` 明确分支，并为两分支分别测试。
2. **Shell 选项与变量**：不依赖用户 `set -e`/`set -u` 行为；所有局部变量 `local`；变量展开加双引号（除明确的模式匹配）；命令替换后检查空值与退出码；不修改用户 `PROMPT_COMMAND`/`precmd_functions` 既有项（仅幂等追加/移除自身钩子，保留原退出码 `$?`）。
3. **交互与确认**：AI 输出只展示 + 询问 `[y/N]`；仅显式 `y`/`Y` 确认；`n`/空/EOF/Ctrl-D 一律取消且不执行；确认后命令必须再次经过 C 侧/脚本侧护栏（控制字符、`&&`、超长、deny、`rm -rf /`、`dd of=`、重定向目标等）。Linux `ai.sh` 必须实现与 C 桥接/Rust `guards.rs` 对等的二次护栏，禁止仅依赖 `/bin/ai` 内部首层护栏；不得对未校验文本执行 `eval`。
4. **批准队列**：文件名绑定主 shell PID（`queue-$$.cmd`），内容固定两行（PID + 命令）；目录 0700、文件 0600，校验非符号链接/属主 EUID/权限/精确行数/无 NUL/无控制字符；使用 `mktemp` + `mv` 原子入队、原子 `mv` 认领后先清理再 `eval`；drain 必须在主 shell 交互提示符钩子（bash `PROMPT_COMMAND`、zsh `precmd_functions`）执行并保留 `$?`。
5. **非交互/脚本边界**：`-c`、脚本模式、管道 stdin、非 tty 默认不触发 AI；bash 用 `BASH_EXECUTION_STRING` 拒绝 `-c`，zsh 用 `ZSH_EVAL_CONTEXT` 检测 `cmdarg`（按审计 AUD-M5 修复）；早退统一输出 `<cmd>: command not found` 并返回 127，不弹确认、不入队、不残留队列文件。
6. **错误与清理**：临时文件/队列/认领文件失败必须清理；不得留下半写文件；不得在错误路径 swallowing exit code 导致调用方误判；路径/权限校验失败输出明确英文错误并安全返回。
7. **测试**：改动 `ai.sh` 必须使用真实 bash 与真实 zsh PTY 做交互/取消/队列对抗/重复 source/`-c` 回归；不能用直接调用内部函数替代真实 `command_not_found_handle(r)` 派发。

## 9. 异常处理与安全规范

### 9.1 统一错误处理矩阵

| 场景 | 核心/平台行为 | CLI 退出码 / shell 行为 | 约束 |
|---|---|---|---|
| 参数非法、session ID 非法 | 返回 `AiError::InvalidArg/Session` | exit 2 | 不读 stdin、不写会话/网络 |
| 配置/JSON 非法 | `AiError::Config/Json` | exit 2 | 错误消息给出文件名/原因，不含 key |
| 缺少 key/权限过宽 | `AiError::Key` | exit 2 | 不输出 key 内容 |
| 护栏拒绝（命令/工具） | `AiError::Guard` 或 `ToolOutput::err` | 作为工具结果回填/拒绝提议，不执行 | fail-closed，原因英文明确 |
| 路径越界/deny_read_paths | `AiError::Guard` | 工具错误，不读取 | 先归一化再做边界与拒绝名单 |
| HTTP 非 2xx/API error/JSON error | `AiError::Http` | exit 3 | 响应片段 200 字符内并脱敏 |
| 网络/TLS/超时/DNS 失败 | `AiError::Http` | CLI exit 3；shell 桥接回退原路径、不挂起 | 测试必须验证回退与不泄露 key |
| shell 桥接缺 `/bin/ai`/非 0 退出/无输出 | 不需要错误类型 | 回退 `not found!`，原 shell 继续 | 不吞掉原命令路径 |
| 审计写失败 | 仅警告 | 不影响主流程/执行 | 审计失败可观测但不阻塞 |
| 文件/平台 IO 失败 | `AiError::Io` | exit 2 / 工具错误 | 清理临时文件与 fd，不 panic |

### 9.2 安全强制条款

1. **绝不自动执行**：`ai` 只生成提议；任何路径都不得在未获交互 `y/Y` 确认时执行 shell 命令；`write_file`/`edit_file` 等写工具保持禁用且不实现。
2. **双层护栏一致**：Rust 工具层与 C 桥接层对 shell 提议执行同一逐段判定语义；修改 shell 解析（`;`/`|`/`>`/`<`/引号/转义/`cmain` argv）必须同步更新两侧与对拍测试，禁止单边放宽。
3. **密钥保护**：key 仅从环境变量或权限合规的 `$HOME/.ai/key` 读取；不得出现在 stdout/stderr/日志/审计/会话/错误消息/进程中明文参数（通过 stdin 传 prompt）；HTTP 错误片段强制脱敏；默认配置与镜像不得预置 key。`base_url` 必须在配置加载与请求构造两处校验为 `https://`，禁止 `http://` 等明文协议携带 `Authorization`；若确需本地测试 HTTP，仅允许显式开关 + 回环地址，并记录风险。
4. **敏感路径保护**：凡由配置派生的敏感路径（`api_key_file`、`session_dir`、审计/会话/批准队列目录）必须自动加入 `deny_read_paths` 或等效拒绝读取集合，不能只依赖默认路径；只读工具不得读取任何会话/密钥/审计内容。
5. **传输安全**：HTTPS 强制证书链与域名校验，禁止 `HttpsRequestSetInsecure`；EwokOS 与 Linux 两侧均禁用 HTTP 重定向（`SetMaxRedirections(req,0)` / `.redirects(0)`）；握手/校验/熵失败 fail-closed；超时必须生效。
6. **文件权限**：`.ai`、`sessions`、`approved` 目录 0700；`key`、`audit.jsonl`、session 文件、队列文件 0600；写入/追加/创建后必须确保权限，宽松权限应收紧；拒绝符号链接目录/文件跟随（按 AUD-M3/M4 修复）。
7. **只读工具边界**：`read_file` ≤64 KiB、`grep`/`glob` 深度 ≤8、文件数 ≤500、总字节 ≤256 KiB；输出上限严格执行（含截断提示本身）；`grep`/`glob` 不越界遍历，不跟随不可控链接（按 AUD-M4）。
8. **审计完整性**：每次请求/桥接决策写 `audit.jsonl`（0700/0600，字段完整、合法 JSON、无 key、C 侧非法 UTF-8 处理）；按 AUD-M1 补 `logd` klog 摘要；审计失败仅降级告警。
9. **熵源门禁**：在 EwokOS 目标板使用真实 API key 前，必须解决 AUD-H1（硬件 TRNG/内核熵池）；未解决前仅允许 mock/QEMU/宿主测试，文档与发布说明明确禁止真机真实 key。

## 10. 构建与发布流程

1. 修改 `system/basic/bin/shell/`、`etc/basic/` 或内核外系统组件后，按顺序执行：`make x` → `make projs ai` → `make sd`（不得在 `make projs ai` 后再运行 `make x`）；仅修改 `projects/ai` 交叉代码时执行 `make projs ai` → `make sd`。命令前设置 `PATH=/opt/aarch64-none-elf/bin:$PATH`。
2. 禁止修改 `kernel/`（本期范围约束）；不得回退 `kernel/platform/common_objs.mk` 等用户本地构建修复；不修改默认 `init.rd` 网络服务开关与 `system/platform/aarch64/make.rule`。
3. 镜像与 `/bin/ai`、`/bin/shell`、`/etc/ai/*.json` 构建后必须核对 sha256 与源文件一致性；确认最终镜像不含 API key、`Cargo.lock` 可 `--locked` 构建、`/bin/ai` 为静态 ELF 且无未解析动态符号。
4. 交叉编译验证：`cargo check/test --locked`；`ai-ewokos` 需验证 `aarch64-unknown-none` 编译；`shim.c`/`ai_bridge.c` 必须在目标 CFLAGS 下 0 warning（`-Wall -Wextra`）。
5. 提交前清理构建产物与临时文件，不提交测试 key、临时日志、`target/`/`aarch64/` 产物；不在未获授权时执行 git 提交/重置操作。

## 11. 测试规范

1. **host 单测**：`cargo test --locked -p ai-core --target-dir /tmp/<唯一目录>`、`-p ai-linux`；不得使用环境预置 `CARGO_TARGET_DIR` 污染共享缓存；核心单测必须覆盖计划 Host 1–9 契约、SSE 跨 chunk/多行/截断、JSON 边界、配置合并/key 权限、session 修复/裁剪、工具限额/路径护栏、shell 护栏全向量、错误脱敏与退出码。
2. **护栏测试**：每次改 `guards.rs` 或 `ai_bridge.c` 必须运行 C/Rust 双向差分/随机变异对拍（危险执行样本不得有 `BYPASSES=0` 以外的任何绕过），并覆盖：`@` 前缀、转义/单引号/双引号 `|`、`rm \-rf`/`""-rf`/`-r ""/path`、`dd ""of=`/`\of=`、`&&`/换行/超长、重定向目标（按 AUD-M2 修复后新增）；C 侧用 ASan/UBSan + canary 验证缓冲边界。
3. **shell 集成**：`ai.sh` 用真实 bash 与真实 zsh PTY 做交互派发测试（不能手调内部函数冒充真实 `command_not_found_handle(r)`），覆盖父 shell `cd`/`export` 持久、`n`/空/EOF/`Ctrl-D` 取消无残留、队列权限/符号链接/伪造多行/NUL/PID 校验、`PROMPT_COMMAND`/`precmd_functions` 兼容与重复 source 幂等、`-c`/`-i -c` 非交互早退 127、无 key/网络失败回退。
4. **QEMU 目标验证**：使用 `/tmp` 镜像副本并加 `-snapshot`，禁止直接挂正式镜像；Q1–Q10 与 G1–G4 按计划 §8 执行；UART 单条输入分块慢发避免 >100B 丢字节；测试结束关闭 QEMU 并无残留进程；记录审计 `audit.jsonl` 每行可 `json.loads`、权限 0700/0600、无 key。
5. **测试质量**：断言要直接验证目标行为而非间接现象；新增/修改测试需确认不是假阳性（如 AUD-L8 多行 SSE 用例修复）；错误/提示文案改英文时同步更新断言；测试名称体现回归编号与意图。
6. **回归门禁**：每次提交附测试命令、结果与日志路径；R4 独立评审（安全/质量）通过并记录结论；未通过的 P0/P1 必须修复并复验，不得以“依赖用户确认”降级绕过安全护栏缺陷。

## 12. 评审检查清单（合并前逐项勾选）

### 12.1 代码与规范

- [ ] 注释、提示、日志、错误、系统提示词为英文；源文件 CJK 扫描 0 命中（`\u` 转义除外并有注释）。
- [ ] 命名符合 §3；新增公共 API 有 `///` 文档注释；复杂/安全逻辑有“为什么”注释。
- [ ] 只读改动范围，无无关重构/格式化；无构建产物、测试 key、临时文件。
- [ ] `cargo fmt --check`/`clippy`（可用时）通过；`ai-core` 无 `std`/unsafe/外部 crate；`unwrap`/`expect` 仅在测试。

### 12.2 安全与功能

- [ ] 仅提议不自动执行；确认只接受 `y/Y`；无绕过确认路径；写工具未启用。
- [ ] shell 护栏/路径护栏/C 兜底与 Rust 首层语义一致；重定向目标、符号链接、自定义 deny 名单按审计项处理或明确记录残余风险。
- [ ] 密钥不落日志/stdout/stderr/会话/审计；错误脱敏；文件权限 0700/0600；临时文件唯一且原子写；`base_url` 强制 `https://`（AUD-H2）；配置派生的 session/audit/key 路径均进入拒绝读取集合（AUD-M8）。
- [ ] TLS 证书/域名校验开启；禁用 insecure；两侧禁重定向；超时/DNS/网络失败 fail-closed 且不挂起 shell；熵源门禁符合 AUD-H1 要求。
- [ ] Linux `ai.sh` 二次护栏与 C/Rust 护栏语义一致（AUD-M9）；重定向目标/符号链接/自定义 deny 名单按审计项闭环或明确残余风险（AUD-M2/M3/M4/M6）。
- [ ] 审计字段/权限/JavaScript/JSON 合法性；新增行为有审计；`logd` klog 摘要按计划实现或记录偏差。

### 12.3 测试与验收

- [ ] host 单测、C 差分对拍、真实 bash/zsh PTY 测试通过；新增边界有测试且无假阳性。
- [ ] QEMU/真机（允许时）按计划执行；镜像/bin/配置 sha256 核对；`Cargo.lock --locked` 可构建。
- [ ] 文档（计划/设计/审计/规范）与实现偏差已同步；R4 评审签字放行。

## 13. 文档维护

- 本规范由项目开发团队共同维护；当计划契约、工具链或安全要求变化时，先更新本规范再按规范改代码。
- 审计发现的问题在修复后应补充对应测试与规范条款，避免复发；重大架构/接口变更需在 `.trae/documents/` 下同步记录决策与影响范围。
