# EwokOS 全功能固件设计（raspix / Raspberry Pi 3B 优先）

## 1. 目标与范围

设计一个面向 `hardwares/raspix`（AArch64，树莓派 3B 为首要目标、兼容 Pi 4/5 构建产物）的全功能固件 **EwokOS Full Firmware**，在 EwokOS 基础系统之上尽量纳入 `projects/` 中所有在目标硬件上可构建、可运行的功能，同时保证：

- 默认启动可用、不过度占用 Pi 3B 的 1 GiB 内存；
- 不破坏现有 `make x` → `make projs` → `make sd` 构建体系；
- 不预置任何 API key、WiFi 密码等敏感信息；
- 大体积/强依赖硬件的项目按“可用/条件可用/不纳入”清晰分层，避免把不可用功能误打进固件；
- 提供可复现的构建清单、镜像分区方案、启动配置与验收标准。

## 2. 目标硬件与资源约束

| 项目 | 约束 |
|---|---|
| 架构 | AArch64（`ARCH=aarch64`，`HW=raspix`） |
| 首要目标 | Raspberry Pi 3B（BCM2837，1 GiB RAM，VC4/V3D 2.1） |
| 兼容目标 | Pi 4 / Pi 5 使用同一 `raspix` 镜像，GPU 能力按硬件自动降级/启用 |
| 图形 | Pi 3B 上 `PGL_G3D` 的 V3D 4.2 后端会回退到 CPU/NEON 光栅化；重 3D 应用不保证流畅 |
| 存储 | 当前 `make sd` 固定生成 512 MiB ext3 镜像，无法容纳全部项目 |
| 网络 | 板载 WiFi 使用 `wland` + `netd`；QEMU `raspi3b` 无可用 WiFi/虚拟网卡驱动 |
| 安全约束 | EwokOS `getentropy` 仍为非密码学 PRNG，真机真实 API key 门禁仍在 Roadmap R-2 |

## 3. 固件分层与项目清单

### 3.1 系统基础层（非 `projects/`，由 `make x` 提供）

- 内核：`hardwares/raspix/kernel/kernel8.img`
- 基础工具/驱动：`/bin`、`/sbin`、`/drivers`、`/lib`、`/etc/basic`
- 网络栈：`netd`、`wland`、`socket` 库（配合 `/etc/network/init.rd`）
- 图形/桌面基础：`console`、`xserverd`、`libx`、默认窗口管理器等
- 服务：`timed`、`sshd`/`telnetd`（默认配置保持安全基线，不预置密钥）

### 3.2 `projects/` 项目分类

#### A. 核心包含（所有 raspix 全功能固件默认纳入）

| 项目 | 功能 | 安装/依赖说明 |
|---|---|---|
| `ai` | AI shell 客户端、模型配置、桥接工具 | `/bin/ai`、`/etc/ai/{ai.json,policy.json}`；依赖 `browser/libs/ewebview/libtinyhttpsc`（静态链接） |
| `browser` | Web 浏览器（ewebview/WebView 引擎） | `/apps`/相关浏览器可执行与 WebView 资源；依赖 `browser/libs/ewebview` |
| `ewuikit` | EWUI 应用 UI 组件 | 依赖 `browser` 的 WebView 引擎 |
| `sdl2` | SDL2 + image/mixer/gfx/ttf 库 | 供 `video` 等使用 |
| `opengl` | EGL/GLES2（portablegl）栈 | 供 `imgui`、`3dapps`、`re3`、`opencl` 使用 |
| `vulkan` | Vulkan 实现与工具 | 依赖 `opengl`（GPU 前端） |
| `imgui` | Dear ImGui GLES2/Vulkan 后端 | 供 `3dapps` 使用 |
| `3dapps` | GLES2/Vulkan 演示程序 | 依赖 `opengl`、`vulkan`、`imgui` |
| `apps` | 计算器、日历、时钟、SndPlayer 等桌面小应用 | 安装到 rootfs/apps |
| `games` | 纸牌、扫雷等经典游戏 | 安装到 rootfs/apps |
| `xwm` | 窗口管理器变体（mac9/macosx 等） | 需与 `/etc/x` 默认 WM 配置匹配 |
| `nx11` | Nano-X / Xlib 兼容层 | 供 X11 程序使用 |
| `ereader` | TXT/PDF 阅读器与书架 | 依赖图形/字体资源 |
| `video` | FFmpeg + 视频播放器 | 依赖 `sdl2`；Pi 3B CPU 解码较慢，建议小体积文件 |
| `camera` | UVC 摄像头预览（YUY2/MJPEG） | 仅接入兼容 USB 摄像头时可用 |
| `re3` | GTA III 移植（EGL/GLES2） | 依赖 `opengl`；Pi 3B 上性能受限，作为可选内置 |
| `opencl` | OpenCL CPU 后端 + GPU 后端入口 | Pi 3B 仅 CPU 设备可用；GPU 路径依赖 `opengl` 编译链 |
| `macemu` | Basilisk II 68k Mac 模拟器 | 需要用户提供 ROM/系统镜像 |
| `minivmac` | Mini vMac Mac Plus 模拟器 | 需要用户提供 ROM/系统镜像 |
| `nesemu` | NES 模拟器 | 需要用户提供 ROM |
| `git` | Git（支持 HTTP(S) remote） | 需初始化 `projects/git/upstream` 子模块 |
| `lighttpd` | 轻量 Web 服务器（wolfSSL TLS） | 需初始化 `projects/lighttpd/upstream` 子模块；按需启动 |
| `bash` | GNU Bash 移植 | 需初始化 `projects/bash/upstream` 子模块；作为可选 shell |

