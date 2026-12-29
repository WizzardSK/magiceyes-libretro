#ifndef PORTUX_DIDJ_H
#define PORTUX_DIDJ_H
#include <stddef.h>
int didj_is_cart(const char *path);
int didj_cart_unpack(const char *img, const char *cache_root, char *out, size_t cap);
int didj_lfp_unpack(const char *lfp, const char *cache_root, char *out, size_t cap);
int didj_is_ubi(const char *path);
int didj_ubi_unpack(const char *img, const char *cache_root, char *out, size_t cap);
int lex_is_package(const char *path);
int lex_is_pads(const char *path);
int lex_unpack(const char *tar, const char *cache_root, char *out, size_t cap, char *launch, size_t lcap);
void lex_add_apps(const char *fw_programfiles, const char *apps);
int lex_cart_kind(const char *img, int *pads);
void lex_critical_folders(const char *fwroot);
int lex_cart_unpack(const char *img, const char *cache_root, char *out, size_t cap, char *launch, size_t lcap,
                    char *lib, size_t libcap);
#endif
