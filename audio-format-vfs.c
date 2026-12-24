// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * audio-format-vfs: a read-only FUSE filesystem that shows audio files in formats many players
 * cannot read as formats they can, decoded on demand:
 *
 *   Musepack (.mpc)        -> WAV, 32-bit float (or 16-bit), sample-exact via libmpcdec
 *   Opus (.opus)           -> WAV, 48 kHz float, gapless and sample-exact via libopusfile,
 *                             multichannel reordered from Vorbis to WAV channel order
 *   WMA (.wma)             -> WAV float via libavcodec (WMA 1/2, Pro, Lossless); the exact
 *                             length is counted by one full decode at first sight (cached)
 *   WavPack DSD (.wv)      -> DSF (DSD64/128/..., stereo or multichannel) via libwavpack
 *
 * One process shows one source folder as the root of its mount (several: one process each, see
 * audio-format-vfs-sources). Only folders that contain such files are shown, with those files
 * (renamed to the virtual extension) and the cover images next to them. Sizes are exact,
 * seeking is sample-accurate, nothing is cached but small per-file info. Sources are only
 * ever read.
 *
 * Config file (default /etc/audio-format-vfs/audio-format-vfs.conf; optional, other lines are ignored):
 *   cache   = /var/cache/audio-format-vfs
 *   format  = f32 | s16          WAV sample format (Musepack, Opus, WMA; default f32)
 *   rescan  = 600                seconds between folder index rebuilds
 *
 * usage: audio-format-vfs [-c config] --source <folder> <mountpoint> [FUSE options, e.g. -o allow_other -f]
 *        audio-format-vfs --dump <file> [s16]     write one virtual file to stdout (tests)
 */

#define VERSION "0.9.1"

#define FUSE_USE_VERSION 31
#define _GNU_SOURCE
#include <fuse.h>
#include <mpc/mpcdec.h>
#include <wavpack/wavpack.h>
#include <opus/opusfile.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/log.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* ------------------------------------------------------------------ config, log */

struct source { char *name; char *path; };
static struct source g_src[1];     /* one source per process */
static int g_nsrc;
static char g_prog[64] = "audio-format-vfs";   /* our name: mounts of ours have the type fuse.<name> */
static char g_cache[1024] = "/var/cache/audio-format-vfs";
static int g_nocache;   /* --dump: neither reads nor writes the cache folder */
static int g_float = 1;
static int g_rescan = 600;
static const char *g_mpcdec = "/usr/bin/mpcdec";

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static int load_config(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        if (errno == ENOENT) return 0;                  /* defaults are fine */
        logmsg("audio-format-vfs: cannot read %s: %s", file, strerror(errno));
        return -1;
    }
    char line[4096];
    int bom = fgetc(f) == 0xEF && fgetc(f) == 0xBB && fgetc(f) == 0xBF;      /* UTF-8 byte order mark */
    if (!bom) rewind(f);
    while (fgets(line, sizeof line, f)) {
        for (char *c = line; *c; c++)          /* comment: '#' at the start or after whitespace */
            if (*c == '#' && (c == line || isspace((unsigned char)c[-1]))) { *c = 0; break; }
        char *l = trim(line);
        if (!*l) continue;
        char *eq = strchr(l, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = trim(l), *val = trim(eq + 1);
        if (!strcasecmp(key, "cache")) {
            snprintf(g_cache, sizeof g_cache, "%s", val);
        } else if (!strcasecmp(key, "format")) {
            if (strcasecmp(val, "s16") && strcasecmp(val, "f32")) logmsg("audio-format-vfs: %s: format = %s is unknown (f32 or s16), using f32", file, val);
            g_float = strcasecmp(val, "s16") != 0;
        } else if (!strcasecmp(key, "rescan")) {
            g_rescan = atoi(val) > 10 ? atoi(val) : 10;
        } else if (!strcasecmp(key, "mpcdec")) {
            g_mpcdec = strdup(val);
        }
    }
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ small helpers */

static int ends_with(const char *s, const char *ext)
{
    size_t a = strlen(s), b = strlen(ext);
    return a > b && !strcasecmp(s + a - b, ext);
}

/* album extras shown next to the tracks: images and PDF booklets */
static int is_image(const char *n)
{
    static const char *ext[] = { ".jpg", ".jpeg", ".png", ".gif", ".bmp", ".webp", ".tif", ".tiff", ".pdf" };
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
        if (ends_with(n, ext[i])) return 1;
    return 0;
}

/* Errors that are a property of the entry, not of the moment. Anything else (a network share going
 * away, a disk error) means "don't know" and must reach the reader as an error: told that a file
 * doesn't exist, a music library would drop it. */
static int entry_gone(int e)
{
    return e == ENOENT || e == ELOOP || e == EACCES || e == EPERM || e == ENAMETOOLONG || e == ENOTDIR;
}

/* stat() of a folder entry failed: skip it? Yes if it is gone, and for any symlink: a link to a share
 * that is offline must not make the folder it lies in unreadable. Keeps errno. */
static int skip_entry(const char *path)
{
    int e = errno;
    struct stat ls;
    int skip = entry_gone(e) || (!lstat(path, &ls) && S_ISLNK(ls.st_mode));
    errno = e;
    return skip;
}

/* Opens a file for reading only once it is known to be a regular one (a FIFO would block, a device
 * could do anything). allowed() judges the
 * file actually found, before it is opened. */
static int open_regular(const char *path, struct stat *st, int (*allowed)(int))
{
    int pfd = open(path, O_PATH | O_CLOEXEC), fd = -1, e = 0;
    if (pfd < 0) return -1;
    if (fstat(pfd, st)) e = errno;
    else if (!S_ISREG(st->st_mode)) e = ENOENT;
    else if (allowed) { int a = allowed(pfd); if (a <= 0) e = a < 0 ? EIO : ENOENT; }
    if (!e) {
        char l[64];
        snprintf(l, sizeof l, "/proc/self/fd/%d", pfd);
        fd = open(l, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || fstat(fd, st)) e = errno;
    }
    close(pfd);
    if (e) { if (fd >= 0) close(fd); errno = e; return -1; }
    return fd;
}

/* first WavPack block header: "wvpk", flags at offset 24, DSD_FLAG = 0x80000000. A file that can't be
 * read right now counts as DSD: it is listed, and only opening it fails. */
static int fd_inside(int fd);
static int wv_is_dsd(const char *path)
{
    unsigned char h[32];
    struct stat st;
    int fd = open_regular(path, &st, fd_inside);
    if (fd < 0) return !entry_gone(errno);
    ssize_t n = read(fd, h, sizeof h);
    close(fd);
    if (n < 0) return 1;
    if (n != 32 || memcmp(h, "wvpk", 4)) return 0;
    uint32_t flags = h[24] | h[25] << 8 | h[26] << 16 | (uint32_t)h[27] << 24;
    return (flags & 0x80000000u) != 0;
}

/* Source files we present (the index and has_tracks use this); a .wv only when it is DSD. */
static int is_target(const char *path, const char *name)
{
    if (ends_with(name, ".wv")) return wv_is_dsd(path);
    return ends_with(name, ".mpc") || ends_with(name, ".opus") || ends_with(name, ".wma");
}

/* Is a source file one we present? Returns the virtual extension, or NULL. */
static const char *virtual_ext(const char *srcpath, const char *name)
{
    if (ends_with(name, ".mpc") || ends_with(name, ".opus") || ends_with(name, ".wma")) return ".wav";
    if (ends_with(name, ".wv") && wv_is_dsd(srcpath)) return ".dsf";
    return NULL;
}

struct buf { unsigned char *p; size_t n, cap; };

static void b_put(struct buf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 256;
        while (c < b->n + n) c *= 2;
        b->p = realloc(b->p, c);
        b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}
static void b_u8(struct buf *b, unsigned v) { unsigned char c = (unsigned char)v; b_put(b, &c, 1); }
static void b_u16(struct buf *b, unsigned v) { unsigned char c[2] = { v & 255, (v >> 8) & 255 }; b_put(b, c, 2); }
static void b_u32(struct buf *b, uint32_t v) { unsigned char c[4] = { v, v >> 8, v >> 16, v >> 24 }; b_put(b, c, 4); }
static void b_u64(struct buf *b, uint64_t v) { b_u32(b, (uint32_t)v); b_u32(b, (uint32_t)(v >> 32)); }
static void b_str(struct buf *b, const char *s) { b_put(b, s, strlen(s)); }
static void b_syncsafe(struct buf *b, uint32_t n)
{
    b_u8(b, (n >> 21) & 0x7f); b_u8(b, (n >> 14) & 0x7f); b_u8(b, (n >> 7) & 0x7f); b_u8(b, n & 0x7f);
}

/* ------------------------------------------------------------------ tags: APEv2 -> ID3v2.4 */

struct tag { char *key, *val; };
struct tags { struct tag *t; int n; };
#define MAX_TAGS 2000       /* a normal file has a few dozen; id3_build() compares every pair of keys */

static void tags_free(struct tags *t)
{
    for (int i = 0; i < t->n; i++) { free(t->t[i].key); free(t->t[i].val); }
    free(t->t);
    t->t = NULL; t->n = 0;
}

static uint32_t ape_le32(const unsigned char *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }

/* APEv2 tag at the end of the file (optionally followed by ID3v1). Text items only. */
static void ape_read(const char *path, struct tags *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseeko(f, 0, SEEK_END)) { fclose(f); return; }
    off_t end = ftello(f);
    unsigned char t3[3];
    if (end >= 128 && !fseeko(f, end - 128, SEEK_SET) && fread(t3, 1, 3, f) == 3 && !memcmp(t3, "TAG", 3))
        end -= 128;
    unsigned char ft[32];
    if (end < 32 || fseeko(f, end - 32, SEEK_SET) || fread(ft, 1, 32, f) != 32 || memcmp(ft, "APETAGEX", 8)) {
        fclose(f); return;
    }
    uint32_t size = ape_le32(ft + 12), count = ape_le32(ft + 16);   /* unsigned: no UB on 0x80+ */
    if (size <= 32 || size > 16 * 1024 * 1024 || (off_t)size > end) { fclose(f); return; }
    size_t dl = (size_t)size - 32;
    unsigned char *d = malloc(dl);
    if (!d || fseeko(f, end - (off_t)size, SEEK_SET) || fread(d, 1, dl, f) != dl) { free(d); fclose(f); return; }
    fclose(f);
    size_t p = 0;
    for (uint32_t i = 0; i < count && p + 8 <= dl; i++) {
        uint32_t vlen = ape_le32(d + p), flags = ape_le32(d + p + 4);
        p += 8;
        unsigned char *z = memchr(d + p, 0, dl - p);
        if (!z) break;
        char *key = strndup((char *)d + p, (size_t)(z - (d + p)));
        p = (size_t)(z - d) + 1;
        if ((size_t)vlen > dl - p) { free(key); break; }
        if (((flags >> 1) & 3) == 0) {
            size_t q = 0;
            while (q < (size_t)vlen) {           /* NUL-separated values */
                size_t l = strnlen((char *)d + p + q, (size_t)vlen - q);
                if (l > 0 && out->n < MAX_TAGS) {
                    out->t = realloc(out->t, sizeof(struct tag) * (out->n + 1));
                    out->t[out->n].key = strdup(key);
                    out->t[out->n].val = strndup((char *)d + p + q, l);
                    out->n++;
                }
                q += l + 1;
            }
        }
        free(key);
        p += (size_t)vlen;
    }
    free(d);
}

