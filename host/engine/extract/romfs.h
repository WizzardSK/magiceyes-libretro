/* Read-only Linux romfs reader (the Dingux root filesystem ships as one: "-rom1fs-"). Emits
 * entries through the tar callback (untar.h tar_cb) like the other firmware readers. */
#ifndef ME_ROMFS_H
#define ME_ROMFS_H
#include <stddef.h>
#include "untar.h"
int romfs_detect(const unsigned char *buf, size_t len);
/* 0 on success, <0 on a malformed image, or the callback's nonzero return. */
int romfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
