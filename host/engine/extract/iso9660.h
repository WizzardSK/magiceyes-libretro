/* Read-only ISO9660 + Rock Ridge reader (some OpenPandora .pnd files are ISO images). Emits
 * entries through the tar callback (untar.h tar_cb) like the other readers. */
#ifndef ME_ISO9660_H
#define ME_ISO9660_H
#include <stddef.h>
#include "untar.h"
int iso9660_detect(const unsigned char *buf, size_t len);
/* 0 on success, <0 on a malformed image, or the callback's nonzero return. */
int iso9660_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
