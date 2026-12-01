"""End-to-end test for nsmbw-extract using a tiny synthetic Wii disc.

The disc is generated here with a random, made-up "common key" hidden inside
a fake keys.bin dump, and DolphinTool is
faked by a small script, so the test needs no real game data or real keys.
Usage: synthetic_disc_test.py <path to nsmbw-extract>
"""
import os
import struct
import subprocess
import sys
import tempfile

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

CLUSTER, HASH, DATA = 0x8000, 0x400, 0x7C00


def cbc_encrypt(key, iv, data):
    enc = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor()
    return enc.update(data) + enc.finalize()


def build_partition_data(files):
    """Plain (decrypted) partition data with boot.bin, a DOL and an FST."""
    data = bytearray(0x18000)
    boot = bytearray(0x440)
    boot[0:6] = b"SMNE01"
    dol_off, fst_off = 0x3000, 0x4000
    # FST: root, dir "Stage" containing "a.bin", then root file "b.txt"
    names = b"Stage\0a.bin\0b.txt\0"
    entries = [
        bytes([1]) + (0).to_bytes(3, "big") + struct.pack(">II", 0, 4),  # root, 4 entries
        bytes([1]) + (0).to_bytes(3, "big") + struct.pack(">II", 0, 3),  # Stage/ (ends before 3)
        bytes([0]) + (6).to_bytes(3, "big") + struct.pack(">II", 0x5000 >> 2, len(files["Stage/a.bin"])),
        bytes([0]) + (12).to_bytes(3, "big") + struct.pack(">II", 0xB000 >> 2, len(files["b.txt"])),
    ]
    fst = b"".join(entries) + names
    fst += b"\0" * (-len(fst) % 4)
    struct.pack_into(">III", boot, 0x420, dol_off >> 2, fst_off >> 2, len(fst) >> 2)
    data[0:0x440] = boot
    data[0x440:0x450] = b"BI2-TEST-DATA..."
    struct.pack_into(">II", data, 0x2440 + 0x14, 0x40, 0)  # apploader body size
    dol = bytearray(0x100)
    struct.pack_into(">I", dol, 0, 0x100)       # text0 file offset
    struct.pack_into(">I", dol, 0x90, 0x40)     # text0 size
    data[dol_off:dol_off + 0x100] = dol
    data[dol_off + 0x100:dol_off + 0x140] = b"\x60\x00\x00\x00" * 16  # nops
    data[fst_off:fst_off + len(fst)] = fst
    data[0x5000:0x5000 + len(files["Stage/a.bin"])] = files["Stage/a.bin"]
    data[0xB000:0xB000 + len(files["b.txt"])] = files["b.txt"]
    return bytes(data)


def build_iso(common_key, plain):
    title_key = os.urandom(16)
    title_id = bytes.fromhex("00010000534d4e45")
    part_off, data_off = 0x50000, 0x20000
    clusters = (len(plain) + DATA - 1) // DATA
    disc = bytearray(part_off + data_off + clusters * CLUSTER)
    disc[0:6] = b"SMNE01"
    disc[7] = 2
    struct.pack_into(">I", disc, 0x18, 0x5D1C9EA3)
    disc[0x20:0x20 + 15] = b"SYNTHETIC TEST\0"
    struct.pack_into(">II", disc, 0x40000, 1, 0x40020 >> 2)
    struct.pack_into(">II", disc, 0x40020, part_off >> 2, 0)
    ticket_key = cbc_encrypt(common_key, title_id + b"\0" * 8, title_key)
    disc[part_off + 0x1BF:part_off + 0x1CF] = ticket_key
    disc[part_off + 0x1DC:part_off + 0x1E4] = title_id
    struct.pack_into(">II", disc, part_off + 0x2B8, data_off >> 2, (clusters * CLUSTER) >> 2)
    for i in range(clusters):
        chunk = plain[i * DATA:(i + 1) * DATA].ljust(DATA, b"\0")
        hashes = os.urandom(HASH)
        enc = cbc_encrypt(title_key, hashes[0x3D0:0x3E0], chunk)
        off = part_off + data_off + i * CLUSTER
        disc[off:off + HASH] = hashes
        disc[off + HASH:off + CLUSTER] = enc
    return bytes(disc)


