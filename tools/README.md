format the partition with ext2/ext3 format by this command:

    sudo mke2fs -L rootfs -b 1024 -I 128 /dev/(SD_PARTITION_EXT4)
		or:
    sudo mke2fs -L rootfs -b 4096 -I 128 /dev/(SD_PARTITION_EXT4)
		or:
    sudo mke2fs -t ext3 -L rootfs -b 1024 -I 128 /dev/(SD_PARTITION_EXT4)
		or:
    sudo mke2fs -t ext3 -L rootfs -b 4096 -I 128 /dev/(SD_PARTITION_EXT4)

## Raspberry Pi full SD card image (`make sdcard`)

Do not write `root_aarch64.img` directly to the whole SD card: it contains only
the ext3 root filesystem and has no FAT32 boot partition.

In `hardwares/raspix/system/`, keep the build order (`make sdcard` only repacks
`$(FINAL_DIR)` and never re-runs `make x`, so installed `projs` stay intact):

    make x
    make projs <project ...>   # e.g. make projs ai
    make sdcard                # builds kernel + rootfs, then full SD image + checks

Output (relative to `hardwares/raspix/system/`):
- `ewokos_sdcard.img` — complete flashable MBR image (512-byte sectors):
  * P1: LBA 2048, 128 MiB FAT32 (type 0x0C, boot flag 0x80, >= 65525 clusters),
    `tools/bootfs/raspix` files + freshly built `kernel8.img`
  * P2: next LBA, ext3 (type 0x83, 4096 block, 128-byte inode, pinned feature set)
- `ewokos_sdcard.img.sha256` — SHA-256 checksum for `sha256sum -c`

Build-time fail-fast checks (`tools/make_sdcard_img.py`, root/loop-mount free):
- Pi4 firmware `start4.elf` / `fixup4.dat` / `bcm2711-rpi-4-b.dtb` SHA-256 pinned to
  official `1.20260915` (blocks the old 2023-03-17 start4.elf that caused black
  screen / no HDMI with 2026 EEPROM bootloaders on real Pi 4B).
- `config.txt` must be plain ASCII without BOM, `arm_64bit=1`, no `force_turbo=1`.
- `kernel8.img` must be a raw AArch64 binary (not an ELF file).
- FAT32 is verified by `fsck.fat -vn`, cluster count >= 65525, and SHA-256 readback
  of key boot files from the generated FAT chains.
- Rootfs superblock feature flags are matched exactly against
  `kernel/lib/ext3/src/ext3read.c:ext3_validate_super()`, and `/sbin/init` and
  `/etc/init.rd` must exist.

Re-verify an existing image without rebuilding:

    make verify-sdcard

Flash `ewokos_sdcard.img` to the whole card with Raspberry Pi Imager (Custom
image), balenaEtcher, or raw dd — never to a single partition file path such as
`...p1` — then safely eject and boot the Pi 4B from HDMI0.
