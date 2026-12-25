#!/usr/bin/env python3
"""Let the fork build with UNICORN_ARCH="arm;mips" (Dingux / OpenDingux titles are MIPS).

Unicorn compiles qemu's target-dependent files once per architecture and keeps the copies
apart by renaming every global through qemu/<arch>.h. A global our patches ADD is not in
those headers, so the MIPS copies would collide with the ARM one at link time. Rename them
here for the four MIPS variants; ARM keeps the plain names the engine calls.

Usage: python3 mips_symbols.py /path/to/me-unicorn-fork   (idempotent)
"""
import os, sys

ADDED = ["gp2x_smc_reset", "mmap_lock", "mmap_unlock", "have_mmap_lock", "mmap_lock_reset"]

def main(fork):
    for arch in ("mips", "mipsel", "mips64", "mips64el"):
        p = os.path.join(fork, "qemu", arch + ".h")
        if not os.path.exists(p):
            continue
        s = open(p).read()
        add = "".join("#define %s %s_%s\n" % (n, n, arch) for n in ADDED if "#define %s " % n not in s)
        if not add:
            continue
        i = s.rfind("#endif")
        s = s[:i] + "/* magiceyes: globals added by the fork patches */\n" + add + s[i:]
        open(p, "w").write(s)
        print("mips_symbols: %s.h" % arch)

if __name__ == "__main__":
    main(sys.argv[1])