#### B. 条件可用（初始化子模块后可纳入 Full 镜像，受 Pi 3B 资源限制）

| 项目 | 条件与定位 | 默认策略 |
|---|---|---|
| `Python` | 需初始化 `projects/Python/3.12/upstream`；生成 `/bin/python3` 及 `/lib/python3.12`，体积较大 | 纳入“完整开发镜像”；Pi 3B 单进程运行，避免重脚本 |
| `PyTorch` | 依赖 `Python`，CPU 子集可在 raspix 运行；无 GPU/KUDA 加速时性能有限 | 纳入完整镜像，供小模型/推理验证 |
| `vLLM` | 依赖 `PyTorch`/`Python`；纯 Python 推理服务，Pi 3B 仅能跑极小模型 | 完整镜像可选；默认不自动启动服务 |
| `SGLang` | 依赖 `vLLM`/`PyTorch`/`Python`，纯 Python | 完整镜像可选；默认不自动启动服务 |
| `nshdesk` | 需初始化 `nshdesk` 子模块且具备 Rust >= 1.97 + aarch64-unknown-linux-musl；当前子模块为空，Makefile 会跳过 | 可选，不作为 Full 硬依赖 |
| `kllm` | 仅 `SUPPORTED_HW := orin.nano strix.halo e300`；raspix 上 Makefile 自动跳过 | **不纳入 raspix 镜像**（不属于目标硬件可用功能） |

#### C. 明确不纳入固件

| 项目 | 原因 |
|---|---|
| `kudacc` | Host 工具（nvcc 兼容编译器），非目标镜像内容，按需在主机执行 `make -C projects kudacc` |
| `kuda` / `llm` | 作为 `kllm`/PyTorch 的支撑库按需构建；无对应硬件运行时不单独打包 |
| `nshdesk`（未初始化子模块时） | 子模块为空，构建自动跳过；如启用需先完成子模块初始化和 Rust musl 环境准备 |
| `kllm` | raspix 不支持其 KUDA GPU 路径，Makefile 跳过 |

> `projects/data` 会在 `make projs` 时自动复制到 `/data/`（books/images/media/sounds/sprites/test/videos），属于固件公共数据资产，不单独作为应用计数。

### 3.3 固件配置档

建议提供三档命名，构建时通过项目列表选择：

| Profile | 项目集合 | 目标场景 |
|---|---|---|
| `ai-lite` | 系统基础 + `ai` + `projects/data` | 当前验证镜像，最小体积 |
| `full` | A 类核心项目 + `macemu/minivmac/nesemu` + `git` + `lighttpd` + `bash` + `Python/PyTorch/vLLM/SGLang`（子模块就绪前提） | “所有可用功能”全功能镜像 |
| `full-desktop` | A 类核心项目 + 模拟器 + `git/lighttpd/bash`，不含 Python/PyTorch/vLLM/SGLang | 512 MiB～1 GiB 级别、Pi 3B 日常使用 |

推荐默认交付 **Full Firmware** 使用 2 GiB rootfs；若只做 Pi 3B 演示可退化为 `full-desktop`。

## 4. 固件镜像布局设计

### 4.1 SD 卡分区方案

```text
MBR:
├─ 分区 1: FAT32, 128 MiB, 卷标 bootfs
│   ├─ bootcode.bin / start.elf / fixup.dat 等 GPU 固件
│   ├─ config.txt（从 tools/bootfs/raspix/config.txt 适配）
│   ├─ cmdline.txt（如需）
│   └─ kernel8.img（hardwares/raspix/kernel/kernel8.img）
└─ 分区 2: ext3, 建议 2 GiB（Pi 3B 最少 1 GiB，Full 推荐 2～4 GiB）, 卷标 rootfs
    ├─ /bin /sbin /drivers /lib /usr /apps
    ├─ /etc（系统配置、数据库、AI 配置模板、网络配置模板）
    ├─ /data（projects/data 公共资产）
    ├─ /home（初始用户 home，不预置密钥）
    ├─ /models（可选模型目录，出厂为空）
    └─ /tmp（运行时由 ramfsd 挂载）
```

