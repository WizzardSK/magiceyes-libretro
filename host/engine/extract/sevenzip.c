/* .7z unpacking for the Miyoo Mini's Onion ports (OnionUI/Ports-Collection ships .7z). */
#include "sevenzip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "lzma/7z.h"
#include "lzma/7zAlloc.h"
#include "lzma/7zCrc.h"

#include "paths.h"

typedef struct { ISeekInStream vt; FILE *f; } FileSeek;

static SRes fs_read(ISeekInStreamPtr pp, void *buf, size_t *size) {
    FileSeek *p = Z7_CONTAINER_FROM_VTBL(pp, FileSeek, vt);
    if (!*size) return SZ_OK;
    *size = fread(buf, 1, *size, p->f);
    return ferror(p->f) ? SZ_ERROR_READ : SZ_OK;
}
static SRes fs_seek(ISeekInStreamPtr pp, Int64 *pos, ESzSeek origin) {
    FileSeek *p = Z7_CONTAINER_FROM_VTBL(pp, FileSeek, vt);
    int w = origin == SZ_SEEK_SET ? SEEK_SET : origin == SZ_SEEK_CUR ? SEEK_CUR : SEEK_END;
#ifdef _WIN32
    if (_fseeki64(p->f, *pos, w)) return SZ_ERROR_READ;
    *pos = _ftelli64(p->f);
#else
    if (fseeko(p->f, (off_t)*pos, w)) return SZ_ERROR_READ;
    *pos = (Int64)ftello(p->f);
#endif
    return SZ_OK;
}

static void *sz_alloc(ISzAllocPtr p, size_t size) { (void)p; return size ? malloc(size) : NULL; }
static void sz_free(ISzAllocPtr p, void *a) { (void)p; free(a); }
static const ISzAlloc g_alloc = { sz_alloc, sz_free };

/* UTF-16 name -> UTF-8 (surrogate pairs too) */
static void utf16_to_utf8(const UInt16 *s, char *out, size_t cap) {
    size_t n = 0;
    for (; *s && n + 5 < cap; s++) {
        UInt32 c = *s;
        if (c >= 0xd800 && c < 0xdc00 && s[1] >= 0xdc00 && s[1] < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (s[1] - 0xdc00); s++; }
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) { out[n++] = (char)(0xc0 | c >> 6); out[n++] = (char)(0x80 | (c & 0x3f)); }
        else if (c < 0x10000) { out[n++] = (char)(0xe0 | c >> 12); out[n++] = (char)(0x80 | ((c >> 6) & 0x3f)); out[n++] = (char)(0x80 | (c & 0x3f)); }
        else { out[n++] = (char)(0xf0 | c >> 18); out[n++] = (char)(0x80 | ((c >> 12) & 0x3f)); out[n++] = (char)(0x80 | ((c >> 6) & 0x3f)); out[n++] = (char)(0x80 | (c & 0x3f)); }
    }
    out[n] = 0;
}

int me_7z_extract_all(const char *archive, const char *dest) {
    FileSeek in; in.vt.Read = fs_read; in.vt.Seek = fs_seek;
    if (!(in.f = fopen(archive, "rb"))) return -1;
    CLookToRead2 look;
    LookToRead2_CreateVTable(&look, False);
    const size_t kbuf = 1 << 18;
    look.buf = (Byte *)malloc(kbuf);
    if (!look.buf) { fclose(in.f); return -1; }
    look.bufSize = kbuf;
    look.realStream = &in.vt;
    LookToRead2_INIT(&look)
    static int crc_done;
    if (!crc_done) { CrcGenerateTable(); crc_done = 1; }
    CSzArEx db;
    SzArEx_Init(&db);
    int written = -1;
    if (SzArEx_Open(&db, &look.vt, &g_alloc, &g_alloc) == SZ_OK) {
        written = 0;
        UInt32 block = 0xffffffff; Byte *obuf = NULL; size_t obufsz = 0;
        UInt16 *name16 = NULL; size_t name16cap = 0;
        for (UInt32 i = 0; i < db.NumFiles; i++) {
            size_t len = SzArEx_GetFileNameUtf16(&db, i, NULL);
            if (len > name16cap) { free(name16); name16cap = len; name16 = (UInt16 *)malloc(len * sizeof *name16); if (!name16) break; }
            SzArEx_GetFileNameUtf16(&db, i, name16);
            char rel[4096]; utf16_to_utf8(name16, rel, sizeof rel);
            for (char *c = rel; *c; c++) if (*c == '\\') *c = '/';
            if (!rel[0] || strstr(rel, "..") || rel[0] == '/') continue;
            char out[4096]; snprintf(out, sizeof out, "%s/%s", dest, rel);
            if (SzArEx_IsDir(&db, i)) { me_mkdirs(out); continue; }
            size_t off = 0, got = 0;
            if (SzArEx_Extract(&db, &look.vt, i, &block, &obuf, &obufsz, &off, &got, &g_alloc, &g_alloc) != SZ_OK) { written = -1; break; }
            char dir[4096]; snprintf(dir, sizeof dir, "%s", out);
            char *sl = strrchr(dir, '/'); if (sl) { *sl = 0; me_mkdirs(dir); }
            FILE *o = fopen(out, "wb");
            if (!o) continue;
            if (got && fwrite(obuf + off, 1, got, o) != got) { fclose(o); continue; }
            fclose(o);
#ifndef _WIN32
            chmod(out, 0755);
#endif
            written++;
        }
        free(name16);
        ISzAlloc_Free(&g_alloc, obuf);
    }
    SzArEx_Free(&db, &g_alloc);
    free(look.buf);
    fclose(in.f);
    return written;
}
