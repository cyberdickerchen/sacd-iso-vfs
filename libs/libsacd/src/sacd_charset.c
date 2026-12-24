/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief Character set conversion utilities for SACD text metadata.
 * SACD discs store text in various character encodings depending on region.
 * This module converts these encodings to UTF-8 for consistent handling.
 *
 * DSD-Nexus is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * DSD-Nexus is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with DSD-Nexus; if not, see <https://www.gnu.org/licenses/>.
 */

#include "sacd_charset.h"

#include <stdint.h>
#include <string.h>
#include <libsacd/sacd.h>
#include <libsautil/mem.h>

/* Maximum number of supported codepage indices (0-7) */
#define CODEPAGE_INDEX_MASK 0x07
#define CODEPAGE_COUNT      8

/* ============================================================================
 * Codepage Definitions
 *
 * SACD character set codes (from SACD specification):
 *   0 = ISO 646 (US-ASCII equivalent)
 *   1 = ISO 646 (US-ASCII)
 *   2 = ISO 8859-1 (Latin-1, Western European)
 *   3 = Shift-JIS (Japanese)
 *   4 = KSC 5601 (Korean)
 *   5 = GB 2312 (Simplified Chinese)
 *   6 = Big5 (Traditional Chinese)
 *   7 = ISO 8859-1 (fallback)
 * ============================================================================ */

#include <stdlib.h>
#include <stdio.h>
#include <iconv.h>
#include <errno.h>
#include <stdatomic.h>
#include <libsautil/log.h>

/**
 * iconv charset names corresponding to SACD character set codes.
 *
 * sacd-iso-vfs: the sets really used, which contain the standard ones: glibc doesn't have KSC_5601 and
 * GB_2312-80 as encodings, and SJIS lacks the NEC and IBM characters. The second name is for systems
 * without the first.
 */
static const char *iconv_charsets[CODEPAGE_COUNT][2] = {
    { "US-ASCII" },             /* 0: ISO 646 */
    { "US-ASCII" },             /* 1: ISO 646 */
    { "ISO-8859-1" },           /* 2: Latin-1 */
    { "CP932", "SJIS" },        /* 3: Shift-JIS (Japanese) */
    { "CP949", "KSC_5601" },    /* 4: Korean */
    { "GBK", "GB_2312-80" },    /* 5: Simplified Chinese */
    { "BIG5" },                 /* 6: Traditional Chinese */
    { "ISO-8859-1" },           /* 7: Latin-1 (fallback) */
};

/**
 * @brief Convert string between character sets using iconv.
 *
 * @param[in] input   Input string
 * @param[in] insize  Input string length in bytes
 * @param[in] from    Source charset names, the second may be NULL
 * @param[in] to      Destination charset name
 * @return            Newly allocated converted string, or NULL on error
 */
static char *_charset_convert(const char *input, size_t insize,
                              const char *const from[2], const char *to)
{
    iconv_t cd;
    char *out = NULL;
    char *outptr;
    size_t outsize, outleft;
    size_t result;
    const char *inptr;
    size_t inleft;

    if (!input || !from || !to) {
        return NULL;
    }

    cd = iconv_open(to, from[0]);
    if (cd == (iconv_t)-1 && errno == EINVAL && from[1]) {
        cd = iconv_open(to, from[1]);
    }
    if (cd == (iconv_t)-1) {
        if (errno != EINVAL) {
            return NULL;                /* out of memory or file descriptors */
        }
        static atomic_flag told = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&told))
            sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: this system can't convert text from %s, so some titles and file "
                   "names are incomplete (on Fedora: install glibc-gconv-extra)\n", from[0]);
        /* Conversion not supported here: keep the ASCII part, with a mark for every other byte */
        out = (char *)sa_malloc(insize * strlen(SACD_TEXT_LOST) + 1);
        if (out) {
            outptr = out;
            for (size_t i = 0; i < insize; i++) {
                if ((unsigned char)input[i] < 0x80) {
                    *outptr++ = input[i];
                } else {
                    memcpy(outptr, SACD_TEXT_LOST, strlen(SACD_TEXT_LOST));
                    outptr += strlen(SACD_TEXT_LOST);
                }
            }
            *outptr = '\0';
        }
        return out;
    }

    /*
     * Allocate output buffer.
     * Round up to multiple of 4 due to GLIBC quirks, plus 4 for null terminator.
     */
    outsize = ((insize + 3) & ~3) + 4;
    out = (char *)sa_malloc(outsize);
    if (!out) {
        iconv_close(cd);
        return NULL;
    }

    inptr = input;
    inleft = insize;
    outptr = out;
    outleft = outsize - 4;  /* Reserve space for null terminator */

    /* Convert with automatic buffer expansion */
    while (inleft > 0) {
        result = iconv(cd, (char **)&inptr, &inleft, &outptr, &outleft);

        if (result == (size_t)-1) {
            switch (errno) {
            case E2BIG:
                /* Output buffer full - expand and continue */
                {
                    size_t used = (size_t)(outptr - out);
                    size_t newsize = ((outsize - 4) * 2) + 4;
                    char *newbuf = (char *)sa_realloc(out, newsize);
                    if (!newbuf) {
                        sa_free(out);
                        iconv_close(cd);
                        return NULL;
                    }
                    out = newbuf;
                    outptr = out + used;
                    outleft = newsize - 4 - used;
                    outsize = newsize;
                }
                break;

            case EILSEQ:
                /* Invalid input sequence - skip and continue */
                if (inleft > 0) {
                    inptr++;
                    inleft--;
                }
                break;

            case EINVAL:
                /* Incomplete input sequence - stop processing */
                inleft = 0;
                break;

            default:
                /* Other error - stop processing */
                inleft = 0;
                break;
            }
        }
    }

    /* Null-terminate (up to 4 bytes for UTF-32 safety) */
    memset(outptr, 0, 4);

    iconv_close(cd);
    return out;
}

char *sacd_special_string_to_utf8(const char *str, size_t size, uint8_t codepage_index)
{
    if (!str) {
        return NULL;
    }
    return _charset_convert(str, strnlen(str, size), iconv_charsets[codepage_index & CODEPAGE_INDEX_MASK],
                            "UTF-8");
}
