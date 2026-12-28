/* Read-only little-endian JFFS2 reader (the LeapFrog Didj's root filesystem, erootfs.jffs2, ships
 * as one). Emits entries through the tar callback (untar.h tar_cb) like the other firmware readers. */
#ifndef ME_JFFS2_H
#define ME_JFFS2_H
#include <stddef.h>
#include "untar.h"
int jffs2_detect(const unsigned char *buf, size_t len);
/* 0 on success, <0 on a malformed image, or the callback's nonzero return. */
int jffs2_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