### 4.2 根镜像尺寸改造

当前 `hardwares/raspix/system/Makefile` 的 `sd` 目标固定：

```make
dd if=/dev/zero of=${SD} bs=1k count=512k
```

全功能固件需改为可配置大小，例如：

```make
ROOTFS_SIZE_MB ?= 2048
dd if=/dev/zero of=${SD} bs=1M count=${ROOTFS_SIZE_MB}
```

- 默认保持 512 MiB 时仍兼容旧流程；
- Full 构建传入 `ROOTFS_SIZE_MB=2048`（或 4096）；
- 生成后可对 SD 卡分区执行 `resize2fs` 扩展，保留构建灵活性。

## 5. 启动与系统配置设计

### 5.1 启动服务（`/etc/basic/init.rd`、`/etc/network/init.rd`）

1. 基础驱动：`uartd`、`powerd`、`timerd`、`piped`、`ramfsd`、`nulld`
2. 网络：`wland`、`netd`、`timed`；WiFi 凭据只允许在设备本地配置，仓库默认不写入
3. 远程访问：`sshd`/`telnetd` 按安全需要启停；默认不启用明文 telnet 公网暴露
4. 图形：`xserverd` + 默认 `xwm`（如 misa），`console` 串口保留调试
5. AI：
   - `/etc/ai/ai.json` 默认 `provider=deepseek`、`base_url=https://api.deepseek.com/v1`、`model=deepseek-chat`
   - `/etc/ai/policy.json` 使用默认 deny_commands 与工具策略
   - 不预置 `$HOME/.ai/key`；首次使用 `ai model set` 或启动向导配置
6. 大服务（`lighttpd`、Python 推理服务、模拟器）不默认自启，提供文档化手工启动命令

### 5.2 运行时目录与权限

- `/home/root/.ai` 首次创建时 0700；key/会话/审计文件 0600；
- `/tmp` 使用 ramfs；模型/数据目录只读或按用户权限；
- 审计/日志输出到 `/home/root/.ai/audit.jsonl`（0600），不记录 API key；
- 固件出厂不包含任何 API key、WiFi 密码、SSH 私钥之外的敏感凭据（`ssh_host_rsa_key.der` 若必须存在应重新生成或明确标注测试用途）。

### 5.3 内存与性能策略

- Pi 3B 1 GiB RAM 下，不建议同时运行桌面、浏览器、FFmpeg 播放与 Python 推理；
- `full` 镜像中 Python/PyTorch/vLLM/SGLang 仅按需手动启动；
- Pi 3 上 OpenGL/3D 使用 CPU/NEON 回退属于预期行为，文档标注性能限制；
- 如后续系统支持 swap/zram，可配置为可选优化，不影响基础启动。

## 6. 构建流程设计

### 6.1 前置准备

```bash
# 工具链
export PATH=/opt/aarch64-none-elf/bin:$PATH

# Rust 交叉目标（EwokOS ai 构建）
rustup target add aarch64-unknown-none

# 初始化需要的外部子模块（按需；nshdesk 可选）
cd projects
git submodule update --init --recursive --depth 1 \
  browser/libs/ewebview bash/upstream git/upstream lighttpd/upstream Python/3.12/upstream
```

> `kllm` 在 raspix 自动跳过；`nshdesk` 当前为空子模块，启用前需额外准备 Rust musl 工具链。

### 6.2 构建系统基础

```bash
cd hardwares/raspix/system
make x
```

> 如修改了内核或 shell，必须重新执行 `make x`；不要在 `make projs` 之后再反向执行 `make x`。

### 6.3 构建项目清单（Full 推荐顺序）

```bash
make projs \
  sdl2 opengl vulkan imgui 3dapps \
  games apps xwm ereader video camera \
  browser ewuikit nx11 re3 \
  macemu minivmac nesemu \
  git lighttpd bash \
  ai \
  Python PyTorch vLLM SGLang \
  PROJS_NOSEL=1
```

说明：
- 依赖顺序已按 `projects/Makefile` 的依赖边排列，避免并行构建时找不到已暂存的库；
- 如不构建 Python/PyTorch/vLLM/SGLang，可删除最后一行，即得到 `full-desktop`；
- 当前 `projects/Makefile` 中 `opencl` 可选加入（需排在 `opengl` 后）：`opencl`。

