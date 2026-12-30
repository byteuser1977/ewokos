# EwokOS AI 支持说明：编译、安装与使用

本目录用于存放 EwokOS AI 原生 shell 支持的相关文档。本 README 面向开发者与使用者，介绍 `projects/ai` 的整体说明、编译构建、镜像制作与安装部署、运行配置以及常用接口。

更完整的项目内部实现说明与代码级接口文档见：`projects/ai/README_CN.md`（中文）与 `projects/ai/README.md`（英文）；开发规范见本目录下 [AI支持EwokOS后续开发代码规范.md](./AI支持EwokOS后续开发代码规范.md)。

> **分支说明**：AI 支持相关代码当前位于 `projects/ai` 功能分支及其关联子模块（`projects`、`hardwares`、`projects/browser/libs/ewebview`）的 `projects/ai` 分支，子模块已 fork 到 `byteuser1977` 名下。请勿直接在主分支上提交自定义修改，后续特性开发与修复均在 `projects/ai` 分支开展。

***

## 1. 项目概述

EwokOS AI 支持为 ARM64（树莓派 3B / 4B；3B 为首要验证目标，4B 已支持启动）提供 AI 原生交互 shell 能力，并在 Linux 上复用同一 Rust 核心提供用户态 `ai` 工具及 bash/zsh 集成。

核心设计：

- **AI 只提议、绝不自动执行**：`ai` 只输出说明与单行命令提议（标记行 `@@EWOK_AI_CMD@@<command>`）；shell 展示说明并询问 `[y/N]`，只有用户输入首字符为 `y/Y` 后才执行。
- **只读工具**：内置 `read_file`、`grep`、`glob` 只读工具，`shell` 工具仅生成提议；写工具（`write_file`/`edit_file`）本期禁用且未实现。
- **零第三方依赖核心**：`ai-core` 使用 `#![no_std]` + `alloc`，自带严格 JSON 解析/序列化与 OpenAI 兼容适配器，无 `unsafe`、无外部 crate。
- **远程模型推理**：默认调用 OpenAI 兼容 API（`deepseek` / `https://api.deepseek.com/v1` / `deepseek-chat`），支持 SSE 流式响应与 `mock` 测试 provider。
- **会话与审计**：会话按 append-only JSONL 持久化至 `$HOME/.ai/sessions/`（单会话 ≤256 KiB，超出从最早事件裁剪至 192 KiB）；操作审计写入 `$HOME/.ai/audit.jsonl`，权限 0600，不记录 API key。
- **双平台实现**：EwokOS 侧 `/bin/ai` 为静态 aarch64 ELF，通过 `shim.c` + `libtinyhttpsc`（BearSSL）访问 HTTPS；Linux 侧 `ai` 使用 `ureq`，通过 `linux/ai.sh` 集成 shell 的 `command_not_found_handle(r)`。

> **重要安全限制（务必阅读）**：EwokOS 当前 libc 的 `getentropy` 为软件 PRNG（非密码学安全），且内核未提供硬件 TRNG/熵池接口。**在硬件熵源问题解决前，禁止在真实树莓派上使用真实 API key**；仅允许 `mock`、QEMU 或 Linux 宿主环境进行验证。

***

## 2. 核心模块与相关文件

| 模块/文件                                               | 说明                                                                           |
| --------------------------------------------------- | ---------------------------------------------------------------------------- |
| `projects/ai/crates/ai-core/`                       | 共享核心（`no_std + alloc`）：配置、JSON、会话、工具与护栏、AgentLoop、OpenAI/Mock LLM 适配器、CLI 分发 |
| `projects/ai/crates/ai-ewokos/`                     | EwokOS 平台适配：`EwokPlatform`、`EwokHttpClient`、全局分配器、panic handler、导出 C `main`  |
| `projects/ai/shim.c`                                | EwokOS C shim：文件/权限/目录/时间/熵封装与 tinyhttpsc 流式读取桥接                             |
| `projects/ai/crates/ai-linux/`                      | Linux 平台实现：`LinuxPlatform`、`LinuxHttpClient`（`ureq`，禁用重定向）、`main.rs`         |
| `projects/ai/linux/ai.sh`                           | Linux bash/zsh 集成脚本：未知命令触发 AI、确认后在当前 shell 执行、批准队列                           |
| `system/basic/bin/shell/ai_bridge.c`                | EwokOS shell 桥接：自然语言路由、pipe/fork 调用 `/bin/ai`、C 侧二次护栏、确认交互与审计                |
| `system/basic/bin/shell/{shell.c,shell.h,Makefile}` | 交互主循环钩子与 `find_exec`/`exec_segment` 导出                                       |
| `hardwares/raspix/system/etc/basic/ai/`             | 默认配置模板 `ai.json` 与 `policy.json`（安装到 rootfs `/etc/ai/`）                      |
| `projects/browser/libs/ewebview/libtinyhttpsc/`     | BearSSL/tinyhttpsc TLS 验证时间与熵源 fail-closed 补丁                                |

数据流向简述：

```text
交互 shell 输入
  ├─ 已知命令 / 内建命令 / 特殊语法（; | & > <） -> 原 shell 路径
  └─ 自然语言/未知命令
       └─ ai_bridge.c（EwokOS）或 ai.sh（Linux）
            └─ /bin/ai 或 ai（ai-core + 平台适配 + tinyhttpsc/ureq）
                 ├─ 读取 $HOME/.ai 配置、key、会话，调用 OpenAI 兼容 API
                 ├─ 只读工具循环（read_file/grep/glob），最多 max_steps 步
                 └─ 输出解释 + 末行 @@EWOK_AI_CMD@@<单行命令>
       └─ 展示说明 -> 二次护栏 -> 询问 [y/N] -> 仅 y/Y 后执行
```