static const char *id3_frame_for(const char *key)
{
    static const char *map[][2] = {
        { "title", "TIT2" }, { "artist", "TPE1" }, { "album", "TALB" },
        { "album artist", "TPE2" }, { "albumartist", "TPE2" }, { "album_artist", "TPE2" },
        { "track", "TRCK" }, { "tracknumber", "TRCK" },
        { "disc", "TPOS" }, { "discnumber", "TPOS" },
        { "year", "TDRC" }, { "date", "TDRC" }, { "genre", "TCON" },
        { "composer", "TCOM" }, { "conductor", "TPE3" }, { "publisher", "TPUB" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcasecmp(key, map[i][0])) return map[i][1];
    return NULL;
}

/* ID3v2.4, UTF-8 text frames; values of one key go into one frame, NUL-separated.
 * Unknown keys become TXXX frames; "comment" is skipped. Empty result if no tags.
 * What doesn't fit into TAG_BYTES is left out: the result stays in memory for every file seen. */
#define TAG_BYTES (256 * 1024)
static void id3_build(const struct tags *tg, struct buf *out)
{
    struct grp { const char *frame; const char *desc; struct buf vals; int nv; } *g = NULL;
    int ng = 0;
    size_t total = 0;
    for (int i = 0; i < tg->n; i++) {
        size_t len = strlen(tg->t[i].val) + strlen(tg->t[i].key) + 16;
        if (len > 65536 || total + len > TAG_BYTES) continue;    /* embedded pictures and other blobs: not text */
        total += len;
        const char *frame = id3_frame_for(tg->t[i].key), *desc = NULL;
        if (!frame) {
            if (!strcasecmp(tg->t[i].key, "comment")) continue;
            frame = "TXXX";
            desc = tg->t[i].key;
        }
        int k;
        for (k = 0; k < ng; k++)
            if (!strcmp(g[k].frame, frame) && ((!g[k].desc && !desc) || (g[k].desc && desc && !strcmp(g[k].desc, desc))))
                break;
        if (k == ng) {
            g = realloc(g, sizeof *g * (ng + 1));
            memset(&g[ng], 0, sizeof *g);
            g[ng].frame = frame;
            g[ng].desc = desc;
            ng++;
        }
        if (g[k].nv++) b_u8(&g[k].vals, 0);
        b_str(&g[k].vals, tg->t[i].val);
    }
    if (!ng) return;
    struct buf frames = { 0 };
    for (int k = 0; k < ng; k++) {
        struct buf body = { 0 };
        b_u8(&body, 3);
        if (g[k].desc) { b_str(&body, g[k].desc); b_u8(&body, 0); }
        b_put(&body, g[k].vals.p, g[k].vals.n);
        b_str(&frames, g[k].frame);
        b_syncsafe(&frames, (uint32_t)body.n);
        b_u8(&frames, 0); b_u8(&frames, 0);
        b_put(&frames, body.p, body.n);
        free(body.p);
        free(g[k].vals.p);
    }
    free(g);
    b_str(out, "ID3"); b_u8(out, 4); b_u8(out, 0); b_u8(out, 0);
    b_syncsafe(out, (uint32_t)frames.n);
    b_put(out, frames.p, frames.n);
    free(frames.p);
}

/* ------------------------------------------------------------------ file info (probe) */

enum kind { K_MPC_WAV = 1, K_WV_DSF = 2, K_OPUS_WAV = 3, K_WMA_WAV = 4 };

struct info {
    enum kind kind;
    int channels, rate, mask;      /* rate: PCM Hz, or DSD bit rate */
    int64_t frames;                /* PCM samples per channel, or DSD bytes per channel */
    int bps;                       /* WAV bytes per sample (4 float / 2 s16) */
    int remap[8], has_remap;       /* Opus: WAV channel i = decoder channel remap[i] */
    unsigned char *header; size_t header_len;
    unsigned char *trailer; size_t trailer_len;
    uint64_t data_len, total;
};

static void info_free(struct info *i)
{
    if (!i) return;
    free(i->header);
    free(i->trailer);
    free(i);
}

static int default_mask(int ch)
{
    switch (ch) { case 3: return 0x7; case 4: return 0x33; case 5: return 0x37; case 6: return 0x3F;
                  case 7: return 0x13F; case 8: return 0x63F; default: return 0; }
}

static int build_wav(struct info *in, const struct tags *tg)
{
    if (in->frames > 0xFFFFFFFFll) return -1;            /* can't fit, and the product below must not wrap */
    struct buf fmt = { 0 }, id3 = { 0 }, h = { 0 };
    int ba = in->channels * in->bps, ext = in->channels > 2;
    b_u16(&fmt, ext ? 0xFFFE : g_float ? 3 : 1);
    b_u16(&fmt, (unsigned)in->channels);
    b_u32(&fmt, (uint32_t)in->rate);
    b_u32(&fmt, (uint32_t)(in->rate * ba));
    b_u16(&fmt, (unsigned)ba);
    b_u16(&fmt, (unsigned)(in->bps * 8));
    if (ext) {
        static const unsigned char guid_tail[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 };
        b_u16(&fmt, 22);
        b_u16(&fmt, (unsigned)(in->bps * 8));
        b_u32(&fmt, (uint32_t)(in->mask ? in->mask : default_mask(in->channels)));
        b_u32(&fmt, g_float ? 3 : 1);
        b_put(&fmt, guid_tail, 12);
    } else if (g_float) {
        b_u16(&fmt, 0);
    }
    id3_build(tg, &id3);
    in->data_len = (uint64_t)in->frames * (uint64_t)ba;
    uint64_t riff = 4 + 8 + fmt.n + (fmt.n & 1) + 8 + in->data_len + (in->data_len & 1);
    if (g_float) riff += 8 + 4;
    if (id3.n) riff += 8 + id3.n + (id3.n & 1);
    if (riff > 0xFFFFFFFFull) {               /* RIFF/WAV sizes are 32-bit: refuse, don't wrap */
        free(fmt.p); free(id3.p);
        return -1;
    }
    b_str(&h, "RIFF"); b_u32(&h, (uint32_t)riff); b_str(&h, "WAVE");
    b_str(&h, "fmt "); b_u32(&h, (uint32_t)fmt.n); b_put(&h, fmt.p, fmt.n); if (fmt.n & 1) b_u8(&h, 0);
    if (g_float) { b_str(&h, "fact"); b_u32(&h, 4); b_u32(&h, (uint32_t)(in->frames > 0xffffffffLL ? 0xffffffffLL : in->frames)); }
    if (id3.n) { b_str(&h, "id3 "); b_u32(&h, (uint32_t)id3.n); b_put(&h, id3.p, id3.n); if (id3.n & 1) b_u8(&h, 0); }
    b_str(&h, "data"); b_u32(&h, (uint32_t)in->data_len);
    in->header = h.p; in->header_len = h.n;
    in->trailer = NULL; in->trailer_len = 0;
    in->total = in->header_len + in->data_len;
    free(fmt.p); free(id3.p);
    return 0;
}

#define DSF_BLOCK 4096

static int dsf_channel_type(int ch, int mask)
{
    switch (ch) {
    case 1: return 1;
    case 2: return 2;
    case 3: return (mask && !(mask & 0x4)) ? 0 : 3;   /* DSF 3 ch = L R C */
    case 4: return (mask & 0x8) ? 5 : 4;
    case 5: return (mask & 0x8) ? 0 : 6;
    case 6: return 7;
    default: return 0;
    }
}

static int build_dsf(struct info *in, const struct tags *tg)
{
    int type = dsf_channel_type(in->channels, in->mask);
    if (!type) return -1;
    struct buf id3 = { 0 }, h = { 0 };
    id3_build(tg, &id3);
    uint64_t blocks = ((uint64_t)in->frames + DSF_BLOCK - 1) / DSF_BLOCK;
    in->data_len = blocks * DSF_BLOCK * (uint64_t)in->channels;
    uint64_t total = 28 + 52 + 12 + in->data_len + id3.n;
    b_str(&h, "DSD "); b_u64(&h, 28); b_u64(&h, total); b_u64(&h, id3.n ? 28 + 52 + 12 + in->data_len : 0);
    b_str(&h, "fmt "); b_u64(&h, 52);
    b_u32(&h, 1); b_u32(&h, 0); b_u32(&h, (uint32_t)type); b_u32(&h, (uint32_t)in->channels);
    b_u32(&h, (uint32_t)in->rate); b_u32(&h, 1); b_u64(&h, (uint64_t)in->frames * 8);
    b_u32(&h, DSF_BLOCK); b_u32(&h, 0);
    b_str(&h, "data"); b_u64(&h, 12 + in->data_len);
    in->header = h.p; in->header_len = h.n;
    in->trailer = id3.p; in->trailer_len = id3.n;
    in->total = total;
    return 0;
}

/* Opus mapping family 1 delivers Vorbis channel order; WAV wants FL FR FC LFE BL BR (BC) SL SR. */
static const int vorbis_to_wav[9][8] = {
    { 0 }, { 0 }, { 0, 1 },
    { 0, 2, 1 }, { 0, 1, 2, 3 }, { 0, 2, 1, 3, 4 }, { 0, 2, 1, 5, 3, 4 },
    { 0, 2, 1, 6, 5, 3, 4 }, { 0, 2, 1, 7, 5, 6, 3, 4 },
};
static const int vorbis_mask[9] = { 0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F };

static void cache_file(const char *src, const struct stat *st, const char *ext, char *out, size_t len)
{
    unsigned h = 2166136261u;
    for (const char *c = src; *c; c++) { h ^= (unsigned char)*c; h *= 16777619u; }
    snprintf(out, len, "%s/%08x-%llx-%llx.%lx.%s", g_cache, h, (unsigned long long)st->st_size,
             (unsigned long long)st->st_mtim.tv_sec, (unsigned long)st->st_mtim.tv_nsec, ext);
}

/* ---- WMA via libavformat/libavcodec */
struct wmadec {
    AVFormatContext *fmt; AVCodecContext *cc; AVPacket *pkt; AVFrame *frm;
    int sidx, eof, ch;
};

static void wma_close(struct wmadec *w)
{
    if (w->cc) avcodec_free_context(&w->cc);
    if (w->fmt) avformat_close_input(&w->fmt);
    if (w->pkt) av_packet_free(&w->pkt);
    if (w->frm) av_frame_free(&w->frm);
    memset(w, 0, sizeof *w);
}

static int wma_open(struct wmadec *w, const char *src)
{
    memset(w, 0, sizeof *w);
    /* ASF only, never autodetected: the name says .wma, but the content is untrusted, and FFmpeg would
     * accept any format it knows (playlists that open other files included) */
    const AVInputFormat *asf = av_find_input_format("asf");
    if (!asf || avformat_open_input(&w->fmt, src, asf, NULL) < 0) return -1;
    if (avformat_find_stream_info(w->fmt, NULL) < 0) { wma_close(w); return -1; }
    w->sidx = av_find_best_stream(w->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (w->sidx < 0) { wma_close(w); return -1; }
    const AVCodecParameters *cp = w->fmt->streams[w->sidx]->codecpar;
    if (cp->codec_id != AV_CODEC_ID_WMAV1 && cp->codec_id != AV_CODEC_ID_WMAV2 &&
        cp->codec_id != AV_CODEC_ID_WMAPRO && cp->codec_id != AV_CODEC_ID_WMALOSSLESS) { wma_close(w); return -1; }
    const AVCodec *c = avcodec_find_decoder(cp->codec_id);
    if (!c || !(w->cc = avcodec_alloc_context3(c)) || avcodec_parameters_to_context(w->cc, cp) < 0 ||
        avcodec_open2(w->cc, c, NULL) < 0) { wma_close(w); return -1; }
    w->pkt = av_packet_alloc();
    w->frm = av_frame_alloc();
    w->ch = w->cc->ch_layout.nb_channels;
    if (!w->pkt || !w->frm || w->ch < 1 || w->ch > 8) { wma_close(w); return -1; }
    return 0;
}

/* Next decoded frame as interleaved float into dst (room for cap samples per channel).
 * Returns samples per channel, 0 at the end, -1 on a decode error, -2 on a read error. */
static int wma_next_inner(struct wmadec *w, float *dst, int cap)
{
    for (;;) {
        int r = avcodec_receive_frame(w->cc, w->frm);
        if (r == 0) {
            int n = w->frm->nb_samples, ch = w->ch;
            /* the buffers are sized for the channel count at open: a stream that changes it is refused */
            if (n > cap || w->frm->ch_layout.nb_channels != ch) { av_frame_unref(w->frm); return -1; }
            enum AVSampleFormat f = (enum AVSampleFormat)w->frm->format;
            int planar = av_sample_fmt_is_planar(f);
            for (int c = 0; c < ch; c++) {
                const uint8_t *d = w->frm->extended_data[planar ? c : 0];
                for (int i = 0; i < n; i++) {
                    int k = planar ? i : i * ch + c;
                    float v;
                    switch (av_get_packed_sample_fmt(f)) {
                    case AV_SAMPLE_FMT_FLT: v = ((const float *)d)[k]; break;
                    case AV_SAMPLE_FMT_DBL: v = (float)((const double *)d)[k]; break;
                    case AV_SAMPLE_FMT_S16: v = ((const int16_t *)d)[k] / 32768.0f; break;
                    case AV_SAMPLE_FMT_S32: v = (float)(((const int32_t *)d)[k] / 2147483648.0); break;
                    default: av_frame_unref(w->frm); return -1;
                    }
                    dst[(size_t)i * ch + c] = v;
                }
            }
            av_frame_unref(w->frm);
            if (n == 0) continue;
            return n;
        }
        if (r == AVERROR_EOF) return 0;
        if (r != AVERROR(EAGAIN)) return -1;
        r = av_read_frame(w->fmt, w->pkt);
        if (r < 0) {
            if (r != AVERROR_EOF) return -2;     /* a read error (e.g. a network share), not the end */
            if (w->eof) return 0;
            w->eof = 1;
            avcodec_send_packet(w->cc, NULL);     /* flush */
            continue;
        }
        if (w->pkt->stream_index == w->sidx && avcodec_send_packet(w->cc, w->pkt) < 0) {
            av_packet_unref(w->pkt);
            return -1;
        }
        av_packet_unref(w->pkt);
    }
}

/* FFmpeg mostly reports a failed read as a short packet or the end of the file: ask its I/O layer */
static int wma_next(struct wmadec *w, float *dst, int cap)
{
    int n = wma_next_inner(w, dst, cap);
    return n <= 0 && w->fmt->pb && w->fmt->pb->error < 0 ? -2 : n;
}

/* Samples per channel, for every PCM decoder. One WMA packet can hold 15 frames of 2048, which FFmpeg
 * returns as one frame of 30720 (files from Microsoft's encoder; FFmpeg's own writes one per packet). */
#define FBUF_SAMPLES 32768

/* 1 if the file ends inside its ASF Data Object (a cut download or copy: audio is missing), from the
 * object's own length field; 0 if complete or unknown. A trailing index may be missing: the audio is
 * whole then. (The header's play duration is no good for this: encoders pad it, by 0.8 s in a
 * complete WMA Pro file we tested.) */
static int asf_data_cut(const char *src, off_t real)
{
    static const unsigned char hdr[16] = { 0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
                                           0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
    static const unsigned char dat[16] = { 0x36, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
                                           0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
    unsigned char b[24];
    FILE *f = fopen(src, "rb");
    if (!f) return 0;
    uint64_t hsize = 0, dsize = 0;
    int ok = fread(b, 1, 24, f) == 24 && !memcmp(b, hdr, 16);
    if (ok) for (int k = 7; k >= 0; k--) hsize = hsize << 8 | b[16 + k];
    if (ok && hsize >= 30 && hsize <= (1u << 20)) {     /* File Properties: broadcast = sizes not valid */
        static const unsigned char fp[16] = { 0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11,
                                              0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65 };
        unsigned char *h = malloc(hsize);
        if (h && !fseeko(f, 0, SEEK_SET) && fread(h, 1, hsize, f) == hsize)
            for (size_t i = 30; i + 92 <= hsize; i++)
                if (!memcmp(h + i, fp, 16)) {
                    uint64_t fsize = 0;          /* the file's size when it was finished: still the same, still whole */
                    for (int k = 7; k >= 0; k--) fsize = fsize << 8 | h[i + 40 + k];
                    if ((h[i + 88] & 1) || fsize == (uint64_t)real) ok = 0;
                    break;
                }
        free(h);
    }
    ok = ok && hsize >= 30 && hsize < (uint64_t)INT64_MAX / 2 && !fseeko(f, (off_t)hsize, SEEK_SET) &&
         fread(b, 1, 24, f) == 24 && !memcmp(b, dat, 16);
    if (ok) for (int k = 7; k >= 0; k--) dsize = dsize << 8 | b[16 + k];
    fclose(f);
    return ok && dsize >= 50 && dsize < (uint64_t)INT64_MAX / 2 && hsize + dsize > (uint64_t)real;
}

/* May a verdict about the file as it was at st be kept on disk? Not if it changed meanwhile or was
 * written just now (the key has whole seconds: more may follow within the same one). */
static int settled(const char *op, const struct stat *st)
{
    struct stat now;
    return !stat(op, &now) && now.st_size == st->st_size && now.st_mtim.tv_sec == st->st_mtim.tv_sec &&
           now.st_mtim.tv_nsec == st->st_mtim.tv_nsec && llabs((long long)(time(NULL) - st->st_mtim.tv_sec)) > 5;
}

/* One full decode: samples per channel, -1 on a decode error, -2 on a read error or failed open. */
static int64_t wma_count(const char *op, int channels)
{
    struct wmadec w;
    if (wma_open(&w, op)) return -2;
    int64_t total = 0;
    float *buf = w.ch == channels ? malloc(sizeof(float) * FBUF_SAMPLES * (size_t)channels) : NULL;
    if (!buf) { wma_close(&w); return -2; }
    int n;
    while ((n = wma_next(&w, buf, FBUF_SAMPLES)) > 0) total += n;
    free(buf);
    wma_close(&w);
    return n < 0 ? n : total;
}

/* Exact WMA length = one full decode (ASF timestamps are only ms-accurate); cached on disk, per
 * libavcodec version. A decode error that a second decode confirms, or a file that ends inside its
 * audio data (truncated), is cached as damaged (-1); a read error is not cached (it may be transient). */
static int64_t wma_length(const char *src, const char *op, const struct stat *st, int channels)
{
    char cpath[1200], ext[32];
    snprintf(ext, sizeof ext, "%x.wmalen5", avcodec_version());
    cache_file(src, st, ext, cpath, sizeof cpath);
    FILE *f = g_nocache ? NULL : fopen(cpath, "r");
    long long v = -2;
    if (f) { if (fscanf(f, "%lld", &v) != 1) v = -2; fclose(f); }
    if (v >= -1) return v;
    int64_t total = wma_count(op, channels);
    if (total == -1) total = wma_count(op, channels);
    if (total == -2) { logmsg("audio-format-vfs: read error in %s (not cached)", src); return -1; }
    if (asf_data_cut(op, st->st_size)) {
        logmsg("audio-format-vfs: refused truncated WMA file (ends inside its audio data): %s", src);
        total = -1;
    } else if (total < 0) logmsg("audio-format-vfs: refused damaged WMA file (decode error): %s", src);
    if (g_nocache || !settled(op, st)) return total;
    mkdir(g_cache, 0755);
    f = fopen(cpath, "w");
    if (f) { fprintf(f, "%lld\n", (long long)total); fclose(f); }
    return total;
}

/* The library skips a damaged first block and starts at the next one, as if the track began there. */
static int wv_start_damaged(const char *op, int64_t frames)
{
    WavpackHeader wh;
    FILE *f = fopen(op, "rb");
    unsigned char t[10];
    long at = 0;                               /* a leading ID3v2 tag is allowed */
    if (f && fread(t, 1, 10, f) == 10 && !memcmp(t, "ID3", 3))
        at = 10 + ((t[6] & 127L) << 21 | (t[7] & 127L) << 14 | (t[8] & 127L) << 7 | (t[9] & 127L));
    int ok = f && !fseek(f, at, SEEK_SET) && fread(&wh, 1, sizeof wh, f) == sizeof wh && !memcmp(wh.ckID, "wvpk", 4);
    if (f) fclose(f);
    if (!ok) return 0;                         /* starts with something else: not judged */
    WavpackLittleEndianToNative(&wh, "4LS2LLLLL");
    return GET_BLOCK_INDEX(wh) != 0 || GET_TOTAL_SAMPLES(wh) != frames;
}

static pthread_mutex_t g_initmu = PTHREAD_MUTEX_INITIALIZER;   /* first libmpcdec init builds shared tables */

static _Thread_local int t_hopeless;         /* see FAILED_RETRY */

/* src is the file's name (it gives the format), op the path to open: /proc/self/fd/<n> of the file the
 * caller has opened and checked, so a file swapped in under that name is never read. */
static struct info *probe(const char *src, const char *op)
{
    t_hopeless = 0;
    struct tags tg = { 0 };
    struct info *in = calloc(1, sizeof *in);
    if (ends_with(src, ".mpc")) {
        mpc_reader rd;
        if (mpc_reader_init_stdio(&rd, op) != MPC_STATUS_OK) { free(in); return NULL; }
        pthread_mutex_lock(&g_initmu);
        mpc_demux *d = mpc_demux_init(&rd);
        pthread_mutex_unlock(&g_initmu);
        if (!d) { logmsg("audio-format-vfs: cannot open as Musepack: %s", src); mpc_reader_exit_stdio(&rd); free(in); return NULL; }
        mpc_streaminfo si;
        mpc_demux_get_info(d, &si);
        in->kind = K_MPC_WAV;
        in->channels = (int)si.channels;
        in->rate = (int)si.sample_freq;
        in->frames = mpc_streaminfo_get_length_samples(&si);
        in->bps = g_float ? 4 : 2;
        mpc_demux_exit(d);
        mpc_reader_exit_stdio(&rd);
        if (in->channels < 1 || in->channels > 8 || in->rate <= 0 || in->rate > 1536000 || in->frames <= 0) { free(in); return NULL; }
        ape_read(op, &tg);
        if (build_wav(in, &tg)) {
            logmsg("audio-format-vfs: refused, longer than a WAV file can hold (4 GiB; format = s16 halves the size): %s", src);
            tags_free(&tg); free(in); return NULL;
        }
    } else if (ends_with(src, ".opus")) {
        int err = 0;
        OggOpusFile *of = op_open_file(op, &err);
        if (!of) {
            logmsg("audio-format-vfs: opus open %s: error %d", src, err);
            t_hopeless = err != OP_EREAD && err != OP_EFAULT;      /* not a read error or out of memory */
            free(in); return NULL;
        }
        in->kind = K_OPUS_WAV;
        in->channels = op_channel_count(of, -1);
        for (int i = 0; i < op_link_count(of); i++)      /* chained streams: one WAV has one layout */
            if (op_channel_count(of, i) != in->channels) {
                logmsg("audio-format-vfs: refused, chained Opus streams with different channel counts: %s", src);
                op_free(of); free(in); return NULL;
            }
        in->rate = 48000;                     /* Opus always decodes at 48 kHz */
        in->frames = op_pcm_total(of, -1);
        in->bps = g_float ? 4 : 2;
        const OpusHead *hd = op_head(of, -1);
        if (hd && hd->mapping_family == 1 && in->channels >= 3 && in->channels <= 8) {
            in->has_remap = 1;
            memcpy(in->remap, vorbis_to_wav[in->channels], sizeof in->remap);
            in->mask = vorbis_mask[in->channels];
        }
        const OpusTags *t = op_tags(of, -1);
        for (int i = 0; t && i < t->comments && tg.n < MAX_TAGS; i++) {
            const char *c = t->user_comments[i], *eq = strchr(c, '=');
            if (!eq || eq == c || !strncasecmp(c, "METADATA_BLOCK_PICTURE=", 23) || !strncasecmp(c, "COVERART", 8)) continue;
            tg.t = realloc(tg.t, sizeof(struct tag) * (tg.n + 1));
            tg.t[tg.n].key = strndup(c, (size_t)(eq - c));
            tg.t[tg.n].val = strdup(eq + 1);
            tg.n++;
        }
        op_free(of);
        if (in->channels < 1 || in->channels > 8 || in->frames <= 0) { tags_free(&tg); free(in); return NULL; }
        if (build_wav(in, &tg)) {
            logmsg("audio-format-vfs: refused, longer than a WAV file can hold (4 GiB; format = s16 halves the size): %s", src);
            tags_free(&tg); free(in); return NULL;
        }
    } else if (ends_with(src, ".wma")) {
        struct wmadec w;
        if (wma_open(&w, op)) { logmsg("audio-format-vfs: cannot open as WMA (v1, v2, Pro or Lossless): %s", src); free(in); return NULL; }
        in->kind = K_WMA_WAV;
        in->channels = w.ch;
        in->rate = w.cc->sample_rate;
        in->bps = g_float ? 4 : 2;
        if (w.cc->ch_layout.order == AV_CHANNEL_ORDER_NATIVE) in->mask = (int)w.cc->ch_layout.u.mask;
        const AVDictionaryEntry *e = NULL;
        while (tg.n < MAX_TAGS && (e = av_dict_iterate(w.fmt->metadata, e))) {
            const char *key = !strcasecmp(e->key, "WM/Year") ? "year" : !strcasecmp(e->key, "WM/Conductor") ? "conductor" : e->key;
            if (!strncasecmp(key, "WM/", 3) || !strcasecmp(e->key, "encoder") || !*e->value) continue;
            tg.t = realloc(tg.t, sizeof(struct tag) * (tg.n + 1));
            tg.t[tg.n].key = strdup(key);
            tg.t[tg.n].val = strdup(e->value);
            tg.n++;
        }
        wma_close(&w);
        struct stat st;
        if (in->channels < 1 || in->channels > 8 || in->rate <= 0 || in->rate > 1536000 || stat(op, &st)) { tags_free(&tg); free(in); return NULL; }
        in->frames = wma_length(src, op, &st, in->channels);
        if (in->frames <= 0) { tags_free(&tg); free(in); return NULL; }
        if (build_wav(in, &tg)) {
            logmsg("audio-format-vfs: refused, longer than a WAV file can hold (4 GiB; format = s16 halves the size): %s", src);
            tags_free(&tg); free(in); return NULL;
        }
    } else if (ends_with(src, ".wv")) {
        char err[128] = "";
        WavpackContext *w = WavpackOpenFileInput(op, err, OPEN_DSD_NATIVE | OPEN_ALT_TYPES, 0);
        if (!w) { logmsg("audio-format-vfs: wavpack open %s: %s", src, err); free(in); return NULL; }
        int q = WavpackGetQualifyMode(w);
        if (!(q & QMODE_DSD_AUDIO)) { WavpackCloseFile(w); free(in); return NULL; } /* PCM: not yet */
        in->kind = K_WV_DSF;
        in->channels = WavpackGetNumChannels(w);
        in->mask = WavpackGetChannelMask(w);
        in->rate = (int)WavpackGetNativeSampleRate(w);
        in->frames = WavpackGetNumSamples64(w);
        WavpackCloseFile(w);
        if (in->frames <= 0) { free(in); return NULL; }
        if (wv_start_damaged(op, in->frames)) {
            logmsg("audio-format-vfs: refused damaged WavPack file (its first block can't be used): %s", src);
            free(in); return NULL;
        }
        ape_read(op, &tg);
        if (build_dsf(in, &tg)) { logmsg("audio-format-vfs: no DSF layout for %d ch: %s", in->channels, src); tags_free(&tg); free(in); return NULL; }
    } else {
        free(in);
        return NULL;
    }
    tags_free(&tg);
    return in;
}

/* ------------------------------------------------------------------ staying inside the sources */

static int under(const char *a, const char *b)     /* a == b or a inside b */
{
    size_t n = strlen(b);
    return !strcmp(b, "/") || (!strncmp(a, b, n) && (a[n] == 0 || a[n] == '/'));
}


/* The kernel's own name for an open file. Used for both sides of every comparison (realpath() would
 * keep the spelling asked for on a case-insensitive filesystem). */
static int fd_name(int fd, char *out, size_t len)
{
    char l[64];
    snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, out, len - 1);
    if (n <= 0) return -1;
    out[n] = 0;
    return 0;
}

static int real_name(const char *path, char *out, size_t len)
{
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) return -1;
    int r = fd_name(fd, out, len), e = errno;
    close(fd);
    errno = e;
    return r;
}

/* A real name inside one of the sources? The mount is served as root to every user, so a symlink
 * in a source must not lead out of it: whoever may write there could read any file that way. */
static int real_inside(const char *real)          /* 1 yes, 0 no, -1 a source can't be looked up */
{
    char rs[PATH_MAX];
    int res = 0;
    for (int i = 0; i < g_nsrc; i++) {
        if (real_name(g_src[i].path, rs, sizeof rs)) res = -1;
        else if (under(real, rs)) return 1;
    }
    if (res < 0) errno = EIO;
    return res;
}

static int fd_inside(int fd)
{
    char r[PATH_MAX];
    return fd_name(fd, r, sizeof r) ? -1 : real_inside(r);
}

/* Said once per path: the reason why something is hidden or fails although it is there. */
static void log_denied(const char *path, int e)
{
    static char *told[256];
    static int n;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (e != EACCES && e != EPERM) return;
    pthread_mutex_lock(&mu);
    int i = 0;
    while (i < n && strcmp(told[i], path)) i++;
    if (i == n && n < 256 && (told[n] = strdup(path))) {
        n++;
        logmsg("audio-format-vfs: %s: %s (the source must be readable for the user this runs as)", path, strerror(e));
    }
    pthread_mutex_unlock(&mu);
}

/* opendir() that checks the folder it really got: the path may have been swapped for a link since. */
static DIR *open_folder(const char *path)
{
    DIR *d = opendir(path);
    if (!d) { int e = errno; log_denied(path, e); errno = e; return NULL; }
    int in = fd_inside(dirfd(d));
    if (in > 0) return d;
    closedir(d);
    errno = in < 0 ? EIO : ENOENT;
    return NULL;
}

static int inside(const char *path)               /* 1 yes, 0 no, -1 can't tell (errno) */
{
    char r[PATH_MAX];
    if (real_name(path, r, sizeof r)) return -1;
    return real_inside(r);
}

/* Is path on a mount of this program (ours or another instance's)? */
static int on_our_mount(const char *path)
{
    FILE *f = fopen("/proc/self/mountinfo", "re");
    if (!f) return 1;                            /* can't tell: don't follow */
    char line[8192], type[80];
    int hit = 0;
    snprintf(type, sizeof type, " - fuse.%s ", g_prog);
    while (!hit && fgets(line, sizeof line, f)) {
        if (!strstr(line, type)) continue;
        char *sv = NULL, *tok = strtok_r(line, " ", &sv);
        for (int i = 0; tok && i < 4; i++) tok = strtok_r(NULL, " ", &sv);
        if (!tok) continue;
        char mp[PATH_MAX]; size_t k = 0;
        for (const char *c = tok; *c && k + 1 < sizeof mp; c++) {
            if (c[0] == '\\' && c[1] >= '0' && c[1] <= '7' && c[2] && c[3]) {
                mp[k++] = (char)((c[1] - '0') * 64 + (c[2] - '0') * 8 + (c[3] - '0'));
                c += 3;
            } else mp[k++] = *c;
        }
        mp[k] = 0;
        hit = under(path, mp);
    }
    fclose(f);
    return hit;
}

/* Does this entry's symlink lead (at any step) onto a mount of ours? Following it could make us wait
 * for ourselves, for good: the kernel holds the folder we are looking into. So it is found out by
 * reading the links one by one, never by following them. The entry's folder has been checked before. */
static int unsafe_link(const char *path)
{
    struct stat ls;
    if (lstat(path, &ls) || !S_ISLNK(ls.st_mode)) return 0;
    char cur[PATH_MAX], rest[PATH_MAX], next[PATH_MAX], buf[PATH_MAX];
    snprintf(buf, sizeof buf, "%s", path);
    char *sl = strrchr(buf, '/');
    if (!sl) return 1;
    snprintf(rest, sizeof rest, "%s", sl + 1);
    if (sl == buf) sl[1] = 0; else *sl = 0;
    if (real_name(buf, cur, sizeof cur)) return 0;
    for (int links = 0; *rest;) {
        size_t n = strcspn(rest, "/");
        char comp[NAME_MAX + 1];
        if (n > NAME_MAX) return 1;
        memcpy(comp, rest, n); comp[n] = 0;
        memmove(rest, rest + n + (rest[n] == '/'), strlen(rest + n + (rest[n] == '/')) + 1);
        if (!*comp || !strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) {
            sl = strrchr(cur, '/');
            if (sl == cur) cur[1] = 0; else *sl = 0;
            continue;
        }
        if (snprintf(next, sizeof next, "%s/%s", strcmp(cur, "/") ? cur : "", comp) >= (int)sizeof next) return 1;
        if (on_our_mount(next)) return 1;
        if (lstat(next, &ls)) return 0;                      /* leads nowhere: stat() will say so */
        if (!S_ISLNK(ls.st_mode)) { snprintf(cur, sizeof cur, "%s", next); continue; }
        if (++links > 40) return 1;
        ssize_t l = readlink(next, buf, sizeof buf - 1);
        if (l <= 0) return 1;
        buf[l] = 0;
        if (snprintf(next, sizeof next, "%s/%s", buf, rest) >= (int)sizeof next) return 1;
        snprintf(rest, sizeof rest, "%s", next);
        if (*buf == '/') strcpy(cur, "/");
    }
    return 0;
}

/* An entry of a folder that is itself inside: only a symlink can lead out. */
enum link { L_ERROR = -1, L_PLAIN, L_INSIDE, L_OUTSIDE };
static enum link link_kind(const char *path)
{
    struct stat ls;
    if (lstat(path, &ls)) return L_ERROR;
    if (!S_ISLNK(ls.st_mode)) return L_PLAIN;
    int in = inside(path);
    return in < 0 ? L_ERROR : in ? L_INSIDE : L_OUTSIDE;
}

/* Opens a source file and judges what was really opened (the path may have been swapped since it was
 * resolved): a regular file inside a source. Returns the fd or -errno. */
static int open_source(const char *src, struct stat *st, int confined)
{
    int fd = open_regular(src, st, confined ? fd_inside : NULL);
    if (fd >= 0) return fd;
    int e = errno;
    log_denied(src, e);
    return -e;
}

struct fdpath { char p[48]; };
static struct fdpath fd_path(int fd)
{
    struct fdpath f;
    snprintf(f.p, sizeof f.p, "/proc/self/fd/%d", fd);
    return f;
}

/* In-memory info cache, keyed by source path; entries are checked against size + mtime. */
struct centry { char *path; off_t size; struct timespec mtime; struct info *info; int checked, hopeless; time_t failed; struct centry *next; };
#define FAILED_RETRY 30     /* s: a file that could not be opened is not probed again before that */
/* Set by probe() when only another version of the file could help. Trying again would also cost memory
 * each time: libopusfile 0.12 leaks the tags of a chained stream that it then can't open. */

static time_t mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

#define CBUCKETS 4096
static struct centry *g_ctab[CBUCKETS];
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;

static unsigned hash_str(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static struct centry *find_entry(unsigned b, const char *src, const struct stat *st)
{
    for (struct centry *e = g_ctab[b]; e; e = e->next)
        if (!strcmp(e->path, src) && e->size == st->st_size &&
            e->mtime.tv_sec == st->st_mtim.tv_sec && e->mtime.tv_nsec == st->st_mtim.tv_nsec) return e;
    return NULL;
}

/* Returns a private copy-free pointer that stays valid until the entry is replaced; callers
 * hold g_cmu only during lookup and use the info read-only (entries are never freed while
 * the filesystem runs; a changed file gets a new entry).
 * fd: the opened source file, or -1 (then it is opened here if needed). */
static struct info *get_info(const char *src, const struct stat *st, int fd, int **checked)
{
    unsigned b = hash_str(src) % CBUCKETS;
    pthread_mutex_lock(&g_cmu);
    struct centry *e = find_entry(b, src, st);
    if (e && (e->info || e->hopeless || mono() - e->failed < FAILED_RETRY)) {
        struct info *in = e->info;
        if (checked) *checked = &e->checked;
        pthread_mutex_unlock(&g_cmu);
        return in;
    }
    pthread_mutex_unlock(&g_cmu);
    struct stat fs;
    int own = fd < 0 ? open_source(src, &fs, 1) : -1;
    if (fd < 0 && own < 0) return NULL;        /* not remembered: may be a passing error */
    struct info *in = probe(src, fd_path(fd < 0 ? own : fd).p);
    if (own >= 0) close(own);
    pthread_mutex_lock(&g_cmu);
    e = find_entry(b, src, st);
    if (!e) {
        e = calloc(1, sizeof *e);
        e->path = strdup(src);
        e->size = st->st_size;
        e->mtime = st->st_mtim;
        e->next = g_ctab[b];
        g_ctab[b] = e;
    }
    if (e->info) info_free(in);                /* another thread was first: keep the one in use */
    else { e->info = in; e->failed = mono(); e->hopeless = !in && t_hopeless; }
    in = e->info;
    if (checked) *checked = &e->checked;
    pthread_mutex_unlock(&g_cmu);
    return in;
}

/* ------------------------------------------------------------------ damage check (Musepack) */

/* Runs "mpcdec -c". 0 = fine, 1 = damaged (also when the file crashes it), 2 = can't be run,
 * 3 = killed from outside. */
static int run_mpcdec(const char *src)
{
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *argv[] = { "nice", "-n", "10", (char *)g_mpcdec, "-c", (char *)src, NULL };
    pid_t pid;
    int rc = posix_spawnp(&pid, "nice", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc) return 2;
    int status, w;
    while ((w = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    if (w < 0) return 3;
    if (WIFSIGNALED(status)) {
        int sg = WTERMSIG(status);
        return sg == SIGSEGV || sg == SIGBUS || sg == SIGABRT || sg == SIGFPE || sg == SIGILL ? 1 : 3;
    }
    if (WEXITSTATUS(status) == 126 || WEXITSTATUS(status) == 127) return 2;
    return WEXITSTATUS(status) != 0;
}

/* "mpcdec -c" checks the whole stream out of process; the result is cached on disk so a
 * damaged file is refused at open (EIO) without decoding it in this process. */
static int check_file(const char *src, int fd, const struct stat *st)
{
    if (!ends_with(src, ".mpc")) return 0;
    char cpath[1200];
    cache_file(src, st, "check", cpath, sizeof cpath);
    char line[16] = "";
    FILE *f = fopen(cpath, "r");
    if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    if (!strncmp(line, "ok", 2)) return 0;
    if (!strncmp(line, "bad", 3)) return -1;
    char op[64];                               /* our fd, as the child process sees it */
    snprintf(op, sizeof op, "/proc/%d/fd/%d", (int)getpid(), fd);
    int r = run_mpcdec(op);
    if (r == 1) r = run_mpcdec(op);           /* twice: a passing read error must not be remembered */
    if (r == 2) {
        static int warned;
        if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED)) logmsg("audio-format-vfs: cannot run nice/%s (musepack-tools installed?): Musepack files are served unchecked", g_mpcdec);
        return 1;                              /* unchecked: neither cached nor remembered */
    }
    if (r == 3) { logmsg("audio-format-vfs: check of %s was interrupted (not cached)", src); return -1; }
    if (!settled(op, st)) {
        if (r) logmsg("audio-format-vfs: refused for now, still being written or damaged: %s", src);
        return r ? -1 : 1;
    }
    if (r) {                                   /* damaged, or a read error? cache only the former */
        char rb[65536];
        ssize_t k;
        for (off_t o = 0; (k = pread(fd, rb, sizeof rb, o)) > 0; o += k) {}
        if (k < 0) { logmsg("audio-format-vfs: read error in %s (not cached)", src); return -1; }
    }
    mkdir(g_cache, 0755);
    f = fopen(cpath, "w");
    if (f) { fputs(r ? "bad\n" : "ok\n", f); fclose(f); }
    if (r) logmsg("audio-format-vfs: refused damaged file (mpcdec -c failed): %s", src);
    return r ? -1 : 0;
}

/* ------------------------------------------------------------------ open handles, decoding */

#define MPC_BUF (MPC_DECODER_BUFFER_LENGTH)

static const unsigned char *bitrev(void)
{
    static unsigned char r[256];
    static int done;
    if (!done) {
        for (int i = 0; i < 256; i++) {
            int v = i, o = 0;
            for (int b = 0; b < 8; b++) { o = (o << 1) | (v & 1); v >>= 1; }
            r[i] = (unsigned char)o;
        }
        done = 1;
    }
    return r;
}

struct handle {
    pthread_mutex_t mu;
    char *src;                       /* name, for messages */
    int fd; char op[48];             /* the source file, opened once; decoders open it through op */
    struct stat st;                  /* as it was then */
    struct info *in;
    /* Musepack */
    mpc_reader rd; int rd_open;
    mpc_demux *demux;
    int64_t pos;                     /* next sample/byte the decoder will return */
    float *fbuf, *tmp;               /* FBUF_SAMPLES * channels (WAV order / decoder order) */
    /* Opus */
    OggOpusFile *of;
    int64_t run_start;               /* Opus: first sample of the segment being decoded */
    struct { float **data; int *cap; int64_t *start; int *n; int head, count, max; int64_t total, budget; } ring;   /* Musepack, WMA: recent frames */
    /* WMA */
    struct wmadec wma; int wma_open;
    /* WavPack */
    WavpackContext *wv;
    int32_t *unpack;                 /* DSF_BLOCK * channels */
    /* last decoded block, already in output byte layout */
    unsigned char *blk;
    int64_t blk_start; int blk_count; /* MPC: sample range; WV: group index in blk_start */
};

static void handle_free(struct handle *h)
{
    if (h->demux) mpc_demux_exit(h->demux);
    if (h->rd_open) mpc_reader_exit_stdio(&h->rd);
    if (h->wv) WavpackCloseFile(h->wv);
    if (h->of) op_free(h->of);
    if (h->wma_open) wma_close(&h->wma);
    free(h->fbuf);
    free(h->tmp);
    for (int i = 0; h->ring.data && i < h->ring.max; i++) free(h->ring.data[i]);
    free(h->ring.data); free(h->ring.cap); free(h->ring.start); free(h->ring.n);
    free(h->unpack);
    free(h->blk);
    if (h->fd >= 0) close(h->fd);
    free(h->src);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

/* The buffers and the size we announced fit the file as it was at open. Before a decoder (re)opens it:
 * still the same? (Each opener also compares the channels itself: times can be forged.) */
static int unchanged(struct handle *h)
{
    struct stat st;
    return !fstat(h->fd, &st) && st.st_size == h->st.st_size && st.st_mtim.tv_sec == h->st.st_mtim.tv_sec &&
           st.st_mtim.tv_nsec == h->st.st_mtim.tv_nsec;
}

static OggOpusFile *opus_open(struct handle *h)
{
    int err = 0;
    OggOpusFile *of = unchanged(h) ? op_open_file(h->op, &err) : NULL;
    for (int i = 0; of && i < op_link_count(of); i++)
        if (op_channel_count(of, i) != h->in->channels) { op_free(of); of = NULL; }
    return of;
}

/* h->fbuf holds n samples (interleaved, WAV order) starting at `start`: convert into h->blk. */
static void finish_block(struct handle *h, int64_t start, int n)
{
    int cnt = n * h->in->channels;
    if (g_float) {
        memcpy(h->blk, h->fbuf, (size_t)cnt * 4);
    } else {
        int16_t *o = (int16_t *)h->blk;
        for (int i = 0; i < cnt; i++) {
            long s = lrintf(h->fbuf[i] * 32768.0f);
            o[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
        }
    }
    h->blk_start = start;
    h->blk_count = n;
}

#define FWD_LIMIT_PCM (5LL * 48000)

/* Opus decoding is not bit-identical after a seek (the decoder state is rebuilt from pre-roll),
 * so a sample would differ depending on how it was reached (and the kernel's read-ahead makes
 * reads arrive out of order). Deterministic instead: the stream is cut into fixed segments of
 * OPUS_SEGMENT samples, and every segment is always decoded from its own start: a fresh open
 * for the first, op_pcm_seek() to its start for all others, also when reading straight through. */
#define OPUS_SEGMENT (4LL * 48000)
#define OPUS_WARMUP  (1LL * 48000)    /* decoded and dropped before each segment (not the first) */

static int opus_load(struct handle *h, int64_t sample)
{
    int ch = h->in->channels;
    int64_t seg = sample - sample % OPUS_SEGMENT, seg_end = seg + OPUS_SEGMENT;
    if (!h->of || h->run_start != seg || sample < h->pos) {
        if (seg == 0) {
            if (h->of) op_free(h->of);
            if (!(h->of = opus_open(h))) return -EIO;
        } else {
            if (!h->of && !(h->of = opus_open(h))) return -EIO;
            /* warm-up: start OPUS_WARMUP before the segment and drop that part, so the decoder
             * state at the segment start is that of a straight decode (bit-identical for music in our
             * tests; for low-bitrate speech up to 0.006 apart, but always the same bytes) */
            int64_t at = seg - OPUS_WARMUP;
            /* op_pcm_seek() keeps the decoder state when the target is less than 90 ms ahead: start over
             * then, or the bytes would depend on what was read before */
            int64_t tell = op_pcm_tell(h->of);       /* its own position: h->pos differs in a damaged file */
            if (at >= tell && at - tell <= 90 * 48 && op_pcm_seek(h->of, 0)) return -EIO;
            if (op_pcm_seek(h->of, at)) return -EIO;
            for (int64_t left = OPUS_WARMUP; left > 0;) {
                int k = op_read_float(h->of, h->tmp, (int)(left < FBUF_SAMPLES ? left : FBUF_SAMPLES) * ch, NULL);
                if (k == 0) break;            /* past the end of what there is, see below */
                if (k < 0) return -EIO;
                left -= k;
                if (left < 0) return -EIO;    /* cannot happen: reads never exceed the request */
            }
        }
        h->pos = seg;
        h->run_start = seg;
    }
    for (;;) {
        float *dst = h->in->has_remap ? h->tmp : h->fbuf;
        int n = op_read_float(h->of, dst, FBUF_SAMPLES * ch, NULL);
        if (n < 0) return -EIO;
        if (n == 0) {
            /* ended before the length its positions announce: some encoders' page positions skip ahead by a
             * frame now and then. Players just end there; the announced rest is silence. (A cut file
             * announces less, a hole in the stream is an error.) */
            n = FBUF_SAMPLES;
            memset(dst, 0, sizeof(float) * (size_t)n * ch);
        }
        int64_t start = h->pos;
        h->pos += n;
        if (start + n > seg_end) n = (int)(seg_end - start);           /* the rest belongs to the next segment */
        if (start + n > h->in->frames) n = (int)(h->in->frames - start);
        if (n <= 0) return -EIO;
        if (sample < start + n) {
            if (h->in->has_remap)
                for (int i = 0; i < n; i++)
                    for (int c = 0; c < ch; c++)
                        h->fbuf[(size_t)i * ch + c] = h->tmp[(size_t)i * ch + h->in->remap[c]];
            finish_block(h, start, n);
            return 0;
        }
        if (h->pos >= seg_end) return -EIO;         /* cannot happen: sample < seg_end */
    }
}

/* Recent decoded frames per open file (Musepack, WMA: formats that are never seeked), so the
 * kernel's slightly out-of-order reads don't make the decoder start again from the top. */
#define RING_SECONDS 12

#define RING_SLOTS 4096                /* upper bound; the budget in samples decides */

static int ring_init(struct handle *h)
{
    if (h->ring.data) return 0;
    h->ring.max = RING_SLOTS;
    h->ring.budget = (int64_t)h->in->rate * RING_SECONDS;
    h->ring.data = calloc(RING_SLOTS, sizeof(float *));
    h->ring.cap = calloc(RING_SLOTS, sizeof(int));
    h->ring.start = calloc(RING_SLOTS, sizeof(int64_t));
    h->ring.n = calloc(RING_SLOTS, sizeof(int));
    if (h->ring.data && h->ring.cap && h->ring.start && h->ring.n) return 0;
    free(h->ring.data); free(h->ring.cap); free(h->ring.start); free(h->ring.n);
    memset(&h->ring, 0, sizeof h->ring);
    return -1;
}

/* Only the slots in use hold a buffer: a dropped frame gives its memory back, or every file played
 * would end up holding all RING_SLOTS frames. */
static void ring_drop_oldest(struct handle *h)
{
    int o = (h->ring.head - h->ring.count + h->ring.max) % h->ring.max;
    free(h->ring.data[o]);
    h->ring.data[o] = NULL;
    h->ring.cap[o] = 0;
    h->ring.total -= h->ring.n[o];
    h->ring.count--;
}

static void ring_clear(struct handle *h)
{
    while (h->ring.count > 0) ring_drop_oldest(h);
    h->ring.total = 0;
}

static int ring_get(struct handle *h, int64_t sample)
{
    for (int k = 0; k < h->ring.count; k++) {
        int slot = (h->ring.head - 1 - k + h->ring.max) % h->ring.max;
        if (sample >= h->ring.start[slot] && sample < h->ring.start[slot] + h->ring.n[slot]) {
            memcpy(h->fbuf, h->ring.data[slot], sizeof(float) * (size_t)h->ring.n[slot] * h->in->channels);
            finish_block(h, h->ring.start[slot], h->ring.n[slot]);
            return 1;
        }
    }
    return 0;
}

static int ring_put(struct handle *h, int64_t start, int n)
{
    if (h->ring.count == h->ring.max) ring_drop_oldest(h);
    int slot = h->ring.head, need = n * h->in->channels;
    if (h->ring.cap[slot] < need) {
        float *d = realloc(h->ring.data[slot], sizeof(float) * (size_t)need);
        if (!d) return -1;
        h->ring.data[slot] = d;
        h->ring.cap[slot] = need;
    }
    memcpy(h->ring.data[slot], h->fbuf, sizeof(float) * (size_t)need);
    h->ring.start[slot] = start;
    h->ring.n[slot] = n;
    h->ring.head = (slot + 1) % h->ring.max;
    h->ring.count++;
    h->ring.total += n;
    while (h->ring.count > 1 && h->ring.total > h->ring.budget) ring_drop_oldest(h);   /* about RING_SECONDS */
    return 0;
}

static int wma_load(struct handle *h, int64_t sample)
{
    if (ring_init(h)) return -EIO;
    if (ring_get(h, sample)) return 0;
    if (h->wma_open && sample < h->pos) { wma_close(&h->wma); h->wma_open = 0; }   /* back: decode from the start */
    if (!h->wma_open) {
        if (!unchanged(h) || wma_open(&h->wma, h->op)) return -EIO;
        h->wma_open = 1;
        if (h->wma.ch != h->in->channels) return -EIO;
        h->pos = 0;
        ring_clear(h);
    }
    for (;;) {
        int n = wma_next(&h->wma, h->fbuf, FBUF_SAMPLES);
        if (n <= 0) return -EIO;
        int64_t start = h->pos;
        h->pos += n;
        if (start + n > h->in->frames) n = (int)(h->in->frames - start);
        if (n <= 0) return -EIO;
        if (ring_put(h, start, n)) return -EIO;
        if (sample < start + n) { finish_block(h, start, n); return 0; }
    }
}

/* Musepack: libmpcdec's output after mpc_demux_seek_sample() is not bit-identical to a straight
 * decode, and unlike Opus it does not converge after a warm-up (even with a 1 s warm-up,
 * thousands of values per track differ; part of the decoder state builds up over the whole stream). So Musepack is never seeked: a jump backwards decodes again from the start
 * (libmpcdec runs at ~900x real time: 0.3 s for a 5-minute track); the frame ring above keeps
 * the kernel's slightly out-of-order reads from triggering that. */

static int mpc_open(struct handle *h)
{
    if (h->demux) { mpc_demux_exit(h->demux); h->demux = NULL; }
    if (h->rd_open) { mpc_reader_exit_stdio(&h->rd); h->rd_open = 0; }
    if (!unchanged(h) || mpc_reader_init_stdio(&h->rd, h->op) != MPC_STATUS_OK) return -EIO;
    h->rd_open = 1;
    pthread_mutex_lock(&g_initmu);      /* first init builds shared tables */
    h->demux = mpc_demux_init(&h->rd);
    pthread_mutex_unlock(&g_initmu);
    h->pos = 0;
    ring_clear(h);
    if (!h->demux) return -EIO;
    mpc_streaminfo si;
    mpc_demux_get_info(h->demux, &si);
    return (int)si.channels == h->in->channels ? 0 : -EIO;
}

static int mpc_load(struct handle *h, int64_t sample)
{
    if (ring_init(h)) return -EIO;
    if (ring_get(h, sample)) return 0;                 /* already decoded and still in the ring */
    if (!h->demux || sample < h->pos)
        if (mpc_open(h)) return -EIO;          /* behind the decoder: start again from the top */
    for (;;) {
        mpc_frame_info fi;
        memset(&fi, 0, sizeof fi);
        fi.buffer = h->fbuf;
        if (mpc_demux_decode(h->demux, &fi) != MPC_STATUS_OK) return -EIO;
        if (fi.bits == -1) return -EIO;          /* ended before the expected length */
        if (fi.samples == 0) continue;
        int n = (int)fi.samples;
        if (n > MPC_FRAME_LENGTH) return -EIO;
        int64_t start = h->pos;
        h->pos += n;
        if (start + n > h->in->frames) n = (int)(h->in->frames - start);
        if (n <= 0) return -EIO;
        if (ring_put(h, start, n)) return -EIO;
        if (sample < start + n) { finish_block(h, start, n); return 0; }
    }
}

/* Decode the block holding `sample` (any WAV kind). */
static int pcm_load(struct handle *h, int64_t sample)
{
    if (h->blk_count > 0 && sample >= h->blk_start && sample < h->blk_start + h->blk_count) return 0;
    int rc;
    switch (h->in->kind) {
    case K_MPC_WAV: rc = mpc_load(h, sample); break;
    case K_OPUS_WAV: rc = opus_load(h, sample); break;
    case K_WMA_WAV: rc = wma_load(h, sample); break;
    default: rc = -EIO;
    }
    if (rc) {
        /* after an error the decoder's position no longer matches h->pos: drop all state, so a later
         * read on this handle starts clean instead of serving audio from the wrong place */
        if (h->demux) { mpc_demux_exit(h->demux); h->demux = NULL; }
        if (h->rd_open) { mpc_reader_exit_stdio(&h->rd); h->rd_open = 0; }
        if (h->of) { op_free(h->of); h->of = NULL; }
        if (h->wma_open) { wma_close(&h->wma); h->wma_open = 0; }
        h->pos = 0;
        h->run_start = -1;
        h->blk_count = 0;
        ring_clear(h);
    }
    return rc;
}

static int wv_load_inner(struct handle *h, int64_t group);

static int wv_load(struct handle *h, int64_t group)
{
    int rc = wv_load_inner(h, group);
    if (rc) {                                   /* same as pcm_load: no stale decoder position */
        if (h->wv) { WavpackCloseFile(h->wv); h->wv = NULL; }
        h->pos = 0;
        h->blk_count = 0;
    }
    return rc;
}

static int wv_load_inner(struct handle *h, int64_t group)
{
    if (h->blk_count > 0 && h->blk_start == group) return 0;
    int ch = h->in->channels;
    if (!h->wv) {
        char err[128] = "";
        h->wv = unchanged(h) ? WavpackOpenFileInput(h->op, err, OPEN_DSD_NATIVE | OPEN_ALT_TYPES, 0) : NULL;
        if (!h->wv || WavpackGetNumChannels(h->wv) != ch || !(WavpackGetQualifyMode(h->wv) & QMODE_DSD_AUDIO)) return -EIO;
        h->pos = 0;
    }
    /* libwavpack fills a damaged part with silence and only counts it: that is an I/O error here.
     * Counted from before the seek, which already decodes the start of the block it lands in. */
    int errors = WavpackGetNumErrors(h->wv);
    int64_t first = group * DSF_BLOCK;
    if (first != h->pos) {
        if (!WavpackSeekSample64(h->wv, first)) return -EIO;
        h->pos = first;
    }
    int want = (int)(h->in->frames - first < DSF_BLOCK ? h->in->frames - first : DSF_BLOCK);
    int got = 0;
    while (got < want) {
        uint32_t n = WavpackUnpackSamples(h->wv, h->unpack + (size_t)got * ch, (uint32_t)(want - got));
        if (!n) return -EIO;
        got += (int)n;
        h->pos += n;
    }
    if (WavpackGetNumErrors(h->wv) != errors) return -EIO;
    const unsigned char *rev = bitrev();
    memset(h->blk, 0, (size_t)DSF_BLOCK * ch);
    for (int c = 0; c < ch; c++) {
        unsigned char *o = h->blk + (size_t)c * DSF_BLOCK;
        for (int j = 0; j < want; j++)
            o[j] = rev[(unsigned char)h->unpack[(size_t)j * ch + c]];  /* MSB first -> DSF LSB first */
    }
    h->blk_start = group;
    h->blk_count = 1;
    return 0;
}

static int handle_read(struct handle *h, char *out, size_t size, off_t off)
{
    struct info *in = h->in;
    size_t total = 0;
    uint64_t data_end = in->header_len + in->data_len;
    while (size > 0 && (uint64_t)off < in->total) {
        size_t n;
        if ((uint64_t)off < in->header_len) {
            n = in->header_len - (size_t)off;
            if (n > size) n = size;
            memcpy(out, in->header + off, n);
        } else if ((uint64_t)off < data_end) {
            uint64_t rel = (uint64_t)off - in->header_len;
            if (in->kind != K_WV_DSF) {
                int ba = in->channels * in->bps;
                int64_t sample = (int64_t)(rel / (uint64_t)ba);
                int rc = pcm_load(h, sample);
                if (rc) return rc;
                size_t inblk = (size_t)(sample - h->blk_start) * ba + rel % (uint64_t)ba;
                n = (size_t)h->blk_count * ba - inblk;
                if (n > size) n = size;
                if (n > data_end - (uint64_t)off) n = (size_t)(data_end - (uint64_t)off);
                memcpy(out, h->blk + inblk, n);
            } else {
                size_t gsize = (size_t)DSF_BLOCK * in->channels;
                int64_t group = (int64_t)(rel / gsize);
                int rc = wv_load(h, group);
                if (rc) return rc;
                size_t ing = (size_t)(rel % gsize);
                n = gsize - ing;
                if (n > size) n = size;
                memcpy(out, h->blk + ing, n);
            }
        } else {
            size_t rel = (size_t)((uint64_t)off - data_end);
            n = in->trailer_len - rel;
            if (n > size) n = size;
            memcpy(out, in->trailer + rel, n);
        }
        out += n; off += (off_t)n; size -= n; total += n;
    }
    return (int)total;
}

/* ------------------------------------------------------------------ folder index */

/* Set of source folders (absolute paths) that contain presented files, directly or below.
 * Rebuilt by a background thread every g_rescan seconds. */
struct seen { char *p; struct timespec m; };   /* a folder the walk visited, and its mtime then */
struct index { char **dirs; size_t n, cap; struct seen *seen; size_t ns, scap; };
static struct index *g_idx;              /* swapped under g_idxlock; read atomically for the "built yet?" test */
/* folders walked live between rebuilds: those that hold presented files, and all of them with their mtime
 * (sorted), so that a large folder with nothing to show is walked once, not at every lookup */
static struct index g_live;
static pthread_mutex_t g_livemu = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t g_idxlock = PTHREAD_RWLOCK_INITIALIZER;

static void idx_add(struct index *x, const char *p)
{
    if (x->n == x->cap) { x->cap = x->cap ? x->cap * 2 : 1024; x->dirs = realloc(x->dirs, x->cap * sizeof(char *)); }
    x->dirs[x->n++] = strdup(p);
}

static void idx_seen(struct index *x, const char *p, struct timespec m)
{
    if (x->ns == x->scap) { x->scap = x->scap ? x->scap * 2 : 1024; x->seen = realloc(x->seen, x->scap * sizeof(struct seen)); }
    x->seen[x->ns].p = strdup(p);
    x->seen[x->ns].m = m;
    x->ns++;
}

static int cmpseen(const void *a, const void *b) { return strcmp(((const struct seen *)a)->p, ((const struct seen *)b)->p); }

struct anc { dev_t dev; ino_t ino; };

#define W_FOUND 1
#define W_INCOMPLETE 2      /* something below could not be read: "nothing here" must not be remembered */

/* Folder symlinks followed one inside the other. More has no use, and folders that all link to each
 * other would otherwise multiply into an endless number of paths. */
#define MAX_LINKS 2

static int walk_chain(struct index *x, const char *dir, int depth, int links, struct anc *chain)
{
    if (depth > 32) return 0;
    struct stat ds;
    if (stat(dir, &ds)) return entry_gone(errno) ? 0 : W_INCOMPLETE;
    for (int i = 0; i < depth; i++)                   /* a symlink back to an ancestor: skip */
        if (chain[i].dev == ds.st_dev && chain[i].ino == ds.st_ino) return 0;
    chain[depth].dev = ds.st_dev;
    chain[depth].ino = ds.st_ino;
    DIR *d = open_folder(dir);
    if (!d) return entry_gone(errno) ? 0 : W_INCOMPLETE;
    int res = 0;
    struct dirent *e;
    char p[4096];
    while (errno = 0, (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (unsafe_link(p)) continue;
        if (stat(p, &st)) { if (!skip_entry(p)) res |= W_INCOMPLETE; continue; }
        enum link lk = link_kind(p);
        if (lk == L_ERROR && !skip_entry(p)) res |= W_INCOMPLETE;
        if (lk == L_ERROR || lk == L_OUTSIDE) continue;
        if (S_ISDIR(st.st_mode)) {
            if (lk == L_PLAIN || links < MAX_LINKS) res |= walk_chain(x, p, depth + 1, links + (lk == L_INSIDE), chain);
        } else if (S_ISREG(st.st_mode)) {
            if (!(res & W_FOUND) && is_target(p, e->d_name)) res |= W_FOUND;
        }
    }
    if (errno) res |= W_INCOMPLETE;
    closedir(d);
    if (res & W_FOUND) idx_add(x, dir);
    if (!(res & W_INCOMPLETE)) idx_seen(x, dir, ds.st_mtim);
    return res;
}

static int walk(struct index *x, const char *dir)
{
    struct anc chain[34];
    return walk_chain(x, dir, 0, 0, chain);
}

static int cmpstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int sources_there(void)
{
    struct stat st;
    for (int i = 0; i < g_nsrc; i++) if (stat(g_src[i].path, &st)) return 0;
    return 1;
}

static void index_free(struct index *x)
{
    for (size_t i = 0; i < x->n; i++) free(x->dirs[i]);
    for (size_t i = 0; i < x->ns; i++) free(x->seen[i].p);
    free(x->dirs); free(x->seen); free(x);
}

static void index_rebuild(void)
{
    if (!sources_there()) return;                /* offline: keep what we know until it is back */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct index *x = calloc(1, sizeof *x);
    for (int i = 0; i < g_nsrc; i++) walk(x, g_src[i].path);
    if (!sources_there()) { index_free(x); return; }     /* went away meanwhile */
    if (x->n) qsort(x->dirs, x->n, sizeof(char *), cmpstr);
    if (x->ns) qsort(x->seen, x->ns, sizeof(struct seen), cmpseen);
    pthread_rwlock_wrlock(&g_idxlock);
    struct index *old = g_idx;
    __atomic_store_n(&g_idx, x, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&g_idxlock);
    pthread_mutex_lock(&g_livemu);
    for (size_t i = 0; i < g_live.n; i++) free(g_live.dirs[i]);
    g_live.n = 0;
    for (size_t i = 0; i < g_live.ns; i++) free(g_live.seen[i].p);
    g_live.ns = 0;
    pthread_mutex_unlock(&g_livemu);
    if (old) index_free(old);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    static size_t last = (size_t)-1;
    if (x->n != last)
        logmsg("audio-format-vfs: index: %zu folders with supported files (%.1f s)", x->n,
               (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    last = x->n;
}

static int in_list(char **v, size_t n, const char *s)
{
    for (size_t i = 0; i < n; i++) if (!strcmp(v[i], s)) return 1;
    return 0;
}

static struct seen *seen_find(const struct index *x, const char *dir)
{
    struct seen key = { (char *)dir, { 0 } };
    return x->ns ? bsearch(&key, x->seen, x->ns, sizeof(struct seen), cmpseen) : NULL;
}

/* Does this source folder hold presented files (directly or below)? Uses the index; a folder
 * the last walk never saw (new since then) is walked live. One that
 * can't be read right now counts as yes: listing it then reports the error. */
static int idx_has(const char *dir)
{
    /* until the first index is built (a large or slow source), show folders without walking them:
     * listings stay fast, so a health probe doesn't time out; empty ones vanish after the build */
    if (!__atomic_load_n(&g_idx, __ATOMIC_ACQUIRE)) return 1;
    pthread_rwlock_rdlock(&g_idxlock);
    int r = 0, known_neg = 0;
    struct timespec then = { 0 };
    r = g_idx->n && bsearch(&dir, g_idx->dirs, g_idx->n, sizeof(char *), cmpstr) != NULL;
    if (!r) {
        struct seen *hit = seen_find(g_idx, dir);
        if (hit) { known_neg = 1; then = hit->m; }
    }
    pthread_rwlock_unlock(&g_idxlock);
    if (r) return 1;
    pthread_mutex_lock(&g_livemu);
    int lp = in_list(g_live.dirs, g_live.n, dir);
    struct seen *lh = seen_find(&g_live, dir);
    if (lh) { known_neg = 1; then = lh->m; }
    pthread_mutex_unlock(&g_livemu);
    if (lp) return 1;
    if (known_neg) {                     /* had nothing at the last walk: unchanged since? */
        struct stat st;
        if (stat(dir, &st)) return !entry_gone(errno);
        if ((st.st_mtim.tv_sec == then.tv_sec && st.st_mtim.tv_nsec == then.tv_nsec)) return 0;
    }
    struct index t = { 0 };
    r = walk(&t, dir);                   /* new or changed since the last index build */
    pthread_mutex_lock(&g_livemu);
    for (size_t i = 0; i < t.n; i++) if (!in_list(g_live.dirs, g_live.n, t.dirs[i])) idx_add(&g_live, t.dirs[i]);
    size_t sorted = g_live.ns;
    for (size_t i = 0; i < t.ns; i++) {
        struct index old = { .seen = g_live.seen, .ns = sorted };
        struct seen *h = seen_find(&old, t.seen[i].p);
        if (h) h->m = t.seen[i].m; else idx_seen(&g_live, t.seen[i].p, t.seen[i].m);
    }
    if (g_live.ns > sorted) qsort(g_live.seen, g_live.ns, sizeof(struct seen), cmpseen);
    pthread_mutex_unlock(&g_livemu);
    for (size_t i = 0; i < t.n; i++) free(t.dirs[i]);
    for (size_t i = 0; i < t.ns; i++) free(t.seen[i].p);
    free(t.dirs); free(t.seen);
    if (r & W_FOUND) logmsg("audio-format-vfs: new folder picked up before the next rescan: %s", dir);
    return r != 0;
}

/* A mount point inside a source (or a source inside the mount point) would make the index walk read
 * our own mount: every FUSE thread then waits for itself and the instance hangs for good. Compares
 * resolved paths (libfuse itself mounts on realpath(mount point)); when the mount point can't be
 * resolved, its parent is (it may be a stale mount; ExecStartPre unmounted it lazily). */
static char *resolve_mp(const char *mp)
{
    char *r = realpath(mp, NULL);
    if (r) return r;
    char *dup = strdup(mp), *slash = dup ? strrchr(dup, '/') : NULL;
    if (!dup) return NULL;
    const char *base = slash ? mp + (slash - dup) + 1 : mp;
    char *parent;
    if (!slash) parent = realpath(".", NULL);
    else { if (slash == dup) slash[1] = 0; else *slash = 0; parent = realpath(dup, NULL); }
    free(dup);
    if (!parent) return NULL;
    size_t need = strlen(parent) + strlen(base) + 2;
    char *full = malloc(need);
    if (full) snprintf(full, need, "%s%s%s", parent, strcmp(parent, "/") ? "/" : "", base);
    free(parent);
    return full;
}

static char *g_mount;                 /* the resolved mount point */
static int g_ready;                    /* the source has been looked at: requests may touch it */
static int g_refused;                  /* main() returns an error */
static time_t g_started;

static int overlaps(const char *src)
{
    if (!g_mount || (!under(g_mount, src) && !under(src, g_mount))) return 0;
    logmsg("audio-format-vfs: the mount point %s and the source %s overlap: choose a mount point outside the source", g_mount, src);
    return 1;
}

/* Before mounting: by name only. Touching a source on a dead share could block, and until we are
 * mounted the bare mount point looks like an empty folder. */
static int mount_in_source(int fargc, char **fargv)
{
    const char *mp = NULL;
    for (int i = 1; i < fargc && !mp; i++) {
        if (!strcmp(fargv[i], "-o")) i++;
        else if (fargv[i][0] != '-') mp = fargv[i];
    }
    if (!mp) return 0;                           /* FUSE reports the missing mount point */
    g_mount = resolve_mp(mp);
    for (int i = 0; i < g_nsrc; i++) if (overlaps(g_src[i].path)) return 1;
    return 0;
}

/* After mounting, in the index thread: the same with links resolved. 1 = go on, 0 = not there yet,
 * -1 = refused. */
static int source_check(void)
{
    for (int i = 0; i < g_nsrc; i++) {
        struct stat st;
        char *rs = realpath(g_src[i].path, NULL);
        if (!rs || stat(rs, &st)) {
            free(rs);
            return 0;
        }
        int bad = overlaps(rs);
        free(rs);
        if (!bad && !S_ISDIR(st.st_mode)) {
            logmsg("audio-format-vfs: source is not a folder: %s", g_src[i].path);
            bad = 1;
        }
        if (bad) return -1;
    }
    return 1;
}

/* May requests touch the source? Right after the start they wait a moment for the check. */
static int ready(void)
{
    while (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
        if (mono() - g_started > 30) return 0;       /* a disk may have to spin up, a share to connect */
        usleep(10000);
    }
    return 1;
}

/* First build right after mounting (until then every folder is shown), then every g_rescan s. */
static void *index_thread(void *arg)
{
    (void)arg;
    for (int told = 0, c; (c = source_check()) != 1;) {
        if (c < 0) { g_refused = 1; kill(getpid(), SIGTERM); return NULL; }
        if (!told) logmsg("audio-format-vfs: source not available, waiting for it: %s", g_src[0].path);
        told = 1;
        sleep(2);
    }
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    for (;;) {
        index_rebuild();
        sleep(__atomic_load_n(&g_idx, __ATOMIC_ACQUIRE) ? (unsigned)g_rescan : 10);     /* no index yet: source offline */
    }
    return NULL;
}

/* ------------------------------------------------------------------ path mapping */

enum ptype { P_NONE, P_ROOT, P_DIR, P_VIRT, P_IMAGE };

static int has_tracks(const char *dir);

/* Lookup failed with errno e: a definite "no such entry", or an I/O error? */
#define MISS(e) do { if (!entry_gone(e)) *err = EIO; return P_NONE; } while (0)

/* Folder symlinks and loops. The mount shows a symlinked folder as a plain folder, so a walker
 * can't see a loop. A folder symlink is hidden when its target is one of the folders it was reached
 * through (the realpath chain from the source root down to it) or contains one of them: that covers
 * a link to an ancestor and links pointing at each other (A/toB -> B, B/toA -> A). Symlinks to
 * other folders of the source work as usual; those leading out of it are hidden (link_kind). */
struct chain { char **p; int n, links; };

static void chain_free(struct chain *c)
{
    for (int i = 0; i < c->n; i++) free(c->p[i]);
    free(c->p);
    c->p = NULL; c->n = 0; c->links = 0;
}

static void chain_add(struct chain *c, const char *path)
{
    char *r = realpath(path, NULL);
    if (!r) return;
    c->p = realloc(c->p, sizeof(char *) * (c->n + 1));
    c->p[c->n++] = r;
}

static int link_loops(const char *link, const struct chain *c)
{
    struct stat ls;
    if (lstat(link, &ls) || !S_ISLNK(ls.st_mode)) return 0;
    if (unsafe_link(link)) return 1;
    if (c->links >= MAX_LINKS && !stat(link, &ls) && S_ISDIR(ls.st_mode)) return 1;
    char *t = realpath(link, NULL);
    if (!t) return 0;
    size_t l = strlen(t);
    int loop = l == 1;
    for (int i = 0; !loop && i < c->n; i++)
        if (!strncmp(c->p[i], t, l) && (c->p[i][l] == '/' || !c->p[i][l])) loop = 1;
    free(t);
    return loop;
}

/* Builds the chain for dir (source root .. dir). Returns -1 if the path itself runs through a loop. */
static int build_chain(const char *dir, const char *root, struct chain *c)
{
    char p[PATH_MAX];
    size_t rl = strlen(root);
    c->p = NULL; c->n = 0; c->links = 0;
    if (strncmp(dir, root, rl) || snprintf(p, sizeof p, "%s", dir) >= (int)sizeof p) return 0;
    chain_add(c, root);
    for (char *x = p + rl + 1; x <= p + strlen(dir) && x > p + rl; x++) {
        if (*x != '/' && *x) continue;
        char keep = *x;
        *x = 0;
        if (link_loops(p, c)) { *x = keep; return -1; }
        struct stat ls;
        if (!lstat(p, &ls) && S_ISLNK(ls.st_mode)) c->links++;
        chain_add(c, p);
        *x = keep;
        if (!keep) break;
    }
    return 0;
}

static int path_has_loop(const char *src, const char *root)
{
    struct chain c;
    int r = build_chain(src, root, &c);
    chain_free(&c);
    return r < 0;
}

/* Maps a mount path to its source. For virtual files, src gets the real file. On P_NONE, *err is
 * ENOENT, or EIO when the source could not be read. */
static enum ptype resolve_any(const char *path, char *src, size_t srclen, struct stat *st, int *root, int *err)
{
    char inner[4096];
    /* "/x/y" -> "/src/x/y" */
    if (snprintf(inner, sizeof inner, "/%s%s", g_src[0].name, strcmp(path, "/") ? path : "") >= (int)sizeof inner)
        return P_NONE;
    path = inner;
    if (!strcmp(path, "/")) return P_ROOT;
    const char *p = path + 1, *slash = strchr(p, '/');
    size_t nl = slash ? (size_t)(slash - p) : strlen(p);
    int s;
    for (s = 0; s < g_nsrc; s++)
        if (strlen(g_src[s].name) == nl && !strncmp(g_src[s].name, p, nl)) break;
    if (s == g_nsrc) return P_NONE;
    *root = s;
    const char *rest = slash ? slash : "";
    if (snprintf(src, srclen, "%s%s", g_src[s].path, rest) >= (int)srclen) return P_NONE;
    if (*rest && path_has_loop(src, g_src[s].path)) return P_NONE;
    if (!*rest || !strcmp(rest, "/")) {
        if (stat(src, st)) MISS(errno);
        return S_ISDIR(st->st_mode) ? P_DIR : P_NONE;
    }
    if (!stat(src, st)) {
        if (S_ISDIR(st->st_mode)) {
            int in = inside(src);               /* before idx_has(), which may walk it */
            if (in < 0) MISS(errno);
            return in && idx_has(src) ? P_DIR : P_NONE;
        }
        const char *name = strrchr(src, '/') + 1;
        if (S_ISREG(st->st_mode) && is_image(name)) {
            char parent[4096];
            snprintf(parent, sizeof parent, "%s", src);
            *strrchr(parent, '/') = 0;
            return idx_has(parent) ? P_IMAGE : P_NONE;
        }
        /* any other real file is never shown; a virtual name may shadow it (y.wav next to y.mpc) */
    } else if (!skip_entry(src)) MISS(errno);
    /* an extra inherited from the parent folder? */
    {
        const char *name = strrchr(src, '/') + 1;
        if (is_image(name)) {
            char dir[4096], up[4096];
            snprintf(dir, sizeof dir, "%s", src);
            *strrchr(dir, '/') = 0;
            const char *ds = strrchr(dir, '/');
            int ht = ds && (size_t)(ds - dir) >= strlen(g_src[s].path) ? has_tracks(dir) : 0;
            if (ht < 0) MISS(EIO);
            if (ht) {
                snprintf(up, sizeof up, "%.*s/%s", (int)(ds - dir), dir, name);
                if (unsafe_link(up)) return P_NONE;
                if (!stat(up, st)) {
                    if (S_ISREG(st->st_mode)) { snprintf(src, srclen, "%s", up); return P_IMAGE; }
                } else if (!skip_entry(up)) MISS(errno);
            }
        }
    }
    /* virtual name -> real file: same stem, a source extension in any case (".MPC" too) */
    {
        const char *dot = strrchr(src, '.'), *sl = strrchr(src, '/');
        if (!dot || dot < sl) return P_NONE;
        const char *vext = !strcasecmp(dot, ".wav") ? ".wav" : !strcasecmp(dot, ".dsf") ? ".dsf" : NULL;
        if (!vext || strcmp(dot, vext)) return P_NONE;           /* we only ever list lower-case .wav/.dsf */
        char dir[4096];
        size_t dl = (size_t)(sl - src);
        if (dl >= sizeof dir) return P_NONE;
        memcpy(dir, src, dl); dir[dl] = 0;
        const char *stem = sl + 1;
        size_t stl = (size_t)(dot - stem);
        /* source extensions that give this virtual extension, in order of preference */
        static const char *wav_src[] = { ".mpc", ".opus", ".wma", NULL }, *dsf_src[] = { ".wv", NULL };
        const char **order = !strcmp(vext, ".wav") ? wav_src : dsf_src;
        for (int i = 0; order[i]; i++) {      /* the usual case, without reading the whole folder */
            char lc[4096];
            if (snprintf(lc, sizeof lc, "%s/%.*s%s", dir, (int)stl, stem, order[i]) >= (int)sizeof lc) return P_NONE;
            if (unsafe_link(lc) || stat(lc, st) || !S_ISREG(st->st_mode) || !virtual_ext(lc, strrchr(lc, '/') + 1)) continue;
            snprintf(src, srclen, "%s", lc);
            return P_VIRT;
        }
        DIR *d = open_folder(dir);
        if (!d) MISS(errno);
        char best[1024] = ""; int besti = 99;
        struct dirent *e;
        char cand[4096];
        int bad = 0;                       /* an errno that is not just "gone" */
        while (errno = 0, (e = readdir(d))) {
            if (strncmp(e->d_name, stem, stl) || e->d_name[stl] != '.') continue;
            for (int i = 0; order[i]; i++)
                if (i < besti && !strcasecmp(e->d_name + stl, order[i])
                    && snprintf(cand, sizeof cand, "%s/%s", dir, e->d_name) < (int)sizeof cand && !unsafe_link(cand)) {
                    if (virtual_ext(cand, e->d_name)) {
                        snprintf(best, sizeof best, "%s", e->d_name);
                        besti = i;
                    }
                }
        }
        if (errno) bad = errno;
        closedir(d);
        if (!*best && bad) MISS(bad);
        if (!*best) return P_NONE;
        if (snprintf(src, srclen, "%s/%s", dir, best) >= (int)srclen) return P_NONE;
        if (stat(src, st)) MISS(errno);
        return S_ISREG(st->st_mode) ? P_VIRT : P_NONE;
    }
}

static enum ptype resolve(const char *path, char *src, size_t srclen, struct stat *st, int *err)
{
    int root = -1;
    if (!ready()) { *err = EIO; return P_NONE; }
    *err = ENOENT;
    enum ptype t = resolve_any(path, src, srclen, st, &root, err);
    if (t != P_NONE && t != P_ROOT) {
        int in = inside(src);
        if (in < 0 && !entry_gone(errno)) *err = EIO;
        if (in <= 0) t = P_NONE;
    }
    /* nothing there because the whole source is gone (offline, unmounted)? Then it is an error, not
     * a missing file. */
    struct stat rs;
    if (t == P_NONE && root >= 0 && stat(g_src[root].path, &rs)) *err = EIO;
    return t;
}

/* ------------------------------------------------------------------ FUSE operations */

/* Track folder = folder with presented files. Its parent's extras are shown in it too (unless it
 * has a file of the same name), so covers/booklets next to Stereo/ and Multi-channel/ are found by programs that only
 * look next to the tracks.
 * -1: could not be read. */
static int has_tracks(const char *dir)
{
    DIR *d = open_folder(dir);
    if (!d) return entry_gone(errno) ? 0 : -1;
    struct dirent *e;
    int r = 0, bad = 0;
    char p[4096];
    while (errno = 0, !r && (e = readdir(d))) {
        if (e->d_name[0] == '.' || snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        if (!unsafe_link(p) && is_target(p, e->d_name)) r = 1;
    }
    if (errno) bad = 1;
    closedir(d);
    return r ? 1 : bad ? -1 : 0;
}

static int fs_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
    char src[4096];
    struct stat st;
    int err;
    memset(stbuf, 0, sizeof *stbuf);
    switch (resolve(path, src, sizeof src, &st, &err)) {
    case P_ROOT:
        stbuf->st_mode = S_IFDIR | 0555;
        stbuf->st_nlink = 2;
        return 0;
    case P_DIR:
        *stbuf = st;
        stbuf->st_mode = S_IFDIR | 0555;
        return 0;
    case P_IMAGE:
        *stbuf = st;
        stbuf->st_mode = S_IFREG | 0444;
        return 0;
    case P_VIRT: {
        struct info *in = get_info(src, &st, -1, NULL);
        if (!in) return -EIO;
        *stbuf = st;
        stbuf->st_mode = S_IFREG | 0444;
        stbuf->st_size = (off_t)in->total;
        stbuf->st_blocks = (blkcnt_t)((in->total + 511) / 512);
        return 0;
    }
    default:
        if (err == ENOENT && fi && fi->fh) {     /* deleted while open: it stays readable, like any file */
            struct handle *h = (struct handle *)(uintptr_t)fi->fh;
            *stbuf = h->st;
            stbuf->st_mode = S_IFREG | 0444;
            if (h->in) stbuf->st_size = (off_t)h->in->total;
            return 0;
        }
        return -err;
    }
}

static int fs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                      struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi; (void)flags;
    char src[4096];
    struct stat st;
    int err;                     /* a source that can't be read is an error, not an empty folder */
    enum ptype t = resolve(path, src, sizeof src, &st, &err);
    struct stat sdir = { .st_mode = S_IFDIR }, sreg = { .st_mode = S_IFREG };   /* d_type only */
    filler(buf, ".", &sdir, 0, 0);
    filler(buf, "..", &sdir, 0, 0);
    if (t == P_ROOT) {
        for (int i = 0; i < g_nsrc; i++) filler(buf, g_src[i].name, &sdir, 0, 0);
        return 0;
    }
    if (t != P_DIR) return -err;
    DIR *d = open_folder(src);
    if (!d) return entry_gone(errno) ? -errno : -EIO;
    err = 0;
    struct dirent *e;
    char p[4096], vname[1024];
    int tracks = 0;
    /* own names first, so inherited extras can skip duplicates */
    char **own = NULL; size_t nown = 0;
    char **vnames = NULL; size_t nv = 0;
    struct chain ch = { 0 };
    for (int k = 0; k < g_nsrc; k++) {
        size_t kl = strlen(g_src[k].path);
        if (!strncmp(src, g_src[k].path, kl) && (src[kl] == '/' || !src[kl])) { build_chain(src, g_src[k].path, &ch); break; }
    }
    while (errno = 0, (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (snprintf(p, sizeof p, "%s/%s", src, e->d_name) >= (int)sizeof p) continue;
        struct stat es;
        if (unsafe_link(p)) continue;
        if (stat(p, &es)) { if (skip_entry(p)) continue; err = errno; break; }
        enum link lk = link_kind(p);
        if (lk == L_ERROR && !skip_entry(p)) { err = errno; break; }
        if (lk == L_ERROR || lk == L_OUTSIDE) continue;
        if (S_ISDIR(es.st_mode)) {
            if (!link_loops(p, &ch) && idx_has(p)) filler(buf, e->d_name, &sdir, 0, 0);
        } else if (S_ISREG(es.st_mode)) {
            const char *ve = virtual_ext(p, e->d_name);
            if (ve) {
                const char *dot = strrchr(e->d_name, '.');
                snprintf(vname, sizeof vname, "%.*s%s", (int)(dot - e->d_name), e->d_name, ve);
                struct stat vs;
                char vp[4096];
                int shadowed = snprintf(vp, sizeof vp, "%s/%s", src, vname) < (int)sizeof vp && !unsafe_link(vp) && !stat(vp, &vs) && S_ISDIR(vs.st_mode);
                if (!shadowed && !in_list(vnames, nv, vname)) {   /* x.mpc + x.opus: x.wav once; a folder x.wav wins */
                    filler(buf, vname, &sreg, 0, 0);
                    vnames = realloc(vnames, sizeof(char *) * (nv + 1));
                    vnames[nv++] = strdup(vname);
                }
                tracks = 1;
            } else if (is_image(e->d_name)) {
                filler(buf, e->d_name, &sreg, 0, 0);
                own = realloc(own, sizeof(char *) * (nown + 1));
                own[nown++] = strdup(e->d_name);
            }
        }
    }
    if (!e) err = errno;
    closedir(d);
    /* inherited extras from the parent folder (within the source) */
    int s;
    for (s = 0; s < g_nsrc; s++) {
        size_t kl = strlen(g_src[s].path);
        if (!strncmp(src, g_src[s].path, kl) && (src[kl] == '/' || !src[kl])) break;
    }
    const char *ds = strrchr(src, '/');
    if (tracks && s < g_nsrc && ds && (size_t)(ds - src) >= strlen(g_src[s].path)) {
        char up[4096];
        snprintf(up, sizeof up, "%.*s", (int)(ds - src), src);
        DIR *u = open_folder(up);
        if (!u && !entry_gone(errno)) err = EIO;
        while (u && (errno = 0, e = readdir(u))) {
            if (e->d_name[0] == '.' || !is_image(e->d_name) || in_list(own, nown, e->d_name)) continue;
            if (snprintf(p, sizeof p, "%s/%s", up, e->d_name) >= (int)sizeof p) continue;
            struct stat es;
            if (unsafe_link(p)) continue;
            if (stat(p, &es)) { if (!skip_entry(p)) err = EIO; continue; }
            enum link lk = link_kind(p);
            if (lk == L_ERROR && !skip_entry(p)) err = EIO;
            if (S_ISREG(es.st_mode) && (lk == L_PLAIN || lk == L_INSIDE)) filler(buf, e->d_name, &sreg, 0, 0);
        }
        if (u && errno) err = EIO;
        if (u) closedir(u);
    }
    for (size_t i = 0; i < nown; i++) free(own[i]);
    free(own);
    for (size_t i = 0; i < nv; i++) free(vnames[i]);
    free(vnames);
    chain_free(&ch);
    struct stat rs;              /* went away while we read it: what we have is not the whole folder */
    if (!err && s < g_nsrc && stat(g_src[s].path, &rs)) err = EIO;
    return err ? -EIO : 0;
}

static struct handle *handle_new(const char *src, int fd, const struct stat *st, struct info *in)
{
    struct handle *h = calloc(1, sizeof *h);
    if (!h) { close(fd); return NULL; }
    pthread_mutex_init(&h->mu, NULL);
    h->src = strdup(src);
    h->fd = fd;
    snprintf(h->op, sizeof h->op, "%s", fd_path(fd).p);
    h->st = *st;
    h->in = in;
    h->run_start = -1;
    if (!in) {                                  /* an image or booklet: passed through */
        if (h->src) return h;
        handle_free(h);
        return NULL;
    }
    size_t nf = (size_t)FBUF_SAMPLES * in->channels, ng = (size_t)DSF_BLOCK * in->channels;
    int ok;
    if (in->kind != K_WV_DSF) {
        h->fbuf = malloc(nf * sizeof(float));
        h->tmp = malloc(nf * sizeof(float));
        h->blk = malloc(nf * 4);
        ok = h->fbuf && h->tmp && h->blk;
    } else {
        h->blk = malloc(ng);
        h->unpack = malloc(sizeof(int32_t) * ng);
        ok = h->blk && h->unpack;
    }
    if (!ok || !h->src) { handle_free(h); return NULL; }
    return h;
}

static int fs_open(const char *path, struct fuse_file_info *fi)
{
    if ((fi->flags & O_ACCMODE) != O_RDONLY) return -EROFS;
    char src[4096];
    struct stat st;
    int err;
    enum ptype t = resolve(path, src, sizeof src, &st, &err);
    if (t != P_IMAGE && t != P_VIRT) return -err;
    int fd = open_source(src, &st, 1);
    if (fd < 0) return entry_gone(-fd) ? fd : -EIO;
    if (t == P_IMAGE) {
        struct handle *ih = handle_new(src, fd, &st, NULL);
        if (!ih) return -ENOMEM;
        fi->fh = (uint64_t)(uintptr_t)ih;
        return 0;
    }
    int *checked = NULL;
    struct info *in = get_info(src, &st, fd, &checked);
    if (!in) { close(fd); return -EIO; }
    if (checked && !__atomic_load_n(checked, __ATOMIC_ACQUIRE)) {
        int r = check_file(src, fd, &st);
        if (r < 0) { close(fd); return -EIO; }
        if (r == 0) __atomic_store_n(checked, 1, __ATOMIC_RELEASE);
    }
    struct handle *h = handle_new(src, fd, &st, in);
    if (!h) return -ENOMEM;
    fi->fh = (uint64_t)(uintptr_t)h;
    return 0;
}

/* Has another file taken this one's name since it was opened? The kernel keeps one page cache per
 * name, so what we still read from the old file would end up in the new one. */
static int replaced(const struct handle *h)
{
    struct stat st;
    if (unsafe_link(h->src)) return 1;
    return !stat(h->src, &st) && (st.st_size != h->st.st_size || st.st_mtim.tv_sec != h->st.st_mtim.tv_sec ||
                                  st.st_mtim.tv_nsec != h->st.st_mtim.tv_nsec);
}

static int fs_read(const char *path, char *buf, size_t size, off_t off, struct fuse_file_info *fi)
{
    (void)path;
    struct handle *h = (struct handle *)(uintptr_t)fi->fh;
    int r;
    if (!h->in) {
        ssize_t n = pread(h->fd, buf, size, off);
        r = n < 0 ? -EIO : (int)n;
    } else {
        pthread_mutex_lock(&h->mu);
        r = handle_read(h, buf, size, off);
        pthread_mutex_unlock(&h->mu);
    }
    if (r >= 0 && replaced(h)) return -EIO;       /* after reading: what we return is from before a change */
    if (r < 0) logmsg("audio-format-vfs: read error at %lld in %s", (long long)off, h->src);
    return r;
}

static int fs_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    handle_free((struct handle *)(uintptr_t)fi->fh);
    return 0;
}

/* libfuse (3.17) makes fuse_main() return 8 after a SIGTERM/SIGINT/HUP exit, so every `systemctl stop`
 * or restart ended as "failed". Its handlers are in place once init runs: wrap them to note the
 * signal, and main() returns 0 for a stop by signal (a real loop error still returns 8). */
static volatile sig_atomic_t g_stop_signal;
static struct sigaction g_fuse_sa[3];
static const int g_stop_sigs[3] = { SIGTERM, SIGINT, SIGHUP };

static void stop_handler(int sig)
{
    g_stop_signal = sig;
    for (int i = 0; i < 3; i++)
        if (g_stop_sigs[i] == sig && g_fuse_sa[i].sa_handler != SIG_DFL && g_fuse_sa[i].sa_handler != SIG_IGN)
            g_fuse_sa[i].sa_handler(sig);
}

static void wrap_stop_signals(void)
{
    for (int i = 0; i < 3; i++) {
        struct sigaction sa;
        if (sigaction(g_stop_sigs[i], NULL, &g_fuse_sa[i]) || (g_fuse_sa[i].sa_flags & SA_SIGINFO) ||
            g_fuse_sa[i].sa_handler == SIG_DFL || g_fuse_sa[i].sa_handler == SIG_IGN)
            continue;                            /* libfuse left it alone (e.g. ignored under nohup) */
        sa = g_fuse_sa[i];
        sa.sa_handler = stop_handler;
        sigaction(g_stop_sigs[i], &sa, NULL);
    }
}

static void *fs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    wrap_stop_signals();
    cfg->kernel_cache = 0;
    cfg->ac_attr_timeout_set = 1; /* judged at every open, not up to 10 s later */
    cfg->ac_attr_timeout = 0;
    cfg->auto_cache = 1;          /* page cache dropped when size/mtime change */
    cfg->attr_timeout = 1;       /* a replaced file is read with its old length for as long as this */
    cfg->entry_timeout = 10;
    cfg->negative_timeout = 0;    /* never cache "not found": a folder that comes back must be found at once */
    pthread_t t;
    pthread_create(&t, NULL, index_thread, NULL);
    pthread_detach(t);
    return NULL;
}

static const struct fuse_operations ops = {
    .init = fs_init,
    .getattr = fs_getattr,
    .readdir = fs_readdir,
    .open = fs_open,
    .read = fs_read,
    .release = fs_release,
};

/* ------------------------------------------------------------------ main, test mode */

/* audio-format-vfs --dump <file> : write the virtual file to stdout (testing) */
static int dump(const char *src)
{
    struct stat st;
    int fd = open_source(src, &st, 0);
    if (fd < 0) { fprintf(stderr, "%s: %s\n", src, strerror(-fd)); return 1; }
    struct info *in = probe(src, fd_path(fd).p);
    if (!in) { fprintf(stderr, "cannot probe %s\n", src); close(fd); return 1; }
    struct handle *h = handle_new(src, fd, &st, in);
    if (!h) { info_free(in); return 1; }
    static char buf[1 << 17];
    off_t off = 0;
    for (;;) {
        int n = handle_read(h, buf, sizeof buf, off);
        if (n < 0) { fprintf(stderr, "read error at %lld\n", (long long)off); handle_free(h); info_free(in); return 1; }
        if (n == 0) break;
        fwrite(buf, 1, (size_t)n, stdout);
        off += n;
    }
    handle_free(h);
    info_free(in);
    return 0;
}

static void usage(FILE *f)
{
    fprintf(f, "audio-format-vfs " VERSION "\n"
               "usage: audio-format-vfs [-c config] --source <folder> <mountpoint> [FUSE options]\n"
               "       audio-format-vfs --dump <file> [s16]\n"
               "Shows Musepack, Opus and WMA as WAV and WavPack DSD as DSF, decoded on demand.\n"
               "  -c config          default /etc/audio-format-vfs/audio-format-vfs.conf (cache, format, rescan, mpcdec)\n"
               "  --source <folder>  the folder to show\n"
               "  FUSE options       e.g. -f (foreground), -o ro,allow_other\n");
}

int main(int argc, char *argv[])
{
    if (argc < 2) { usage(stderr); return 1; }
    if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) { usage(stdout); return 0; }
    if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V")) { puts("audio-format-vfs " VERSION); return 0; }
    const char *conf = "/etc/audio-format-vfs/audio-format-vfs.conf";
    if (!strcmp(argv[1], "--dump") && argc < 3) { usage(stderr); return 1; }
    av_log_set_level(AV_LOG_ERROR);              /* FFmpeg: errors only, not its notices */
    if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        g_nocache = 1;
        if (argc >= 4 && !strcmp(argv[3], "s16")) g_float = 0;
        return dump(argv[2]);
    }
    /* our own options first, the rest goes to FUSE */
    char **fargv = calloc((size_t)argc + 1, sizeof(char *));
    int fargc = 0;
    fargv[fargc++] = argv[0];
    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--source")) && i + 1 == argc) { usage(stderr); return 1; }
        if (!strcmp(argv[i], "-c") && i + 1 < argc) conf = argv[++i];
        else if (!strcmp(argv[i], "--source") && i + 1 < argc) {
            char cwd[PATH_MAX], *v = NULL;             /* absolute: a daemonised FUSE process runs in / */
            if (*argv[++i] == '/') v = strdup(argv[i]);
            else if (!getcwd(cwd, sizeof cwd) || asprintf(&v, "%s/%s", strcmp(cwd, "/") ? cwd : "", argv[i]) < 0) return 1;
            size_t n = strlen(v);
            while (n > 1 && v[n - 1] == '/') v[--n] = 0;
            g_src[0].name = strdup("src");
            g_src[0].path = v;
            g_nsrc = 1;
        } else fargv[fargc++] = argv[i];
    }
    if (!g_nsrc) { usage(stderr); return 1; }
    if (load_config(conf)) return 1;
    logmsg("audio-format-vfs: source %s", g_src[0].path);
    if (mount_in_source(fargc, fargv)) return 1;
    mkdir(g_cache, 0755);
    bitrev();                                   /* build the table before threads exist */
    const char *me = strrchr(argv[0], '/');
    snprintf(g_prog, sizeof g_prog, "%s", me ? me + 1 : argv[0]);     /* what libfuse makes the type of */
    g_started = mono();
    int rc = fuse_main(fargc, fargv, &ops, NULL);
    free(fargv);
    if (g_refused) return 2;
    if (rc == 8 && g_stop_signal) return 0;      /* stopped by a signal: a clean exit */
    return rc;
}