### 6.4 生成镜像

```bash
make sd ROOTFS_SIZE_MB=2048
```

生成物：
- 根文件系统：`hardwares/raspix/system/root_aarch64.img`
- 内核：`hardwares/raspix/kernel/kernel8.img`
- 启动分区模板：`tools/bootfs/raspix/*`

SD 卡烧录：按 `docs/wiki/14-raspi-image.zh.md` 使用 `tools/makesd.sh` 分区，将 bootfs 文件与 `kernel8.img` 复制到 FAT32 分区，将 `root_aarch64.img` 用 `dd` 写入 ext3 分区。

## 7. 固件清单与可追溯性

建议构建结束后生成 `/etc/firmware-manifest.json`（由构建脚本采集）：

```json
{
  "name": "ewokos-full-raspix",
  "arch": "aarch64",
  "hw": "raspix",
  "kernel_sha256": "...",
  "rootfs_sha256": "...",
  "projects": {
    "ai": {"included": true, "path": "/bin/ai"},
    "browser": {"included": true},
    "Python": {"included": true, "requires_submodule": "Python/3.12/upstream"},
    "kllm": {"included": false, "reason": "HW=raspix unsupported"},
    "nshdesk": {"included": false, "reason": "submodule empty / optional"}
  }
}
```

同时在根目录生成 `/etc/firmware-projects` 文本清单，便于现场核对镜像内容与审计。

## 8. 验证与验收标准

### 8.1 构建验收

- [ ] `make x`、`make projs ...`、`make sd` 均无未预期错误；
- [ ] `root_aarch64.img` 尺寸符合配置，ext3 可挂载；
- [ ] 所有声明纳入项目的可执行文件/库/数据存在；
- [ ] `kllm` 为跳过状态，`nshdesk` 按子模块状态明确记录；
- [ ] 镜像/配置/git 工作区中不存在 API key、WiFi 密码。

### 8.2 板端验收（树莓派 3B）

- [ ] 阻塞启动到串口登录，`/bin/shell` 可用，`date`/NTP 正常；
- [ ] 桌面/默认 WM 可启动，`apps`、`games`、`ereader` 能启动；
- [ ] `browser` 可打开本地页面；`lighttpd` 可按需启动；
- [ ] `git`、`bash` 可运行；`Python` 可执行 `python3 -V`；
- [ ] `ai model` / `ai ask --provider mock` 正常；未配置 key 时交互式启动进入配置向导；
- [ ] 模拟器需要用户自备 ROM/系统盘时给出明确提示；
- [ ] 记录内存占用与启动时间，不因 Full 镜像默认自启重服务导致 OOM。

### 8.3 仿真环境验收（QEMU）

- QEMU `raspi3b` 可验证系统启动、shell、AI mock、静态配置与文本工具；
- 图形/WiFi/USB 摄像头/真实网络受 QEMU 设备仿真限制，需在真机验证；
- 任何“板端可用”结论必须由真机验证支撑，不能仅凭 QEMU 通过。

## 9. 风险与后续演进

| 风险 | 影响 | 缓解措施 |
|---|---|---|
| 512 MiB 镜像装不下 Full | 构建失败或 rootfs 满 | 采用 `ROOTFS_SIZE_MB=2048`；必要时拆分 `full-desktop` |
| Pi 3B 1 GiB 内存不足运行重项目 | OOM/卡顿 | 默认不自动启动 Python/推理/视频；文档注明资源限制 |
| 子模块未初始化 | bash/git/lighttpd/Python 构建失败 | 构建前执行 submodule 初始化；离线镜像预置源码或缓存 |
| GPU 能力差异 | Pi 3 上 3D/OpenCL 性能差 | 自动回退 CPU；文档标注；GPU 重应用建议 Pi 4/5 |
| EwokOS 熵源门禁 | 真机真实 API key 存在风险 | 保持 `docs/ai/ROADMAP.md` R-1/R-2；固件不预置 key |
| 厂商 ROM/模型版权 | 模拟器/Python 模型缺内容 | 固件不打包受版权 ROM/模型，用户自行放入 `/home` 或 `/models` |

## 10. 实施下一步建议

1. 在 `hardwares/raspix/system/Makefile` 支持 `ROOTFS_SIZE_MB` 参数；
2. 增加 `tools/build_full_firmware.sh`（或 Makefile `full` 目标）固化本文项目清单与顺序；
3. 引入 `/etc/firmware-manifest.json` 生成与镜像验收脚本；
4. 在具备真机与网络环境后按第 8 节逐项执行验收并归档日志。
