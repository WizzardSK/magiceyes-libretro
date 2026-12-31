/* Read-only squashfs 2.x reader (the Sharp Zaurus Cacko ROM's /usr image, boot/usr.bin). Emits
 * entries through the tar callback (untar.h tar_cb) like the other firmware readers. */
#ifndef ME_SQUASHFS2_H
#define ME_SQUASHFS2_H
#include <stddef.h>
#include "untar.h"
/* 1 if buf starts with a little-endian squashfs 2.x superblock */
int squashfs2_detect(const unsigned char *buf, size_t len);
/* 0 on success, <0 on a bad image, or the callback's nonzero return */
int squashfs2_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