***

## 3. 环境准备

### 3.1 硬件与系统

- 目标板：树莓派 3B / 4B（ARM64）。Pi3B 为首要验证目标；Pi4B 已支持启动（`tools/bootfs/raspix` 固定官方 firmware 1.20260915 的 `start4.elf/fixup4.dat/bcm2711-rpi-4-b.dtb` 与精简 `config.txt`）。可运行 Linux 的构建机上需具备 aarch64 裸机交叉工具链。
- 可选：QEMU `system-aarch64`（`-M raspi3b`）用于 QEMU 调试（QEMU 无 WiFi 模型，仅验证 mock/桥接/护栏/审计流程）。
- 真实树莓派验收还需：USB 转 TTL 串口线、SD 卡、网络配置及稳定供电。

### 3.2 编译依赖

- GNU Make、`gcc`、`mke2fs`、`e2cp`（e2tools）、`debugfs`（e2fsprogs）、`python3`、分区工具（`parted`/`mkfs.vfat`/`mkfs.fat` 或仓库 `tools/makesd.sh`）；整卡镜像脚本 `tools/make_sdcard_img.py` 构建无需 root 权限（`mkfs.fat` + 纯 Python FAT32 填充 + `e2cp`/`debugfs` 校验）；
- aarch64 裸机工具链（如 `aarch64-none-elf-gcc`/`ld`），默认加入 PATH：
  ```bash
  export PATH=/opt/aarch64-none-elf/bin:$PATH
  ```
- Rust 工具链（`rustc`/`cargo`）及裸机 target：
  ```bash
  rustup target add aarch64-unknown-none
  ```
- 首次构建 Linux 版 `ai` 需访问 crates.io 下载 `ureq` 等依赖（仓库已包含 `projects/ai/Cargo.lock`，推荐使用 `--locked`）；构建 `ai-ewokos` 交叉目标不依赖外部网络。

### 3.3 获取代码（含子模块）

本项目位于 `projects/ai` 分支，`.gitmodules` 指向 `byteuser1977` 下的子模块 fork：

```bash
git clone https://github.com/byteuser1977/ewokos.git
cd ewokos
git checkout projects/ai
git submodule update --init projects hardwares
git -C projects submodule update --init browser/libs/ewebview
```

如需跟踪官方上游，可另外添加远程并仅用于同步主分支：

```bash
git remote add upstream https://github.com/MisaZhu/ewokos.git
git fetch upstream
```

***

## 4. 编译构建

### 4.1 完整构建 EwokOS 镜像（含 AI 支持）

在 `hardwares/raspix/system/` 目录下按固定顺序执行：

```bash
cd hardwares/raspix/system
export PATH=/opt/aarch64-none-elf/bin:$PATH

make x            # 构建系统基础组件、网络库、tinyhttpsc、shell 等
make projs ai     # 构建 projects/ai 并合并到 rootfs
make sd           # 打包生成 root_aarch64.img（约 4 分钟）
make sdcard       # 可选：生成完整整卡镜像 ewokos_sdcard.img（MBR FAT32 bootfs + ext3 rootfs）
python3 ../../../tools/make_sdcard_img.py --verify-image ewokos_sdcard.img
```

> **注意顺序**：
>
> - 必须在 `make x` 之后再执行 `make projs ai`，且**不要在 `make projs ai` 后再次执行 `make x`**（会破坏最终合并结果）。
> - 仅修改 `projects/ai` 交叉代码时，可执行 `make projs ai && make sd`。
> - 修改 shell 桥接（`system/basic/bin/shell/*`）或默认配置（`hardwares/raspix/system/etc/basic/ai/*`）后，应执行完整的 `make x` → `make projs ai` → `make sd`。
> - 仅修改 `system/basic/bin/shell/*` 时可单独重编 shell 并快速重打包：`make -C system/basic/bin/shell ARCH=aarch64 HW=raspix`，再在 `hardwares/raspix/system` 执行 `make final && make sd`（或在完整产物上重新 `make sdcard`）。
> - `make sd` 只重打包 rootfs；生成可直接烧录的完整 SD 镜像需使用 `make sdcard` 或 `tools/make_sdcard_img.py`，不要将 `root_aarch64.img` 当作整卡镜像写入 SD 卡起始位置。

主要产物：

| 产物          | 位置                                                                   | 说明                                                                                                                 |
| ----------- | -------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------ |
| 根文件系统镜像     | `hardwares/raspix/system/root_aarch64.img`                           | ext3（可通过 `FS=ext2` 调整），写入 SD 卡 rootfs 分区                                                                           |
| 完整整卡镜像      | `hardwares/raspix/system/ewokos_sdcard.img`                          | MBR + FAT32 bootfs + ext3 rootfs，可直接烧录 SD 卡；由 `make sdcard` 或 `tools/make_sdcard_img.py` 生成，可用 `--verify-image` 校验 |
| 内核镜像        | `hardwares/raspix/kernel/kernel8.img`                                | 写入 SD 卡 bootfs 分区                                                                                                  |
| AI 可执行程序    | `hardwares/raspix/system/build_aarch64/bin/ai`（及镜像内 `/bin/ai`）       | 静态 aarch64 ELF                                                                                                     |
| Shell 可执行程序 | `hardwares/raspix/system/build_aarch64/bin/shell`（及镜像内 `/bin/shell`） | 含 `ai_shell_try_handle` 钩子                                                                                         |
| AI 默认配置     | `hardwares/raspix/system/etc/basic/ai/{ai.json,policy.json}`         | 构建时复制到镜像 `/etc/ai/`                                                                                                |

### 4.2 单独编译/测试 `projects/ai`

