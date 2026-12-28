/* OpenGL ES 1.1 over OpenGL ES 2.0 (es1emu.c), for glpass.c on hosts without ES 1 */
#ifndef ME_ES1EMU_H
#define ME_ES1EMU_H
#include <stdint.h>
struct es1;
struct es1 *es1_new(void *(*fn)(const char *));
void es1_free(struct es1 *e);
/* 1 if the call was ES 1 state the emulation keeps (its result in *ret), 0 to pass it to the host */
int es1_call(struct es1 *e, int op, const uint32_t *args, uint32_t *ret);
/* gl{Vertex,Color,Normal,TexCoord}Pointer (which 0..3): ptr a host pointer, or the offset into buf */
void es1_pointer(struct es1 *e, int which, int size, unsigned type, int stride, const void *ptr, unsigned buf);
void es1_draw_elements(struct es1 *e, unsigned mode, int count, unsigned type, const void *indices, unsigned elem_buf);
const char *es1_string(struct es1 *e, unsigned name);   /* NULL: ask the host */
void *glp_G(uint32_t gaddr);   /* glpass.c: a guest pointer as the host reads it */
#endif
