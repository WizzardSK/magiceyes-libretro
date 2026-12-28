#ifndef PORTUX_DIDJ_H
#define PORTUX_DIDJ_H
#include <stddef.h>
int didj_is_cart(const char *path);
int didj_cart_unpack(const char *img, const char *cache_root, char *out, size_t cap);
#endif