以下命令在 `projects/ai` 目录执行（使用独立 `--target-dir` 避免污染源码树）：

```bash
cd projects/ai

# EwokOS 交叉静态库（依赖 aarch64-unknown-none target）
cargo build --release --locked --target-dir /tmp/ai-target \
  --target aarch64-unknown-none -p ai-ewokos

# Linux 版 ai 可执行文件
cargo build --release --locked --target-dir /tmp/ai-target -p ai-linux
# 产物：/tmp/ai-target/release/ai

# host 单元测试
cargo test --locked --target-dir /tmp/ai-core-test -p ai-core
cargo test --locked --target-dir /tmp/ai-linux-test -p ai-linux
```

`projects/ai/Makefile` 也提供快捷目标（默认不带 `--locked`/`--target-dir`）：

```bash
make host    # cargo build --release -p ai-linux
make test    # cargo test -p ai-core
make clean
```

### 4.3 QEMU 调试镜像

QEMU `raspi3b` 无 WiFi 模型，可使用 `mock` provider 验证桥接、确认、护栏与审计流程。务必使用 `/tmp` 下的副本或加 `-snapshot`，避免污染正式镜像：

```bash
cp hardwares/raspix/system/root_aarch64.img /tmp/root_aarch64_test.img
cd hardwares/raspix/kernel
qemu-system-aarch64 -M raspi3b -kernel kernel8.img \
  -drive file=/tmp/root_aarch64_test.img,format=raw,if=sd \
  -display none -serial null -serial mon:stdio
```

登录账号：`root` / `root`。串口输入建议分块慢发，避免单次 >100B 高速灌入导致丢字节。

***

## 5. 安装部署

### 5.1 制作 SD 卡并烧录（树莓派）

SD 卡需要两个分区：分区 1（FAT32，卷标 `bootfs`）存放固件与 `kernel8.img`；分区 2（ext3，卷标 `rootfs`）写入 `root_aarch64.img`。详细说明可参考 [14-raspi-image.zh.md](../wiki/14-raspi-image.zh.md)。

#### 推荐：生成并烧录完整整卡镜像

仓库提供整卡镜像脚本 `tools/make_sdcard_img.py`，会把 `tools/bootfs/raspix`（Pi4 官方 firmware 1.20260915 的 `start4.elf/fixup4.dat/bcm2711-rpi-4-b.dtb` + 精简 `config.txt`）、`hardwares/raspix/kernel/kernel8.img` 与 `root_aarch64.img` 一起打包为 MBR 整卡镜像：

```bash
cd hardwares/raspix/system
export PATH=/opt/aarch64-none-elf/bin:$PATH
make x && make projs ai
make sdcard        # 生成 ewokos_sdcard.img（约 1 GiB：FAT32 bootfs + ext3 rootfs）
python3 ../../../tools/make_sdcard_img.py --verify-image ewokos_sdcard.img
```

也可直接指定归档输出路径并校验（构建产物统一归档到固件目录，如 `D:\ewokos_firmware`，按版本命名并附 SHA-256）：

```bash
python3 tools/make_sdcard_img.py \
  --boot-dir tools/bootfs/raspix \
  --kernel hardwares/raspix/kernel/kernel8.img \
  --rootfs hardwares/raspix/system/root_aarch64.img \
  --out /mnt/d/ewokos_firmware/ewokos_sdcard_vN.img
python3 tools/make_sdcard_img.py --verify-image /mnt/d/ewokos_firmware/ewokos_sdcard_vN.img
(cd /mnt/d/ewokos_firmware && sha256sum ewokos_sdcard_vN.img > SHA256SUMS_vN.txt)
```

写卡方式（任选其一）：

- Windows：使用 Rufus / balenaEtcher 将整卡镜像写入 SD 卡；
- Linux：`lsblk` 确认设备号后执行 `sudo dd if=ewokos_sdcard_vN.img of=/dev/sdX bs=4M status=progress conv=fsync`。

> 不要将 `make sd` 产出的 `root_aarch64.img` 直接烧录到 SD 卡起始位置（它是单独的 ext3 根分区镜像，不是整卡镜像）。

#### 手动分区烧录（备选）

Linux 下可使用仓库脚本一键分区（**务必先确认设备号，避免误写系统盘**）：

```bash
lsblk
sudo tools/makesd.sh /dev/sdX
```

手动方式示例：

```bash
sudo parted /dev/sdX mklabel msdos
sudo parted /dev/sdX mkpart primary fat32 4MiB 132MiB
sudo parted /dev/sdX mkpart primary ext3 132MiB 100%
sudo mkfs.vfat -F 32 -n bootfs /dev/sdX1
sudo dd if=hardwares/raspix/system/root_aarch64.img of=/dev/sdX2 bs=1M status=progress
sudo mount /dev/sdX1 /mnt/boot
sudo cp tools/bootfs/raspix/* hardwares/raspix/kernel/kernel8.img /mnt/boot/
sudo umount /mnt/boot
```

> macOS 下无法直接挂载 ext3，分区 2 的 `root_aarch64.img` 写入需在 Linux 环境完成（见上述 wiki 章节）。
>
> 单独编译应用/驱动不会自动更新 `root_aarch64.img`，烧录前必须重新执行 `make sd`；确认镜像时间戳晚于新编译产物。

烧录完成后：

- 串口调试：接 USB-TTL（115200 8N1）观察启动日志并登录（默认账号 `root`/`root`，以设备本地配置为准）；
- 远程登录：设备启用网络与 `sshd` 后可用 `ssh root@<device-ip>` 登录；登录 shell 支持 AI 自动路由（见 §6.3）。

