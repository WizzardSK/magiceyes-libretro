/* ext2/3/4 reader (read-only): walks a filesystem image that is reached through a read callback,
   so the image need not be in memory or even exist as a file (the Nokia N9's firmware holds its
   rootfs as LZO blocks, decoded on demand). Extents and the old block maps; no journal replay. */
#ifndef ME_EXT4_H
#define ME_EXT4_H
#include <stddef.h>
#include <stdint.h>

/* read len bytes at off of the image into buf; 0 on success */
typedef int (*ext4_read_fn)(void *ud, uint64_t off, void *buf, size_t len);

struct ext4;
enum { EXT4_FILE = 0, EXT4_DIR = 1, EXT4_SYMLINK = 2 };
/* want(path, is_dir): 1 to take the file, or for a directory to descend into it */
typedef int (*ext4_want_fn)(void *ud, const char *path, int is_dir);
/* emit: a wanted entry; for a file its data comes from ext4_file_read(fs, ino, ...) */
typedef int (*ext4_emit_fn)(void *ud, struct ext4 *fs, const char *path, int type, uint32_t ino,
                            uint64_t size, unsigned mode, const char *link);

struct ext4 *ext4_open(ext4_read_fn rd, void *rud);
void ext4_close(struct ext4 *fs);
/* walk the tree from the root; returns 0, or the first non-zero emit result / -1 on a bad image */
int ext4_walk(struct ext4 *fs, ext4_want_fn want, ext4_emit_fn emit, void *ud);
/* read len bytes at off of a regular file; returns bytes read or -1 */
long ext4_file_read(struct ext4 *fs, uint32_t ino, uint64_t off, void *buf, size_t len);

#endif
