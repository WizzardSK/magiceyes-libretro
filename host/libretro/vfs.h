/* Content behind the frontend's VFS (Android SAF: saf://, content://) */
#ifndef ME_LR_VFS_H
#define ME_LR_VFS_H
#include <stddef.h>
#include "libretro.h"
void me_vfs_init(retro_environment_t cb);
/* a path with a URI scheme, which only the frontend can open */
int me_vfs_is_uri(const char *path);
/* copy the content (and, for a binary, the game folder it lives in) into cachedir; out = the copy */
int me_vfs_import(const char *uri, const char *cachedir, char *out, size_t cap);
#endif
