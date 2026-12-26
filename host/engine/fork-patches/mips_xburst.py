#!/usr/bin/env python3
"""Ingenic XBurst indexed loads (MXU LXB/LXH/LXW/LXBU/LXHU) on the plain MIPS32 CPU.

OpenDingux's RS-90 toolchain (jz4725b, XBurst1) emits them everywhere: SPECIAL2 funct 0x28,
rd = load(rs + (rt << strd2)), with strd2 in bits 10:9 and the size in bits 8:6
(0 LXB, 1 LXH, 3 LXW, 4 LXBU, 5 LXHU). musl's own ld.so uses one in its first instructions,
so without them no program of that firmware ran (Reserved Instruction at the loader's start).
Unicorn's decode_opc_mxu needs ASE_MXU, which its CPU models lack, and has no LX* anyway;
the legacy SPECIAL2 decoder gets them instead (funct 0x28 is unused there).

Usage: python3 mips_xburst.py /path/to/me-unicorn-fork   (idempotent)
"""
import sys

TAG = "magiceyes: Ingenic XBurst"

def main(fork):
    p = fork + "/qemu/target/mips/translate.c"
    s = open(p).read()
    if TAG in s:
        print("mips_xburst: already applied"); return
    a = """        gen_cl(ctx, op1, rd, rs);
        break;
    case OPC_SDBBP:"""
    b = """        gen_cl(ctx, op1, rd, rs);
        break;
    case OPC_SPECIAL2 | 0x28: { /* magiceyes: Ingenic XBurst LXB/LXH/LXW/LXBU/LXHU rd, rs, rt, strd2 */
        TCGContext *tcg_ctx = ctx->uc->tcg_ctx;
        uint32_t optn = (ctx->opcode >> 6) & 7, strd2 = (ctx->opcode >> 9) & 3;
        MemOp mop = optn == 0 ? MO_SB : optn == 1 ? MO_TESW : optn == 3 ? MO_TESL :
                    optn == 4 ? MO_UB : MO_TEUW;
        if (optn == 2 || optn > 5) {
            generate_exception_end(ctx, EXCP_RI);
            break;
        }
        TCGv t0 = tcg_temp_new(tcg_ctx), t1 = tcg_temp_new(tcg_ctx);
        gen_load_gpr(tcg_ctx, t0, rs);
        gen_load_gpr(tcg_ctx, t1, rt);
        tcg_gen_shli_tl(tcg_ctx, t1, t1, strd2);
        tcg_gen_add_tl(tcg_ctx, t0, t0, t1);
        tcg_gen_qemu_ld_tl(tcg_ctx, t0, t0, ctx->mem_idx, mop);
        gen_store_gpr(tcg_ctx, t0, rd);
        tcg_temp_free(tcg_ctx, t0);
        tcg_temp_free(tcg_ctx, t1);
        break;
    }
    case OPC_SDBBP:"""
    if s.count(a) != 1:
        sys.exit("mips_xburst: anchor not found (or not unique) in %s" % p)
    open(p, "w").write(s.replace(a, b, 1))
    print("mips_xburst: patched %s" % p)

if __name__ == "__main__":
    main(sys.argv[1])
