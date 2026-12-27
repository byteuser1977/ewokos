#!/usr/bin/env python3
"""Build and verify a complete Raspberry Pi SD card image for EwokOS (raspix).

Layout (matches tools/makesd.sh and kernel/lib/ext2/src/partition.c):
  * MBR disk (512-byte sectors, 0x55AA signature)
  * Partition 1: LBA 2048, 128 MiB, FAT32 LBA (0x0C), boot flag 0x80, label bootfs
  * Partition 2: next LBA, ext3 (0x83) containing rootfs (built by `make sd`)
  * Image file padded with zeros to a power-of-2 size so QEMU `-sd` accepts it.

Runs without root (mkfs.fat on a file, pure-Python FAT32 population, e2cp is
handled by `make sd`, read-only debugfs checks). No loop mounts required.
"""

import argparse
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

SECTOR_SIZE = 512
BOOT_LBA = 2048
DEFAULT_BOOT_MB = 128

# Official raspberrypi/firmware release 1.20260915 (matched Pi4 set).
# The repo previously shipped start4.elf from 2023-03-17, which failed on real
# Pi 4B paired with a 2026-11 bootloader EEPROM (green ACT on then off, no HDMI).
PINNED_FIRMWARE_SHA256 = {
    "start4.elf": "560ead37044d849325755d3684ac1f74654b3ce6450604a42df6dd832cda9ede",
    "fixup4.dat": "d181d5055daebac22513d6904fa9ce21d1e99b852cc391af095ade6f0b45c400",
    "bcm2711-rpi-4-b.dtb": "75761b73c284e26623e4d1624bff13e67bce2ae620880efd81d6571a3739fcfb",
}

# Keep in sync with ext3_validate_super() in kernel/lib/ext3/src/ext3read.c.
EXT3_MAGIC = 0xEF53
EXT3_ALLOWED_COMPAT = 0x0004 | 0x0008 | 0x0010 | 0x0020
EXT3_ALLOWED_INCOMPAT = 0x0002 | 0x0004
EXT3_ALLOWED_RO_COMPAT = 0x0001 | 0x0002

FAT32_EOC = 0x0FFFFFFF
FAT32_END_MASK = 0x0FFFFFF8

SKIP_BOOT_FILES = {".DS_Store", "Thumbs.db", "config.txt.bak", "System Volume Information"}


class SdcardBuildError(Exception):
    pass


def sha256_bytes(data):
    import hashlib
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    import hashlib
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run_checked(cmd, label):
    try:
        return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except FileNotFoundError as e:
        raise SdcardBuildError(f"缺少工具 {cmd[0]}（{label}）。请安装 dosfstools / e2fsprogs。") from e
    except subprocess.CalledProcessError as e:
        out = (e.stdout or b"").decode("utf-8", "replace")
        err = (e.stderr or b"").decode("utf-8", "replace")
        raise SdcardBuildError(f"{label} 失败（退出码 {e.returncode}）:\n{out}\n{err}") from e


# ---------------------------------------------------------------------------
# Pre-build source validation
# ---------------------------------------------------------------------------

def validate_kernel_image(kernel_path):
    if not os.path.isfile(kernel_path):
        raise SdcardBuildError(f"找不到内核镜像 {kernel_path}，请先编译内核。")
    size = os.path.getsize(kernel_path)
    with open(kernel_path, "rb") as f:
        head = f.read(16)
    if head[:4] == b"\x7fELF":
        raise SdcardBuildError(f"{kernel_path} 是 ELF 文件而非裸二进制；树莓派固件会跳到 0x80000 直接执行，必须用 objcopy 生成的 kernel8.img。")
    if size < 32 * 1024:
        raise SdcardBuildError(f"{kernel_path} 大小异常（{size} 字节），疑似空文件或构建不完整。")


def validate_config_text(text, kernel_name="kernel8.img"):
    if "\ufffe" in text or "\x00" in text:
        raise SdcardBuildError("config.txt 含有 NUL 字符或疑似 UTF-16 编码，必须保存为纯 ASCII/UTF-8（无 BOM）文本。")
    section = ""
    arm64_ok = False
    kernel_entry = None
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip().lower()
            continue
        if "=" not in line:
            continue
        k, v = [x.strip().lower() for x in line.split("=", 1)]
        if k == "force_turbo" and v == "1":
            raise SdcardBuildError("config.txt 包含 force_turbo=1（真机启动时序风险，已从默认模板移除）。")
        if section in ("all", "pi4"):
            if k == "arm_64bit" and v == "1":
                arm64_ok = True
            if k == "kernel":
                kernel_entry = v
    if not arm64_ok:
        raise SdcardBuildError("config.txt 缺少 arm_64bit=1。")
    if kernel_entry is not None and kernel_entry != kernel_name.lower():
        raise SdcardBuildError(f"config.txt 的 kernel={kernel_entry} 与烧录的内核文件名 {kernel_name} 不一致。")


