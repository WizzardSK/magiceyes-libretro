#!/usr/bin/env python3
"""aarch64 host: take the softmmu slow path while memory hooks exist, as the x86 backend does.

Idempotent. Usage: python3 aarch64_memhook.py /path/to/me-unicorn-fork

Unicorn 2.0.1 makes the x86-64 TCG backend jump unconditionally to the slow path (load_helper /
store_helper, where UC_HOOK_MEM_READ/WRITE callbacks run) whenever a memory hook is registered:
tcg/i386/tcg-target.inc.c, "Unicorn: fast path if hookmem is not enable". The aarch64 backend
has no such check, so on an ARM64 host a TLB hit goes straight to host RAM and the hooks never
fire. magiceyes serves the MMSP2 blitter through such hooks: the read hook clears MESG STATUS,
so on aarch64 a title that waits for the blitter to go idle (paeryn SDL while loading, e.g. Mad
Bomber) polls STATUS forever and stays on its loading screen.

Fix: in tcg_out_tlb_read, emit B.AL instead of B.NE to the slow path while a memory hook
exists. Same label and reloc (pc19); only the condition changes.
"""
import sys, os

MARKER = "magiceyes: aarch64 hookmem slow path"
fork = sys.argv[1]
p = os.path.join(fork, "qemu/tcg/aarch64/tcg-target.inc.c")
s = open(p).read()
if MARKER in s:
    print("aarch64_memhook: already applied"); sys.exit(0)
old = """    /* If not equal, we jump to the slow path. */
    *label_ptr = s->code_ptr;
    tcg_out_insn(s, 3202, B_C, TCG_COND_NE, 0);
}"""
new = """    /* If not equal, we jump to the slow path. */
    *label_ptr = s->code_ptr;
    /* magiceyes: aarch64 hookmem slow path. As the i386 backend: with memory hooks always
       take the slow path, else a TLB hit bypasses UC_HOOK_MEM_READ/WRITE. */
    if (!HOOK_EXISTS(s->uc, UC_HOOK_MEM_READ) && !HOOK_EXISTS(s->uc, UC_HOOK_MEM_WRITE))
        tcg_out_insn(s, 3202, B_C, TCG_COND_NE, 0);
    else
        tcg_out32(s, I3202_B_C | COND_AL);
}"""
assert s.count(old) == 1, "aarch64_memhook: anchor not found"
open(p, "w").write(s.replace(old, new))
print("aarch64_memhook: applied")
