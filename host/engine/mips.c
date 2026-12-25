/* mips.c -- little-endian MIPS32 (o32) guests: Dingux on the Dingoo A320.

   The engine's syscall layer (syscalls.c), its devices and its threads speak ARM Linux. Rather
   than a second copy of all that, a MIPS syscall is translated into the ARM one and the result
   back: the syscall number (Linux numbers the two ABIs differently), flag words whose bits differ
   (open, mmap, sigaction), signal numbers and masks, the struct layouts that differ (stat,
   termios, sigaction), the ioctl encoding, and errno on the way out. Everything else -- paths,
   fds, threads, futexes, the framebuffer and OSS devices -- is shared as is.

   o32 in short: number in v0 (4000 + n), arguments a0-a3 then the stack at sp+16 / sp+20, the
   result in v0 with a3 = 1 and v0 = errno on failure. Unicorn has already moved PC past the
   `syscall` instruction when the interrupt hook runs, as the kernel would.

   The constant tables below are generated from the Linux 6.6 uapi headers and syscall tables
   (see the comments on each), not typed in. */
#include "engine.h"
#include "arch.h"
#include "hostabi.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>

int g_arch = ME_ARCH_ARM;
int g_sregs[ME_MAX_SREGS];
int g_nsregs;
int g_reg_pc = UC_ARM_REG_PC, g_reg_sp = UC_ARM_REG_SP, g_reg_lr = UC_ARM_REG_LR;

void me_arch_set(int arch) {
    g_arch = arch;
    if (arch == ME_ARCH_MIPS) {
        for (int i = 0; i < 32; i++) g_sregs[i] = UC_MIPS_REG_0 + i;
        g_sregs[32] = UC_MIPS_REG_PC; g_sregs[33] = UC_MIPS_REG_HI; g_sregs[34] = UC_MIPS_REG_LO;
        g_nsregs = 35;
        g_reg_pc = UC_MIPS_REG_PC; g_reg_sp = UC_MIPS_REG_SP; g_reg_lr = UC_MIPS_REG_RA;
    } else {
        static const int arm[17] = {
            UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
            UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
            UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
            UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR };
        memcpy(g_sregs, arm, sizeof arm);
        g_nsregs = 17;
        g_reg_pc = UC_ARM_REG_PC; g_reg_sp = UC_ARM_REG_SP; g_reg_lr = UC_ARM_REG_LR;
    }
}

__attribute__((constructor)) static void arch_default(void) { me_arch_set(ME_ARCH_ARM); }

int me_elf_machine_ok(uint16_t m) { return m == 40 /*EM_ARM*/ || m == 8 /*EM_MIPS*/; }

int me_arch_from_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char h[20];
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < sizeof h || memcmp(h, "\177ELF", 4) || h[4] != 1 /*ELFCLASS32*/) return 0;
    uint16_t m = (uint16_t)(h[18] | h[19] << 8);
    if (m == 8 && h[5] == 1 /*ELFDATA2LSB*/) { me_arch_set(ME_ARCH_MIPS); return 1; }
    if (m == 40) { me_arch_set(ME_ARCH_ARM); return 1; }
    return 0;
}

uc_err me_uc_open(uc_engine **u) {
    if (g_arch == ME_ARCH_MIPS) {
        uc_err e = uc_open(UC_ARCH_MIPS, UC_MODE_MIPS32 | UC_MODE_LITTLE_ENDIAN, u);
        return e;
    }
    uc_err e = uc_open(UC_ARCH_ARM, UC_MODE_ARM, u);
    if (e) return e;
    /* VFP/NEON on: OpenPandora's libraries (Cortex-A8, softfp) and EABI homebrew built for
       ARMv7 use them. A reset CPU has CPACR cp10/cp11 access off and FPEXC.EN clear, so every
       VFP instruction would fault as undefined. Older ARM code never touches them. */
    uint32_t cpacr = 0; uc_reg_read(*u, UC_ARM_REG_C1_C0_2, &cpacr);
    cpacr |= 0xfu << 20; uc_reg_write(*u, UC_ARM_REG_C1_C0_2, &cpacr);
    uint32_t fpexc = 0x40000000u; uc_reg_write(*u, UC_ARM_REG_FPEXC, &fpexc);
    return UC_ERR_OK;
}

/* ---- generated tables --------------------------------------------------------------------- */

