/* Read-only cramfs reader: GP2X games keep their data in a cramfs image that the launcher script
 * loop-mounts (Cave Story's data.cramfs). Emits entries through the tar callback (untar.h). */
#ifndef ME_CRAMFS_H
#define ME_CRAMFS_H
#include <stddef.h>
#include "untar.h"
int cramfs_detect(const unsigned char *buf, size_t len);
/* 0 on success, <0 on a malformed image, or the callback's nonzero return. */
int cramfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