> Pi4 启动依赖 bootfs 中与当前 bootloader EEPROM 匹配的 firmware 与 `config.txt`（`arm_64bit=1`、`kernel=kernel8.img`、`hdmi_force_hotplug=1` 等）。`make sdcard` 默认使用 `tools/bootfs/raspix`，修改 bootfs 文件后需重新生成整卡镜像。

### 5.2 EwokOS 运行时配置

以下操作均在设备本地执行（SSH 或串口登录后），不要把密钥写入仓库、镜像或文档。

#### 5.2.1 系统就绪检查

```sh
date                    # 必须为当前时间；停在 1970 会导致 TLS 证书校验 fail-closed
ping 223.5.5.5          # 确认网络/DNS 出网；DNS 默认 223.5.5.5、8.8.8.8
ls -l /bin/ai /bin/shell               # 确认 AI 程序与带桥接的 shell 存在
```

- 默认 `/etc/xwin/init.rd` 中 `wland`、`netd`、`telnetd`、`sshd` 可能为注释状态；真机联网/远程登录时仅在**测试设备本地**配置 `/etc/wlan/network.json` 并启用相关服务，不要修改仓库默认 `init.rd`。
- 校时依赖 `timed`/NTP 或本地设置；时间不正确时 HTTPS 请求会失败（退出码 3）。
- 当前 EwokOS `getentropy` 为非密码学软件 PRNG，门禁要求真机禁止真实 API key（见 §7 与 ROADMAP R-1/R-2）；若仅做临时功能验证，请使用低权限/临时 key，验证完成后立即删除 `$HOME/.ai/key`。

#### 5.2.2 配置模型与 API key

三种方式任选其一（推荐 A 或 B）：

**A. 首次交互向导**：直接运行 `ai ask` 或 `ai chat`，若配置不完整且 stdin 为交互终端，会依次提示 Base URL、Model、API Key（回车接受默认值），保存到 `$HOME/.ai/ai.json` 与 `$HOME/.ai/key`（0600）。

**B. 命令行设置（推荐，密钥经 stdin 传入，不出现在进程参数中）**：

```sh
printf '%s\n' 'sk-...' | ai model set \
  --url https://api.deepseek.com/v1 \
  --model deepseek-chat \
  --api-key-stdin
```

`--api-key KEY` 已禁用（避免密钥暴露在 `ps` 参数中）；不带 `--api-key-stdin` 时仅更新 URL/模型并保留 `~/.ai/ai.json` 其他字段。

**C. 手动编辑文件**：

```sh
mkdir -p $HOME/.ai && chmod 700 $HOME/.ai
cat > $HOME/.ai/ai.json <<'EOF'
{
  "provider": "deepseek",
  "base_url": "https://api.deepseek.com/v1",
  "model": "deepseek-chat"
}
EOF
printf '%s' 'sk-...' > $HOME/.ai/key
chmod 600 $HOME/.ai/key
```

- key 解析优先级：环境变量 `EWOK_AI_API_KEY` > 配置文件项 `api_key_file`（默认 `$HOME/.ai/key`）。
- key 文件必须是普通文件（拒绝符号链接），权限满足 `mode & 077 == 0`（`chmod 600`），否则拒绝读取并返回退出码 2；不要通过命令行参数、日志或会话传递密钥。

配置生效检查：

```sh
ai model       # 显示 provider / base_url / model / api_key_source（不显示 key 明文）
ai config      # 显示完整公开配置（不含 key 明文）
```

`ai.json` 与 `policy.json` 的完整字段表和合并顺序见 §6.2。

#### 5.2.3 安全策略文件

- 默认策略位于 `/etc/ai/policy.json`，用户级覆盖为 `$HOME/.ai/policy.json`（优先级更高）。
- `deny_commands` 取多层并集；`deny_read_paths` 取并集且优先于 `allowed_roots`；`require_confirmation` 在代码中固定为 `true`，不能通过配置关闭。
- 常用调整：在 `$HOME/.ai/policy.json` 增加 `deny_commands`、收窄 `allowed_roots` 或补充 `deny_read_paths`（`$HOME/.ai`、`api_key_file` 与自定义 `session_dir` 会自动加入只读拒绝路径）。

#### 5.2.4 最小验证命令

```sh
# 1) mock 流程验证（无需网络与 key）
ai ask --provider mock --mode shell "list files"

# 2) 真实模型最小请求
ai ask "只回复 OK"

# 3) shell 提议模式（只输出提议，不执行）
ai ask --mode shell "列出当前目录文件，只给出一条命令，不要使用重定向"

# 4) 会话与审计
ai session list
ai session show <session-id>
tail -n 5 $HOME/.ai/audit.jsonl
```

失败时按 §9 排查；会话与审计均不保存 key 明文。

### 5.3 真机首次配置与验收清单（EwokOS）

1. 烧录完整镜像（§5.1）并启动；串口（115200 8N1）或 SSH 登录（默认 `root`/`root`，以设备本地配置为准）。
2. 检查 `date`、`ping 223.5.5.5`、`/bin/ai`、`/bin/shell`。
3. 按 §5.2.2 配置模型与密钥；`ai model` / `ai config` 输出符合预期且 `api_key_source` 指向预期来源。
4. 最小验证：`ai ask "只回复 OK"`；`ai ask --mode shell "列出当前目录文件，只给出一条命令"`。
5. 交互 shell 验收：输入系统命令（如 `date`）正常执行；输入自然语言（如“今天几号”）触发 AI，显示 `AI proposes to execute: date` 与 `Execute? [y/N] `，输入 `y` 回车执行；输入 `n`/直接回车打印 `Cancelled`。
6. SSH 交互登录 shell 同样支持自动路由（`CONSOLE_ID=ssh`）；`ssh host '<cmd>'` 一次性 `-c`、脚本模式、管道 stdin 不触发 AI，详见 §6.3。
7. 检查 `$HOME/.ai/sessions/` 与 `$HOME/.ai/audit.jsonl`（0600，不含 key 明文）。
8. 验收结束后清理测试密钥：`rm -f $HOME/.ai/key`（并取消临时 `EWOK_AI_API_KEY`）。

