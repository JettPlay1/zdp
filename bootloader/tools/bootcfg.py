#!/usr/bin/env python3
"""bootcfg - configure the ZPD boot manager inside a DISK IMAGE FILE.

Layout and config format: see src/ABI.md. Works on regular files only.
"""
import argparse
import getpass
import hashlib
import hmac
import os
import secrets
import stat
import struct
import sys

SECTOR = 512
LBA_CFG = 1
LBA_STAGE2 = 2
STAGE2_MAX_SECTORS = 32
LBA_BACKUP = 34
MIN_PART_LBA = 35
CODE_SIZE = 446
MAGIC = b"ZPDB"
NAME_LEN = 24
NAME_MAX = 24            # a full-length name has no NUL terminator (stage2 stops at 24)
STAGE2_SIG = b"ZPD-STAGE2"   # at offset 2 of stage2 (after a short jmp)
STAGE2_SIG_OFF = 2
RESERVED = range(1, LBA_BACKUP + 1)   # LBA 1..34 used by the boot manager
HOST_BACKUP_SECTORS = LBA_BACKUP + 1  # --backup / --restore file: LBA 0..34


class BootcfgError(Exception):
    pass


def default_config():
    c = bytearray(SECTOR)
    c[0:4] = MAGIC
    c[4] = 1
    c[5] = 0
    struct.pack_into("<H", c, 6, 60)
    c[152] = 3
    c[153] = 3
    c[154] = 0
    c[155] = 10
    struct.pack_into("<H", c, 156, 30)
    c[510:512] = b"\x55\xaa"
    return c