/* MIPS o32 number - 4000 -> ARM EABI number (Linux 6.6 syscall_o32.tbl / arm syscall.tbl, by
   name). -1 unknown, -2 mmap (byte offset), -3 waitpid, -4 cache ops, -5 sysmips,
   -6 set_thread_area, -7 pipe. */
#include "mips_nr.inc"

/* ARM/generic errno -> MIPS errno (errno-base.h, errno.h, arch/mips errno.h) */
static const uint16_t mips_errno_tab[134] = {
0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,45,78,46,89,93,90,41,35,36,37,38,39,40,41,42,43,44,50,51,52,53,54,55,58,59,60,61,62,63,64,65,66,67,68,69,70,71,74,73,77,79,80,81,82,83,84,85,86,87,88,91,92,94,95,96,97,98,99,120,121,122,123,124,125,126,127,128,129,130,131,132,133,134,143,144,145,146,147,148,149,150,151,135,137,138,139,140,1133,159,160,158,161,162,163,164,165,166,167,168};

/* MIPS signal number -> ARM signal number (arch signal.h); SIGEMT, which ARM lacks, -> SIGSTKFLT */
static const uint8_t mips_sig_m2a[65] = {0,1,2,3,4,5,6,16,8,9,7,11,31,13,14,15,10,12,17,30,28,23,29,19,20,18,21,22,26,27,24,25,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64};
static uint8_t mips_sig_a2m[65];

/* open flag bits { mips, arm } (fcntl.h) */
static const uint32_t mips_o_bits[][2] = {{0x8,0x400}/*O_APPEND*/, {0x10,0x1000}/*O_DSYNC*/, {0x80,0x800}/*O_NONBLOCK*/, {0x100,0x40}/*O_CREAT*/, {0x200,0x200}/*O_TRUNC*/, {0x400,0x80}/*O_EXCL*/, {0x800,0x100}/*O_NOCTTY*/, {0x2000,0x20000}/*O_LARGEFILE*/, {0x8000,0x10000}/*O_DIRECT*/, {0x10000,0x4000}/*O_DIRECTORY*/, {0x20000,0x8000}/*O_NOFOLLOW*/, {0x40000,0x40000}/*O_NOATIME*/, {0x80000,0x80000}/*O_CLOEXEC*/, {0x4000,0x100000}/*__O_SYNC*/, {0x200000,0x200000}/*O_PATH*/, {0x1000,0x2000}/*FASYNC*/};
/* mmap flag bits { mips, arm } (mman.h); MAP_SHARED/PRIVATE/FIXED are the same */
static const uint32_t mips_map_bits[][2] = {{0x800,0x20}/*MAP_ANONYMOUS*/, {0x400,0x4000}/*MAP_NORESERVE*/, {0x1000,0x100}/*MAP_GROWSDOWN*/, {0x2000,0x800}/*MAP_DENYWRITE*/, {0x4000,0x1000}/*MAP_EXECUTABLE*/, {0x8000,0x2000}/*MAP_LOCKED*/, {0x10000,0x8000}/*MAP_POPULATE*/, {0x20000,0x10000}/*MAP_NONBLOCK*/, {0x40000,0x20000}/*MAP_STACK*/, {0x80000,0x40000}/*MAP_HUGETLB*/};
/* tty/fio ioctls with different plain numbers { mips, arm } (ioctls.h), plus the ones MIPS
   encodes with _IOR/_IOW but ARM numbers plainly (TIOC[GS]WINSZ, TIOC[GS]PGRP) */