def validate_boot_sources(boot_dir, kernel_path, kernel_name):
    if not os.path.isdir(boot_dir):
        raise SdcardBuildError(f"启动文件目录不存在：{boot_dir}")
    for name, expected in PINNED_FIRMWARE_SHA256.items():
        path = os.path.join(boot_dir, name)
        if not os.path.isfile(path):
            raise SdcardBuildError(f"缺少固件文件 {path}（需要官方 1.20260915 配套文件）。")
        actual = sha256_file(path)
        if actual != expected:
            raise SdcardBuildError(
                f"{path} SHA-256 不匹配已知可用固件：\n  期望(1.20260915): {expected}\n  实际: {actual}\n"
                f"请使用官方 raspberrypi/firmware 1.20260915 的 {name}（仓库 tools/bootfs/raspix 已更新为该版本）。"
            )
    validate_kernel_image(kernel_path)
    cfg_path = os.path.join(boot_dir, "config.txt")
    if not os.path.isfile(cfg_path):
        raise SdcardBuildError(f"缺少 {cfg_path}")
    with open(cfg_path, "rb") as cf:
        raw = cf.read()
    if raw.startswith(b"\xef\xbb\xbf"):
        raise SdcardBuildError("config.txt 含 UTF-8 BOM，请去除 BOM。")
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as e:
        raise SdcardBuildError("config.txt 必须为非 BOM 的纯 ASCII 文本。") from e
    validate_config_text(text, kernel_name)
    return raw


def validate_rootfs_superblock(sb, partition_bytes):
    if len(sb) < 1024:
        raise SdcardBuildError("根文件系统过小，无法容纳 ext 超级块。")
    magic = struct.unpack_from("<H", sb, 56)[0]
    if magic != EXT3_MAGIC:
        raise SdcardBuildError(f"根分区不是 ext2/ext3（magic=0x{magic:04x}，期望 0xef53）。")
    blocks_lo = struct.unpack_from("<I", sb, 4)[0]
    log_block = struct.unpack_from("<I", sb, 24)[0]
    if log_block > 6:
        raise SdcardBuildError("根文件系统 log_block_size 非法。")
    block_size = 1024 << log_block
    if block_size not in (1024, 2048, 4096):
        raise SdcardBuildError(f"根文件系统块大小 {block_size} 不受内核支持（仅支持 1024/2048/4096）。")
    rev = struct.unpack_from("<I", sb, 76)[0]
    inode_size = struct.unpack_from("<H", sb, 88)[0] if rev >= 1 else 128
    desc_size = struct.unpack_from("<H", sb, 254)[0] if rev >= 1 else 0
    compat = struct.unpack_from("<I", sb, 92)[0]
    incompat = struct.unpack_from("<I", sb, 96)[0]
    ro_compat = struct.unpack_from("<I", sb, 100)[0]
    if inode_size < 128 or inode_size % 4 != 0:
        raise SdcardBuildError(f"根文件系统 inode size {inode_size} 不受支持（需为 >=128 的 4 字节倍数）。")
    if desc_size not in (0, 32):
        raise SdcardBuildError(f"根文件系统组描述符大小 {desc_size} 不受支持。")
    bad_c = compat & ~EXT3_ALLOWED_COMPAT
    bad_i = incompat & ~EXT3_ALLOWED_INCOMPAT
    bad_ro = ro_compat & ~EXT3_ALLOWED_RO_COMPAT
    if bad_c or bad_i or bad_ro:
        raise SdcardBuildError(
            f"根文件系统含 EwokOS 内核 ext3 驱动不支持的特性标志："
            f"compat+0x{bad_c:x} incompat+0x{bad_i:x} rocompat+0x{bad_ro:x}。"
            f"请用 Makefile 中的固定 mke2fs -O 参数重建（避免主机默认启用 64bit/extents/metadata_csum 等特性）。"
        )
    fs_bytes = blocks_lo * block_size
    if fs_bytes > partition_bytes:
        raise SdcardBuildError(f"根文件系统声明大小 {fs_bytes} 超出分区容量 {partition_bytes}。")
    return {"block_size": block_size, "inode_size": inode_size,
            "compat": compat, "incompat": incompat, "ro_compat": ro_compat}


