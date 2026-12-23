/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * tags.txt: overrides for the tags from the disc; see sacd_tags.h.
 */
#define _GNU_SOURCE
#include "sacd_tags.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <libsautil/log.h>

#define TAGS_MAX_ENTRIES 4096
#define TAGS_MAX_LINE 1023          /* bytes, without the line end */
#define TAGS_MAX_VALUE 512          /* with the terminator */
#define TAGS_MAX_MESSAGES 10        /* about ignored lines */

typedef struct { int disc, track, key; char *val; } entry_t;

struct sacd_tags {
    char *path;
    entry_t *ent;
    int n;
    atomic_bool told;               /* "too long" was logged */
};

static const struct { const char *key; const char *frame; } tag_keys[] = {
    { "album", "TALB" }, { "albumartist", "TPE2" }, { "artist", "TPE1" },
    { "composer", "TCOM" }, { "conductor", "TPE3" }, { "year", "TDRC" },
    { "genre", "TCON" }, { "title", "TIT2" }, { "disc", "TPOS" }
};
enum { K_ALBUM = 0, K_TITLE = 7, K_DISC = 8, NKEYS = sizeof(tag_keys) / sizeof(tag_keys[0]) };

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
    return s;
}

static bool utf8_valid(const unsigned char *s)
{
    while (*s) {
        int n = *s < 0x80 ? 0 : *s >= 0xc2 && *s < 0xe0 ? 1 : (*s & 0xf0) == 0xe0 ? 2 : *s >= 0xf0 && *s < 0xf5 ? 3 : -1;
        if (n < 0) return false;
        s++;
        while (n--) if ((*s++ & 0xc0) != 0x80) return false;
    }
    return true;
}