static const uint32_t mips_ioctl_tab[][2] = {{0x667d,0x5452}/*FIOASYNC*/, {0x6601,0x5451}/*FIOCLEX*/, {0x667e,0x5421}/*FIONBIO*/, {0x6602,0x5450}/*FIONCLEX*/, {0x467f,0x541b}/*FIONREAD*/, {0x667f,0x5460}/*FIOQSIZE*/, {0x5407,0x540b}/*TCFLSH*/, {0x5401,0x5405}/*TCGETA*/, {0x540d,0x5401}/*TCGETS*/, {0x5405,0x5409}/*TCSBRK*/, {0x5486,0x5425}/*TCSBRKP*/, {0x5402,0x5406}/*TCSETA*/, {0x5404,0x5408}/*TCSETAF*/, {0x5403,0x5407}/*TCSETAW*/, {0x540e,0x5402}/*TCSETS*/, {0x5410,0x5404}/*TCSETSF*/, {0x540f,0x5403}/*TCSETSW*/, {0x5406,0x540a}/*TCXONC*/, {0x740d,0x540c}/*TIOCEXCL*/, {0x7400,0x5424}/*TIOCGETD*/, {0x7416,0x5429}/*TIOCGSID*/, {0x5481,0x5419}/*TIOCGSOFTCAR*/, {0x5483,0x541c}/*TIOCLINUX*/, {0x741c,0x5417}/*TIOCMBIC*/, {0x741b,0x5416}/*TIOCMBIS*/, {0x741d,0x5415}/*TIOCMGET*/, {0x741a,0x5418}/*TIOCMSET*/, {0x5471,0x5422}/*TIOCNOTTY*/, {0x740e,0x540d}/*TIOCNXCL*/, {0x7472,0x5411}/*TIOCOUTQ*/, {0x5470,0x5420}/*TIOCPKT*/, {0x5480,0x540e}/*TIOCSCTTY*/, {0x7401,0x5423}/*TIOCSETD*/, {0x5482,0x541a}/*TIOCSSOFTCAR*/, {0x5472,0x5412}/*TIOCSTI*/,
    {0x40087468,0x5413}/*TIOCGWINSZ*/, {0x80087467,0x5414}/*TIOCSWINSZ*/, {0x40047477,0x540f}/*TIOCGPGRP*/, {0x80047476,0x5410}/*TIOCSPGRP*/};

#define NELEM(a) ((int)(sizeof(a) / sizeof((a)[0])))

static uint32_t bits_m2a(uint32_t v, const uint32_t (*t)[2], int n) {
    uint32_t mask = 0, out = 0;
    for (int i = 0; i < n; i++) { mask |= t[i][0]; if (v & t[i][0]) out |= t[i][1]; }
    return out | (v & ~mask);
}
static uint32_t bits_a2m(uint32_t v, const uint32_t (*t)[2], int n) {
    uint32_t mask = 0, out = 0;
    for (int i = 0; i < n; i++) { mask |= t[i][1]; if (v & t[i][1]) out |= t[i][0]; }
    return out | (v & ~mask);
}
static int sig_m2a(int s) { return (s > 0 && s <= 64) ? mips_sig_m2a[s] : s; }
static int sig_a2m(int s) { return (s > 0 && s <= 64) ? mips_sig_a2m[s] : s; }
/* sigset words: MIPS bit (s-1) <-> ARM bit (m2a[s]-1); only the first 64 signals exist here */
static uint64_t mask_m2a(uint64_t m) {
    uint64_t o = 0;
    for (int s = 1; s <= 64; s++) if (m & (1ULL << (s - 1))) o |= 1ULL << (mips_sig_m2a[s] - 1);
    return o;
}
static uint64_t mask_a2m(uint64_t m) {
    uint64_t o = 0;
    for (int s = 1; s <= 64; s++) if (m & (1ULL << (s - 1))) o |= 1ULL << (mips_sig_a2m[s] - 1);
    return o;
}

/* MIPS SA_SIGINFO is 8, ARM's 4; the other sa_flags bits used in practice are equal */
static uint32_t saflags_m2a(uint32_t f) { return (f & ~8u) | ((f & 8u) ? 4u : 0); }
static uint32_t saflags_a2m(uint32_t f) { return (f & ~4u) | ((f & 4u) ? 8u : 0); }

static uint32_t ioctl_m2a(uint32_t c) {
    for (int i = 0; i < NELEM(mips_ioctl_tab); i++) if (mips_ioctl_tab[i][0] == c) return mips_ioctl_tab[i][1];
    uint32_t dir = c >> 29;                 /* MIPS: 1 none, 2 read, 4 write; 13-bit size */
    if (!dir) return c;                     /* a plain number (fb, kd, vt ioctls): same on both */
    uint32_t size = (c >> 16) & 0x1fff, low = c & 0xffff;
    uint32_t adir = ((dir & 4) ? 1u : 0) | ((dir & 2) ? 2u : 0);   /* ARM: 1 write, 2 read */
    return adir << 30 | size << 16 | low;
}