def build_wbfs(iso):
    hd_shift, wbfs_shift = 9, 21
    wbfs_sec = 1 << wbfs_shift
    blocks = (143432 * 2) >> (wbfs_shift - 15)
    out = bytearray(2 * wbfs_sec)
    out[0:4] = b"WBFS"
    struct.pack_into(">I", out, 4, len(out) >> hd_shift)
    out[8], out[9] = hd_shift, wbfs_shift
    out[12] = 1
    table_off = (1 << hd_shift) + 0x100
    out[(1 << hd_shift):(1 << hd_shift) + 0x100] = iso[:0x100]
    assert table_off + blocks * 2 < wbfs_sec
    struct.pack_into(">H", out, table_off, 1)  # disc block 0 -> WBFS sector 1
    out[wbfs_sec:wbfs_sec + len(iso)] = iso
    return bytes(out)


def run(exe, image, out_dir, dolphin_dir):
    r = subprocess.run([exe, image, out_dir, "--dolphin", dolphin_dir], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {image}: exit {r.returncode}\n{r.stdout}\n{r.stderr}")
    return r.stdout


def main():
    exe = sys.argv[1]
    files = {"Stage/a.bin": os.urandom(0x5000), "b.txt": b"hello from a synthetic disc\n"}
    common_key = os.urandom(16)
    plain = build_partition_data(files)
    iso = build_iso(common_key, plain)
    with tempfile.TemporaryDirectory() as tmp:
        dolphin = os.path.join(tmp, "dolphin-test")
        os.makedirs(dolphin)
        with open(os.path.join(dolphin, "keys.bin"), "wb") as f:
            f.write(os.urandom(300_000) + common_key + os.urandom(1000))
        images = {"ISO": iso, "WBFS": build_wbfs(iso)}
        for fmt, data in images.items():
            img = os.path.join(tmp, f"game.{fmt.lower()}")
            with open(img, "wb") as f:
                f.write(data)
            out = os.path.join(tmp, "out-" + fmt)
            stdout = run(exe, img, out, dolphin)
            assert f"{fmt} image: SMNE01 rev 2" in stdout, stdout
            for name, content in files.items():
                with open(os.path.join(out, "files", name), "rb") as f:
                    assert f.read() == content, f"{fmt}: {name} differs"
            with open(os.path.join(out, "sys", "main.dol"), "rb") as f:
                dol = f.read()
            assert len(dol) == 0x140 and dol[0x100:0x104] == b"\x60\x00\x00\x00", f"{fmt}: bad main.dol"
            # Wrong key source must fail cleanly.
            empty = os.path.join(tmp, "no-dolphin")
            os.makedirs(empty, exist_ok=True)
            r = subprocess.run([exe, img, out + "-x", "--dolphin", empty], capture_output=True, text=True)
            assert r.returncode == 1 and "no key dump decrypts this disc" in r.stderr, r.stderr
            print(f"ok {fmt}")
        if os.name != "nt":  # the fake DolphinTool is a script, which Windows can't run as an .exe
            check_dolphin_tool_path(exe, tmp, files)


FAKE_TOOL = r"""#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
assert args[0] == "extract" and "-g" in args, args
out = args[args.index("-o") + 1]
data = os.path.join(out, "DATA")
for d in ("sys", "files/Stage", "disc"):
    os.makedirs(os.path.join(data, d), exist_ok=True)
open(os.path.join(data, "sys", "main.dol"), "wb").write(b"DOL")
open(os.path.join(data, "sys", "boot.bin"), "wb").write(b"SMNE01\0\2")
open(os.path.join(data, "files", "Stage", "a.bin"), "wb").write(b"A")
open(os.path.join(data, "disc", "header.bin"), "wb").write(b"SMNE01\0\2".ljust(0x80, b"\0"))
"""


def check_dolphin_tool_path(exe, tmp, files):
    """When DolphinTool is present it must be used, even for formats we can't read (RVZ)."""
    dolphin = os.path.join(tmp, "dolphin-with-tool", "Dolphin-x64")
    os.makedirs(dolphin)
    tool = os.path.join(dolphin, "dolphin-tool")
    with open(tool, "w") as f:
        f.write(FAKE_TOOL)
    os.chmod(tool, 0o755)
    img = os.path.join(tmp, "game.rvz")
    with open(img, "wb") as f:
        f.write(b"RVZ\x01" + b"\0" * 100)
    out = os.path.join(tmp, "out-dolphintool")
    stdout = run(exe, img, out, os.path.dirname(dolphin))
    assert "Extracting with" in stdout and "1 files" in stdout, stdout
    with open(os.path.join(out, "sys", "main.dol"), "rb") as f:
        assert f.read() == b"DOL"
    assert not os.path.exists(os.path.join(out, ".dolphintool-tmp"))
    with open(os.path.join(out, "disc.txt")) as f:
        txt = f.read()
        assert "game_id=SMNE01" in txt and "format=RVZ" in txt, txt
    print("ok DolphinTool")


if __name__ == "__main__":
    main()
