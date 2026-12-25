#!/usr/bin/env python3
"""Two MIPS fixes for running Linux user code (Dingux titles).

1. Unaligned loads and stores go through. A MIPS Linux kernel emulates them for user code
   (do_ade), and uClibc's ld.so and the games rely on it; Unicorn raised AdEL/AdES instead.
   mips_cpu_do_unaligned_access now returns for data accesses, so the softmmu slow path does
   the access byte-wise. An unaligned instruction fetch still raises.

2. Only a syscall moves the PC to uc->next_pc. cpu_handle_exception set PC = next_pc (the
   address after the LAST syscall) for every exception, so a fault resumed somewhere earlier
   and re-ran code (an `addiu sp,sp,32` twice = a corrupt stack). Other exceptions keep the
   PC that cpu_loop_exit_restore put back: the faulting instruction.

Usage: python3 mips_fixups.py /path/to/me-unicorn-fork   (idempotent)
"""
import sys

def sub(p, a, b, tag):
    s = open(p).read()
    if tag in s:
        print("mips_fixups: %s already applied" % p); return
    if a not in s:
        sys.exit("mips_fixups: anchor not found in %s" % p)
    open(p, "w").write(s.replace(a, b, 1))
    print("mips_fixups: patched %s" % p)

def main(fork):
    sub(fork + "/qemu/target/mips/op_helper.c",
        """    int error_code = 0;
    int excp;

    if (!(env->hflags & MIPS_HFLAG_DM)) {
        env->CP0_BadVAddr = addr;
    }
""",
        """    int error_code = 0;
    int excp;

    /* magiceyes: Linux emulates unaligned user loads/stores; let the slow path do them */
    if (access_type != MMU_INST_FETCH) {
        return;
    }

    if (!(env->hflags & MIPS_HFLAG_DM)) {
        env->CP0_BadVAddr = addr;
    }
""", "magiceyes: Linux emulates unaligned")
    sub(fork + "/qemu/accel/tcg/cpu-exec.c",
        """        CPUMIPSState *env = &(MIPS_CPU(cpu)->env);
        env->active_tc.PC = uc->next_pc;""",
        """        CPUMIPSState *env = &(MIPS_CPU(cpu)->env);
        if (cpu->exception_index == 0x11 /* EXCP_SYSCALL; magiceyes: only a syscall */) {
            env->active_tc.PC = uc->next_pc;
        }""", "magiceyes: only a syscall")

if __name__ == "__main__":
    main(sys.argv[1])