static inline uint32_t rr(int r) { uint32_t v; uc_reg_read(g_uc, r, &v); return v; }
static inline void wr(int r, uint32_t v) { uc_reg_write(g_uc, r, &v); }
static uint32_t rd32(uint32_t a) { uint32_t v = 0; uc_mem_read(g_uc, a, &v, 4); return v; }
static void wr32(uint32_t a, uint32_t v) { uc_mem_write(g_uc, a, &v, 4); }

void mips_set_sysret(long r) {
    if ((unsigned long)r >= (unsigned long)-4095L) {
        long e = -r;
        wr(UC_MIPS_REG_V0, (uint32_t)(e < NELEM(mips_errno_tab) ? mips_errno_tab[e] : e));
        wr(UC_MIPS_REG_A3, 1);
    } else {
        wr(UC_MIPS_REG_V0, (uint32_t)r);
        wr(UC_MIPS_REG_A3, 0);
    }
}

/* ---- struct layouts ---------------------------------------------------------------------- */

int mips_fill_stat(uint32_t gbuf, const void *hsv, int is64) {
    if (g_arch != ME_ARCH_MIPS) return 0;
    const struct stat *hs = hsv;
    uint8_t b[144]; memset(b, 0, sizeof b);
#define P32(o, v) do { uint32_t _v = (uint32_t)(v); memcpy(b + (o), &_v, 4); } while (0)
#define P64(o, v) do { uint64_t _v = (uint64_t)(v); memcpy(b + (o), &_v, 8); } while (0)
    uint32_t ino = stat_ino32(hs);
    if (is64) {   /* o32 struct stat64: 104 bytes */
        P32(0, hs->st_dev); P64(16, ino); P32(24, hs->st_mode); P32(28, hs->st_nlink);
        P32(32, hs->st_uid); P32(36, hs->st_gid); P32(40, hs->st_rdev); P64(56, hs->st_size);
        P32(64, hs->st_atime); P32(72, hs->st_mtime); P32(80, hs->st_ctime);
        P32(88, 4096); P64(96, (hs->st_size + 511) / 512);
        uc_mem_write(g_uc, gbuf, b, 104);
    } else {      /* o32 struct stat: 144 bytes */
        P32(0, hs->st_dev); P32(16, ino); P32(20, hs->st_mode); P32(24, hs->st_nlink);
        P32(28, hs->st_uid); P32(32, hs->st_gid); P32(36, hs->st_rdev); P32(48, hs->st_size);
        P32(56, hs->st_atime); P32(64, hs->st_mtime); P32(72, hs->st_ctime);
        P32(80, 4096); P32(84, (hs->st_size + 511) / 512);
        uc_mem_write(g_uc, gbuf, b, 144);
    }
#undef P32
#undef P64
    return 1;
}

/* termios: MIPS has 23 control chars in another order and swaps TOSTOP/IEXTEN */
static const int8_t cc_a2m[19] = {0,1,2,3,16,5,4,7,8,9,10,17,12,13,14,15,6,-1,-1};
static uint32_t lflag_x(uint32_t f, uint32_t from_tostop, uint32_t from_iexten, uint32_t to_tostop, uint32_t to_iexten) {
    uint32_t o = f & ~(from_tostop | from_iexten);
    if (f & from_tostop) o |= to_tostop;
    if (f & from_iexten) o |= to_iexten;
    return o;
}
static void termios_a2m(uint32_t arm, uint32_t mips) {
    uint8_t a[36], m[40]; memset(m, 0, sizeof m);
    uc_mem_read(g_uc, arm, a, 36);
    memcpy(m, a, 17);
    uint32_t lf; memcpy(&lf, a + 12, 4); lf = lflag_x(lf, 0x100, 0x8000, 0x8000, 0x100); memcpy(m + 12, &lf, 4);
    for (int i = 0; i < 19; i++) if (cc_a2m[i] >= 0) m[17 + cc_a2m[i]] = a[17 + i];
    uc_mem_write(g_uc, mips, m, 40);
}
static void termios_m2a(uint32_t mips, uint32_t arm) {
    uint8_t a[36], m[40]; memset(a, 0, sizeof a);
    uc_mem_read(g_uc, mips, m, 40);
    memcpy(a, m, 17);
    uint32_t lf; memcpy(&lf, m + 12, 4); lf = lflag_x(lf, 0x8000, 0x100, 0x100, 0x8000); memcpy(a + 12, &lf, 4);
    for (int i = 0; i < 19; i++) if (cc_a2m[i] >= 0) a[17 + i] = m[17 + cc_a2m[i]];
    uc_mem_write(g_uc, arm, a, 36);
}