def validate_rootfs_image(rootfs_path, check_debugfs=True):
    if not os.path.isfile(rootfs_path):
        raise SdcardBuildError(f"找不到根文件系统镜像 {rootfs_path}，请先执行 make sd 或 make sdcard。")
    size = os.path.getsize(rootfs_path)
    if size % SECTOR_SIZE != 0:
        raise SdcardBuildError(f"{rootfs_path} 大小不是 512 字节整数倍（{size}）。")
    with open(rootfs_path, "rb") as f:
        f.seek(1024)
        sb = f.read(1024)
    info = validate_rootfs_superblock(sb, size)
    if check_debugfs and shutil.which("debugfs"):
        for path, want_regular in (("/sbin/init", True), ("/etc/init.rd", False)):
            r = subprocess.run(["debugfs", "-R", f"stat {path}", rootfs_path],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            out = r.stdout.decode("utf-8", "replace")
            if r.returncode != 0 or "Inode:" not in out or "File not found" in out:
                raise SdcardBuildError(f"根文件系统缺少必要启动文件 {path}（请先正确执行 make x / make projs / make sd，勿重跑 make x 清掉 projs）。")
            if want_regular and "Type: regular" not in out:
                raise SdcardBuildError(f"根文件系统中的 {path} 不是普通文件。")
    return info


# ---------------------------------------------------------------------------
# Pure-Python FAT32 writer (populates an mkfs.fat -F 32 partition file, no mount)
# ---------------------------------------------------------------------------

def _sfn_checksum(name11):
    s = 0
    for b in name11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _make_short_name(filename, used):
    stem, dot, ext = filename.rpartition(".")
    if not dot:
        stem, ext = filename, ""
    stem_clean = "".join(ch for ch in stem.upper() if ch.isalnum() or ch in ("_", "-", "$")) or "FILE"
    ext_clean = "".join(ch for ch in ext.upper() if ch.isalnum() or ch in ("_", "$"))[:3]
    if len(stem_clean) <= 8 and "~" not in stem_clean and ext_clean == ext.upper() and ext_clean.isalnum():
        name11 = stem_clean.ljust(8).encode("ascii") + ext_clean.ljust(3).encode("ascii")
        if name11 not in used:
            used.add(name11)
            return name11
    for n in range(1, 100000):
        suffix = f"~{n}"
        base = stem_clean[:8 - len(suffix)]
        cand = base + suffix
        name11 = cand.ljust(8).encode("ascii") + ext_clean.ljust(3).encode("ascii")
        if name11 not in used:
            used.add(name11)
            return name11
    raise SdcardBuildError(f"无法为文件 {filename} 分配 8.3 短文件名。")


def _build_dir_entries(filename, first_cluster, size, used_shorts):
    short11 = _make_short_name(filename, used_shorts)
    checksum = _sfn_checksum(short11)
    units = list(struct.unpack(f"<{len(filename.encode('utf-16-le')) // 2}H", filename.encode("utf-16-le")))
    n = max(1, math.ceil(len(units) / 13))
    out = bytearray()
    for seq in range(n, 0, -1):
        chunk = units[(seq - 1) * 13: seq * 13]
        if len(chunk) < 13:
            chunk = chunk + [0x0000] + [0xFFFF] * (12 - len(chunk))
        rec = bytearray(32)
        rec[0] = seq | (0x40 if seq == n else 0)
        rec[11] = 0x0F
        rec[12] = 0
        rec[13] = checksum
        offsets = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)
        for off, val in zip(offsets, chunk):
            struct.pack_into("<H", rec, off, val)
        # bytes 26-27 (cluster) already zero
        out.extend(rec)
    rec = bytearray(32)
    rec[0:11] = short11
    rec[11] = 0x20  # archive
    struct.pack_into("<H", rec, 20, (first_cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", rec, 26, first_cluster & 0xFFFF)
    struct.pack_into("<I", rec, 28, size & 0xFFFFFFFF)
    out.extend(rec)
    return bytes(out)


class Fat32Populator:
    def __init__(self, part_path):
        self.path = part_path
        with open(part_path, "rb") as pf:
            self.data = bytearray(pf.read())
        b = self.data
        self.bps = struct.unpack_from("<H", b, 11)[0]
        self.spc = b[13]
        self.reserved = struct.unpack_from("<H", b, 14)[0]
        self.nfats = b[16]
        self.fatsz = struct.unpack_from("<I", b, 36)[0]
        self.root_cluster = struct.unpack_from("<I", b, 44)[0]
        self.fsinfo_sec = struct.unpack_from("<H", b, 48)[0]
        if self.bps != SECTOR_SIZE:
            raise SdcardBuildError(f"mkfs.fat 逻辑扇区大小 {self.bps} != 512")
        if self.spc == 0 or (self.spc & (self.spc - 1)):
            raise SdcardBuildError("每簇扇区数必须为 2 的幂")
        self.cluster_bytes = self.bps * self.spc
        self.fat_offset = self.reserved * self.bps
        self.data_offset = (self.reserved + self.nfats * self.fatsz) * self.bps
        self.data_sectors = (len(self.data) - self.data_offset) // self.bps
        self.data_clusters = self.data_sectors // self.spc
        if self.data_clusters < 65525:
            raise SdcardBuildError(f"FAT32 数据簇数 {self.data_clusters} 小于规范最小值 65525（会被误判为 FAT16）。")
        self.fat = bytearray(self.data[self.fat_offset: self.fat_offset + self.fatsz * self.bps])
        self.used_shorts = set()
        self.free_cursor = 3

    def _get_fat(self, c):
        return struct.unpack_from("<I", self.fat, c * 4)[0] & FAT32_EOC

    def _set_fat(self, c, v):
        off = c * 4
        old = struct.unpack_from("<I", self.fat, off)[0] & 0xF0000000
        struct.pack_into("<I", self.fat, off, (v & FAT32_EOC) | old)

    def _cluster_off(self, c):
        return self.data_offset + (c - 2) * self.cluster_bytes

    def _chain(self, first):
        out = []
        c = first
        seen = set()
        while 2 <= c < FAT32_END_MASK:
            if c in seen:
                raise SdcardBuildError("FAT 链存在环。")
            seen.add(c)
            out.append(c)
            c = self._get_fat(c)
        return out

    def _alloc_cluster(self):
        total_slots = self.fatsz * self.bps // 4
        limit = min(self.data_clusters + 2, total_slots)
        c = self.free_cursor
        for _ in range(limit * 2):
            if 2 <= c < limit and self._get_fat(c) == 0:
                self._set_fat(c, FAT32_EOC)
                self.free_cursor = c + 1
                return c
            c += 1
            if c >= limit:
                c = 3
        raise SdcardBuildError("FAT32 分区可用簇不足。")

    def add_file(self, filename, content):
        size = len(content)
        nclusters = max(1, math.ceil(size / self.cluster_bytes)) if size else 0
        first = 0
        chain = []
        for _ in range(nclusters):
            c = self._alloc_cluster()
            if chain:
                self._set_fat(chain[-1], c)
            else:
                first = c
            chain.append(c)
        for i, c in enumerate(chain):
            start = i * self.cluster_bytes
            chunk = content[start:start + self.cluster_bytes]
            off = self._cluster_off(c)
            self.data[off:off + len(chunk)] = chunk
        return _build_dir_entries(filename, first, size, self.used_shorts)

    def commit(self):
        # Gather root directory cluster chain and existing non-deleted entries.
        chain = self._chain(self.root_cluster)
        slots = []
        for c in chain:
            off = self._cluster_off(c)
            for s in range(0, self.cluster_bytes, 32):
                rec = bytes(self.data[off + s:off + s + 32])
                if rec[0] == 0x00:
                    break
                if rec[0] != 0xE5:
                    slots.append(rec)
        per_cluster = self.cluster_bytes // 32
        return slots, chain, per_cluster

    def write_root_entries(self, base_entries, new_blob_entries):
        flat_new = []
        for blob in new_blob_entries:
            if len(blob) % 32 != 0:
                raise SdcardBuildError("目录项 blob 长度不是 32 字节整数倍。")
            for off in range(0, len(blob), 32):
                flat_new.append(blob[off:off + 32])
        entries = list(base_entries) + flat_new
        needed = len(entries) + 1  # +1 for 0x00 end-of-directory marker
        chain = self._chain(self.root_cluster)
        per_cluster = self.cluster_bytes // 32
        while len(chain) * per_cluster < needed:
            c = self._alloc_cluster()
            self._set_fat(chain[-1], c)
            self._set_fat(c, FAT32_EOC)
            chain.append(c)
        buf = bytearray(len(chain) * self.cluster_bytes)
        for i, rec in enumerate(entries):
            buf[i * 32:(i + 1) * 32] = rec
        if len(buf) != len(chain) * self.cluster_bytes:
            raise SdcardBuildError("根目录写入长度异常。")
        for i, c in enumerate(chain):
            off = self._cluster_off(c)
            self.data[off:off + self.cluster_bytes] = buf[i * self.cluster_bytes:(i + 1) * self.cluster_bytes]
        # Flush FAT copies and update FSInfo.
        for i in range(self.nfats):
            start = self.fat_offset + i * len(self.fat)
            self.data[start:start + len(self.fat)] = self.fat
        free = 0
        first_free = None
        for c in range(2, self.data_clusters + 2):
            if self._get_fat(c) == 0:
                free += 1
                if first_free is None:
                    first_free = c
        fs_off = self.fsinfo_sec * self.bps
        if fs_off + self.bps <= len(self.data) and struct.unpack_from("<I", self.data, fs_off)[0] == 0x41615252:
            struct.pack_into("<I", self.data, fs_off + 488, free)
            struct.pack_into("<I", self.data, fs_off + 492, first_free if first_free is not None else 0xFFFFFFFF)
        with open(self.path, "wb") as f:
            f.write(self.data)


def fat32_read_file(fat_img_bytes, wanted_name):
    b = fat_img_bytes
    bps = struct.unpack_from("<H", b, 11)[0]
    spc = b[13]
    reserved = struct.unpack_from("<H", b, 14)[0]
    nfats = b[16]
    fatsz = struct.unpack_from("<I", b, 36)[0]
    root_cluster = struct.unpack_from("<I", b, 44)[0]
    cluster_bytes = bps * spc
    fat_off = reserved * bps
    data_off = (reserved + nfats * fatsz) * bps

    def get_fat(c):
        return struct.unpack_from("<I", b, fat_off + c * 4)[0] & FAT32_EOC

    def read_chain(first, max_size):
        out = bytearray()
        c = first
        seen = set()
        while 2 <= c < FAT32_END_MASK and len(out) < max_size:
            if c in seen:
                raise SdcardBuildError("FAT 读取时遇到循环链。")
            seen.add(c)
            off = data_off + (c - 2) * cluster_bytes
            out.extend(b[off:off + cluster_bytes])
            c = get_fat(c)
        return bytes(out[:max_size])

    # Walk root dir chain.
    dir_bytes = bytearray()
    c = root_cluster
    while 2 <= c < FAT32_END_MASK:
        off = data_off + (c - 2) * cluster_bytes
        dir_bytes.extend(b[off:off + cluster_bytes])
        c = get_fat(c)
        if len(dir_bytes) > 16 * 1024 * 1024:
            break

    lfn_units = {}
    for i in range(0, len(dir_bytes), 32):
        rec = dir_bytes[i:i + 32]
        if rec[0] == 0x00:
            break
        if rec[0] == 0xE5:
            lfn_units = {}
            continue
        if rec[11] == 0x0F:
            seq = rec[0] & 0x1F
            offsets = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)
            vals = [struct.unpack_from("<H", rec, off)[0] for off in offsets]
            for idx, val in enumerate(vals):
                lfn_units[(seq - 1) * 13 + idx] = val
            continue
        name = ""
        if rec[11] == 0x08:  # volume label entry
            lfn_units = {}
            continue
        if lfn_units:
            clean_u = []
            for k in sorted(lfn_units):
                u = lfn_units[k]
                if u in (0x0000, 0xFFFF):
                    break
                clean_u.append(u)
            raw_u = b"".join(struct.pack("<H", u) for u in clean_u)
            name = raw_u.decode("utf-16-le", "replace")
            lfn_units = {}
        else:
            base = rec[0:8].decode("ascii", "ignore").rstrip()
            ext = rec[8:11].decode("ascii", "ignore").rstrip()
            name = f"{base}.{ext}" if ext else base
        if name.lower() == wanted_name.lower():
            clus = struct.unpack_from("<H", rec, 26)[0] | (struct.unpack_from("<H", rec, 20)[0] << 16)
            size = struct.unpack_from("<I", rec, 28)[0]
            if size == 0:
                return b""
            return read_chain(clus, size)
    raise SdcardBuildError(f"生成的 FAT32 中找不到文件 {wanted_name}")


def build_boot_partition(boot_dir, kernel_path, kernel_name, part_path, boot_mb):
    boot_bytes = boot_mb * 1024 * 1024
    with open(part_path, "wb") as f:
        f.truncate(boot_bytes)
    run_checked(["mkfs.fat", "-F", "32", "-s", "1", "-n", "bootfs", part_path], "格式化 FAT32 bootfs")

    pop = Fat32Populator(part_path)
    base_entries, _, _ = pop.commit()
    entries = []
    names = []
    for name in sorted(os.listdir(boot_dir)):
        if name in SKIP_BOOT_FILES or name.startswith("."):
            continue
        full = os.path.join(boot_dir, name)
        if not os.path.isfile(full):
            continue
        with open(full, "rb") as ff:
            content = ff.read()
        if name == kernel_name:
            # Always use the freshly built kernel even if boot_dir carries a stale copy.
            with open(kernel_path, "rb") as kf:
                content = kf.read()
        entries.append((name, pop.add_file(name, content)))
        names.append(name)
    # Ensure the selected --kernel is present even when boot_dir has a different kernel filename.
    if kernel_name not in names:
        with open(kernel_path, "rb") as kf:
            content = kf.read()
        entries.append((kernel_name, pop.add_file(kernel_name, content)))
        names.append(kernel_name)
    pop.write_root_entries(base_entries, [blob for _, blob in entries])

    # fsck must pass cleanly (also validates FAT mirror, FSInfo free count and chains).
    run_checked(["fsck.fat", "-vn", part_path], "FAT32 完整性自检")

    with open(part_path, "rb") as pf:
        raw = pf.read()
    for probe in ("start4.elf", "fixup4.dat", kernel_name, "config.txt"):
        expected_path = kernel_path if probe == kernel_name else os.path.join(boot_dir, probe)
        got = fat32_read_file(raw, probe)
        if sha256_bytes(got) != sha256_file(expected_path):
            raise SdcardBuildError(f"FAT32 回读校验失败：{probe} 内容与源文件不一致。")
    return raw, names


# ---------------------------------------------------------------------------
# Full image assembly & verification
# ---------------------------------------------------------------------------

def _build_mbr(p1_sectors, p2_start, p2_sectors, disk_sig):
    mbr = bytearray(512)
    struct.pack_into("<I", mbr, 440, disk_sig)
    # status, CHS start(3), type, CHS end(3), lba(u32), sectors(u32)
    e1 = bytes([0x80, 0x20, 0x21, 0x00, 0x0C, 0xFE, 0xFF, 0xFF]) + struct.pack("<II", BOOT_LBA, p1_sectors)
    e2 = bytes([0x00, 0xFE, 0xFF, 0xFF, 0x83, 0xFE, 0xFF, 0xFF]) + struct.pack("<II", p2_start, p2_sectors)
    mbr[446:462] = e1
    mbr[462:478] = e2
    mbr[510], mbr[511] = 0x55, 0xAA
    return bytes(mbr)


def build_sdcard(boot_dir, kernel_path, rootfs_path, out_path, boot_mb=DEFAULT_BOOT_MB, check_debugfs=True):
    for tool in ("mkfs.fat", "fsck.fat"):
        if not shutil.which(tool):
            raise SdcardBuildError(f"缺少构建工具 {tool}，请安装 dosfstools。")
    kernel_name = os.path.basename(kernel_path)
    validate_boot_sources(boot_dir, kernel_path, kernel_name)
    validate_rootfs_image(rootfs_path, check_debugfs=check_debugfs)

    rootfs_size = os.path.getsize(rootfs_path)
    p2_start = BOOT_LBA + (boot_mb * 1024 * 1024) // SECTOR_SIZE
    p2_sectors = math.ceil(rootfs_size / SECTOR_SIZE)
    total_sectors_needed = p2_start + p2_sectors
    # Power-of-2 byte size for QEMU -sd compatibility (512MiB rootfs -> 1GiB image).
    total_bytes_needed = total_sectors_needed * SECTOR_SIZE
    total_bytes = 1 << math.ceil(math.log2(max(total_bytes_needed, 2 * 1024 * 1024)))
    out_sectors = total_bytes // SECTOR_SIZE
    if out_sectors - total_sectors_needed < 0:
        raise SdcardBuildError("镜像容量计算错误。")

    with tempfile.TemporaryDirectory(prefix="ewok_sdcard_") as td:
        part_path = os.path.join(td, "boot_part.img")
        boot_part, file_names = build_boot_partition(boot_dir, kernel_path, kernel_name, part_path, boot_mb)
        p1_sectors = len(boot_part) // SECTOR_SIZE
        p2_start = BOOT_LBA + p1_sectors
        total_sectors_needed = p2_start + p2_sectors
        total_bytes_needed = total_sectors_needed * SECTOR_SIZE
        total_bytes = 1 << math.ceil(math.log2(max(total_bytes_needed, 2 * 1024 * 1024)))
        mbr = _build_mbr(p1_sectors, p2_start, p2_sectors, struct.unpack("<I", os.urandom(4))[0])

        out_tmp = out_path + ".tmp"
        with open(out_tmp, "wb") as out:
            out.write(mbr)
            out.write(b"\x00" * (BOOT_LBA * SECTOR_SIZE - SECTOR_SIZE))
            out.write(boot_part)
            with open(rootfs_path, "rb") as rf:
                shutil.copyfileobj(rf, out, length=4 * 1024 * 1024)
            written = out.tell()
            if written < total_bytes:
                chunk = b"\x00" * (4 * 1024 * 1024)
                rem = total_bytes - written
                while rem > 0:
                    n = min(rem, len(chunk))
                    out.write(chunk[:n])
                    rem -= n
            out.flush()
            os.fsync(out.fileno())
        os.replace(out_tmp, out_path)

    digest = verify_full_image(out_path, check_debugfs=check_debugfs)
    with open(out_path + ".sha256", "w") as f:
        f.write(f"{digest}  {os.path.basename(out_path)}\n")
    return {"sha256": digest, "bytes": total_bytes, "files": file_names}


def verify_full_image(image_path, check_debugfs=True):
    if not os.path.isfile(image_path):
        raise SdcardBuildError(f"镜像不存在：{image_path}")
    size = os.path.getsize(image_path)
    if size % SECTOR_SIZE != 0:
        raise SdcardBuildError("整卡镜像大小不是 512 字节整数倍。")
    with open(image_path, "rb") as f:
        mbr = f.read(512)
    if mbr[510:512] != b"\x55\xaa":
        raise SdcardBuildError("MBR 缺少 0x55AA 签名。")
    p1 = mbr[446:462]
    p2 = mbr[462:478]
    p1_lba, p1_sec = struct.unpack_from("<II", p1, 8)
    p2_lba, p2_sec = struct.unpack_from("<II", p2, 8)
    if p1[0] != 0x80 or p1[4] != 0x0C or p1_lba != BOOT_LBA:
        raise SdcardBuildError(f"P1 分区表项异常：boot=0x{p1[0]:02x} type=0x{p1[4]:02x} lba={p1_lba}")
    if p2[4] != 0x83 or p2_lba <= p1_lba + p1_sec - 1 or p2_sec == 0:
        raise SdcardBuildError(f"P2 分区表项异常：type=0x{p2[4]:02x} lba={p2_lba} sec={p2_sec}")
    if (p2_lba + p2_sec) * SECTOR_SIZE > size:
        raise SdcardBuildError("P2 分区超出镜像文件末尾。")

    with open(image_path, "rb") as f:
        f.seek(p1_lba * SECTOR_SIZE)
        p1_bytes = f.read(p1_sec * SECTOR_SIZE)
    bpb = p1_bytes[:512]
    if bpb[510:512] != b"\x55\xaa" or struct.unpack_from("<H", bpb, 11)[0] != 512:
        raise SdcardBuildError("P1 FAT32 引导扇区签名或 512 扇区参数异常。")
    fatsz = struct.unpack_from("<I", bpb, 36)[0]
    reserved = struct.unpack_from("<H", bpb, 14)[0]
    nfats = bpb[16]
    spc = bpb[13]
    data_sectors = p1_sec - reserved - nfats * fatsz
    clusters = data_sectors // spc if spc else 0
    if clusters < 65525:
        raise SdcardBuildError(f"P1 FAT32 簇数 {clusters} 过少（<65525 会被误判为 FAT16）。")
    for name in ("start4.elf", "fixup4.dat", "kernel8.img", "config.txt", "bcm2711-rpi-4-b.dtb"):
        fat32_read_file(p1_bytes, name)  # raises if missing/unreadable

    cfg = fat32_read_file(p1_bytes, "config.txt").decode("ascii", "replace")
    validate_config_text(cfg, "kernel8.img")
    if sha256_bytes(fat32_read_file(p1_bytes, "start4.elf")) != PINNED_FIRMWARE_SHA256["start4.elf"]:
        raise SdcardBuildError("镜像内 start4.elf 不是固定的 1.20260915 版本。")
    if sha256_bytes(fat32_read_file(p1_bytes, "fixup4.dat")) != PINNED_FIRMWARE_SHA256["fixup4.dat"]:
        raise SdcardBuildError("镜像内 fixup4.dat 不是固定的 1.20260915 版本。")
    kern = fat32_read_file(p1_bytes, "kernel8.img")
    if kern[:4] == b"\x7fELF" or len(kern) < 32 * 1024:
        raise SdcardBuildError("镜像内 kernel8.img 不是有效裸二进制。")

    # Extract P2 temporarily only when full debugfs checks are enabled.
    if check_debugfs and shutil.which("debugfs"):
        with tempfile.NamedTemporaryFile(prefix="ewok_p2_", suffix=".img") as tmp:
            with open(image_path, "rb") as f:
                f.seek(p2_lba * SECTOR_SIZE)
                rem = p2_sec * SECTOR_SIZE
                while rem > 0:
                    chunk = f.read(min(rem, 4 * 1024 * 1024))
                    if not chunk:
                        break
                    tmp.write(chunk)
                    rem -= len(chunk)
            tmp.flush()
            validate_rootfs_image(tmp.name, check_debugfs=True)
    else:
        with open(image_path, "rb") as f:
            f.seek(p2_lba * SECTOR_SIZE + 1024)
            sb = f.read(1024)
        validate_rootfs_superblock(sb, p2_sec * SECTOR_SIZE)
    return sha256_file(image_path)


def main():
    ap = argparse.ArgumentParser(description="Build/verify a complete EwokOS SD card image for Raspberry Pi")
    ap.add_argument("--boot-dir", help="FAT 启动文件目录（含 start4.elf/fixup4.dat/config.txt）")
    ap.add_argument("--kernel", help="内核裸二进制 kernel8.img 路径（默认取 boot-dir/kernel8.img）")
    ap.add_argument("--rootfs", help="make sd 生成的 root_aarch64.img")
    ap.add_argument("--out", help="输出整卡镜像路径（与 --verify-only 配合时可指定）")
    ap.add_argument("--boot-mb", type=int, default=DEFAULT_BOOT_MB)
    ap.add_argument("--no-debugfs", action="store_true", help="跳过 debugfs 文件存在性检查")
    ap.add_argument("--verify-image", metavar="IMG", help="只校验已有整卡镜像，不重新构建")
    args = ap.parse_args()

    try:
        if args.verify_image:
            digest = verify_full_image(args.verify_image, check_debugfs=not args.no_debugfs)
            print(f"[OK] 镜像校验通过: {args.verify_image}\n     SHA-256: {digest}")
            return 0
        if not args.boot_dir or not args.rootfs or not args.out:
            ap.error("构建模式需要 --boot-dir、--rootfs 和 --out（或使用 --verify-image）")
        kernel_path = args.kernel or os.path.join(args.boot_dir, "kernel8.img")
        res = build_sdcard(args.boot_dir, kernel_path, args.rootfs, args.out, args.boot_mb, not args.no_debugfs)
        print(f"[OK] 整卡 SD 镜像已生成并通过自检：{args.out}")
        print(f"     大小: {res['bytes']} 字节 | 启动分区文件数: {len(res['files'])}")
        print(f"     SHA-256: {res['sha256']}")
        print("     烧录方式：用 Raspberry Pi Imager（自定义镜像）/ balenaEtcher 选择该 .img 整卡写入，")
        print("     切勿只写 root_aarch64.img。烧录前请安全弹出，确认目标盘无误。")
        return 0
    except SdcardBuildError as e:
        print(f"[sdcard][ERROR] {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