### 5.4 Linux 安装

```bash
# 1. 构建 ai
cargo build --release --locked --target-dir /tmp/ai-target -p ai-linux

# 2. 安装到 PATH
install -d -m 755 ~/.local/bin
install -m 755 /tmp/ai-target/release/ai ~/.local/bin/ai

# 3. 配置 API key（环境变量或文件，推荐文件 0600）
install -d -m 700 ~/.ai
install -m 600 /path/to/key ~/.ai/key

# 4. 在 ~/.bashrc 或 ~/.zshrc 中加载集成脚本
source /path/to/ewokos/projects/ai/linux/ai.sh

# 5. 可选环境变量
export EWOK_AI_SHELL=1        # 0 关闭 AI hook；1 启用（默认按 tty 判断）
export EWOK_AI_BIN=ai         # 指定 ai 可执行文件路径
```

重新打开 bash/zsh 后，直接输入自然语言即可触发 AI；确认后命令在当前 shell 中执行（`cd`/`export` 等内建命令对父 shell 生效）。

***

## 6. 运行与配置说明

### 6.1 CLI 用法与命令参考

```text
ai ask [--mode shell] [--session ID] [--provider P] [--thinking | --thinking-full | --no-thinking] [prompt]
ai chat [--session ID] [--provider P] [--thinking | --thinking-full | --no-thinking]
ai session list
ai session show <ID>
ai model [show]
ai model set [--url URL] [--model MODEL] [--api-key-stdin]
ai config
provider P: deepseek | openai | mock; session ID: [A-Za-z0-9_-]{1,64}
```

| 命令                     | 说明                                                                                                                                                           | 退出码                                                     |
| ---------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------- |
| `ai ask ...`           | 单轮提问；`--mode shell` 时 stdout 末行输出 `@@EWOK_AI_CMD@@<单行命令>`（无提议则无标记行）；无 `[prompt]` 时从 stdin 读到 EOF（上限 1 MiB）；`--provider` 覆盖配置                                 | 0 成功；2 参数/配置/密钥/会话/JSON/IO/护栏错误；3 网络/TLS/超时/API/HTTP 错误 |
| `ai chat ...`          | 多轮 REPL，逐行读 stdin；`exit`/`quit` 或 EOF 退出；有提议时额外输出 `proposed command: <cmd>`                                                                                  | 同上                                                      |
| `ai session list`      | 列出 `$HOME/.ai/sessions/*.jsonl` 摘要：`<id>\tevents=<n>\tlast_ts=<ms>\t<首条用户消息摘要>`；目录不存在返回 0                                                                    | 0                                                       |
| `ai session show <ID>` | 展示会话事件（`session:`、`user`、`assistant`、`tool_call`、`tool`）                                                                                                     | 非法 ID/不存在 2                                             |
| `ai model [show]`      | 显示当前模型配置（`provider`、`base_url`、`model`、`api_key_source`），不显示 key 明文                                                                                          | 0                                                       |
| `ai model set ...`     | 更新 `$HOME/.ai/ai.json`（保留其他字段）；`--api-key-stdin` 从 stdin 读入密钥并关闭回显写入 key 文件（默认 `$HOME/.ai/key`，0600）；命令行 `--api-key KEY` 已禁用；`--url` 必须 HTTPS；至少提供一项；不打印 key | 0/2                                                     |
| `ai config`            | 输出公开配置 JSON（不含 key 明文，仅含 `api_key_source`）；配置警告写 stderr 并返回 0                                                                                                | 0                                                       |

其它规则：

- `--provider P`：`deepseek`、`openai` 或 `mock`；`--session ID`：仅允许 `[A-Za-z0-9_-]`，长度 1–64；
- 启动就绪检查：执行 `ai ask` / `ai chat` 前若未配置默认模型或模型不可运行（非 mock 时缺少有效 HTTPS `base_url`、模型名或可读 API key），交互式终端会启动模型配置向导（依次输入 Base URL、Model、API Key，回车使用默认值，保存到 `$HOME/.ai/ai.json` 与 `$HOME/.ai/key`）；非交互管道环境直接返回退出码 2 并提示使用 `ai model set`，不会阻塞读取 stdin；
- 思维链与工具进度（写 stderr，不污染 stdout 答案/标记行）：`--thinking`/`--thinking-full`/`--no-thinking` 或环境变量 `EWOK_AI_THINKING=1|0|full|auto`（默认 `auto`，仅 stderr 为 TTY 时开启）；DeepSeek `deepseek-chat` 为非思考模型（不返回 `reasoning_content`），可切到 `deepseek-reasoner` 查看推理；输出统一对 API key 脱敏。

常用示例：

```bash
# 使用 mock 验证提议流程（无需网络/key）
ai ask --provider mock --mode shell "list files"

# 从 stdin 读取 prompt
echo "show current directory" | ai ask --provider mock --mode shell --session demo

# 多轮对话与会话查看
ai chat --provider mock --session demo
ai session list
ai session show demo

# 配置模型地址、模型名与 API key（保存到 $HOME/.ai/ai.json 与 $HOME/.ai/key，0600）
printf '%s\n' 'sk-...' | ai model set --url https://api.deepseek.com/v1 --model deepseek-chat --api-key-stdin

# 查看当前模型配置（不显示 key 明文）
ai model

# 查看公开配置（不含 key 明文）
ai config
```