/* ---- signals, done here directly on the shared disposition table (ARM numbering) --------- */

static long mips_sigaction(int msig, uint32_t act, uint32_t oact) {
    int s = sig_m2a(msig);
    if (s <= 0 || s > 64) return -22;
    if (oact) {   /* o32 struct sigaction: flags, handler, sigset (4 words) */
        uint32_t o[6] = { saflags_a2m(g_sigact[s].flags), g_sigact[s].handler, 0, 0, 0, 0 };
        uint64_t m = mask_a2m(g_sigact[s].mask); memcpy(&o[2], &m, 8);
        uc_mem_write(g_uc, oact, o, sizeof o);
    }
    if (act) {
        uint32_t h[4]; uc_mem_read(g_uc, act, h, 16);
        uint64_t m; memcpy(&m, &h[2], 8);
        g_sigact[s].flags = saflags_m2a(h[0]); g_sigact[s].handler = h[1];
        g_sigact[s].restorer = 0; g_sigact[s].mask = mask_m2a(m);
    }
    return 0;
}
static long mips_sigprocmask(uint32_t how, uint32_t set, uint32_t oset, int words) {
    struct thread *t = g_self;
    if (oset) { uint64_t m = mask_a2m(t->sig_blocked);
                if (words == 1) wr32(oset, (uint32_t)m); else { uint32_t z[4] = {0}; memcpy(z, &m, 8); uc_mem_write(g_uc, oset, z, 16); } }
    if (set) {
        uint64_t m = 0;
        if (words == 1) m = rd32(set); else uc_mem_read(g_uc, set, &m, 8);
        m = mask_m2a(m);
        /* MIPS SIG_BLOCK 1, SIG_UNBLOCK 2, SIG_SETMASK 3 (ARM 0/1/2) */
        if (how == 1) t->sig_blocked |= m; else if (how == 2) t->sig_blocked &= ~m; else if (how == 3) t->sig_blocked = m;
        else return -22;
    }
    return 0;
}

/* The signal return stub: `li v0, 4119 (sigreturn); syscall`, in a user-mode page of its own
   (the ARM engine's kuser page sits at 0xffff0000, which on MIPS is kernel segment). */
#define MIPS_TRAMP_PAGE 0x70ff0000u   /* between MMAP_END and INTERP_BASE */
uint32_t mips_sig_tramp(void) { return MIPS_TRAMP_PAGE; }
void mips_map_tramp(void) {
    map_region(MIPS_TRAMP_PAGE, 0x1000, UC_PROT_READ | UC_PROT_EXEC);   /* shared with worker ucs */
    uint32_t code[4] = { 0x24021017 /* addiu v0,zero,4119 */, 0x0000000c /* syscall */, 0, 0 };
    uc_mem_write(g_uc, MIPS_TRAMP_PAGE, code, sizeof code);
}

void mips_enter_handler(uint32_t handler, int arm_sig) {
    wr(UC_MIPS_REG_A0, (uint32_t)sig_a2m(arm_sig));
    wr(UC_MIPS_REG_A1, 0); wr(UC_MIPS_REG_A2, 0);
    wr(UC_MIPS_REG_T9, handler);   /* PIC code finds its GOT from t9 */
    wr(UC_MIPS_REG_RA, MIPS_TRAMP_PAGE);
    /* A frame of its own below the interrupted code's stack, as the kernel's sigframe gives it.
       An o32 callee spills a0-a3 into the 16 bytes ABOVE its sp (its caller's arg area): run
       on the interrupted sp, the handler overwrote live stack slots of whatever it interrupted
       (a varargs wrapper's arguments, a leaf's spills) -- random heap/stack corruption, broken
       PNG inflates and jumps to 0 in uClibc's LinuxThreads titles. sigreturn restores sp. */
    wr(UC_MIPS_REG_SP, (rr(UC_MIPS_REG_SP) - 1024u) & ~15u);
    wr(UC_MIPS_REG_PC, handler);
}

/* Unicorn's instruction-count stop syncs only the PC: stopped between a branch and its delay
   slot, the pending branch (translation-time state) is lost and the resumed guest runs the
   delay slot as a plain instruction and falls through -- the branch silently not taken.
   Nondeterministic corruption: broken PNG inflates, jumps to 0, ELF headers run as code.
   Resume at the branch instead: re-running it is harmless (a link writes the same ra). */
