# AI 支持 EwokOS Roadmap（暂缓项）

当前阶段优先解决功能实现、配置与护栏类问题。以下事项涉及内核范围、硬件条件或密码学密钥管理，暂不阻塞当前功能开发，登记为后续路线图项。

## R-1 本地 API key 加密保存与防泄露

- **现状**：API key 保存在 `$HOME/.ai/key`（明文，权限 0600）或环境变量 `EWOK_AI_API_KEY`。
- **风险**：本地加密本身不能消除泄露；若解密密钥同盘存放、硬编码、与进程同权限可读，或明文落临时文件/日志/core dump，仍会泄露；树莓派 3B 无内置 TPM/安全 enclave。
- **前置条件**：引入硬件安全芯片（ATECC608A/TPM 等）保存 KEK，或用户口令解锁 + Argon2id/PBKDF2 派生；并完成 R-2 熵源修复。
- **验收**：密钥不与密文同盘、不落日志/临时文件；仅内存解密并清零；禁用 core dump；目录 0700/文件 0600；支持轮换/吊销与威胁模型说明。

## R-2 EwokOS 内核 CSPRNG 与硬件熵源（AUD-H1）

- **现状**：libc `getentropy` 为 `SplitMix64` 软件 PRNG；tinyhttpsc 的 fail-closed 补丁只覆盖调用失败，不覆盖输出强度；**真机真实 API key 仍禁用**。
- **方案**：批准修改 `kernel/` 后实现内核 CSPRNG（ChaCha20 或 SHA-256 DRBG）+ 硬件/多源熵（BCM283x 硬件 RNG、中断/定时抖动）+ 健康检测 + fail-closed 系统调用；libc `getentropy` 改为内核接口。
- **验收**：内核初始化早于用户态；重播种/并发/故障注入/未初始化失败路径测试；R4 评审通过后才解除真实 key 门禁。

## R-3 M5 树莓派真机与真实 API 验收

- **前置**：R-2 完成并经架构/安全评审；具备树莓派 3B、真实 API key、NTP 校时与本地网络配置（不修改默认 `init.rd`）。
- **内容**：执行真机 T1–T7 验收，归档镜像 sha256、串口日志、审计 JSONL 与响应时间/内存波动记录。

## 当前功能批次（先完成）

- `base_url` 强制 HTTPS 与 `$HOME/.ai`/自定义 `session_dir` 只读保护（已完成）。
- AI 提议默认拒绝未引用重定向，Rust/C/Linux 脚本二次护栏一致（已完成）。
- 其余审计项（符号链接/临时文件加固、C 自定义 deny 并集、审计 klog/UTF-8、工具边界、测试修复等）按 `.trae/documents/AI支持EwokOS下一阶段开发计划.md` 后续批次推进。