交互式 shell 的路由、确认与审计操作见 §6.3。

### 6.2 配置与文件位置

配置合并顺序（后者覆盖前者）：

1. 内置默认值；
2. `/etc/ai/ai.json`；
3. `/etc/ai/policy.json`；
4. `$HOME/.ai/ai.json`；
5. `$HOME/.ai/policy.json`。

`$HOME` 未设置时回退 `/home/root`。主要配置项：

```json
{
  "provider": "deepseek",
  "base_url": "https://api.deepseek.com/v1",
  "model": "deepseek-chat",
  "max_tokens": 512,
  "temperature": 0,
  "timeout_ms": 30000,
  "max_steps": 4,
  "session_dir": "$HOME/.ai/sessions"
}
```

```json
{
  "require_confirmation": true,
  "deny_commands": [
    "reboot", "halt", "poweroff", "shutdown", "mkfs",
    "passwd", "su", "sudo", "mount", "umount"
  ],
  "disabled_tools": ["write_file", "edit_file"],
  "allowed_roots": ["$HOME", "/tmp"],
  "deny_read_paths": [
    "$HOME/.ai/key",
    "$HOME/.ai/sessions",
    "$HOME/.ai/audit.jsonl"
  ]
}
```

- `allowed_roots`：只读工具可访问的根目录；`deny_read_paths` 取各层并集且优先于 `allowed_roots`；`deny_commands` 取各层并集；`disabled_tools` 默认禁用写工具；
- `mock_script`：可选字符串数组，按顺序循环消费（字符串为命令提议，`{"text":"..."}` 为纯文本，`{"command":"..."}` 为命令）；仅配置 `mock_script` 且未显式配置 `provider` 时默认以 mock 运行；
- 环境变量：`EWOK_AI_API_KEY`（最高优先级 key 来源）、`EWOK_AI_SHELL`（`0` 关闭 shell 桥接，`1` 强制）、`EWOK_AI_BIN`（Linux 集成指定 ai 路径）、`EWOK_AI_THINKING`（`auto`/`1`/`0`/`full`）、`EWOK_AI_FORCE_TEST`（仅测试）、`HOME`；
- 运行时文件：
  - 会话：`$HOME/.ai/sessions/<session-id>.jsonl`（0600；单会话 ≤256 KiB，超出从最早事件裁剪至 192 KiB）
  - 审计：`$HOME/.ai/audit.jsonl`（0600；Rust 字段 `ts/session/provider/model/prompt_summary/proposal/error`，C 桥接行含 `event: shell_bridge`）
  - Linux 批准队列：`$HOME/.ai/approved/queue-$$.cmd`（0600，用后即删）
  - API key：`$HOME/.ai/key`（0600）或环境变量 `EWOK_AI_API_KEY`

#### 配置字段参考

| 配置项                    | 默认值                           | 说明                                                                  |
| ---------------------- | ----------------------------- | ------------------------------------------------------------------- |
| `provider`             | `deepseek`                    | 模型提供方：`deepseek` / `openai` / `mock`                                |
| `base_url`             | `https://api.deepseek.com/v1` | API 地址，必须 `https://`                                                |
| `model`                | `deepseek-chat`               | 模型名；可换 `deepseek-reasoner` 查看思维链                                    |
| `api_key_file`         | `$HOME/.ai/key`               | API key 文件（0600，拒绝符号链接）                                             |
| `timeout_ms`           | `30000`                       | 单次 HTTP 请求超时（毫秒）                                                    |
| `max_tokens`           | `512`                         | 回复 token 上限                                                         |
| `temperature`          | `0`                           | 采样温度                                                                |
| `max_steps`            | `4`                           | AgentLoop 单轮最多模型调用步数；只读工具循环耗尽时以 `Reached the maximum step limit` 结束 |
| `session_dir`          | `$HOME/.ai/sessions`          | 会话 JSONL 目录（自动加入只读拒绝路径）                                             |
| `allowed_roots`        | `["$HOME", "/tmp"]`           | 只读工具可访问根目录                                                          |
| `deny_read_paths`      | 见上                            | 只读拒绝路径（并集，优先于 allowed\_roots）                                       |
| `deny_commands`        | 见上                            | 禁止提议/执行的命令（各层并集，C 侧与 Rust 侧均校验）                                     |
| `disabled_tools`       | `["write_file","edit_file"]`  | 禁用工具列表                                                              |
| `mock_script`          | `[]`                          | mock 脚本数组                                                           |
| `require_confirmation` | `true`                        | 代码固定为 true，不可通过配置关闭                                                 |

### 6.3 交互式 shell 操作（EwokOS 与 Linux）

#### 自动路由规则

| 输入                                              | 行为                                                    |
| ----------------------------------------------- | ----------------------------------------------------- |
| 已有系统命令（`date`、`ls`、`ai` 等）                      | 按原 shell 执行，不调用 AI                                    |
| 内建命令 `exit`/`cd`/`export`/`history`/`set_stdio` | 原 shell 执行                                            |
| 含未引用 `;`/`\|`/`&`/`>`/`<` 的输入                   | 按原 shell 语法执行，不触发 AI                                  |
| 绝对/相对路径命令（`/bin/ls`、`./app`）                    | 原 shell 执行                                            |
| `!<命令>`                                         | 去掉 `!` 强制按原 shell 命令执行                                |
| 其它自然语言/未知命令                                     | 自动调用 `/bin/ai ask --mode shell --session shell-<pid>` |

