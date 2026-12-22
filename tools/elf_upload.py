"""Uploads the build's ELF to Vittil, so the crashes of this build are decoded.

Run by the build after the link (the module's CMakeLists.txt), with the ELF,
the build's .config and a stamp file:

    python elf_upload.py <zephyr.elf> <.config> <stamp>

The project key and the server come from .config; the key is never printed.
The build is named by the ELF's GNU build id, the id the device reports. On
success it prints one line and writes the stamp. Anything else (no network,
the server down, a refused key) prints nothing and removes the stamp, so the
next build tries again; it never fails the build.
"""

import gzip
import os
import ssl
import json
import struct
import sys
import urllib.request

TIMEOUT_S = 10


def config_of(path):
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("CONFIG_VITTIL_") and "=" in line:
                name, value = line.rstrip("\n").split("=", 1)
                out[name[len("CONFIG_"):]] = value[1:-1] if value[:1] == '"' else value
    return out


def build_id(elf):
    """The GNU build id (hex) from the section .note.gnu.build-id of a 32-bit
    little-endian ELF; None when there is none."""
    if elf[:4] != b"\x7fELF" or elf[4] != 1 or elf[5] != 1:
        return None
    shoff, = struct.unpack_from("<I", elf, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", elf, 0x2E)

    def sh(i):
        name, _, _, _, off, size = struct.unpack_from("<IIIIII", elf, shoff + i * shentsize)
        return name, off, size

    _, stroff, _ = sh(shstrndx)
    for i in range(shnum):
        name, off, size = sh(i)
        end = elf.index(b"\0", stroff + name)
        if elf[stroff + name:end] != b".note.gnu.build-id" or size < 16:
            continue
        namesz, descsz, kind = struct.unpack_from("<III", elf, off)
        if kind != 3 or elf[off + 12:off + 12 + namesz] != b"GNU\0" or not 0 < descsz <= size - 16:
            return None
        return elf[off + 16:off + 16 + descsz].hex()
    return None


def upload(elf_path, config_path, stamp_path):
    config = config_of(config_path)
    key = config.get("VITTIL_PROJECT_KEY") or ""
    # VITTIL_ELF_SERVER: where this machine reaches the server, when that is not the
    # device's URL (an emulator whose guest sees the host under another address)
    server = (os.environ.get("VITTIL_ELF_SERVER") or config.get("VITTIL_SERVER_URL") or "").rstrip("/")
    if not key or not server.startswith(("https://", "http://")):
        return False
    with open(elf_path, "rb") as f:
        elf = f.read()
    bid = build_id(elf)
    if not bid:
        return False
    req = urllib.request.Request(
        server + "/api/firmware/" + bid + "/elf",
        data=gzip.compress(elf, 6),
        method="PUT",
        headers={
            "Authorization": "Bearer " + key,
            "Content-Type": "application/octet-stream",
            "Content-Encoding": "gzip",
        },
    )
    context = None
    if server.startswith("https://"):
        try:
            import certifi  # some Pythons (macOS) have no CA certificates of their own
            context = ssl.create_default_context(cafile=certifi.where())
        except ImportError:
            context = ssl.create_default_context()
    with urllib.request.urlopen(req, timeout=TIMEOUT_S, context=context) as resp:
        answer = json.loads(resp.read())
    # the server names the build it stored; any other 2xx (a proxy's page) is not an upload
    if not isinstance(answer, dict) or answer.get("build_id") != bid:
        return False
    with open(stamp_path, "w", encoding="utf-8") as f:
        f.write(bid + "\n")
    print("vittil: ELF " + bid + " uploaded")
    return True


def main():
    if len(sys.argv) != 4:
        return
    try:
        ok = upload(sys.argv[1], sys.argv[2], sys.argv[3])
    except Exception:  # the build goes on whatever happened here
        ok = False
    if not ok:
        try:
            os.remove(sys.argv[3])
        except OSError:
            pass


if __name__ == "__main__":
    main()