class Image:
    def __init__(self, path, writable=True):
        if path.startswith("/dev/") or os.path.realpath(path).startswith("/dev/"):
            raise BootcfgError("refusing device path %r: only disk image files are allowed" % path)
        try:
            st = os.stat(path)
        except OSError as e:
            raise BootcfgError("cannot open %s: %s" % (path, e.strerror))
        if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode) or not stat.S_ISREG(st.st_mode) \
                or not os.path.isfile(path):
            raise BootcfgError("%r is not a regular file; refusing" % path)
        self.path = path
        self.size = st.st_size
        self.fd = os.open(path, os.O_RDWR if writable else os.O_RDONLY)
        # re-check on the opened descriptor (guards against races/symlink swaps)
        if not stat.S_ISREG(os.fstat(self.fd).st_mode):
            os.close(self.fd)
            raise BootcfgError("%r is not a regular file; refusing" % path)

    def close(self):
        os.close(self.fd)

    def read(self, lba, count=1):
        data = os.pread(self.fd, SECTOR * count, lba * SECTOR)
        return data.ljust(SECTOR * count, b"\0")

    def write(self, lba, data):
        """Write whole sectors, one at a time, then fsync."""
        if len(data) % SECTOR:
            raise BootcfgError("internal: unaligned write")
        for i in range(len(data) // SECTOR):
            chunk = bytes(data[i * SECTOR:(i + 1) * SECTOR])
            if os.pwrite(self.fd, chunk, (lba + i) * SECTOR) != SECTOR:
                raise BootcfgError("short write")
        os.fsync(self.fd)

    def partitions(self):
        mbr = self.read(0)
        out = []
        for i in range(4):
            e = mbr[CODE_SIZE + 16 * i:CODE_SIZE + 16 * i + 16]
            out.append({
                "n": i + 1,
                "active": e[0] == 0x80,
                "type": e[4],
                "start": struct.unpack_from("<I", e, 8)[0],
                "size": struct.unpack_from("<I", e, 12)[0],
            })
        return out

    def is_installed(self):
        cfg = self.read(LBA_CFG)
        return cfg[0:4] == MAGIC and cfg[510:512] == b"\x55\xaa" and \
            self.read(LBA_BACKUP)[510:512] == b"\x55\xaa"

    def reserved_state(self):
        """State of LBA 1..34: ("empty", None), ("ours", None) or
        ("foreign", first non-zero LBA). "ours" = valid config sector
        (magic + 0x55AA) and our stage2 signature at LBA 2."""
        data = self.read(RESERVED[0], len(RESERVED))
        if not any(data):
            return "empty", None
        cfg, s2 = data[0:SECTOR], data[SECTOR:2 * SECTOR]
        if cfg[0:4] == MAGIC and cfg[510:512] == b"\x55\xaa" and \
                s2[STAGE2_SIG_OFF:STAGE2_SIG_OFF + len(STAGE2_SIG)] == STAGE2_SIG:
            return "ours", None
        for i in range(len(RESERVED)):
            if any(data[i * SECTOR:(i + 1) * SECTOR]):
                return "foreign", RESERVED[0] + i

    def load_cfg(self):
        cfg = self.read(LBA_CFG)
        if cfg[0:4] != MAGIC or cfg[510:512] != b"\x55\xaa":
            raise BootcfgError("boot manager is not installed (no config at LBA 1); run install first")
        return bytearray(cfg)


def check_password_text(pw):
    if not 1 <= len(pw) <= 32:
        raise BootcfgError("password length must be 1..32")
    if not all(0x20 <= ord(ch) <= 0x7e for ch in pw):
        raise BootcfgError("password must be printable ASCII")
    return pw.encode("ascii")


def save_host_backup(img, path):
    """Copy LBA 0..34 of the image into a NEW host file (never overwritten)."""
    if path.startswith("/dev/") or os.path.realpath(path).startswith("/dev/"):
        raise BootcfgError("refusing device path %r for the backup file" % path)
    data = img.read(0, HOST_BACKUP_SECTORS)
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        raise BootcfgError("backup file %s already exists; refusing to overwrite it" % path)
    except OSError as e:
        raise BootcfgError("cannot create backup file %s: %s" % (path, e.strerror))
    try:
        if os.write(fd, data) != len(data):
            raise BootcfgError("short write to backup file %s" % path)
        os.fsync(fd)
    finally:
        os.close(fd)


def cmd_install(a):
    if a.force and not a.backup:
        raise BootcfgError("--force requires --backup FILE (LBA 0..34 are saved there first)")
    try:
        with open(a.stage1, "rb") as f:
            s1 = f.read()
        with open(a.stage2, "rb") as f:
            s2 = f.read()
    except OSError as e:
        raise BootcfgError("cannot read stage file: %s" % e)
    if len(s1) != CODE_SIZE:
        raise BootcfgError("stage1 must be exactly %d bytes (got %d)" % (CODE_SIZE, len(s1)))
    if len(s2) == 0 or len(s2) > STAGE2_MAX_SECTORS * SECTOR:
        raise BootcfgError("stage2 must be 1..%d bytes (got %d)" % (STAGE2_MAX_SECTORS * SECTOR, len(s2)))
    if s2[STAGE2_SIG_OFF:STAGE2_SIG_OFF + len(STAGE2_SIG)] != STAGE2_SIG:
        raise BootcfgError("%s is not a ZPD stage2 (no %r signature at offset %d)"
                           % (a.stage2, STAGE2_SIG.decode(), STAGE2_SIG_OFF))
    img = Image(a.image)
    try:
        if img.size < MIN_PART_LBA * SECTOR:
            raise BootcfgError("image too small: need at least %d sectors" % MIN_PART_LBA)
        mbr = bytearray(img.read(0))
        if mbr[510:512] != b"\x55\xaa":
            raise BootcfgError("LBA 0 has no 0x55AA signature; not an MBR disk")
        for p in img.partitions():
            if p["type"] != 0 and p["start"] < MIN_PART_LBA:
                raise BootcfgError("partition %d starts at LBA %d (< %d); no room for boot manager"
                                   % (p["n"], p["start"], MIN_PART_LBA))
        state, first = img.reserved_state()
        if state == "foreign" and not a.force:
            raise BootcfgError(
                "LBA 1..34 are not empty and do not hold the ZPD boot manager "
                "(first non-zero sector: LBA %d); another boot loader (e.g. GRUB "
                "core.img) may live there. Nothing was written. To overwrite anyway: "
                "install --force --backup FILE (saves LBA 0..34 to FILE; undo with "
                "uninstall --restore FILE)" % first)
        if a.backup:
            save_host_backup(img, a.backup)
            print("saved LBA 0..%d to %s" % (HOST_BACKUP_SECTORS - 1, a.backup))
        # keep an existing backup whenever a ZPD config + backup is present (also an
        # older install whose stage2 has no signature, upgraded with --force):
        # otherwise LBA 34 would get our own stage1
        was_ours = img.is_installed()
        if not was_ours:
            img.write(LBA_BACKUP, bytes(mbr))
        stage2 = s2.ljust(STAGE2_MAX_SECTORS * SECTOR, b"\0")
        img.write(LBA_STAGE2, stage2)
        cfg = img.read(LBA_CFG)
        if cfg[0:4] != MAGIC or cfg[510:512] != b"\x55\xaa":
            img.write(LBA_CFG, bytes(default_config()))
        mbr[0:CODE_SIZE] = s1
        mbr[510:512] = b"\x55\xaa"
        img.write(0, bytes(mbr))
    finally:
        img.close()
    print("installed (backup %s)" % ("kept" if was_ours else "created at LBA 34"))


def part_layout(sector):
    """(type, start, size) of the 4 entries; the boot flag is ignored
    (stage2 moves it)."""
    return [(sector[CODE_SIZE + 16 * i + 4],) +
            struct.unpack_from("<II", sector, CODE_SIZE + 16 * i + 8) for i in range(4)]


def cmd_uninstall(a):
    if a.restore:
        return restore_host_backup(a)
    img = Image(a.image)
    try:
        backup = img.read(LBA_BACKUP)
        if not img.is_installed():
            raise BootcfgError("boot manager is not installed; nothing to do")
        mbr = bytearray(img.read(0))
        mbr[0:CODE_SIZE] = backup[0:CODE_SIZE]
        mbr[510:512] = b"\x55\xaa"
        img.write(0, bytes(mbr))
        img.write(RESERVED[0], bytes(SECTOR * len(RESERVED)))   # config, stage2, backup
    finally:
        img.close()
    print("uninstalled: original boot code restored, partition table kept, LBA 1..34 zeroed")


def restore_host_backup(a):
    if a.restore.startswith("/dev/") or os.path.realpath(a.restore).startswith("/dev/"):
        raise BootcfgError("refusing device path %r for the backup file" % a.restore)
    try:
        with open(a.restore, "rb") as f:
            data = f.read(HOST_BACKUP_SECTORS * SECTOR + 1)
    except OSError as e:
        raise BootcfgError("cannot read backup file %s: %s" % (a.restore, e.strerror))
    if len(data) != HOST_BACKUP_SECTORS * SECTOR:
        raise BootcfgError("%s is not a bootcfg backup: need exactly %d bytes (LBA 0..%d), got %d"
                           % (a.restore, HOST_BACKUP_SECTORS * SECTOR, HOST_BACKUP_SECTORS - 1,
                              len(data)))
    if data[510:512] != b"\x55\xaa":
        raise BootcfgError("%s: LBA 0 in the backup has no 0x55AA signature" % a.restore)
    img = Image(a.image)
    try:
        mbr = bytearray(img.read(0))
        if part_layout(mbr) != part_layout(data):
            raise BootcfgError("partition table of %s differs from the one in %s; "
                               "refusing (backup of another disk?)" % (a.image, a.restore))
        img.write(RESERVED[0], data[SECTOR:])
        mbr[0:CODE_SIZE] = data[0:CODE_SIZE]
        mbr[510:512] = b"\x55\xaa"
        img.write(0, bytes(mbr))
    finally:
        img.close()
    print("restored boot code and LBA 1..%d from %s, partition table kept"
          % (HOST_BACKUP_SECTORS - 1, a.restore))


def upgrade_cfg(cfg):
    """Config written by the older version has zeros at 155..157: apply defaults."""
    if cfg[155] == 0 and cfg[156] == 0 and cfg[157] == 0:
        cfg[155] = 10
        struct.pack_into("<H", cfg, 156, 30)


def with_cfg(a, fn):
    img = Image(a.image)
    try:
        cfg = img.load_cfg()
        upgrade_cfg(cfg)
        fn(cfg)
        # never store 155..157 all zero: stage2 reads that as an old config
        # (10 s / 30 s), so "timeout 0" needs an explicit lockout (0 -> 30 anyway)
        if cfg[155] == 0 and cfg[156] == 0 and cfg[157] == 0:
            struct.pack_into("<H", cfg, 156, 30)
        img.write(LBA_CFG, bytes(cfg))
    finally:
        img.close()


def cmd_set_password(a):
    pw = a.password
    if pw is None:
        pw = getpass.getpass("New password: ")
        if getpass.getpass("Repeat password: ") != pw:
            raise BootcfgError("passwords do not match")
    raw = check_password_text(pw)

    def f(cfg):
        salt = secrets.token_bytes(16)
        cfg[8:24] = salt
        cfg[24:56] = hashlib.sha256(salt + raw).digest()
        cfg[5] |= 1
    with_cfg(a, f)
    print("password set")


def cmd_clear_password(a):
    def f(cfg):
        cfg[5] &= ~1 & 0xFF
        cfg[8:56] = bytes(48)
    with_cfg(a, f)
    print("password cleared")


def cmd_verify_password(a):
    img = Image(a.image, writable=False)
    try:
        cfg = img.load_cfg()
    finally:
        img.close()
    if not cfg[5] & 1:
        print("no password set", file=sys.stderr)
        return 1
    pw = a.password if a.password is not None else getpass.getpass("Password: ")
    try:
        raw = check_password_text(pw)
    except BootcfgError:
        print("mismatch", file=sys.stderr)
        return 1
    ok = hmac.compare_digest(hashlib.sha256(bytes(cfg[8:24]) + raw).digest(), bytes(cfg[24:56]))
    print("match" if ok else "mismatch")
    return 0 if ok else 1


def cmd_name(a):
    if not 1 <= a.n <= 4:
        raise BootcfgError("partition number must be 1..4")
    try:
        raw = a.text.encode("ascii")
    except UnicodeEncodeError:
        raise BootcfgError("name must be ASCII")
    if len(raw) > NAME_MAX:
        raise BootcfgError("name must be at most %d characters" % NAME_MAX)
    if any(c < 0x20 or c > 0x7e for c in raw):
        raise BootcfgError("name must be printable ASCII")

    def f(cfg):
        off = 56 + NAME_LEN * (a.n - 1)
        cfg[off:off + NAME_LEN] = raw.ljust(NAME_LEN, b"\0")
    with_cfg(a, f)
    print("name %d set" % a.n)


def cmd_set(a):
    if a.game_seconds is not None and not 1 <= a.game_seconds <= 65535:
        raise BootcfgError("--game-seconds must be 1..65535")
    if a.attempts is not None and not 1 <= a.attempts <= 255:
        raise BootcfgError("--attempts must be 1..255")
    if a.delay is not None and not 0 <= a.delay <= 255:
        raise BootcfgError("--delay must be 0..255")
    if a.default is not None and not 0 <= a.default <= 4:
        raise BootcfgError("--default must be 0..4")
    if a.timeout is not None and not 0 <= a.timeout <= 255:
        raise BootcfgError("--timeout must be 0..255")
    if a.lockout is not None and not 1 <= a.lockout <= 65535:
        raise BootcfgError("--lockout must be 1..65535")
    if all(v is None for v in (a.game_seconds, a.attempts, a.delay, a.default, a.timeout, a.lockout)):
        raise BootcfgError("nothing to set")

    def f(cfg):
        if a.game_seconds is not None:
            struct.pack_into("<H", cfg, 6, a.game_seconds)
        if a.attempts is not None:
            cfg[152] = a.attempts
        if a.delay is not None:
            cfg[153] = a.delay
        if a.default is not None:
            cfg[154] = a.default
        if a.timeout is not None:
            cfg[155] = a.timeout
        if a.lockout is not None:
            struct.pack_into("<H", cfg, 156, a.lockout)
    with_cfg(a, f)
    print("settings saved")


def cmd_status(a):
    img = Image(a.image, writable=False)
    try:
        installed = img.is_installed()
        mbr = img.read(0)
        print("image: %s" % a.image)
        print("MBR signature: %s" % ("ok" if mbr[510:512] == b"\x55\xaa" else "MISSING"))
        print("boot manager installed: %s" % ("yes" if installed else "no"))
        state, first = img.reserved_state()
        print("LBA 1..34: %s" % ({"empty": "empty", "ours": "ZPD boot manager"}.get(state)
                                 or "foreign data (first non-zero LBA %d)" % first))
        print("partitions:")
        parts = img.partitions()
        for p in parts:
            print("  %d: type 0x%02X start %d size %d%s" % (
                p["n"], p["type"], p["start"], p["size"], " active" if p["active"] else ""))
        cfg = img.read(LBA_CFG)
    finally:
        img.close()
    if cfg[0:4] != MAGIC or cfg[510:512] != b"\x55\xaa":
        print("config: absent")
        return 0
    print("config version: %d" % cfg[4])
    print("names:")
    for i in range(4):
        raw = bytes(cfg[56 + NAME_LEN * i:56 + NAME_LEN * (i + 1)]).split(b"\0")[0]
        print("  %d: %s" % (i + 1, raw.decode("ascii", "replace") or "(default)"))
    print("game_seconds: %d" % struct.unpack_from("<H", cfg, 6)[0])
    print("max_attempts: %d" % cfg[152])
    print("fail_delay_sec: %d" % cfg[153])
    print("default_partition: %d" % cfg[154])
    # same rules as stage2 (load_config): 155..157 all zero = config of the
    # first version -> 10 s / 30 s; lockout 0 -> 30
    old = cfg[155] == 0 and cfg[156] == 0 and cfg[157] == 0
    lock = struct.unpack_from("<H", cfg, 156)[0]
    print("menu_timeout_sec: %d%s" % (10 if old else cfg[155], " (0 = wait forever)" if not old and cfg[155] == 0 else ""))
    print("lockout_sec: %d" % (30 if old or lock == 0 else lock))
    print("password: %s" % ("set" if cfg[5] & 1 else "not set"))
    return 0


def build_parser():
    p = argparse.ArgumentParser(prog="bootcfg", description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("install")
    s.add_argument("image")
    s.add_argument("--stage1", default="build/stage1.bin")
    s.add_argument("--stage2", default="build/stage2.bin")
    s.add_argument("--backup", metavar="FILE",
                   help="first save LBA 0..34 of the image to a new host FILE")
    s.add_argument("--force", action="store_true",
                   help="overwrite foreign data in LBA 1..34 (requires --backup)")
    s.set_defaults(fn=cmd_install)

    s = sub.add_parser("uninstall")
    s.add_argument("image")
    s.add_argument("--restore", metavar="FILE",
                   help="write back LBA 0 boot code and LBA 1..34 from a --backup FILE")
    s.set_defaults(fn=cmd_uninstall)

    s = sub.add_parser("set-password")
    s.add_argument("image")
    s.add_argument("--password")
    s.set_defaults(fn=cmd_set_password)

    s = sub.add_parser("clear-password")
    s.add_argument("image")
    s.set_defaults(fn=cmd_clear_password)

    s = sub.add_parser("verify-password")
    s.add_argument("image")
    s.add_argument("--password")
    s.set_defaults(fn=cmd_verify_password)

    s = sub.add_parser("name")
    s.add_argument("image")
    s.add_argument("n", type=int)
    s.add_argument("text")
    s.set_defaults(fn=cmd_name)

    s = sub.add_parser("set")
    s.add_argument("image")
    s.add_argument("--game-seconds", type=int)
    s.add_argument("--attempts", type=int)
    s.add_argument("--delay", type=int)
    s.add_argument("--default", type=int)
    s.add_argument("--timeout", type=int)
    s.add_argument("--lockout", type=int)
    s.set_defaults(fn=cmd_set)

    s = sub.add_parser("status")
    s.add_argument("image")
    s.set_defaults(fn=cmd_status)
    return p


def main(argv=None):
    a = build_parser().parse_args(argv)
    try:
        return a.fn(a) or 0
    except BootcfgError as e:
        print("bootcfg: error: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