- EwokOS 启用条件（`system/basic/bin/shell/ai_bridge.c`）：`EWOK_AI_SHELL=0` 关闭；`=1` 强制（要求 `fd_in==0`）；未设置时在本地 TTY（`isatty(0)==1`）或交互式远程登录（`CONSOLE_ID=ssh`/`telnet`，sshd/telnetd 用管道驱动 stdin 也启用）启用；`-c` 一次性命令、脚本模式、管道 stdin 不启用。
- Linux：由 `projects/ai/linux/ai.sh` 的 `command_not_found_handle(r)` 集成，仅交互式 bash/zsh 触发；确认后通过批准队列回到父 shell 执行（`cd`/`export` 持久生效）。

#### 确认与执行流程（EwokOS）

1. 输入自然语言 → 桥接 fork 子进程运行 `/bin/ai ask --mode shell --session shell-<pid>`，整体 120s 看门狗（超时杀子进程并回退原 shell）。
2. AI 解释文本直接输出；若输出含 `@@EWOK_AI_CMD@@<cmd>` 提议：
   - 先过 C 侧二次护栏（拒绝换行、`&&`、超过 1024B、`deny_commands`、`rm -rf /`、`dd of=` 等）；被拒时打印原因、不执行；
   - 通过则打印 `AI proposes to execute: <cmd>` 并提示 `Execute? [y/N] `；
   - 仅精确输入 `y`/`Y`（裁剪两侧空白）后，按未引用 `;` 分段调用 `exec_segment` 在当前 shell 执行；`yes`/其他输入或空/EOF/Ctrl-D 打印 `Cancelled`；
3. `/bin/ai` 缺失、非 0 退出、超时或无自然语言回复时回退原 shell 路径（如 `'<命令>' not found!`），不挂起 shell。
4. 每次桥接决策追加审计行到 `$HOME/.ai/audit.jsonl`（`event: shell_bridge`，含 `exec`/`accepted`/`cmd`/`ts`）。

注意：

- 确认必须在**同一个交互终端**输入 `y`；不存在自动确认开关（`require_confirmation` 强制为 true）。
- 无交互通道（`ssh host '<cmd>'` 一次性执行、脚本、管道 stdin）不会进入 AI 确认流程，应由调用方直接执行确定命令。
- SSH 交互登录（有 pty 或无 pty 的交互 shell channel）会像本地控制台一样进入桥接；输入系统命令仍直接执行，不产生额外延迟。

#### 会话、审计与调试操作

```sh
ai session list                   # 查看全部会话摘要
ai session show shell-<pid>       # 查看当前交互 shell 的会话事件
tail -n 20 $HOME/.ai/audit.jsonl  # 查看桥接/Rust 审计记录（不含 key 明文）
```

#### 常见交互现象

- `Reached the maximum step limit (max_steps=4)`：模型连续 4 步都在调用只读工具（或编造未注册工具如 `TodoItem`）而未提出 `shell` 命令；在 `$HOME/.ai/ai.json` 增大 `max_steps`（如 12），或直接要求“只给出一条 shell 命令”。当前可用工具仅 `shell`/`read_file`/`grep`/`glob`。
- SSH 中输入中文仍显示 `'<原文>' not found!`：旧镜像未对 SSH 管道 stdin 启用路由；升级到包含 `CONSOLE_ID=ssh/telnet` 判定的镜像后，交互式 SSH 登录即可自动路由。
- HTTPS 报 `failed to connect ... resource temporarily unavailable (errno=1)`：旧版本 socket 非阻塞 connect 未返回 `EINPROGRESS` 导致误判连接失败；升级到已修复 `system/network/libs/socket/src/socket.c` 的镜像即可。

***

## 7. 安全说明与已知限制

1. **熵源门禁**：EwokOS `getentropy` 为非密码学 PRNG，未解决前禁止真机使用真实 API key；仅允许 mock/QEMU/宿主环境。内核 CSPRNG/硬件熵源、本地 API key 加密与防泄露方案已登记为 roadmap 暂缓项，后续解决。
2. **`base_url` HTTPS 校验**：配置加载与请求入口均强制要求 `base_url` 使用 `https://`，拒绝空串、空白/控制字符及明文 HTTP/FTP 等 scheme（AUD-H2 已修复）。
3. **护栏与路径加固**：AI 命令提议默认拒绝未引用重定向（`>`、`<`）；`$HOME/.ai`、`api_key_file` 与自定义 `session_dir` 自动加入 `deny_read_paths`；Linux `ai.sh` 与 C 桥接/ Rust 护栏同步执行二次校验；符号链接/临时文件加固与审计 `logd` 摘要等剩余项仍按审计报告后续批次处理。
4. **默认配置安全**：镜像与仓库配置不预置 API key；`write_file`/`edit_file` 默认禁用；只读工具限制在 `allowed_roots` 且受输出上限约束（`read_file` ≤64 KiB、`grep`/`glob` 深度 ≤8、文件数 ≤500、总输出 ≤256 KiB）。
5. **QEMU 限制**：`raspi3b` 无 WiFi 模型，不能在 QEMU 中验证真实网络与真实 API；真机需本地启用 wland/netd 并完成校时。
6. **AgentLoop 步数限制**：默认 `max_steps=4`，单轮最多 4 次模型调用；模型若只调用只读工具（或编造未注册工具）而不产出 `shell` 提议，会以 `Reached the maximum step limit` 结束，可在 `$HOME/.ai/ai.json` 增大 `max_steps`（见 §6.3）。
7. **远程 shell 与确认**：交互式 SSH/telnet 登录 shell（`CONSOLE_ID=ssh/telnet`）与本地 TTY 一样启用 AI 路由；`ssh host '<cmd>'` 的 `-c` 一次性执行、脚本、管道 stdin 不启用。命令提议必须由用户在同一个交互终端输入 `y`，不存在自动确认开关。

***

## 8. 测试与验证