/* Windows-1252 -> UTF-8 (for files saved as "ANSI"); out holds 3 * strlen(in) + 1 bytes */
static void cp1252_to_utf8(const unsigned char *in, char *out)
{
    static const unsigned short hi[32] = {
        0x20ac, 0x81, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8d, 0x017d, 0x8f,
        0x90, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x9d, 0x017e, 0x0178 };
    for (; *in; in++) {
        unsigned c = *in >= 0x80 && *in < 0xa0 ? hi[*in - 0x80] : *in;
        if (c < 0x80) *out++ = (char)c;
        else if (c < 0x800) { *out++ = (char)(0xc0 | (c >> 6)); *out++ = (char)(0x80 | (c & 0x3f)); }
        else { *out++ = (char)(0xe0 | (c >> 12)); *out++ = (char)(0x80 | ((c >> 6) & 0x3f)); *out++ = (char)(0x80 | (c & 0x3f)); }
    }
    *out = '\0';
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

/* a number in 1..max at *s; moves *s behind it. 0: none */
static int number(char **s, long max)
{
    char *e;
    if (**s < '0' || **s > '9') return 0;
    long v = strtol(*s, &e, 10);
    *s = e;
    return v > 0 && v <= max ? (int)v : 0;
}

/* One line. *disc is the current section, -1 inside an unknown one. Returns why it was ignored, or NULL. */
static const char *parse_line(sacd_tags_t *t, char *l, int *disc)
{
    if (*l == '[') {                /* "[disc N]", spaces allowed inside the brackets */
        char *q = trim(l + 1);
        int d = 0;
        if (!strncasecmp(q, "disc", 4) && blank(q[4])) {
            q = trim(q + 4);
            d = number(&q, INT_MAX);
            q = trim(q);
            if (*q != ']' || *trim(q + 1)) d = 0;
        }
        *disc = d ? d : -1;
        return d ? NULL : "unknown section (lines up to the next [disc N] are ignored)";
    }
    if (*disc < 0) return "inside an unknown section";
    char *eq = strchr(l, '=');
    if (!eq) return "no '='";
    *eq = '\0';
    char *key = trim(l), *val = trim(eq + 1);
    int track = 0, k = 0;
    if (!strncasecmp(key, "track", 5) && blank(key[5])) {
        key = trim(key + 5);
        track = number(&key, 255);
        if (!track || !blank(*key)) return "bad track number (expected: track N key = value)";
        key = trim(key);
    }
    while (k < NKEYS && strcasecmp(key, tag_keys[k].key)) k++;
    if (k == NKEYS) return "unknown key";
    if (!track && k == K_TITLE) return "'title' needs a track number (track N title = ...)";
    if (!*val) return "empty value";
    if (strlen(val) >= TAGS_MAX_VALUE) return "value too long";
    if (t->n == TAGS_MAX_ENTRIES) return "";
    entry_t *e = &t->ent[t->n];
    e->val = strdup(val);
    if (!e->val) return "out of memory";
    e->disc = *disc; e->track = track; e->key = k;
    t->n++;
    return NULL;
}

sacd_tags_t *sacd_tags_parse(const char *text, size_t len, const char *path)
{
    sacd_tags_t *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->path = strdup(path);
    t->ent = malloc(sizeof(entry_t) * TAGS_MAX_ENTRIES);
    if (!t->path || !t->ent) { sacd_tags_free(t); return NULL; }
    char line[TAGS_MAX_LINE + 1], conv[3 * TAGS_MAX_LINE + 1];
    int disc = 0, lineno = 0, ignored = 0;
    if (len >= 3 && !memcmp(text, "\xef\xbb\xbf", 3)) { text += 3; len -= 3; }    /* UTF-8 BOM (Windows Notepad) */
    while (len > 0) {
        const char *nl = memchr(text, '\n', len), *why = NULL;
        size_t n = nl ? (size_t)(nl - text) : len, all = nl ? n + 1 : n;
        lineno++;
        if (n >= TAGS_MAX_LINE) why = "line too long";
        else {
            memcpy(line, text, n);
            line[n] = '\0';
            char *l = trim(line);
            if (!utf8_valid((const unsigned char *)l)) {        /* saved as "ANSI" */
                cp1252_to_utf8((const unsigned char *)l, conv);
                l = conv;
            }
            if (*l && *l != '#') why = parse_line(t, l, &disc);
        }
        if (why && !*why) {
            sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: more than %d values, the rest is ignored\n", path, TAGS_MAX_ENTRIES);
            break;
        }
        if (why && ignored++ < TAGS_MAX_MESSAGES) sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s line %d ignored: %s\n", path, lineno, why);
        text += all;
        len -= all;
    }
    if (ignored > TAGS_MAX_MESSAGES)
        sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: %d more line(s) ignored\n", path, ignored - TAGS_MAX_MESSAGES);
    entry_t *fit = realloc(t->ent, sizeof(entry_t) * (size_t)(t->n ? t->n : 1));
    if (fit) t->ent = fit;
    sa_log(NULL, SA_LOG_INFO, "sacd-iso-vfs: %s read, %d value(s)\n", path, t->n);
    return t;
}

void sacd_tags_free(sacd_tags_t *t)
{
    if (!t) return;
    for (int i = 0; i < t->n; i++) free(t->ent[i].val);
    free(t->ent);
    free(t->path);
    free(t);
}

static uint32_t ss_get(const uint8_t *p)
{
    return ((uint32_t)(p[0] & 0x7f) << 21) | ((uint32_t)(p[1] & 0x7f) << 14) | ((uint32_t)(p[2] & 0x7f) << 7) | (p[3] & 0x7f);
}

static void ss_put(uint8_t *p, uint32_t v)
{
    p[0] = (v >> 21) & 0x7f; p[1] = (v >> 14) & 0x7f; p[2] = (v >> 7) & 0x7f; p[3] = v & 0x7f;
}

size_t sacd_tags_apply(const sacd_vfs_tagging_t *tg, int track, uint8_t *buf, size_t len)
{
    if (!tg || len < 10 || len > SACD_ID3_TAG_CAP || memcmp(buf, "ID3\x04", 4)) return len;
    /* effective value per key: layout < album-wide 0 < disc 1 < track 2 < disc + track 3 */
    const char *val[NKEYS] = { 0 };
    int pri[NKEYS];
    char tpos[32];
    for (int k = 0; k < NKEYS; k++) pri[k] = -1;
    if (tg->disc_number > 0) {
        snprintf(tpos, sizeof(tpos), "%d/%d", tg->disc_number, tg->disc_count);
        val[K_DISC] = tpos;
    }
    if (tg->album && tg->album[0]) val[K_ALBUM] = tg->album;    /* grouped set: one album title for all discs */
    int mydisc = tg->disc_number > 0 ? tg->disc_number : 1;
    for (int i = 0; tg->tags && i < tg->tags->n; i++) {
        const entry_t *e = &tg->tags->ent[i];
        if ((e->disc && e->disc != mydisc) || (e->track && e->track != track)) continue;
        int p = (e->track ? 2 : 0) + (e->disc ? 1 : 0);
        if (p >= pri[e->key]) { val[e->key] = e->val; pri[e->key] = p; }
    }
    bool any = false;
    for (int k = 0; k < NKEYS; k++) any |= val[k] != NULL;
    if (!any) return len;

    /* the frames that stay, then the new ones */
    uint8_t *out = malloc(SACD_ID3_TAG_CAP);
    if (!out) return len;
    size_t end = ss_get(buf + 6) + 10u < len ? ss_get(buf + 6) + 10u : len, pos = 10, o = 10;
    memcpy(out, buf, 10);
    while (pos + 10 <= end && buf[pos]) {
        size_t fs = ss_get(buf + pos + 4) + 10u;
        if (fs > end - pos) break;
        bool replaced = false;
        for (int k = 0; k < NKEYS; k++)
            if (val[k] && !memcmp(buf + pos, tag_keys[k].frame, 4)) replaced = true;
        if (!replaced) { memcpy(out + o, buf + pos, fs); o += fs; }     /* never more than len */
        pos += fs;
    }
    for (int k = 0; k < NKEYS; k++) {
        if (!val[k]) continue;
        size_t vl = strlen(val[k]);
        if (o + 11 + vl > SACD_ID3_TAG_CAP) {
            free(out);
            if (tg->tags && !atomic_exchange(&tg->tags->told, true))
                sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: the values for track %d exceed the ID3 size limit, disc tags kept\n",
                       tg->tags->path, track);
            return len;
        }
        memcpy(out + o, tag_keys[k].frame, 4);
        ss_put(out + o + 4, (uint32_t)(vl + 1));
        out[o + 8] = out[o + 9] = 0;
        out[o + 10] = 3;                                /* UTF-8 */
        memcpy(out + o + 11, val[k], vl);
        o += 11 + vl;
    }
    out[5] = 0;                                         /* no flags */
    ss_put(out + 6, (uint32_t)(o - 10));
    memcpy(buf, out, o);
    free(out);
    return o;
}
