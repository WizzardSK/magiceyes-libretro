/* arch.h -- the guest CPU architecture: ARM (GP2X, Wiz, Caanoo, OpenPandora) or little-endian
   MIPS32 (Dingux). The engine's syscall, device and thread layers speak ARM Linux; a MIPS guest
   goes through mips.c, which translates its o32 syscalls (numbers, flags, structs, signal
   numbers, errno) into that ABI and back. The architecture is per title, read from the ELF's
   e_machine before the CPU is created (me_arch_from_elf), and is the same for every thread. */
#ifndef ME_ARCH_H
#define ME_ARCH_H
#include <stdint.h>
#include <unicorn/unicorn.h>

enum { ME_ARCH_ARM = 0, ME_ARCH_MIPS = 1 };
extern int g_arch;

#define ME_MAX_SREGS 40
extern int g_sregs[ME_MAX_SREGS];   /* the registers a signal frame / thread dump saves */
extern int g_nsregs;                /* ARM 17 (r0-r15, cpsr); MIPS 35 (r0-r31, pc, hi, lo) */
extern int g_reg_pc, g_reg_sp, g_reg_lr;

void me_arch_set(int arch);                    /* select ARM or MIPS for the next title */
int  me_arch_from_elf(const char *path);       /* sets the arch from the ELF header; 0 = not an ELF */
int  me_elf_machine_ok(uint16_t e_machine);    /* EM_ARM or EM_MIPS */
uc_err me_uc_open(uc_engine **u);              /* uc_open for the current arch */

/* ---- mips.c ---- */
void mips_intr(uc_engine *uc, uint32_t intno);              /* the MIPS syscall entry */
void mips_hooks(uc_engine *u);
uint32_t mips_resume_pc(uc_engine *uc, uint32_t pc);   /* back into a split branch+delay slot */
void mips_ring_dump(void);                                  /* print the ME_MIPS_PCRING ring */                               /* diagnostics hooks (ME_MIPS_PCRING) */
void mips_set_sysret(long r);                                /* v0 / a3 from a Linux return value */
void mips_clone_regs(uc_engine *parent, uc_engine *child, uint32_t sp);
void mips_enter_handler(uint32_t handler, int arm_sig);      /* a0 = sig, t9 = pc = handler, ra = tramp */
uint32_t mips_sig_tramp(void);                               /* guest address of the sigreturn stub */
void mips_map_tramp(void);                                   /* map + fill the stub page (per uc) */
int  mips_fill_stat(uint32_t gbuf, const void *host_stat, int is64);   /* 1 = written as MIPS */
#endif