```bash
cd projects/ai

# 核心与平台 host 单测
cargo test --locked --target-dir /tmp/ai-core-test -p ai-core
cargo test --locked --target-dir /tmp/ai-linux-test -p ai-linux

# Linux 二进制构建验证
cargo build --release --locked --target-dir /tmp/ai-target -p ai-linux
```

验证要点：

- `ai-core`：配置合并与 key 权限、JSON 边界、会话修复/裁剪、SSE 跨 chunk/多行/截断、工具护栏与限额、mock 提议、错误脱敏与退出码；
- `ai-linux`：平台文件权限/目录/HTTP（禁重定向、超时）与脚本队列环境测试；
- EwokOS 侧：QEMU 使用镜像副本验证 `/bin/ai`、桥接确认/取消、护栏拒绝、审计 JSONL、回退 `not found!`；
- Linux shell：真实 bash/zsh PTY 验证父 shell 中 `cd`/`export` 持久、取消无残留、队列权限校验；
- 发布前检查：正式镜像、`build_aarch64/bin/{ai,shell}`、`etc/ai/*.json` 与源码一致；`/bin/ai` 为静态 ELF；镜像与配置扫描无 API key。

***

## 9. 常见问题排查

| 现象                                                                                   | 排查/解决                                                                                                                 |
| ------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------- |
| `make projs ai` 后重新 `make x` 导致 AI 不生效                                               | 构建顺序错误：必须 `make x` → `make projs ai` → `make sd`，不要在 `projs` 后再执行 `make x`                                            |
| 烧录后系统仍是旧版本                                                                           | 单独编译不会更新 `root_aarch64.img`，需重新 `make sd` 并重新烧录                                                                       |
| `ai` 启动报密钥权限错误（exit 2）                                                               | 检查 `$HOME/.ai/key` 权限，执行 `chmod 600 $HOME/.ai/key` 与 `chmod 700 $HOME/.ai`                                            |
| 真机 HTTPS 证书校验失败                                                                      | 检查系统时间是否停在 1970，需通过 `timed`/NTP 校时；检查 DNS/出网（`ping 223.5.5.5`）                                                        |
| 真机无网络                                                                                | 默认 `init.rd` 中 `wland`/`netd` 为注释状态，需仅在测试设备本地配置并启用                                                                    |
| QEMU 中无法调用真实 API                                                                     | QEMU `raspi3b` 无 WiFi 模型，属预期；使用 `mock` 验证流程                                                                           |
| `/bin/ai` 不存在或异常时 shell 卡住                                                           | 桥接已设置 120s 看门狗并回退 `not found!`；检查镜像中 `/bin/ai` 是否存在及网络服务状态                                                            |
| EwokOS 构建报 `aarch64-none-elf-*` 找不到                                                  | 确认 `export PATH=/opt/aarch64-none-elf/bin:$PATH`                                                                      |
| `hardwares` 推送提示 Git LFS 未安装                                                         | 安装 `git-lfs`（主机构建工具）后再推送                                                                                              |
| `ai: network/TLS/HTTP request failed ... resource temporarily unavailable (errno=1)` | 旧镜像中 socket 非阻塞 connect 未返回 `EINPROGRESS`，被 tinyhttpsc 误判为失败；升级到已修复 `system/network/libs/socket/src/socket.c` 的镜像     |
| `Reached the maximum step limit (max_steps=4); the tool-call loop was aborted`       | 默认步数上限 4，模型只调用了只读/未注册工具（如编造的 TodoItem）未产出 `shell` 提议；在 `$HOME/.ai/ai.json` 增大 `max_steps`（如 12），或直接要求“只给出一条 shell 命令” |
| SSH 交互 shell 输入自然语言报 `'<原文>' not found!`                                             | 旧镜像仅 `isatty(0)==1` 时启用 AI 路由；升级到包含 `CONSOLE_ID=ssh/telnet` 判定的 `ai_bridge.c` 后，交互式 SSH/telnet 登录自动路由（`-c`/脚本模式仍不触发）  |
| `ai model set --api-key ...` 报不支持                                                    | 命令行明文 key 参数已禁用；改用 `printf '%s\n' 'sk-...' \| ai model set ... --api-key-stdin` 或交互式向导/手动文件                           |
| `make_sdcard_img.py` 报 `根分区不是 ext2/ext3（magic=0x0000`                                | 有并发 `make sd` / `make sdcard` 正在重写 `root_aarch64.img`；等待其结束后重跑打包，避免并发操作同一镜像                                           |
| 整卡镜像烧录后仍为旧系统                                                                         | 仅执行 `make sd` 只更新 `root_aarch64.img`；需重新 `make sdcard`（或 `tools/make_sdcard_img.py`）生成完整整卡镜像并烧录到 SD 卡起始位置             |

***

## 10. 相关文档

- [projects/ai/README\_CN.md](../../projects/ai/README_CN.md)：项目详细中文说明（模块、接口、函数、测试与限制）
- [projects/ai/README.md](../../projects/ai/README.md)：项目英文说明
- [AI支持EwokOS后续开发代码规范.md](./AI支持EwokOS后续开发代码规范.md)：后续开发编码、命名、注释、安全与测试规范
- [ROADMAP.md](./ROADMAP.md)：暂缓安全事项路线图（本地 API key 加密/防泄露、内核熵源、真机验收）
- [docs/wiki/14-raspi-image.zh.md](../wiki/14-raspi-image.zh.md)：树莓派镜像制作与烧录详细步骤
- 工作区内部文档（未随仓库分发）：`.trae/documents/AI支持EwokOS内核执行计划.md`、`AI支持EwokOS代码审计报告.md`、`AI支持EwokOS下一阶段开发计划.md`