static int mips_is_branch(uint32_t i) {
    uint32_t op = i >> 26, rs = (i >> 21) & 31, rt = (i >> 16) & 31, fn = i & 63;
    switch (op) {
    case 0: return fn == 8 || fn == 9;                               /* jr, jalr */
    case 1: return (rt & ~3u) == 0 || (rt & ~3u) == 16;              /* bltz..bgezl, bltzal..bgezall */
    case 2: case 3: case 4: case 5: case 6: case 7:                  /* j jal beq bne blez bgtz */
    case 20: case 21: case 22: case 23: return 1;                    /* beql bnel blezl bgtzl */
    case 17: case 18: return rs == 8;                                /* bc1x, bc2x */
    }
    return 0;
}
uint32_t mips_resume_pc(uc_engine *uc, uint32_t pc) {
    uint32_t prev = 0;
    if (pc >= 4 && uc_mem_read(uc, pc - 4, &prev, 4) == UC_ERR_OK && mips_is_branch(prev)) return pc - 4;
    return pc;
}

void mips_clone_regs(uc_engine *parent, uc_engine *child, uint32_t sp) {
    for (int i = 0; i < g_nsregs; i++) { uint32_t v; uc_reg_read(parent, g_sregs[i], &v); uc_reg_write(child, g_sregs[i], &v); }
    uint32_t z = 0;
    uc_reg_write(child, UC_MIPS_REG_V0, &z);   /* child: clone() == 0, no error */
    uc_reg_write(child, UC_MIPS_REG_A3, &z);
    if (sp) uc_reg_write(child, UC_MIPS_REG_SP, &sp);
}

/* ---- the syscall entry ------------------------------------------------------------------ */

static int g_mips_trace = -1;

/* scratch for translated structs: below the guest stack pointer, free during a syscall */
static uint32_t scratch(void) { return (rr(UC_MIPS_REG_SP) - 1024u) & ~15u; }

