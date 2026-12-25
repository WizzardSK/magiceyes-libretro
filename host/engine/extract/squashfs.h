/* Read-only squashfs 4.0 reader for OpenPandora .pnd packages (a squashfs image with the PXML
 * metadata and icon appended). Emits entries via the tar callback (untar.h tar_cb) like the
 * tar/yaffs/ubifs readers. Compression: gzip (miniz) and LZO (minilzo); xz/lzma/lz4/zstd images
 * are refused. See squashfs.c. */
#ifndef ME_SQUASHFS_H
#define ME_SQUASHFS_H
#include <stddef.h>
#include "untar.h"
/* 1 if buf starts with a squashfs 4.0 superblock. */
int squashfs_detect(const unsigned char *buf, size_t len);
/* Walk the image. Returns 0 on success, <0 on a bad or unsupported image, or the callback's
   nonzero return. */
int squashfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud);
#endif
