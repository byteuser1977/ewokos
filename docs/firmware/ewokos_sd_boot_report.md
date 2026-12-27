# EwokOS 树莓派 4B SD 卡引导启动问题排查报告

- 排查日期：2026-12-27
- 目标硬件：Raspberry Pi 4 Model B（4GB，MAC 前缀 DC:A6:32，局域网 Pi OS 地址 192.168.2.159）
- SD 卡：32GB USB 读卡器，Windows Disk 3（`Mass Storage Device`，序列号 121220160204），盘符 `H:`（FAT32 卷标 `bootfs`）
- 固件源文件目录：`D:\ewokos_firmware\`

---

## 最终验证结果（2026-12-27 20:24 实机确认）

**已修复并通过 Pi 4B 真机全流程引导验证。**
用户换卡上电后，树莓派 4B 成功进入 EwokOS 图形桌面（照片 `D:\IMG_20261227_202459.jpg`）：显示 EwokOS `xwin` 默认水环插画壁纸，底部任务栏可见 `xfinder`、`xapps`、`xterm`、`xcores`、`setup` 组件，HDMI 正常输出。根分区 ext3、SD 内核加载、mailbox HDMI 帧缓冲与 X 图形会话均已在真机闭环跑通。

确认根因归属：旧卡上的 `start4.elf`/`fixup4.dat`（2023-03-17）与 2026-11-17 新 EEPROM 固件不配套、FAT32 脏位及激进 `config.txt` 参数共同导致此前黑屏；替换为官方 `1.20260915` 配套固件 + 干净 FAT32 + 精简 `config.txt` 后一次点亮。EEPROM 升级本身不是最终障碍，内核与根文件系统镜像无需改动。

---

## 1. 排查结论摘要

烧录写入链路本身（镜像字节落盘、内核文件、根分区 ext3 内容）经逐字节比对**没有发生数据损坏**。导致无法正常引导的已确认问题集中在 **启动分区（FAT32）与固件配套关系**：

1. **FAT32 文件系统处于脏状态且 Windows 卷报告异常**
   - 初始状态：`fsutil dirty query H:` 返回 `Volume - H: is Dirty`，`Get-Volume H` 显示 `OperationalStatus = Full Repair Needed`、`HealthStatus = Warning`。
   - 处理：`chkdsk H: /f` 修复后变为 `Volume - H: is NOT Dirty`、`OperationalStatus = OK`、`HealthStatus = Healthy`。随后 v2 镜像重新格式化了干净的 FAT32。
2. **`start4.elf` 为 2023-03-17 老固件，与 2026-11-17 最新 EEPROM 及近期固件生态不配套**
   - 原卡及 `tools/bootfs/raspix` 中的 `start4.elf` 内嵌构建标识为 `Mar 17 2023`（SHA-256 `1b5c031d...`）。
   - 用户提供的实机 EEPROM 输出显示 bootloader 已升级到 **2026/11/17 20:39:59 release**（version `fed420a1...`，`update-time` 为当天）。新 EEPROM 配 3 年半前的 `start4.elf`，叠加同目录下按固件版本严格配对的 `fixup4.dat`（老版本）与新版板卡/显示初始化环境，存在固件加载/视频初始化阶段失败风险。
3. **原 `config.txt` 含非必要激进参数与多平台混杂配置**
   - 含 `force_turbo=1`（锁定超频/核心频率，增加早期时序与显示初始化不稳定因素）、Pi5 专属 `gpu_freq=1150 / over_voltage_delta=25000`、以及 `max_framebuffers=2`（EwokOS 使用 legacy mailbox framebuffer，单帧缓冲更稳妥）。已替换为面向 Pi4 的精简配置。

**镜像本身排除的疑点：**
- `kernel8.img` 首字节为 `df 4f 03 d5`（`d5034fdf`），是纯 AArch64 裸二进制指令，不是 ELF 头（此前记录中“kernel8.img 为 ELF64”的说法不成立，那是 `kernel8.elf` 的属性）；链接入口 `0x80000`，`_boot_start` 位于 `0x801d0`，与 Pi 固件加载地址一致。
- 实卡前 1GiB 与旧镜像的差异仅 1017 字节、16 个扇区，全部位于 FAT 信息扇区、根目录项、后来编辑的 `config.txt` 数据簇及 Windows 自动生成的 `System Volume Information`；根分区数据零差异。
- 根分区（P2，LBA 264192）为标准 ext3：块大小 4096、inode 128、特性仅 `has_journal ext_attr resize_inode dir_index filetype sparse_super large_file`（无 `64bit`/`metadata_csum` 等不兼容标志），MBR 分区类型 `0x83`，与 EwokOS `get_rootfs_entry()` 选取最后一个非空 MBR 分区的逻辑吻合。
- QEMU `raspi3b` 整卡（含 MBR + P1 + P2）仿真启动验证通过：内核正常初始化 SD、识别 ext3 根分区、加载 `/sbin/init`，挂载文件系统并进入 `[/dev/tty0] login:` 提示符，证明镜像内“内核 + 根文件系统 + 启动配置”逻辑闭环完整（Pi3 QEMU 路径）。

---

## 2. 逐项排查记录（对应用户 6 项要求）

### 2.1 分区格式、扇区大小、引导标志
| 项目 | 原卡实测 | 要求/规范 | 结论 |
|---|---|---|---|
| 分区表类型 | MBR（DOS），签名 `0x55AA` | 与 `tools/makesd.sh` 一致 | 符合 |
| 逻辑/物理扇区大小 | 512 / 512 字节 | 512 字节 | 符合 |
| 分区 1 | LBA 2048 起，262144 扇区（128MiB），类型 `0x0C` FAT32 LBA | LBA 2048、128MiB、FAT32 | 符合 |
| 分区 1 引导标志 | `0x80`（Active），Windows `IsActive=True` | 活动主分区 | 符合 |
| P1 FAT32 参数 | 512B/簇（258,078 簇，远大于 FAT32 最低 65525 簇）、32 保留扇区、2 个 FAT | 必须满足 FAT32 簇数判定 | 符合（注：构建过程中曾试 4KB 簇会降至约 3.2 万簇，有被判为 FAT16 的风险，已弃用） |
| P1 文件系统健康 | 初始 Dirty / Full Repair Needed | 无脏位、状态 Healthy | **不符合 → 已修复并重新格式化** |
| 分区 2 | LBA 264192 起，1832960 扇区（约 895MiB），类型 `0x83` Linux | ext3 根分区，起始扇区可被 MBR 扫描到 | 符合 |

### 2.2 烧录写入与校验核对
- 使用管理员权限直读 `\\.\PhysicalDrive3`，与 `ewokos_sdcard.img` 前 1GiB 做逐字节比对：
  - 不同字节数 1017，全部落在 FAT/FSInfo、目录簇、`config.txt` 簇和 Windows `System Volume Information`。
  - `H:\kernel8.img`、`H:\start4.elf`、`H:\fixup4.dat`、`H:\bcm2711-rpi-4-b.dtb` 哈希与烧录源文件完全一致，排除烧录工具参数（块大小、偏移、只写分区不写整盘等）导致的错位写入。
  - 写入方式确认：本次写卡使用 `FSCTL_LOCK_VOLUME` + `FSCTL_DISMOUNT_VOLUME` 卸载卷后，将整卡镜像写入 `\\.\PhysicalDrive3` 偏移 0（真正的整卡写入），写完重新挂载卷，避免 Windows 缓存回写覆盖引导扇区。

### 2.3 镜像完整性与引导段配置
- 原始文件清单：
  - `kernel8.img` SHA-256：`a2bd4670197d6e9a98ec0a6ff7df6f7f19cc2618b89ccdac33f67469f607649b`（192,872 字节，裸二进制）。
  - 原 `start4.elf`：2,251,392 字节，构建时间 `Mar 17 2023`，版本过老。
- 新固件采用官方稳定 tag **`1.20260915`**，通过 GitHub Git Blobs API 下载并逐一校验 git blob SHA-1 与精确字节数（无网络截断风险）：
  - `start4.elf`：2,298,912 字节，git blob SHA-1 `1e3ba12c3888515dda749407c97e03fef4ec3d51`，文件 SHA-256 `560ead37044d849325755d3684ac1f74654b3ce6450604a42df6dd832cda9ede`（内嵌构建日期 `Sep 14 2026`）。
  - `fixup4.dat`：5,510 字节，git blob SHA-1 `073435cb6e0431d951ca53039665d3dcae343e34`，SHA-256 `d181d5055daebac22513d6904fa9ce21d1e99b852cc391af095ade6f0b45c400`。
  - `bcm2711-rpi-4-b.dtb`：56,407 字节，git blob SHA-1 `d94de11502c4e6137c36d41667501c98b6a24047`，SHA-256 `75761b73c284e26623e4d1624bff13e67bce2ae620880efd81d6571a3739fcfb`。
  - 三件套来自同一官方 release tag，`start4.elf` 与 `fixup4.dat` 严格配套。
- 新 `config.txt` 内容（纯 ASCII、LF 换行、无 BOM）：
  ```ini
  [all]
  arm_64bit=1
  kernel=kernel8.img
  enable_uart=1
  uart_2ndstage=0
  disable_overscan=1
  hdmi_force_hotplug=1
  hdmi_group=1
  hdmi_mode=16
  max_framebuffers=1
  disable_fw_kms_setup=1

  [pi3]
  core_freq=250
  dtparam=spi=on
  dtparam=i2c_arm=on
  ```

### 2.4 启动失败现象与故障节点定位
- 已知现象：绿灯（ACT）亮一下后熄灭、HDMI 显示器报无信号；EEPROM 为最新版（2026-11-17）。
- 已定位/排除的故障节点：
  1. **非整卡写入错误**：早期用户直接写 `root_aarch64.img` 导致缺 FAT 分区的问题已解决；当前卡 MBR 双分区正确，可排除 SD 卡引导分区缺失。
  2. **写入数据错误**：排除（文件哈希与根分区逐字节比对均一致）。
  3. **内核镜像格式错误**：排除（裸二进制，入口 0x80000 正确）。
  4. **Pi4 板型/编译参数不支持**：排除（代码已支持 `0xc03111/12/14/15`，MMIO `0xfe000000`、BCM2711 SDHCI 均有专门路径）。
  5. **FAT32 文件系统异常 + 老版本 `start4.elf`/`fixup4.dat` 与 2026-11 EEPROM 不配套 + `force_turbo=1` 干扰**：当前高度可疑且已在 PC 侧实际存在的三项问题，已在 v2 中全部消除。
- EwokOS 显示架构说明：EwokOS 内核早期只输出串口日志（mini UART 115200/19200），HDMI 画面要等用户态 `fbdisplayd` 启动后通过 mailbox 帧缓冲点亮。因此“绿灯熄灭 + HDMI 无信号”也可能出现在**内核已运行但 SD 驱动初始化卡死或根挂载失败**的情况（此时 UART 串口会有输出）。
- 无串口条件下的第二阶段精确定位工具（已预置到 SD 卡 FAT 分区）：
  - 文件 `H:\diag8.img`（SHA-256 `f0b694be1452773164a15748c85cdac3bcfc03ae6d71bb840f7dd39e35bdaca8`）是本次专门编译的 3,879 字节裸机诊断程序，不依赖 EwokOS 驱动：
    - 通过 mailbox 分配 640×480 帧缓冲并点亮 HDMI，显示大字文本与十六进制数值：`MBOX RC`（mailbox 通信返回）、`MODEL`、`REV`（真实板卡 revision 码，用于核对是否被 EwokOS `board.c` 精确匹配）、`FWVER`（固件版本码）、`FB W/H/PITCH`、`SD R`（直接读 SD LBA 的 SDHCI 返回码）、`MBR`（LBA0 签名 0x55AA 是否存在）、`P2LBA`（第 2 分区起始扇区）、`EXT`（根分区 superblock 魔数 0xef53 是否存在）。
    - 绿灯先快闪 3 次表示已进入裸机程序，之后进入 0.4 秒周期慢闪表示诊断程序存活（永不死锁）。
  - 切换方法（无需重新烧整卡）：用 PC 打开 `H:\config.txt`，把 `kernel=kernel8.img` 改为 `kernel=diag8.img` 保存并安全弹出即可。

### 2.5 已实施修复与写后验证结果
- 原 H 盘配置与清单已备份到：`D:\ewokos_firmware\backup_H_v1\`。
- 原镜像保留未动：`D:\ewokos_firmware\ewokos_sdcard.img`。
- 新修正版完整镜像：`D:\ewokos_firmware\ewokos_sdcard_v2.img`（1,073,741,824 字节）
  - SHA-256：`d3216926ee24660215738517130f610ca0eb6b212f97be2771626197d6e787b4`
  - 校验清单：`D:\ewokos_firmware\SHA256SUMS_v2.txt`
- 已将该镜像完整 1GiB 写入物理 SD 卡（Disk 3）扇区 0 起始位置，并核对：
  - `H:\start4.elf` = `560EAD37...`（与官方 `1.20260915` 完全一致）
  - `H:\fixup4.dat` = `D181D505...`
  - `H:\bcm2711-rpi-4-b.dtb` = `75761B73...`
  - `H:\kernel8.img` = `A2BD4670...`（原内核未变）
  - `H:\diag8.img` = `F0B694BE...`（诊断内核已就位）
  - P2 根分区与镜像逐字节比对：`diffCount = 0`
  - `fsutil dirty query H:`：`Volume - H: is NOT Dirty`
  - `Get-Volume H`：`OperationalStatus = OK`，`HealthStatus = Healthy`，FAT32 标签 `bootfs`

---

## 3. 实机全流程引导验证步骤（需现场操作）

由于 SD 卡当前在电脑 USB 读卡器中，而树莓派主板内插的是另一张运行 Raspberry Pi OS 的 SD 卡（`192.168.2.159`），物理换卡和上电需现场完成：

1. **安全弹出 U 盘读卡器**：在 Windows 资源管理器右键 `H:` → 弹出（或右下角安全删除硬件），确认后再拔读卡器，避免 FAT 脏位重新置位。
2. **树莓派断电换卡**：给树莓派 4B 断电，取出内部 Raspberry Pi OS 卡（妥善保管），插入刚写好的 EwokOS SD 卡。
3. **检查 HDMI 连接**：
   - 接到 **HDMI0**（最靠近 USB-C 电源接口的那个 micro-HDMI 口；`hdmi_force_hotplug=1` 主要保证 HDMI0）。
   - 确认显示器输入源切到对应 HDMI 通道，使用可靠的 micro-HDMI 线/转接头。
   - 建议 5V/3A 电源供电（供电不足会导致上电绿灯亮后灭或随机重启）。
4. **上电观察并记录（最多观察 60 秒）**：
   - 正常预期：绿灯闪烁读取固件 → HDMI 有信号（可能短暂彩条/黑屏切换）→ 出现 EwokOS 启动画面/桌面或控制台登录提示。
   - 若绿灯出现**规律重复闪烁**（例如连闪 3、4、7 次后停顿再重复）：这是树莓派固件的硬件/固件错误码，请记录具体闪几下。
   - 若红灯（PWR）闪烁或熄灭：电源功率不足。
   - 若依旧黑屏/无信号且绿灯亮后熄灭：将卡插回电脑，执行 `H:\config.txt` 中 `kernel=` 改为 `diag8.img`（或直接告知我，我一键切换），再上电，把 HDMI 屏幕照片或各行十六进制数值发回。
     - 若诊断屏出现且 `REV` 不在 `0xa03111/12/15`、`0xb03111/12/14/15`、`0xc03111/12/14/15`、`0xd03114/15` 中 → 根因是 EwokOS 板型 revision 白名单未覆盖该批次 Pi4B，会导致 MMIO 误用 Pi3 的 `0x3f000000` 而卡死（可通过补白名单修复）。
     - 若诊断屏出现且 `REV` 受支持、`SD R=0`、`MBR=1`、`EXT=1` → SD 硬件读取与文件系统本身正常，故障在 EwokOS 内核后续阶段（IRQ/SMP/根挂载/用户态），再用早期 framebuffer 镜像定位卡点。
     - 若连诊断屏都不出现、但绿灯慢闪 → HDMI 显示器/线缆/端口或固件显示输出链路问题。
     - 若诊断屏也不出现且绿灯不闪 → 当前卡未被树莓派固件引导（再查读卡器卡接触、卡本身兼容性、或改刷 32KB/64KB 簇的标准 FAT32 测试）。

---

## 4. 附：本次未采用/已纠正的判断
- 不再把“EEPROM 过旧（2020-04-16）”作为根因：用户已完成 EEPROM 更新并提供了 2026/11/17 release 证据。
- 不采信“`kernel8.img` 是 ELF 文件导致不能启动”的说法：已用 `file` 与十六进制首字节核实它是裸二进制。
- 不修改仓库 `kernel/` 或 `hardwares/` 源码；所有诊断产物与报告均在 `D:\ewokos_firmware\` 下，原镜像与备份完整保留。