static long mips_translate(uint32_t mnr, uint32_t a[6]) {
    if (mnr == 0) {   /* syscall(nr, ...): the indirect form */
        uint32_t n = a[0]; memmove(a, a + 1, 5 * sizeof a[0]); a[5] = 0;
        if (n < 4000) return -89;
        mnr = n - 4000;
    }
    int anr = mnr < (uint32_t)NELEM(mips_nr_tab) ? mips_nr_tab[mnr] : -1;
    switch (anr) {
    case -1: if (g_mips_trace) fprintf(stderr, "mips: unknown syscall %u\n", 4000 + mnr); return -89 /*ENOSYS, ARM*/ ;
    case -2: {   /* mmap(addr, len, prot, flags, fd, byte offset) -> mmap2 */
        if (a[5] & 0xfff) return -22;
        a[3] = bits_m2a(a[3], mips_map_bits, NELEM(mips_map_bits));
        return sys_dispatch(192, a[0], a[1], a[2], a[3], a[4], a[5] >> 12);
    }
    case -3: return sys_dispatch(114, a[0], a[1], a[2], 0, 0, 0);   /* waitpid -> wait4 */
    case -4: return 0;                                                /* cacheflush/cachectl */
    case -5:                                                          /* sysmips */
        if (a[0] == 2001) {   /* MIPS_ATOMIC_SET(addr, new): old value; under the big lock */
            uint32_t old = rd32(a[1]); wr32(a[1], a[2]); return (long)old; }
        return 0;
    case -6: return 0;                                                /* set_thread_area */
    case -7: {                                                        /* pipe(): fds in v0, v1 */
        uint32_t s = scratch();
        long r = sys_dispatch(42, s, 0, 0, 0, 0, 0);
        if (r < 0) return r;
        wr(UC_MIPS_REG_V1, rd32(s + 4));
        return (long)rd32(s);
    }
    }
    switch (anr) {
    case 5:   a[1] = bits_m2a(a[1], mips_o_bits, NELEM(mips_o_bits)); break;    /* open */
    case 322: a[2] = bits_m2a(a[2], mips_o_bits, NELEM(mips_o_bits)); break;    /* openat */
    case 192: a[3] = bits_m2a(a[3], mips_map_bits, NELEM(mips_map_bits)); break; /* mmap2 */
    case 55: case 221: {   /* fcntl / fcntl64 */
        uint32_t cmd = a[1];
        if (cmd == 14) cmd = 5; else if (cmd == 6) cmd = 6; else if (cmd == 7) cmd = 7;  /* F_GETLK.. */
        else if (cmd == 24) cmd = 8; else if (cmd == 23) cmd = 9;                          /* F_SETOWN, F_GETOWN */
        a[1] = cmd;
        if (cmd == 4) a[2] = bits_m2a(a[2], mips_o_bits, NELEM(mips_o_bits));            /* F_SETFL */
        long r = sys_dispatch(anr, a[0], a[1], a[2], a[3], a[4], a[5]);
        if (cmd == 3 && r >= 0) r = (long)bits_a2m((uint32_t)r, mips_o_bits, NELEM(mips_o_bits));
        return r;
    }
    case 54: {   /* ioctl */
        uint32_t m = a[1]; a[1] = ioctl_m2a(m);
        if (m == 0x540d) {                                  /* TCGETS: ARM struct -> MIPS struct */
            uint32_t s = scratch();
            long r = sys_dispatch(54, a[0], a[1], s, 0, 0, 0);
            if (r >= 0 && a[2]) termios_a2m(s, a[2]);
            return r;
        }
        if (m == 0x540e || m == 0x540f || m == 0x5410) {   /* TCSETS* */
            uint32_t s = scratch();
            if (a[2]) termios_m2a(a[2], s);
            return sys_dispatch(54, a[0], a[1], a[2] ? s : 0, 0, 0, 0);
        }
        break;
    }
    case 67:  return mips_sigaction((int)a[0], a[1], a[2]);                 /* sigaction */
    case 174: return mips_sigaction((int)a[0], a[1], a[2]);                 /* rt_sigaction */
    case 126: return mips_sigprocmask(a[0], a[1], a[2], 1);                 /* sigprocmask */
    case 175: return mips_sigprocmask(a[0], a[1], a[2], 4);                 /* rt_sigprocmask */
    case 37: case 238: a[1] = (uint32_t)sig_m2a((int)a[1]); break;           /* kill, tkill */
    case 268: a[2] = (uint32_t)sig_m2a((int)a[2]); break;                   /* tgkill */
    case 72: a[0] = (uint32_t)mask_m2a(a[0]); break;                        /* sigsuspend(mask) */
    case 179: {                                                             /* rt_sigsuspend */
        uint64_t m = 0; uc_mem_read(g_uc, a[0], &m, 8); m = mask_m2a(m);
        uint32_t s = scratch(); uc_mem_write(g_uc, s, &m, 8); a[0] = s; a[1] = 8;
        break;
    }
    case 120: {   /* clone(flags, newsp, ptid, tls, ctid): the low byte is the exit signal */
        uint32_t f = a[0]; a[0] = (f & ~0xffu) | (uint32_t)sig_m2a((int)(f & 0xff));
        break;
    }
    }
    return sys_dispatch((uint32_t)anr, a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* ME_MIPS_PCRING=1: a ring of the last executed block starts, printed with each non-syscall
   exception (diagnostics for the CPU bring-up) */
static __thread uint32_t g_ring[32]; static __thread unsigned g_ringi;
static void mips_block_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)size; (void)ud; g_ring[g_ringi++ & 31] = (uint32_t)addr;
}
void mips_ring_dump(void) {
    fprintf(stderr, "  last blocks:");
    for (unsigned i = 0; i < 32; i++) fprintf(stderr, " %08x", g_ring[(g_ringi + i) & 31]);
    fprintf(stderr, "\n");
}
/* ME_MIPS_BREAK=<hex addr>[,<hex addr>...]: print the GPRs and 16 words at s0 and sp each time
   one of those addresses runs (diagnostics) */
