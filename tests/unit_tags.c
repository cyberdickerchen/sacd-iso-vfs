/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * For run_tests.py: sacd_tags_apply() at the size limit of a tag, which the texts of a disc (at most 1000
 * bytes each) and of a tags.txt (511) don't reach together.
 */
#include "sacd_tags.h"

#include <stdio.h>
#include <string.h>

void sa_log(void *ctx, int level, const char *fmt, ...);
void sa_log(void *ctx, int level, const char *fmt, ...) { (void)ctx; (void)level; (void)fmt; }

static unsigned char buf[SACD_ID3_TAG_CAP + 64], was[SACD_ID3_TAG_CAP + 64];

static void put_size(unsigned char *p, size_t n)
{
    p[0] = n >> 21 & 127; p[1] = n >> 14 & 127; p[2] = n >> 7 & 127; p[3] = n & 127;
}

int main(void)
{
    static const char text[] = "conductor = 0123456789\n";                 /* a new frame of 10 + 1 + 10 bytes */
    sacd_vfs_tagging_t t = { 0, 0, NULL, sacd_tags_parse(text, sizeof(text) - 1, "test") };
    int bad = 0;
    for (size_t len = SACD_ID3_TAG_CAP - 40; len <= SACD_ID3_TAG_CAP; len++) {
        memset(buf, 0xa5, sizeof(buf));                                     /* one frame that stays, and a mark behind the end */
        memcpy(buf, "ID3\x04\0\0", 6);
        put_size(buf + 6, len - 10);
        memcpy(buf + 10, "TPUB", 4);
        put_size(buf + 14, len - 20);
        buf[18] = buf[19] = 0;
        memcpy(was, buf, sizeof(buf));
        size_t n = sacd_tags_apply(&t, 1, buf, len), fits = len + 21 <= SACD_ID3_TAG_CAP;
        bad += n != (fits ? len + 21 : len) || memcmp(buf + SACD_ID3_TAG_CAP, was + SACD_ID3_TAG_CAP, 64);
        bad += fits ? memcmp(buf + len, "TPE3", 4) != 0 : memcmp(buf, was, sizeof(buf)) != 0;
    }
    sacd_tags_free(t.tags);
    printf("%d wrong\n", bad);
    return bad != 0;
}
