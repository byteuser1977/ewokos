import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO_ROOT = os.path.dirname(TOOLS_DIR)
sys.path.insert(0, TOOLS_DIR)

import make_sdcard_img as msi  # noqa: E402

BOOTFS_SRC = os.path.join(REPO_ROOT, "tools", "bootfs", "raspix")
REAL_KERNEL = os.path.join(REPO_ROOT, "hardwares", "raspix", "kernel", "kernel8.img")
EXT3_FEATURES = "has_journal,ext_attr,resize_inode,dir_index,filetype,sparse_super,large_file"


class SdcardBuilderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("mkfs.fat", "fsck.fat", "mke2fs", "debugfs"):
            if not shutil.which(tool):
                raise unittest.SkipTest(f"required tool missing: {tool}")

    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix="test_sdcard_")
        self.tmp = self.td.name
        self.boot = os.path.join(self.tmp, "boot")
        shutil.copytree(BOOTFS_SRC, self.boot)
        self.kernel = os.path.join(self.tmp, "kernel8.img")
        if os.path.isfile(REAL_KERNEL):
            shutil.copyfile(REAL_KERNEL, self.kernel)
        else:
            with open(self.kernel, "wb") as f:
                f.write(b"\xd5\x03\x4f\xdf" + b"\x00" * (64 * 1024))
        # Remove kernel8.img from boot dir so --kernel injection is exercised.
        stale = os.path.join(self.boot, "kernel8.img")
        if os.path.exists(stale):
            os.remove(stale)

        root_src = os.path.join(self.tmp, "root_src")
        os.makedirs(os.path.join(root_src, "sbin"))
        os.makedirs(os.path.join(root_src, "etc"))
        with open(os.path.join(root_src, "sbin", "init"), "wb") as f:
            f.write(b"\x7fELF-fake-init")
        os.chmod(os.path.join(root_src, "sbin", "init"), 0o755)
        with open(os.path.join(root_src, "etc", "init.rd"), "w") as f:
            f.write("@/sbin/init\n")
        self.rootfs = self._make_ext3(root_src)

    def tearDown(self):
        self.td.cleanup()

    def _make_ext3(self, populate_dir=None, extra_opts=None):
        path = os.path.join(self.tmp, f"root_{len(os.listdir(self.tmp))}.img")
        with open(path, "wb") as f:
            f.truncate(32 * 1024 * 1024)
        cmd = ["mke2fs", "-q", "-F", "-t", "ext3", "-b", "4096", "-I", "128", "-O", EXT3_FEATURES]
        if extra_opts:
            cmd = ["mke2fs", "-q", "-F", "-t", "ext3", "-b", "4096", "-I", "128", "-O", extra_opts]
        if populate_dir:
            cmd += ["-d", populate_dir]
        cmd.append(path)
        subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return path

    def _build(self, out_name="sdcard.img"):
        out = os.path.join(self.tmp, out_name)
        return msi.build_sdcard(self.boot, self.kernel, self.rootfs, out, boot_mb=64), out

    def test_build_and_verify_ok(self):
        res, out = self._build()
        self.assertTrue(os.path.isfile(out + ".sha256"))
        # Independent re-verification of the produced image.
        digest = msi.verify_full_image(out)
        self.assertEqual(digest, res["sha256"])
        with open(out, "rb") as f:
            mbr = f.read(512)
        self.assertEqual(mbr[510:512], b"\x55\xaa")
        self.assertEqual(mbr[446], 0x80)
        self.assertEqual(mbr[446 + 4], 0x0C)
        self.assertEqual(mbr[462 + 4], 0x83)
        p2_lba = struct.unpack_from("<I", mbr, 462 + 8)[0]
        self.assertEqual(p2_lba, 2048 + 64 * 2048)
        # Image file size must be a power of two for QEMU -sd.
        self.assertEqual(os.path.getsize(out) & (os.path.getsize(out) - 1), 0)

    def test_reject_elf_kernel(self):
        with open(self.kernel, "wb") as f:
            f.write(b"\x7fELF" + b"\x00" * (64 * 1024))
        with self.assertRaises(msi.SdcardBuildError):
            self._build()

    def test_reject_force_turbo_config(self):
        cfg = os.path.join(self.boot, "config.txt")
        with open(cfg, "a") as f:
            f.write("\nforce_turbo=1\n")
        with self.assertRaises(msi.SdcardBuildError):
            self._build()

    def test_reject_old_or_modified_firmware(self):
        st = os.path.join(self.boot, "start4.elf")
        with open(st, "rb") as f:
            data = bytearray(f.read())
        data[-1] ^= 0xFF
        with open(st, "wb") as f:
            f.write(data)
        with self.assertRaises(msi.SdcardBuildError):
            self._build()

    def test_reject_unsupported_ext3_features(self):
        root_src = os.path.join(self.tmp, "bad_src")
        os.makedirs(os.path.join(root_src, "sbin"))
        with open(os.path.join(root_src, "sbin", "init"), "wb") as f:
            f.write(b"init")
        self.rootfs = self._make_ext3(root_src, extra_opts="has_journal,64bit,extents")
        with self.assertRaises(msi.SdcardBuildError):
            self._build()

    def test_reject_rootfs_missing_init(self):
        empty_src = os.path.join(self.tmp, "empty_src")
        os.makedirs(empty_src)
        self.rootfs = self._make_ext3(empty_src)
        with self.assertRaises(msi.SdcardBuildError):
            self._build()


if __name__ == "__main__":
    unittest.main()