static void mips_break_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size; (void)ud;
    fprintf(stderr, "MBRK %08x:", (uint32_t)addr);
    for (int i = 0; i < 32; i++) { uint32_t v; uc_reg_read(uc, UC_MIPS_REG_0 + i, &v); fprintf(stderr, " %08x", v); }
    uint32_t r[2]; uc_reg_read(uc, UC_MIPS_REG_16, &r[0]); uc_reg_read(uc, UC_MIPS_REG_29, &r[1]);
    for (int k = 0; k < 2; k++) {
        fprintf(stderr, "\n  @%s:", k ? "sp" : "s0");
        for (int i = 0; i < 64; i++) { uint32_t w = 0; uc_mem_read(uc, r[k] + i * 4, &w, 4); fprintf(stderr, " %08x", w); }
    }
    fprintf(stderr, "\n");
}
void mips_hooks(uc_engine *u) {
    const char *bk = getenv("ME_MIPS_BREAK");
    while (bk && *bk) {
        char *e; uint32_t a = (uint32_t)strtoul(bk, &e, 16);
        if (e == bk) break;
        uc_hook h; uc_hook_add(u, &h, UC_HOOK_CODE, (void *)mips_break_cb, NULL, a, a);
        bk = *e == ',' ? e + 1 : e;
    }
    static int on = -1;
    if (on < 0) on = getenv("ME_MIPS_PCRING") ? atoi(getenv("ME_MIPS_PCRING")) : 0;
    /* 1: block starts, 2: every instruction */
    if (on) { uc_hook h; uc_hook_add(u, &h, on == 2 ? UC_HOOK_CODE : UC_HOOK_BLOCK, (void *)mips_block_cb, NULL, 1, 0); }
}

void mips_intr(uc_engine *uc, uint32_t intno) {
    if (g_mips_trace < 0) g_mips_trace = getenv("ME_MIPS_TRACE") ? 1 : 0;
    if (!mips_sig_a2m[1]) for (int s = 0; s <= 64; s++) mips_sig_a2m[mips_sig_m2a[s]] = (uint8_t)s;
    uint32_t pc = rr(UC_MIPS_REG_PC);
    if (intno != 17 /* EXCP_SYSCALL */) {
        uint32_t insn = 0; uc_mem_read(uc, pc, &insn, 4);
        fprintf(stderr, "magiceyes: MIPS exception %u at pc=%08x insn=%08x ra=%08x sp=%08x\n", intno, pc, insn,
                rr(UC_MIPS_REG_RA), rr(UC_MIPS_REG_SP));
        if (getenv("ME_MIPS_PCRING")) {
            fprintf(stderr, "  last blocks:");
            for (unsigned i = 0; i < 32; i++) fprintf(stderr, " %08x", g_ring[(g_ringi + i) & 31]);
            fprintf(stderr, "\n  gprs:");
            for (int i = 0; i < 32; i++) fprintf(stderr, " %08x", rr(UC_MIPS_REG_0 + i));
            fprintf(stderr, "\n");
        }
        /* Linux would deliver SIGSEGV/SIGILL/SIGBUS here; no title handles those, so end the
           guest. Resuming re-ran the faulting instruction forever (a 3.5 GB log). */
        g_exit = 1;
        uc_emu_stop(uc);
        return;
    }
    uint32_t mnr = rr(UC_MIPS_REG_V0) - 4000u;
    uint32_t a[6] = { rr(UC_MIPS_REG_A0), rr(UC_MIPS_REG_A1), rr(UC_MIPS_REG_A2), rr(UC_MIPS_REG_A3), 0, 0 };
    uint32_t sp = rr(UC_MIPS_REG_SP);
    a[4] = rd32(sp + 16); a[5] = rd32(sp + 20);
    if (g_self) { g_self->last_pc = pc; g_self->sc_nr = 4000 + mnr; g_self->sc_pc = pc; g_self->sc_active = 0; }
    dbg_leave_tcg();
    BIGLOCK_LOCK();
    g_setpc = 0;
    if (g_self) { memcpy(g_self->sc_arg, a, sizeof a); g_self->sc_active = 1; }
    long r = mips_translate(mnr, a);
    if (g_self) g_self->sc_active = 0;
    if (!g_setpc && !g_exit) mips_set_sysret(r);
    if (g_mips_trace)
        fprintf(stderr, "MSC t%d pc=%08x nr=%u(%08x,%08x,%08x,%08x)=%08lx\n", g_self ? g_self->tid : -1,
                pc, 4000 + mnr, a[0], a[1], a[2], a[3], (unsigned long)(uint32_t)r);
    BIGLOCK_UNLOCK();
    dbg_enter_tcg();
    if (g_exit) uc_emu_stop(uc);
    else if (g_dbg_armed && dbg_stop_pending()) { dbg_mark_pause_stop(); uc_emu_stop(uc); }
}
