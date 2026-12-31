#ifndef ME_SEVENZIP_H
#define ME_SEVENZIP_H
/* Unpacks a whole .7z archive into dest (folders made as needed, names with ".." skipped).
   Returns the number of files written, or -1 if the archive could not be read. Uses the LZMA SDK's
   7z decoder (host/engine/extract/lzma, public domain): LZMA, LZMA2, PPMd, BCJ/BCJ2, ARM, Delta. */
int me_7z_extract_all(const char *archive, const char *dest);
#endif
