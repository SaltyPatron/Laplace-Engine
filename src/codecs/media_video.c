#include "codecs.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len,
                                            int *x, int *y, int *channels_in_file,
                                            int desired_channels);
extern void stbi_image_free(void *retval_from_stbi_load);

#define VIDEO_MAGIC        "lp-video-v1"
#define VIDEO_RASTER_MAGIC "lp-video-raster-v1"
#define VIDEO_PACKET_MAGIC "lp-video-packet-v1"
#define VIDEO_TILE_DIM     16u

static uint32_t rd_be32(const uint8_t *p){
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t rd_be64(const uint8_t *p){
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}
static uint16_t rd_be16(const uint8_t *p){
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
static uint32_t rd_le32(const uint8_t *p){
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd_le16(const uint8_t *p){
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static void wr_le16(uint8_t *p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_le32(uint8_t *p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static lp_ref video_compose_sink(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier){
    (void)sink;
    return compose(ch, n, tier);
}

typedef struct {
    char     container[16];
    char     codec[32];
    uint32_t width, height;
    uint32_t fps_num, fps_den;
    uint64_t duration;
    uint64_t frame_count;
    int      avi_top_down;
    uint16_t avi_bpp;
} VideoMeta;

typedef struct {
    int mode;
} VideoRecipe;

static int video_says(Recipe *r, const char *path, char *tok){
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(VideoRecipe));
    VideoRecipe *vr = r->native_recipe;
    if (!strcmp(tok, "records")) {
        char *v = strtok(NULL, " \t\r\n");
        if (!v || (strcmp(v, "media") && strcmp(v, "video") && strcmp(v, "frames"))) {
            fprintf(stderr, "%s: records media | video | frames\n", path);
            return -1;
        }
        vr->mode = 1;
        return 1;
    }
    fprintf(stderr, "%s: \"%s\" is not something a video recipe says\n", path, tok);
    return -1;
}

static int video_done(Recipe *r, const char *path){
    (void)path;
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(VideoRecipe));
    r->curated = 1;
    return 1;
}

typedef struct {
    uint64_t pts;
    size_t   payload_off;
    uint32_t payload_len;
    uint8_t *rgba;          /* non-NULL when decoded to width * height * 4 RGBA */
} FrameDesc;

typedef lp_vec(FrameDesc) FrameVec;

static void free_frame_vec(FrameVec *frames){
    for (size_t i = 0; i < frames->n; i++) free(frames->v[i].rgba);
    lp_vec_free(frames);
}

static uint8_t clamp_u8_int(int v){
    return v < 0 ? 0u : (v > 255 ? 255u : (uint8_t)v);
}

/* Deterministic BT.601 integer YCbCr -> RGBA conversion */
static void ycbcr_to_rgba_px(uint8_t yv, uint8_t cb, uint8_t cr, uint8_t a, uint8_t out[4]){
    int c = (int)yv - 16;
    int d = (int)cb - 128;
    int e = (int)cr - 128;
    if (c < 0) c = 0;
    out[0] = clamp_u8_int((298 * c + 409 * e + 128) >> 8);
    out[1] = clamp_u8_int((298 * c - 100 * d - 208 * e + 128) >> 8);
    out[2] = clamp_u8_int((298 * c + 516 * d + 128) >> 8);
    out[3] = a;
}

static uint8_t *decode_planar_yuv(const uint8_t *p, size_t len, uint32_t w, uint32_t h,
                                  int sub_x, int sub_y, int vu_swap, int has_alpha){
    if (!w || !h || w > 16384u || h > 16384u) return NULL;
    size_t y_sz = (size_t)w * (size_t)h;
    size_t cw = sub_x ? ((size_t)w + 1u) / 2u : (size_t)w;
    size_t ch = sub_y ? ((size_t)h + 1u) / 2u : (size_t)h;
    size_t c_sz = cw * ch;
    size_t need = y_sz + 2u * c_sz + (has_alpha ? y_sz : 0u);
    if (len != need) return NULL;

    uint8_t *rgba = malloc(y_sz * 4u);
    if (!rgba) return NULL;
    const uint8_t *yp = p;
    const uint8_t *up = p + y_sz + (vu_swap ? c_sz : 0u);
    const uint8_t *vp = p + y_sz + (vu_swap ? 0u : c_sz);
    const uint8_t *ap = has_alpha ? (p + y_sz + 2u * c_sz) : NULL;

    for (uint32_t y = 0; y < h; y++) {
        size_t cy = sub_y ? (y >> 1) : y;
        for (uint32_t x = 0; x < w; x++) {
            size_t cx = sub_x ? (x >> 1) : x;
            uint8_t yv = yp[(size_t)y * w + x];
            uint8_t cb = up[cy * cw + cx];
            uint8_t cr = vp[cy * cw + cx];
            uint8_t al = ap ? ap[(size_t)y * w + x] : 255u;
            ycbcr_to_rgba_px(yv, cb, cr, al, rgba + ((size_t)y * w + x) * 4u);
        }
    }
    return rgba;
}

static uint8_t *try_decode_frame_rgba(const VideoMeta *meta, const uint8_t *pay, size_t len){
    uint32_t w = meta->width, h = meta->height;
    if (!pay || !len || !w || !h || w > 16384u || h > 16384u) return NULL;
    size_t npx = (size_t)w * (size_t)h;

    if (!strcasecmp(meta->codec, "RGBA") && len == npx * 4u) {
        uint8_t *rgba = malloc(npx * 4u);
        if (rgba) memcpy(rgba, pay, npx * 4u);
        return rgba;
    }
    if (!strcasecmp(meta->codec, "BGRA") && len == npx * 4u) {
        uint8_t *rgba = malloc(npx * 4u);
        if (!rgba) return NULL;
        for (size_t i = 0; i < npx; i++) {
            rgba[i * 4u + 0] = pay[i * 4u + 2];
            rgba[i * 4u + 1] = pay[i * 4u + 1];
            rgba[i * 4u + 2] = pay[i * 4u + 0];
            rgba[i * 4u + 3] = pay[i * 4u + 3];
        }
        return rgba;
    }
    if ((!strcasecmp(meta->codec, "RGB3") || !strcasecmp(meta->codec, "RGB ")
         || !strcasecmp(meta->codec, "RAW ")) && len == npx * 3u) {
        uint8_t *rgba = malloc(npx * 4u);
        if (!rgba) return NULL;
        for (size_t i = 0; i < npx; i++) {
            rgba[i * 4u + 0] = pay[i * 3u + 0];
            rgba[i * 4u + 1] = pay[i * 3u + 1];
            rgba[i * 4u + 2] = pay[i * 3u + 2];
            rgba[i * 4u + 3] = 255u;
        }
        return rgba;
    }
    if (!strcasecmp(meta->codec, "BI_RGB")) {
        uint16_t bpp = meta->avi_bpp ? meta->avi_bpp : 24u;
        size_t row_bytes = (((size_t)w * bpp + 31u) / 32u) * 4u;
        if ((bpp == 24u || bpp == 32u) && len >= row_bytes * h) {
            uint8_t *rgba = malloc(npx * 4u);
            if (!rgba) return NULL;
            for (uint32_t y = 0; y < h; y++) {
                uint32_t sy = meta->avi_top_down ? y : (h - 1u - y);
                const uint8_t *sr = pay + (size_t)sy * row_bytes;
                uint8_t *dr = rgba + (size_t)y * w * 4u;
                for (uint32_t x = 0; x < w; x++) {
                    const uint8_t *sp = sr + (size_t)x * (bpp / 8u);
                    dr[x * 4u + 0] = sp[2];
                    dr[x * 4u + 1] = sp[1];
                    dr[x * 4u + 2] = sp[0];
                    dr[x * 4u + 3] = (bpp == 32u) ? sp[3] : 255u;
                }
            }
            return rgba;
        }
    }
    if (!strcasecmp(meta->codec, "I420") || !strcasecmp(meta->codec, "IYUV")) {
        return decode_planar_yuv(pay, len, w, h, 1, 1, 0, 0);
    }
    if (!strcasecmp(meta->codec, "YV12")) {
        return decode_planar_yuv(pay, len, w, h, 1, 1, 1, 0);
    }
    if (!strcasecmp(meta->codec, "YUY2") && len == npx * 2u && (w & 1u) == 0u) {
        uint8_t *rgba = malloc(npx * 4u);
        if (!rgba) return NULL;
        for (size_t i = 0; i < npx / 2u; i++) {
            uint8_t y0 = pay[i * 4u + 0], u = pay[i * 4u + 1];
            uint8_t y1 = pay[i * 4u + 2], v = pay[i * 4u + 3];
            ycbcr_to_rgba_px(y0, u, v, 255u, rgba + i * 8u);
            ycbcr_to_rgba_px(y1, u, v, 255u, rgba + i * 8u + 4u);
        }
        return rgba;
    }

    int is_intra_img = !strcasecmp(meta->codec, "MJPG") || !strcasecmp(meta->codec, "JPEG")
                    || !strcasecmp(meta->codec, "MPNG") || !strcasecmp(meta->codec, "PNG ")
                    || !strcasecmp(meta->codec, "mjpa")
                    || (len >= 8u && !memcmp(pay, "\x89PNG\r\n\x1a\n", 8))
                    || (len >= 3u && pay[0] == 0xFFu && pay[1] == 0xD8u && pay[2] == 0xFFu);
    if (is_intra_img && len <= (size_t)INT_MAX) {
        int iw = 0, ih = 0, ic = 0;
        unsigned char *stbi = stbi_load_from_memory(pay, (int)len, &iw, &ih, &ic, 4);
        if (stbi) {
            if ((uint32_t)iw == w && (uint32_t)ih == h) {
                uint8_t *rgba = malloc(npx * 4u);
                if (rgba) memcpy(rgba, stbi, npx * 4u);
                stbi_image_free(stbi);
                return rgba;
            }
            stbi_image_free(stbi);
        }
    }
    return NULL;
}

/* ---- YUV4MPEG2 (.y4m) parser ---- */
static int parse_y4m_stream(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
    if (n < 10u || memcmp(src, "YUV4MPEG2 ", 10) != 0) return 0;
    const uint8_t *nl = memchr(src, '\n', n);
    if (!nl) return 0;

    snprintf(meta->container, sizeof meta->container, "y4m");
    snprintf(meta->codec, sizeof meta->codec, "C420");
    meta->fps_num = 30u;
    meta->fps_den = 1u;

    size_t hlen = (size_t)(nl - src);
    size_t i = 10u;
    while (i < hlen) {
        while (i < hlen && (src[i] == ' ' || src[i] == '\r')) i++;
        if (i >= hlen) break;
        size_t ts = i;
        while (i < hlen && src[i] != ' ' && src[i] != '\r') i++;
        char tok[64];
        size_t tl = i - ts < sizeof tok - 1u ? i - ts : sizeof tok - 1u;
        memcpy(tok, src + ts, tl);
        tok[tl] = 0;
        if (tok[0] == 'W') meta->width = (uint32_t)strtoul(tok + 1, NULL, 10);
        else if (tok[0] == 'H') meta->height = (uint32_t)strtoul(tok + 1, NULL, 10);
        else if (tok[0] == 'F') {
            unsigned long fn = 0, fd = 0;
            if (sscanf(tok + 1, "%lu:%lu", &fn, &fd) == 2 && fn > 0 && fd > 0) {
                meta->fps_num = (uint32_t)fn;
                meta->fps_den = (uint32_t)fd;
            }
        } else if (tok[0] == 'C' && tok[1]) {
            snprintf(meta->codec, sizeof meta->codec, "%s", tok);
        }
    }
    if (!meta->width || !meta->height || meta->width > 16384u || meta->height > 16384u) return 0;

    int mode = 0; /* 0:420, 1:422, 2:444, 3:444alpha, 4:mono */
    if (!strncmp(meta->codec, "C420", 4)) mode = 0;
    else if (!strcmp(meta->codec, "C422")) mode = 1;
    else if (!strcmp(meta->codec, "C444")) mode = 2;
    else if (!strcmp(meta->codec, "C444alpha")) mode = 3;
    else if (!strcmp(meta->codec, "Cmono")) mode = 4;
    else return 0;

    size_t y_sz = (size_t)meta->width * (size_t)meta->height;
    size_t fsz = 0;
    if (mode == 0) fsz = y_sz + 2u * (((size_t)meta->width + 1u) / 2u) * (((size_t)meta->height + 1u) / 2u);
    else if (mode == 1) fsz = y_sz + 2u * (((size_t)meta->width + 1u) / 2u) * (size_t)meta->height;
    else if (mode == 2) fsz = y_sz * 3u;
    else if (mode == 3) fsz = y_sz * 4u;
    else fsz = y_sz;

    size_t pos = hlen + 1u;
    uint64_t pts = 0;
    while (pos < n) {
        if (n - pos < 6u || memcmp(src + pos, "FRAME", 5) != 0
            || (src[pos + 5] != '\n' && src[pos + 5] != ' ' && src[pos + 5] != '\r')) {
            return 0;
        }
        const uint8_t *fnl = memchr(src + pos, '\n', n - pos);
        if (!fnl) return 0;
        pos = (size_t)(fnl - src) + 1u;
        if (n - pos < fsz) return 0;

        uint8_t *rgba = NULL;
        if (mode == 4) {
            rgba = malloc(y_sz * 4u);
            if (!rgba) return 0;
            for (size_t p = 0; p < y_sz; p++) {
                uint8_t g = src[pos + p];
                rgba[p * 4u + 0] = g;
                rgba[p * 4u + 1] = g;
                rgba[p * 4u + 2] = g;
                rgba[p * 4u + 3] = 255u;
            }
        } else {
            rgba = decode_planar_yuv(src + pos, fsz, meta->width, meta->height,
                                     mode <= 1, mode == 0, 0, mode == 3);
            if (!rgba) return 0;
        }

        FrameDesc fd = { .pts = pts++, .payload_off = pos, .payload_len = (uint32_t)fsz, .rgba = rgba };
        lp_push(frames, fd);
        pos += fsz;
    }
    meta->frame_count = frames->n;
    return frames->n > 0;
}

/* ---- ISOBMFF (.mp4 / .mov) sample-table parser ---- */
typedef struct { uint32_t first_chunk, samples_per_chunk, desc_idx; } Mp4Stsc;
typedef struct { uint32_t count, delta; } Mp4Stts;

typedef struct {
    int               is_video;
    char              codec[32];
    uint32_t          width, height;
    uint32_t          timescale;
    uint64_t          duration;
    uint32_t          fixed_sample_size;
    uint32_t          sample_count;
    lp_vec(uint32_t)  sample_sizes;
    lp_vec(Mp4Stsc)   stsc;
    lp_vec(uint64_t)  chunk_offsets;
    lp_vec(Mp4Stts)   stts;
} Mp4Trak;

static void mp4_trak_free(Mp4Trak *t){
    lp_vec_free(&t->sample_sizes);
    lp_vec_free(&t->stsc);
    lp_vec_free(&t->chunk_offsets);
    lp_vec_free(&t->stts);
}

static void parse_mp4_trak_boxes(const uint8_t *buf, size_t len, Mp4Trak *tr, int depth){
    if (depth > 8) return;
    size_t pos = 0;
    while (pos + 8u <= len) {
        uint64_t sz = rd_be32(buf + pos);
        const char *typ = (const char *)(buf + pos + 4);
        size_t hdr = 8u;
        if (sz == 1u && pos + 16u <= len) {
            sz = rd_be64(buf + pos + 8);
            hdr = 16u;
        } else if (sz == 0u) {
            sz = len - pos;
        }
        if (sz < hdr || sz > len - pos) break;
        const uint8_t *pay = buf + pos + hdr;
        size_t plen = (size_t)sz - hdr;

        if (!memcmp(typ, "tkhd", 4) && plen >= 84u) {
            uint8_t ver = pay[0];
            size_t wo = (ver == 1u) ? 88u : 76u;
            if (wo + 8u <= plen) {
                uint32_t w = rd_be32(pay + wo) >> 16;
                uint32_t h = rd_be32(pay + wo + 4) >> 16;
                if (w > tr->width) tr->width = w;
                if (h > tr->height) tr->height = h;
            }
        } else if (!memcmp(typ, "mdhd", 4) && plen >= 20u) {
            uint8_t ver = pay[0];
            if (ver == 0u && plen >= 20u) {
                tr->timescale = rd_be32(pay + 12);
                tr->duration = rd_be32(pay + 16);
            } else if (ver == 1u && plen >= 32u) {
                tr->timescale = rd_be32(pay + 20);
                tr->duration = rd_be64(pay + 24);
            }
        } else if (!memcmp(typ, "hdlr", 4) && plen >= 12u) {
            if (!memcmp(pay + 8, "vide", 4)) tr->is_video = 1;
            else if (!memcmp(pay + 8, "soun", 4) || !memcmp(pay + 8, "hint", 4)) tr->is_video = -1;
        } else if (!memcmp(typ, "stsd", 4) && plen >= 16u) {
            uint32_t entries = rd_be32(pay + 4);
            if (entries > 0u && plen >= 16u) {
                uint32_t esz = rd_be32(pay + 8);
                snprintf(tr->codec, sizeof tr->codec, "%c%c%c%c", pay[12], pay[13], pay[14], pay[15]);
                if (esz >= 36u && plen >= 8u + 36u) {
                    uint16_t vw = rd_be16(pay + 8u + 24u);
                    uint16_t vh = rd_be16(pay + 8u + 26u);
                    if (vw > 0u && vh > 0u) {
                        tr->width = vw;
                        tr->height = vh;
                        if (tr->is_video == 0) tr->is_video = 1;
                    }
                }
            }
        } else if (!memcmp(typ, "stsz", 4) && plen >= 12u) {
            tr->fixed_sample_size = rd_be32(pay + 4);
            tr->sample_count = rd_be32(pay + 8);
            if (tr->fixed_sample_size == 0u && plen >= 12u + (size_t)tr->sample_count * 4u) {
                for (uint32_t i = 0; i < tr->sample_count; i++) {
                    lp_push(&tr->sample_sizes, rd_be32(pay + 12u + (size_t)i * 4u));
                }
            }
        } else if (!memcmp(typ, "stsc", 4) && plen >= 8u) {
            uint32_t cnt = rd_be32(pay + 4);
            if (plen >= 8u + (size_t)cnt * 12u) {
                for (uint32_t i = 0; i < cnt; i++) {
                    const uint8_t *ep = pay + 8u + (size_t)i * 12u;
                    Mp4Stsc e = { rd_be32(ep), rd_be32(ep + 4), rd_be32(ep + 8) };
                    lp_push(&tr->stsc, e);
                }
            }
        } else if (!memcmp(typ, "stco", 4) && plen >= 8u) {
            uint32_t cnt = rd_be32(pay + 4);
            if (plen >= 8u + (size_t)cnt * 4u) {
                for (uint32_t i = 0; i < cnt; i++)
                    lp_push(&tr->chunk_offsets, (uint64_t)rd_be32(pay + 8u + (size_t)i * 4u));
            }
        } else if (!memcmp(typ, "co64", 4) && plen >= 8u) {
            uint32_t cnt = rd_be32(pay + 4);
            if (plen >= 8u + (size_t)cnt * 8u) {
                for (uint32_t i = 0; i < cnt; i++)
                    lp_push(&tr->chunk_offsets, rd_be64(pay + 8u + (size_t)i * 8u));
            }
        } else if (!memcmp(typ, "stts", 4) && plen >= 8u) {
            uint32_t cnt = rd_be32(pay + 4);
            if (plen >= 8u + (size_t)cnt * 8u) {
                for (uint32_t i = 0; i < cnt; i++) {
                    Mp4Stts e = { rd_be32(pay + 8u + (size_t)i * 8u), rd_be32(pay + 12u + (size_t)i * 8u) };
                    lp_push(&tr->stts, e);
                }
            }
        } else if (!memcmp(typ, "mdia", 4) || !memcmp(typ, "minf", 4) || !memcmp(typ, "stbl", 4)) {
            parse_mp4_trak_boxes(pay, plen, tr, depth + 1);
        }
        pos += (size_t)sz;
    }
}

static int parse_isobmff_stream(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
    size_t mdat_off = 0, mdat_len = 0;
    int saw_ftyp = 0;
    Mp4Trak best = { 0 };
    int have_best = 0;

    size_t pos = 0;
    while (pos + 8u <= n) {
        uint64_t sz = rd_be32(src + pos);
        const char *typ = (const char *)(src + pos + 4);
        size_t hdr = 8u;
        if (sz == 1u && pos + 16u <= n) { sz = rd_be64(src + pos + 8); hdr = 16u; }
        else if (sz == 0u) sz = n - pos;
        if (sz < hdr || sz > n - pos) return 0;
        const uint8_t *pay = src + pos + hdr;
        size_t plen = (size_t)sz - hdr;

        if (!memcmp(typ, "ftyp", 4) && plen >= 4u) {
            saw_ftyp = 1;
            snprintf(meta->container, sizeof meta->container, "isobmff");
        } else if (!memcmp(typ, "mdat", 4)) {
            if (!mdat_len) { mdat_off = pos + hdr; mdat_len = plen; }
        } else if (!memcmp(typ, "moov", 4)) {
            size_t mpos = 0;
            while (mpos + 8u <= plen) {
                uint64_t bsz = rd_be32(pay + mpos);
                const char *btyp = (const char *)(pay + mpos + 4);
                size_t bhdr = 8u;
                if (bsz == 1u && mpos + 16u <= plen) { bsz = rd_be64(pay + mpos + 8); bhdr = 16u; }
                else if (bsz == 0u) bsz = plen - mpos;
                if (bsz < bhdr || bsz > plen - mpos) break;
                const uint8_t *bpay = pay + mpos + bhdr;
                size_t bplen = (size_t)bsz - bhdr;

                if (!memcmp(btyp, "mvhd", 4) && bplen >= 20u) {
                    uint8_t ver = bpay[0];
                    if (ver == 0u && bplen >= 20u) {
                        meta->fps_num = rd_be32(bpay + 12);
                        meta->fps_den = 1u;
                        meta->duration = rd_be32(bpay + 16);
                    } else if (ver == 1u && bplen >= 32u) {
                        meta->fps_num = rd_be32(bpay + 20);
                        meta->fps_den = 1u;
                        meta->duration = rd_be64(bpay + 24);
                    }
                } else if (!memcmp(btyp, "trak", 4)) {
                    Mp4Trak tr = { 0 };
                    parse_mp4_trak_boxes(bpay, bplen, &tr, 0);
                    if (tr.is_video >= 0 && tr.width > 0 && tr.height > 0 && tr.sample_count > 0 && !have_best) {
                        best = tr;
                        have_best = 1;
                    } else {
                        mp4_trak_free(&tr);
                    }
                }
                mpos += (size_t)bsz;
            }
        }
        pos += (size_t)sz;
    }

    if (!saw_ftyp || !have_best) {
        mp4_trak_free(&best);
        return 0;
    }
    meta->width = best.width;
    meta->height = best.height;
    if (best.codec[0]) snprintf(meta->codec, sizeof meta->codec, "%s", best.codec);
    if (best.timescale > 0u) {
        meta->fps_num = best.timescale;
        meta->fps_den = best.stts.n > 0 && best.stts.v[0].delta > 0 ? best.stts.v[0].delta : 1u;
    }
    if (!meta->fps_num) { meta->fps_num = 30u; meta->fps_den = 1u; }

    if (best.fixed_sample_size == 0u && best.sample_sizes.n != best.sample_count) {
        mp4_trak_free(&best);
        return 0;
    }

    uint64_t cur_pts = 0;
    size_t stts_idx = 0;
    uint32_t stts_rem = best.stts.n ? best.stts.v[0].count : 0u;

    if (best.chunk_offsets.n > 0u) {
        uint32_t sidx = 0;
        size_t sc_pos = 0;
        for (size_t ci = 0; ci < best.chunk_offsets.n && sidx < best.sample_count; ci++) {
            uint32_t chunk1 = (uint32_t)(ci + 1u);
            while (sc_pos + 1u < best.stsc.n && best.stsc.v[sc_pos + 1u].first_chunk <= chunk1) sc_pos++;
            uint32_t spc = best.stsc.n ? best.stsc.v[sc_pos].samples_per_chunk : best.sample_count;
            uint64_t coff = best.chunk_offsets.v[ci];
            for (uint32_t k = 0; k < spc && sidx < best.sample_count; k++, sidx++) {
                uint32_t ssz = best.fixed_sample_size ? best.fixed_sample_size : best.sample_sizes.v[sidx];
                if (ssz == 0u || coff > n || ssz > n - (size_t)coff) {
                    mp4_trak_free(&best);
                    return 0;
                }
                FrameDesc fd = {
                    .pts = cur_pts,
                    .payload_off = (size_t)coff,
                    .payload_len = ssz,
                    .rgba = try_decode_frame_rgba(meta, src + (size_t)coff, ssz)
                };
                lp_push(frames, fd);
                coff += ssz;
                uint32_t delta = 1u;
                if (stts_idx < best.stts.n) {
                    delta = best.stts.v[stts_idx].delta ? best.stts.v[stts_idx].delta : 1u;
                    if (stts_rem > 1u) stts_rem--;
                    else { stts_idx++; stts_rem = stts_idx < best.stts.n ? best.stts.v[stts_idx].count : 0u; }
                }
                cur_pts += delta;
            }
        }
        if (sidx != best.sample_count) {
            mp4_trak_free(&best);
            return 0;
        }
    } else if (mdat_len > 0u) {
        size_t coff = mdat_off;
        for (uint32_t sidx = 0; sidx < best.sample_count; sidx++) {
            uint32_t ssz = best.fixed_sample_size ? best.fixed_sample_size : best.sample_sizes.v[sidx];
            if (ssz == 0u || ssz > (mdat_off + mdat_len) - coff) {
                mp4_trak_free(&best);
                return 0;
            }
            FrameDesc fd = {
                .pts = sidx,
                .payload_off = coff,
                .payload_len = ssz,
                .rgba = try_decode_frame_rgba(meta, src + coff, ssz)
            };
            lp_push(frames, fd);
            coff += ssz;
        }
    } else {
        mp4_trak_free(&best);
        return 0;
    }

    mp4_trak_free(&best);
    meta->frame_count = frames->n;
    return frames->n > 0;
}

/* ---- AVI (RIFF .... AVI ) parser ---- */
static void parse_avi_hdrl(const uint8_t *buf, size_t len, VideoMeta *meta){
    size_t pos = 0;
    int in_vids = 0;
    while (pos + 8u <= len) {
        const char *ck = (const char *)(buf + pos);
        uint32_t sz = rd_le32(buf + pos + 4);
        pos += 8u;
        if (sz > len - pos) break;
        const uint8_t *pay = buf + pos;
        if (!memcmp(ck, "avih", 4) && sz >= 40u) {
            uint32_t usec = rd_le32(pay);
            meta->frame_count = rd_le32(pay + 16);
            meta->width = rd_le32(pay + 32);
            meta->height = rd_le32(pay + 36);
            if (usec > 0u) { meta->fps_num = 1000000u; meta->fps_den = usec; }
        } else if (!memcmp(ck, "strh", 4) && sz >= 32u) {
            in_vids = !memcmp(pay, "vids", 4);
            if (in_vids) {
                uint32_t scale = rd_le32(pay + 20);
                uint32_t rate = rd_le32(pay + 24);
                if (rate > 0u && scale > 0u) { meta->fps_num = rate; meta->fps_den = scale; }
            }
        } else if (!memcmp(ck, "strf", 4) && in_vids && sz >= 40u) {
            int32_t bw = (int32_t)rd_le32(pay + 4);
            int32_t bh = (int32_t)rd_le32(pay + 8);
            uint16_t bpp = rd_le16(pay + 14);
            uint32_t comp = rd_le32(pay + 16);
            if (bw > 0) meta->width = (uint32_t)bw;
            if (bh < 0) { meta->height = (uint32_t)(-bh); meta->avi_top_down = 1; }
            else if (bh > 0) { meta->height = (uint32_t)bh; meta->avi_top_down = 0; }
            meta->avi_bpp = bpp;
            if (comp == 0u) snprintf(meta->codec, sizeof meta->codec, "BI_RGB");
            else snprintf(meta->codec, sizeof meta->codec, "%c%c%c%c",
                          pay[16], pay[17], pay[18], pay[19]);
        } else if (!memcmp(ck, "LIST", 4) && sz >= 4u) {
            parse_avi_hdrl(pay + 4u, sz - 4u, meta);
        }
        pos += sz + (sz & 1u);
    }
}

static void parse_avi_movi(const uint8_t *src, size_t base_off, size_t len,
                           const VideoMeta *meta, FrameVec *frames){
    size_t pos = 0;
    while (pos + 8u <= len) {
        const char *ck = (const char *)(src + base_off + pos);
        uint32_t sz = rd_le32(src + base_off + pos + 4);
        pos += 8u;
        if (sz > len - pos) break;
        if (!memcmp(ck, "LIST", 4) && sz >= 4u && !memcmp(src + base_off + pos, "rec ", 4)) {
            parse_avi_movi(src, base_off + pos + 4u, sz - 4u, meta, frames);
        } else if (isdigit((unsigned char)ck[0]) && isdigit((unsigned char)ck[1])
                   && ((!memcmp(ck + 2, "db", 2)) || (!memcmp(ck + 2, "dc", 2))) && sz > 0u) {
            size_t foff = base_off + pos;
            FrameDesc fd = {
                .pts = frames->n,
                .payload_off = foff,
                .payload_len = sz,
                .rgba = try_decode_frame_rgba(meta, src + foff, sz)
            };
            lp_push(frames, fd);
        }
        pos += sz + (sz & 1u);
    }
}

static int parse_avi_stream(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
    if (n < 12u || memcmp(src, "RIFF", 4) != 0 || memcmp(src + 8, "AVI ", 4) != 0) return 0;
    snprintf(meta->container, sizeof meta->container, "avi");
    snprintf(meta->codec, sizeof meta->codec, "BI_RGB");
    meta->fps_num = 30u;
    meta->fps_den = 1u;

    size_t pos = 12u;
    while (pos + 8u <= n) {
        const char *ck = (const char *)(src + pos);
        uint32_t sz = rd_le32(src + pos + 4);
        pos += 8u;
        if (sz > n - pos) break;
        if (!memcmp(ck, "LIST", 4) && sz >= 4u) {
            const char *lt = (const char *)(src + pos);
            if (!memcmp(lt, "hdrl", 4)) parse_avi_hdrl(src + pos + 4u, sz - 4u, meta);
            else if (!memcmp(lt, "movi", 4)) parse_avi_movi(src, pos + 4u, sz - 4u, meta, frames);
        }
        pos += sz + (sz & 1u);
    }
    meta->frame_count = frames->n;
    return meta->width > 0u && meta->height > 0u && frames->n > 0u;
}

/* ---- EBML / WebM / Matroska (.webm / .mkv) parser ---- */
static int ebml_read_id(const uint8_t *buf, size_t len, size_t *pos, uint32_t *id_out){
    if (*pos >= len) return 0;
    uint8_t b0 = buf[*pos];
    if (!b0) return 0;
    unsigned nbytes = 1u;
    uint8_t mask = 0x80u;
    while (nbytes <= 4u && (b0 & mask) == 0u) { nbytes++; mask >>= 1; }
    if (nbytes > 4u || *pos + nbytes > len) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < nbytes; i++) v = (v << 8) | buf[*pos + i];
    *pos += nbytes;
    *id_out = v;
    return 1;
}

static int ebml_read_size(const uint8_t *buf, size_t len, size_t *pos, uint64_t *sz_out, int *unknown_out){
    if (unknown_out) *unknown_out = 0;
    if (*pos >= len) return 0;
    uint8_t b0 = buf[*pos];
    if (!b0) return 0;
    unsigned nbytes = 1u;
    uint8_t mask = 0x80u;
    while (nbytes <= 8u && (b0 & mask) == 0u) { nbytes++; mask >>= 1; }
    if (nbytes > 8u || *pos + nbytes > len) return 0;
    uint64_t v = b0 & (mask - 1u);
    uint64_t all_ones = mask - 1u;
    for (unsigned i = 1u; i < nbytes; i++) {
        v = (v << 8) | buf[*pos + i];
        all_ones = (all_ones << 8) | 0xFFu;
    }
    *pos += nbytes;
    if (v == all_ones) {
        if (unknown_out) *unknown_out = 1;
        *sz_out = len - *pos;
    } else {
        *sz_out = v;
    }
    return 1;
}

static uint64_t ebml_uint(const uint8_t *p, size_t n){
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8u; i++) v = (v << 8) | p[i];
    return v;
}

static int parse_ebml_block(const uint8_t *src, size_t boff, size_t blen,
                            uint64_t video_track, uint64_t cluster_ts,
                            const VideoMeta *meta, FrameVec *frames){
    size_t p = 0;
    uint64_t tnum = 0;
    if (!ebml_read_size(src + boff, blen, &p, &tnum, NULL)) return 0;
    if (blen - p < 3u) return 0;
    int16_t rel_ts = (int16_t)(((uint16_t)src[boff + p] << 8) | src[boff + p + 1u]);
    uint8_t flags = src[boff + p + 2u];
    p += 3u;
    if (tnum != video_track) return 1;

    int64_t pts_i = (int64_t)cluster_ts + (int64_t)rel_ts;
    uint64_t pts = pts_i > 0 ? (uint64_t)pts_i : frames->n;
    uint8_t lacing = (flags >> 1) & 0x03u;

    if (lacing == 0u) {
        size_t flen = blen - p;
        if (!flen || flen > UINT32_MAX) return 0;
        FrameDesc fd = {
            .pts = pts,
            .payload_off = boff + p,
            .payload_len = (uint32_t)flen,
            .rgba = try_decode_frame_rgba(meta, src + boff + p, flen)
        };
        lp_push(frames, fd);
        return 1;
    }

    if (p >= blen) return 0;
    uint32_t nlaces = (uint32_t)src[boff + p++] + 1u;
    size_t *lsz = calloc(nlaces, sizeof *lsz);
    if (!lsz) return 0;

    if (lacing == 2u) {
        size_t rem = blen - p;
        if (rem == 0u || (rem % nlaces) != 0u) { free(lsz); return 0; }
        for (uint32_t i = 0; i < nlaces; i++) lsz[i] = rem / nlaces;
    } else if (lacing == 1u) {
        size_t sum = 0;
        for (uint32_t i = 0; i + 1u < nlaces; i++) {
            size_t s = 0;
            for (;;) {
                if (p >= blen) { free(lsz); return 0; }
                uint8_t b = src[boff + p++];
                s += b;
                if (b < 255u) break;
            }
            lsz[i] = s;
            sum += s;
        }
        if (sum > blen - p) { free(lsz); return 0; }
        lsz[nlaces - 1u] = (blen - p) - sum;
    } else {
        size_t sum = 0;
        int64_t prev = 0;
        for (uint32_t i = 0; i + 1u < nlaces; i++) {
            size_t p0 = p;
            uint64_t uv = 0;
            if (!ebml_read_size(src + boff, blen, &p, &uv, NULL)) { free(lsz); return 0; }
            if (i == 0u) {
                prev = (int64_t)uv;
            } else {
                unsigned nb = (unsigned)(p - p0);
                int64_t bias = ((int64_t)1 << (nb * 7u - 1u)) - 1;
                prev += (int64_t)uv - bias;
            }
            if (prev <= 0) { free(lsz); return 0; }
            lsz[i] = (size_t)prev;
            sum += (size_t)prev;
        }
        if (sum >= blen - p) { free(lsz); return 0; }
        lsz[nlaces - 1u] = (blen - p) - sum;
    }

    for (uint32_t i = 0; i < nlaces; i++) {
        if (!lsz[i] || lsz[i] > blen - p || lsz[i] > UINT32_MAX) { free(lsz); return 0; }
        FrameDesc fd = {
            .pts = pts + i,
            .payload_off = boff + p,
            .payload_len = (uint32_t)lsz[i],
            .rgba = try_decode_frame_rgba(meta, src + boff + p, lsz[i])
        };
        lp_push(frames, fd);
        p += lsz[i];
    }
    free(lsz);
    return p == blen;
}

static int parse_ebml_stream(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
    size_t pos = 0;
    uint32_t eid = 0;
    uint64_t esz = 0;
    if (!ebml_read_id(src, n, &pos, &eid) || eid != 0x1A45DFA3u) return 0;
    if (!ebml_read_size(src, n, &pos, &esz, NULL) || esz > n - pos) return 0;
    pos += (size_t)esz;

    snprintf(meta->container, sizeof meta->container, "ebml");
    meta->fps_num = 1000u;
    meta->fps_den = 1u;

    uint64_t video_track = 0;
    while (pos < n) {
        int unk = 0;
        if (!ebml_read_id(src, n, &pos, &eid) || !ebml_read_size(src, n, &pos, &esz, &unk)) return 0;
        if (esz > n - pos) return 0;
        size_t seg_end = pos + (size_t)esz;
        if (eid == 0x18538067u) { /* Segment */
            size_t sp = pos;
            while (sp < seg_end) {
                uint32_t cid = 0; uint64_t csz = 0;
                if (!ebml_read_id(src, seg_end, &sp, &cid) || !ebml_read_size(src, seg_end, &sp, &csz, NULL)) return 0;
                if (csz > seg_end - sp) return 0;
                size_t cend = sp + (size_t)csz;

                if (cid == 0x1654AE6Bu) { /* Tracks */
                    size_t tp = sp;
                    while (tp < cend) {
                        uint32_t tid = 0; uint64_t tsz = 0;
                        if (!ebml_read_id(src, cend, &tp, &tid) || !ebml_read_size(src, cend, &tp, &tsz, NULL)) return 0;
                        if (tsz > cend - tp) return 0;
                        size_t tend = tp + (size_t)tsz;
                        if (tid == 0xAEu) { /* TrackEntry */
                            uint64_t tnum = 0, ttype = 0, pw = 0, ph = 0;
                            char cid_str[32] = "";
                            char fourcc[8] = "";
                            size_t ep = tp;
                            while (ep < tend) {
                                uint32_t fid = 0; uint64_t fsz = 0;
                                if (!ebml_read_id(src, tend, &ep, &fid) || !ebml_read_size(src, tend, &ep, &fsz, NULL)) return 0;
                                if (fsz > tend - ep) return 0;
                                if (fid == 0xD7u) tnum = ebml_uint(src + ep, (size_t)fsz);
                                else if (fid == 0x83u) ttype = ebml_uint(src + ep, (size_t)fsz);
                                else if (fid == 0x86u && fsz > 0) {
                                    size_t cl = (size_t)fsz < sizeof cid_str - 1u ? (size_t)fsz : sizeof cid_str - 1u;
                                    memcpy(cid_str, src + ep, cl); cid_str[cl] = 0;
                                } else if (fid == 0xE0u) { /* Video */
                                    size_t vp = ep, vend = ep + (size_t)fsz;
                                    while (vp < vend) {
                                        uint32_t vid = 0; uint64_t vsz = 0;
                                        if (!ebml_read_id(src, vend, &vp, &vid) || !ebml_read_size(src, vend, &vp, &vsz, NULL)) return 0;
                                        if (vsz > vend - vp) return 0;
                                        if (vid == 0xB0u) pw = ebml_uint(src + vp, (size_t)vsz);
                                        else if (vid == 0xBAu) ph = ebml_uint(src + vp, (size_t)vsz);
                                        else if (vid == 0x2EB524u && vsz == 4u) {
                                            memcpy(fourcc, src + vp, 4); fourcc[4] = 0;
                                        }
                                        vp += (size_t)vsz;
                                    }
                                }
                                ep += (size_t)fsz;
                            }
                            if (ttype == 1u && tnum > 0u && pw > 0u && ph > 0u && !video_track) {
                                video_track = tnum;
                                meta->width = (uint32_t)pw;
                                meta->height = (uint32_t)ph;
                                if (fourcc[0]) snprintf(meta->codec, sizeof meta->codec, "%s", fourcc);
                                else if (cid_str[0]) snprintf(meta->codec, sizeof meta->codec, "%s", cid_str);
                            }
                        }
                        tp = tend;
                    }
                } else if (cid == 0x1F43B675u && video_track > 0u) { /* Cluster */
                    uint64_t cluster_ts = 0;
                    size_t kp = sp;
                    while (kp < cend) {
                        uint32_t kid = 0; uint64_t ksz = 0;
                        if (!ebml_read_id(src, cend, &kp, &kid) || !ebml_read_size(src, cend, &kp, &ksz, NULL)) return 0;
                        if (ksz > cend - kp) return 0;
                        if (kid == 0xE7u) cluster_ts = ebml_uint(src + kp, (size_t)ksz);
                        else if (kid == 0xA3u) { /* SimpleBlock */
                            if (!parse_ebml_block(src, kp, (size_t)ksz, video_track, cluster_ts, meta, frames)) return 0;
                        } else if (kid == 0xA0u) { /* BlockGroup */
                            size_t gp = kp, gend = kp + (size_t)ksz;
                            while (gp < gend) {
                                uint32_t gid = 0; uint64_t gsz = 0;
                                if (!ebml_read_id(src, gend, &gp, &gid) || !ebml_read_size(src, gend, &gp, &gsz, NULL)) return 0;
                                if (gsz > gend - gp) return 0;
                                if (gid == 0xA1u) {
                                    if (!parse_ebml_block(src, gp, (size_t)gsz, video_track, cluster_ts, meta, frames)) return 0;
                                }
                                gp += (size_t)gsz;
                            }
                        }
                        kp += (size_t)ksz;
                    }
                }
                sp = cend;
            }
        }
        pos = seg_end;
    }
    meta->frame_count = frames->n;
    return meta->width > 0u && meta->height > 0u && frames->n > 0u;
}

static int parse_video_container(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
    memset(meta, 0, sizeof *meta);

    if (n >= 10u && !memcmp(src, "YUV4MPEG2 ", 10)) {
        return parse_y4m_stream(src, n, meta, frames);
    }

    if (n >= 32u && !memcmp(src, "DKIF", 4)) {
        snprintf(meta->container, sizeof meta->container, "ivf");
        snprintf(meta->codec, sizeof meta->codec, "%c%c%c%c", src[8], src[9], src[10], src[11]);
        meta->width = rd_le16(src + 12);
        meta->height = rd_le16(src + 14);
        meta->fps_num = rd_le32(src + 16);
        meta->fps_den = rd_le32(src + 20);
        if (!meta->fps_num) meta->fps_num = 30u;
        if (!meta->fps_den) meta->fps_den = 1u;
        uint32_t declared_frames = rd_le32(src + 24);
        size_t hdr_len = rd_le16(src + 6);
        if (hdr_len < 32u || hdr_len > n) return 0;
        size_t pos = hdr_len;
        while (pos < n) {
            if (n - pos < 12u) return 0;
            uint32_t fsz = rd_le32(src + pos);
            uint64_t pts = (uint64_t)rd_le32(src + pos + 4) | ((uint64_t)rd_le32(src + pos + 8) << 32);
            pos += 12u;
            if (fsz == 0u || fsz > n - pos) return 0;
            FrameDesc fd = {
                .pts = pts,
                .payload_off = pos,
                .payload_len = fsz,
                .rgba = try_decode_frame_rgba(meta, src + pos, fsz)
            };
            lp_push(frames, fd);
            pos += fsz;
        }
        meta->frame_count = frames->n;
        if (declared_frames && declared_frames != frames->n) return 0;
        return meta->width > 0u && meta->height > 0u && frames->n > 0u;
    }

    if (n >= 12u && !memcmp(src + 4, "ftyp", 4)) {
        return parse_isobmff_stream(src, n, meta, frames);
    }

    if (n >= 12u && !memcmp(src, "RIFF", 4) && !memcmp(src + 8, "AVI ", 4)) {
        return parse_avi_stream(src, n, meta, frames);
    }

    if (n >= 4u && src[0] == 0x1Au && src[1] == 0x45u && src[2] == 0xDFu && src[3] == 0xA3u) {
        return parse_ebml_stream(src, n, meta, frames);
    }

    return 0;
}

/* ---- Merkle DAG composition (16x16 spatial RGBA tiles + u8 packet blocks) ---- */

static Ref video_block_tree(Ref *items, size_t n){
    if (!n) return (Ref){ 0 };
    if (n == 1u) return items[0];
    if (n <= 4096u) return compose(items, (uint32_t)n, ref_above(items, n));
    size_t nup = (n + 4095u) / 4096u;
    Ref *up = malloc(sizeof *up * nup);
    for (size_t i = 0; i < nup; i++) {
        size_t a = i * 4096u;
        size_t k = n - a < 4096u ? n - a : 4096u;
        up[i] = k == 1u ? items[a] : compose(items + a, (uint32_t)k, ref_above(items + a, k));
    }
    Ref res = video_block_tree(up, nup);
    free(up);
    return res;
}

static Ref compose_u8_packet_tree(const lp_scalars *sc, const uint8_t *p, size_t plen){
    if (plen == 1u) return lp_scalar_u8(sc, p[0]);
    size_t nblk = (plen + 4095u) / 4096u;
    Ref *blks = malloc(sizeof *blks * nblk);
    Ref *brefs = malloc(sizeof *brefs * (plen < 4096u ? plen : 4096u));
    for (size_t b = 0; b < nblk; b++) {
        size_t off = b * 4096u;
        size_t cnt = plen - off < 4096u ? plen - off : 4096u;
        for (size_t k = 0; k < cnt; k++) brefs[k] = lp_scalar_u8(sc, p[off + k]);
        blks[b] = cnt == 1u ? brefs[0] : compose(brefs, (uint32_t)cnt, ref_above(brefs, cnt));
    }
    free(brefs);
    Ref root = video_block_tree(blks, nblk);
    free(blks);
    return root;
}

/* Decompose RGBA video frame into 16x16 spatial tiles of [R,G,B,A] decimal u8 tuples.
 * Unchanged 16x16 tiles across frames collapse automatically to identical BLAKE3-128 IDs. */
static Ref compose_rgba_tile_dag(const lp_scalars *sc, const uint8_t *rgba, uint32_t w, uint32_t h){
    uint32_t tiles_x = (w + VIDEO_TILE_DIM - 1u) / VIDEO_TILE_DIM;
    uint32_t tiles_y = (h + VIDEO_TILE_DIM - 1u) / VIDEO_TILE_DIM;
    size_t ntiles = (size_t)tiles_x * (size_t)tiles_y;
    Ref *tiles = malloc(sizeof *tiles * ntiles);

    for (uint32_t ty = 0; ty < tiles_y; ty++) {
        uint32_t y0 = ty * VIDEO_TILE_DIM;
        uint32_t th = (h - y0) < VIDEO_TILE_DIM ? (h - y0) : VIDEO_TILE_DIM;
        for (uint32_t tx = 0; tx < tiles_x; tx++) {
            uint32_t x0 = tx * VIDEO_TILE_DIM;
            uint32_t tw = (w - x0) < VIDEO_TILE_DIM ? (w - x0) : VIDEO_TILE_DIM;
            Ref tile_rows[VIDEO_TILE_DIM];
            for (uint32_t ry = 0; ry < th; ry++) {
                Ref row_px[VIDEO_TILE_DIM];
                const uint8_t *rp = rgba + ((size_t)(y0 + ry) * w + x0) * 4u;
                for (uint32_t rx = 0; rx < tw; rx++) {
                    const uint8_t *px = rp + (size_t)rx * 4u;
                    Ref ch[4] = {
                        lp_scalar_u8(sc, px[0]),
                        lp_scalar_u8(sc, px[1]),
                        lp_scalar_u8(sc, px[2]),
                        lp_scalar_u8(sc, px[3])
                    };
                    row_px[rx] = compose(ch, 4, ref_above(ch, 4));
                }
                tile_rows[ry] = tw == 1u ? row_px[0] : compose(row_px, tw, ref_above(row_px, tw));
            }
            tiles[(size_t)ty * tiles_x + tx] = th == 1u
                ? tile_rows[0]
                : compose(tile_rows, th, ref_above(tile_rows, th));
        }
    }

    Ref root = video_block_tree(tiles, ntiles);
    free(tiles);
    return root;
}

static void video_read(const Recipe *r, File *f, const uint8_t *src, size_t n){
    (void)r;
    VideoMeta meta;
    FrameVec frames = { 0 };
    if (!parse_video_container(src, n, &meta, &frames) || frames.n == 0) {
        free_frame_vec(&frames);
        f->invalid = 1;
        return;
    }

    lp_scalars *sc = lp_scalars_of(T0, video_compose_sink, NULL);
    Ref raster_tag = text_ref(CTX[0], (const uint8_t *)VIDEO_RASTER_MAGIC, sizeof VIDEO_RASTER_MAGIC - 1);
    Ref packet_tag = text_ref(CTX[0], (const uint8_t *)VIDEO_PACKET_MAGIC, sizeof VIDEO_PACKET_MAGIC - 1);

    size_t nf = frames.n;
    Ref *frefs = malloc(sizeof *frefs * nf);
    for (size_t i = 0; i < nf; i++) {
        const FrameDesc *fd = &frames.v[i];
        if (fd->rgba) {
            Ref tiles_root = compose_rgba_tile_dag(sc, fd->rgba, meta.width, meta.height);
            Ref fp[3] = {
                raster_tag,
                lp_ref_u64(T0, fd->pts, video_compose_sink, NULL),
                tiles_root
            };
            frefs[i] = compose(fp, 3, ref_above(fp, 3));
        } else {
            Ref pay_root = compose_u8_packet_tree(sc, src + fd->payload_off, fd->payload_len);
            Ref fp[4] = {
                packet_tag,
                lp_ref_u64(T0, fd->pts, video_compose_sink, NULL),
                lp_ref_u64(T0, fd->payload_len, video_compose_sink, NULL),
                pay_root
            };
            frefs[i] = compose(fp, 4, ref_above(fp, 4));
        }
    }
    Ref frames_root = video_block_tree(frefs, nf);
    free(frefs);
    lp_scalars_free(sc);
    free_frame_vec(&frames);

    const char *codec_str = meta.codec[0] ? meta.codec : "raw";
    Ref hdr_parts[8] = {
        text_ref(CTX[0], (const uint8_t *)VIDEO_MAGIC, sizeof VIDEO_MAGIC - 1),
        text_ref(CTX[0], (const uint8_t *)meta.container, strlen(meta.container)),
        text_ref(CTX[0], (const uint8_t *)codec_str, strlen(codec_str)),
        lp_ref_u64(T0, meta.width, video_compose_sink, NULL),
        lp_ref_u64(T0, meta.height, video_compose_sink, NULL),
        lp_ref_u64(T0, meta.fps_num ? meta.fps_num : 30u, video_compose_sink, NULL),
        lp_ref_u64(T0, meta.fps_den ? meta.fps_den : 1u, video_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)nf, video_compose_sink, NULL)
    };
    Ref hdr = compose(hdr_parts, 8, ref_above(hdr_parts, 8));
    Ref root_parts[2] = { hdr, frames_root };
    Ref content = compose(root_parts, 2, ref_above(root_parts, 2));

    Ref vclaim_p[3] = {
        content,
        text_ref(CTX[0], (const uint8_t *)"video_track", 11),
        hdr
    };
    Ref vc = compose(vclaim_p, 3, ref_above(vclaim_p, 3));
    lp_codec_emit_claim_record(f, &content, &vc, 1);

    f->trunk = content;
    f->laid = 0;
    f->records += 1;
}

/* ---- Reader-backed Video Frame & Container Realization ---- */

static int video_expand_ids(LpCodecReader *cr, const lp_id *id, lp_id *out, size_t max_out, size_t *count_out){
    *count_out = 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    size_t n = 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (n < max_out) out[n] = ch[i].id;
            n++;
        }
    }
    free(ch);
    *count_out = n;
    return n <= max_out;
}

typedef struct {
    char     container[16];
    char     codec[32];
    uint32_t width, height;
    uint32_t fps_num, fps_den;
    uint64_t nframes;
    lp_id    frames_root;
} VideoDagInfo;

static int find_video_content(LpCodecReader *cr, const lp_id *id, int depth, VideoDagInfo *info){
    if (depth > 4) return 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch == 2 && ch[0].run == 1 && ch[1].run == 1) {
        lp_id hp[8]; size_t hn = 0;
        if (video_expand_ids(cr, &ch[0].id, hp, 8, &hn) && hn == 8) {
            char *magic = NULL; size_t ml = 0;
            if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml)
                && ml == sizeof VIDEO_MAGIC - 1 && !memcmp(magic, VIDEO_MAGIC, ml)) {
                free(magic);
                char *cont = NULL, *cod = NULL;
                size_t cl1 = 0, cl2 = 0;
                uint64_t w = 0, h = 0, fn = 0, fd = 0, nf = 0;
                int ok = lp_codec_realize_text_cr(cr, &hp[1], &cont, &cl1)
                      && lp_codec_realize_text_cr(cr, &hp[2], &cod, &cl2)
                      && lp_codec_decode_u64_cr(cr, &hp[3], &w)
                      && lp_codec_decode_u64_cr(cr, &hp[4], &h)
                      && lp_codec_decode_u64_cr(cr, &hp[5], &fn)
                      && lp_codec_decode_u64_cr(cr, &hp[6], &fd)
                      && lp_codec_decode_u64_cr(cr, &hp[7], &nf)
                      && w > 0 && h > 0 && w <= 16384u && h <= 16384u && nf > 0;
                if (ok) {
                    memset(info, 0, sizeof *info);
                    snprintf(info->container, sizeof info->container, "%s", cont);
                    snprintf(info->codec, sizeof info->codec, "%s", cod);
                    info->width = (uint32_t)w;
                    info->height = (uint32_t)h;
                    info->fps_num = fn ? (uint32_t)fn : 30u;
                    info->fps_den = fd ? (uint32_t)fd : 1u;
                    info->nframes = nf;
                    info->frames_root = ch[1].id;
                    free(cont); free(cod); free(ch);
                    return 1;
                }
                free(cont); free(cod);
            } else {
                free(magic);
            }
        }
    }

    for (size_t v = 0; v < nch; v++) {
        if (find_video_content(cr, &ch[v].id, depth + 1, info)) {
            free(ch);
            return 1;
        }
    }
    free(ch);
    return 0;
}

static int collect_id_tree(LpCodecReader *cr, const lp_id *id, int depth,
                           size_t total, size_t *cursor, lp_id *out){
    if (*cursor >= total) return 0;
    if (depth == 0) {
        out[(*cursor)++] = *id;
        return 1;
    }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (!collect_id_tree(cr, &ch[i].id, depth - 1, total, cursor, out)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

static int unpack_id_sequence(LpCodecReader *cr, const lp_id *root, size_t total, lp_id *out){
    if (!total) return 0;
    uint64_t nb = total;
    int depth = 0;
    while (nb > 1u) { depth++; nb = (nb + 4095u) / 4096u; }
    size_t cur = 0;
    return collect_id_tree(cr, root, depth, total, &cur, out) && cur == total;
}

static int decode_video_px(LpCodecReader *cr, const lp_id *px_id, uint8_t rgba[4]){
    lp_id ch[4]; size_t n = 0;
    if (!video_expand_ids(cr, px_id, ch, 4, &n) || n != 4u) return 0;
    for (size_t i = 0; i < 4u; i++) {
        if (!lp_codec_decode_u8_cr(cr, &ch[i], &rgba[i])) return 0;
    }
    return 1;
}

static int decode_tile_row(LpCodecReader *cr, const lp_id *row_id, uint32_t tw, uint8_t *dst_row){
    if (tw == 1u) return decode_video_px(cr, row_id, dst_row);
    lp_id px_ids[VIDEO_TILE_DIM]; size_t n = 0;
    if (!video_expand_ids(cr, row_id, px_ids, VIDEO_TILE_DIM, &n) || n != tw) return 0;
    for (uint32_t rx = 0; rx < tw; rx++) {
        if (!decode_video_px(cr, &px_ids[rx], dst_row + (size_t)rx * 4u)) return 0;
    }
    return 1;
}

static int decode_rgba_tiles(LpCodecReader *cr, const lp_id *tiles_root,
                             uint32_t w, uint32_t h, uint8_t *rgba){
    uint32_t tiles_x = (w + VIDEO_TILE_DIM - 1u) / VIDEO_TILE_DIM;
    uint32_t tiles_y = (h + VIDEO_TILE_DIM - 1u) / VIDEO_TILE_DIM;
    size_t ntiles = (size_t)tiles_x * (size_t)tiles_y;
    lp_id *tile_ids = malloc(sizeof *tile_ids * ntiles);
    if (!tile_ids) return 0;
    if (!unpack_id_sequence(cr, tiles_root, ntiles, tile_ids)) {
        free(tile_ids);
        return 0;
    }

    for (size_t ti = 0; ti < ntiles; ti++) {
        uint32_t ty = (uint32_t)(ti / tiles_x);
        uint32_t tx = (uint32_t)(ti % tiles_x);
        uint32_t x0 = tx * VIDEO_TILE_DIM;
        uint32_t y0 = ty * VIDEO_TILE_DIM;
        uint32_t tw = (w - x0) < VIDEO_TILE_DIM ? (w - x0) : VIDEO_TILE_DIM;
        uint32_t th = (h - y0) < VIDEO_TILE_DIM ? (h - y0) : VIDEO_TILE_DIM;

        if (th == 1u) {
            if (!decode_tile_row(cr, &tile_ids[ti], tw, rgba + ((size_t)y0 * w + x0) * 4u)) {
                free(tile_ids);
                return 0;
            }
        } else {
            lp_id row_ids[VIDEO_TILE_DIM]; size_t nr = 0;
            if (!video_expand_ids(cr, &tile_ids[ti], row_ids, VIDEO_TILE_DIM, &nr) || nr != th) {
                free(tile_ids);
                return 0;
            }
            for (uint32_t ry = 0; ry < th; ry++) {
                if (!decode_tile_row(cr, &row_ids[ry], tw, rgba + ((size_t)(y0 + ry) * w + x0) * 4u)) {
                    free(tile_ids);
                    return 0;
                }
            }
        }
    }
    free(tile_ids);
    return 1;
}

static int collect_pkt_leaf(LpCodecReader *cr, const lp_id *id, size_t total_len,
                            size_t *cursor, uint8_t *dst){
    size_t rem = total_len - *cursor;
    size_t expected = rem < 4096u ? rem : 4096u;
    if (expected == 1u) {
        uint8_t b = 0;
        if (!lp_codec_decode_u8_cr(cr, id, &b)) return 0;
        dst[(*cursor)++] = b;
        return 1;
    }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    size_t got = 0;
    for (size_t i = 0; i < nch; i++) {
        uint8_t b = 0;
        if (!lp_codec_decode_u8_cr(cr, &ch[i].id, &b) || *cursor + ch[i].run > total_len) {
            free(ch);
            return 0;
        }
        memset(dst + *cursor, b, ch[i].run);
        *cursor += ch[i].run;
        got += ch[i].run;
    }
    free(ch);
    return got == expected;
}

static int collect_pkt_tree(LpCodecReader *cr, const lp_id *id, int depth,
                            size_t total_len, size_t *cursor, uint8_t *dst){
    if (*cursor >= total_len) return 0;
    if (depth == 0) return collect_pkt_leaf(cr, id, total_len, cursor, dst);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (!collect_pkt_tree(cr, &ch[i].id, depth - 1, total_len, cursor, dst)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

static int unpack_packet_bytes(LpCodecReader *cr, const lp_id *pay_root, size_t plen, uint8_t *dst){
    if (!plen) return 0;
    if (plen == 1u) return lp_codec_decode_u8_cr(cr, pay_root, dst);
    uint64_t nb = (plen + 4095u) / 4096u;
    int depth = 0;
    while (nb > 1u) { depth++; nb = (nb + 4095u) / 4096u; }
    size_t cur = 0;
    return collect_pkt_tree(cr, pay_root, depth, plen, &cur, dst) && cur == plen;
}

/* Returns 1 for raster frame (rgba_out malloc'd), 2 for packet frame (pkt_out malloc'd), 0 on error. */
static int decode_video_frame_node(LpCodecReader *cr, const lp_id *frame_id,
                                   uint32_t w, uint32_t h, uint64_t *pts_out,
                                   uint8_t **rgba_out, uint8_t **pkt_out, size_t *pkt_len_out){
    *rgba_out = NULL;
    *pkt_out = NULL;
    *pkt_len_out = 0;

    lp_id fp[4]; size_t n = 0;
    if (!video_expand_ids(cr, frame_id, fp, 4, &n) || (n != 3u && n != 4u)) return 0;

    char *tag = NULL; size_t tl = 0;
    if (!lp_codec_realize_text_cr(cr, &fp[0], &tag, &tl)) return 0;
    uint64_t pts = 0;
    if (!lp_codec_decode_u64_cr(cr, &fp[1], &pts)) { free(tag); return 0; }
    *pts_out = pts;

    if (n == 3u && tl == sizeof VIDEO_RASTER_MAGIC - 1 && !memcmp(tag, VIDEO_RASTER_MAGIC, tl)) {
        free(tag);
        lp_codec_reader_prefetch_dag(cr, &fp[2], 8);
        size_t npx = (size_t)w * (size_t)h;
        uint8_t *rgba = malloc(npx * 4u);
        if (!rgba) return 0;
        if (!decode_rgba_tiles(cr, &fp[2], w, h, rgba)) {
            free(rgba);
            return 0;
        }
        *rgba_out = rgba;
        return 1;
    }

    if (n == 4u && tl == sizeof VIDEO_PACKET_MAGIC - 1 && !memcmp(tag, VIDEO_PACKET_MAGIC, tl)) {
        free(tag);
        uint64_t plen = 0;
        if (!lp_codec_decode_u64_cr(cr, &fp[2], &plen) || !plen || plen > (1u << 28)) return 0;
        lp_codec_reader_prefetch_dag(cr, &fp[3], 8);
        uint8_t *pkt = malloc((size_t)plen);
        if (!pkt) return 0;
        if (!unpack_packet_bytes(cr, &fp[3], (size_t)plen, pkt)) {
            free(pkt);
            return 0;
        }
        *pkt_out = pkt;
        *pkt_len_out = (size_t)plen;
        return 2;
    }

    free(tag);
    return 0;
}

int lp_video_realize_frame_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                      uint64_t frame_index, uint8_t **png_out, size_t *png_len){
    *png_out = NULL;
    *png_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 10);

    VideoDagInfo info;
    if (!find_video_content(&cr, root, 0, &info) || frame_index >= info.nframes || info.nframes > (1u << 24)) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &info.frames_root, 6);
    lp_id *frame_ids = malloc(sizeof *frame_ids * (size_t)info.nframes);
    if (!frame_ids || !unpack_id_sequence(&cr, &info.frames_root, (size_t)info.nframes, frame_ids)) {
        free(frame_ids);
        lp_codec_reader_close(&cr);
        return 0;
    }

    uint64_t pts = 0;
    uint8_t *rgba = NULL, *pkt = NULL;
    size_t pkt_len = 0;
    int kind = decode_video_frame_node(&cr, &frame_ids[frame_index], info.width, info.height,
                                       &pts, &rgba, &pkt, &pkt_len);
    free(frame_ids);
    lp_codec_reader_close(&cr);
    free(pkt);
    if (kind != 1 || !rgba) {
        free(rgba);
        return 0;
    }

    int ok = lp_rgba_encode_png(rgba, info.width, info.height, png_out, png_len);
    free(rgba);
    return ok;
}

int lp_video_realize_frame_png(const lp_id *root, const lp_tier0_record *t0, uint64_t frame_index,
                               uint8_t **png_out, size_t *png_len){
    return lp_video_realize_frame_png_reader(root, t0, NULL, frame_index, png_out, png_len);
}

static void rgba_to_ycbcr444(const uint8_t *rgba, uint32_t w, uint32_t h,
                             uint8_t *yp, uint8_t *up, uint8_t *vp, uint8_t *ap){
    size_t npx = (size_t)w * (size_t)h;
    for (size_t i = 0; i < npx; i++) {
        int r = rgba[i * 4u + 0];
        int g = rgba[i * 4u + 1];
        int b = rgba[i * 4u + 2];
        yp[i] = clamp_u8_int(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        up[i] = clamp_u8_int(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
        vp[i] = clamp_u8_int(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        if (ap) ap[i] = rgba[i * 4u + 3];
    }
}

int lp_video_realize_y4m_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **y4m_out, size_t *y4m_len){
    *y4m_out = NULL;
    *y4m_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 10);

    VideoDagInfo info;
    if (!find_video_content(&cr, root, 0, &info) || info.nframes > (1u << 20)) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &info.frames_root, 6);
    lp_id *frame_ids = malloc(sizeof *frame_ids * (size_t)info.nframes);
    if (!frame_ids || !unpack_id_sequence(&cr, &info.frames_root, (size_t)info.nframes, frame_ids)) {
        free(frame_ids);
        lp_codec_reader_close(&cr);
        return 0;
    }

    int has_alpha = !strcmp(info.codec, "C444alpha");
    lp_buf out = { 0 };
    lp_buf_fmt(&out, "YUV4MPEG2 W%u H%u F%u:%u Ip A1:1 %s\n",
               info.width, info.height, info.fps_num, info.fps_den,
               has_alpha ? "C444alpha" : "C444");

    size_t npx = (size_t)info.width * (size_t)info.height;
    size_t plane_bytes = npx * (has_alpha ? 4u : 3u);
    uint8_t *planes = malloc(plane_bytes);
    int ok = (planes != NULL);

    for (size_t fi = 0; ok && fi < (size_t)info.nframes; fi++) {
        uint64_t pts = 0;
        uint8_t *rgba = NULL, *pkt = NULL;
        size_t pkt_len = 0;
        int kind = decode_video_frame_node(&cr, &frame_ids[fi], info.width, info.height,
                                           &pts, &rgba, &pkt, &pkt_len);
        free(pkt);
        if (kind != 1 || !rgba) {
            free(rgba);
            ok = 0;
            break;
        }
        rgba_to_ycbcr444(rgba, info.width, info.height,
                         planes, planes + npx, planes + npx * 2u,
                         has_alpha ? planes + npx * 3u : NULL);
        free(rgba);
        lp_buf_put(&out, "FRAME\n", 6u);
        lp_buf_put(&out, planes, plane_bytes);
    }

    free(planes);
    free(frame_ids);
    lp_codec_reader_close(&cr);
    if (!ok) {
        lp_buf_free(&out);
        return 0;
    }

    *y4m_len = out.n;
    *y4m_out = (uint8_t *)lp_buf_take(&out);
    return 1;
}

int lp_video_realize_y4m(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **y4m_out, size_t *y4m_len){
    return lp_video_realize_y4m_reader(root, t0, NULL, y4m_out, y4m_len);
}

int lp_video_realize_ivf_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **ivf_out, size_t *ivf_len){
    *ivf_out = NULL;
    *ivf_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 10);

    VideoDagInfo info;
    if (!find_video_content(&cr, root, 0, &info)
        || info.width > 65535u || info.height > 65535u || info.nframes > UINT32_MAX) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &info.frames_root, 6);
    lp_id *frame_ids = malloc(sizeof *frame_ids * (size_t)info.nframes);
    if (!frame_ids || !unpack_id_sequence(&cr, &info.frames_root, (size_t)info.nframes, frame_ids)) {
        free(frame_ids);
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_buf frames_buf = { 0 };
    int first_kind = 0;
    int ok = 1;

    for (size_t fi = 0; ok && fi < (size_t)info.nframes; fi++) {
        uint64_t pts = 0;
        uint8_t *rgba = NULL, *pkt = NULL;
        size_t pkt_len = 0;
        int kind = decode_video_frame_node(&cr, &frame_ids[fi], info.width, info.height,
                                           &pts, &rgba, &pkt, &pkt_len);
        if (!kind || (first_kind && kind != first_kind)) {
            free(rgba); free(pkt);
            ok = 0; break;
        }
        first_kind = kind;
        const uint8_t *pay = (kind == 1) ? rgba : pkt;
        size_t pay_len = (kind == 1) ? ((size_t)info.width * info.height * 4u) : pkt_len;
        if (pay_len > UINT32_MAX) {
            free(rgba); free(pkt);
            ok = 0; break;
        }
        uint8_t fhdr[12];
        wr_le32(fhdr, (uint32_t)pay_len);
        wr_le32(fhdr + 4, (uint32_t)pts);
        wr_le32(fhdr + 8, (uint32_t)(pts >> 32));
        lp_buf_put(&frames_buf, fhdr, 12u);
        lp_buf_put(&frames_buf, pay, pay_len);
        free(rgba);
        free(pkt);
    }

    free(frame_ids);
    lp_codec_reader_close(&cr);
    if (!ok) {
        lp_buf_free(&frames_buf);
        return 0;
    }

    uint8_t hdr[32];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "DKIF", 4);
    wr_le16(hdr + 4, 0u);
    wr_le16(hdr + 6, 32u);
    if (first_kind == 1) {
        memcpy(hdr + 8, "RGBA", 4);
    } else {
        char fcc[4] = { 'V', 'P', '8', '0' };
        size_t cl = strlen(info.codec);
        if (cl >= 4u) memcpy(fcc, info.codec, 4);
        memcpy(hdr + 8, fcc, 4);
    }
    wr_le16(hdr + 12, (uint16_t)info.width);
    wr_le16(hdr + 14, (uint16_t)info.height);
    wr_le32(hdr + 16, info.fps_num);
    wr_le32(hdr + 20, info.fps_den);
    wr_le32(hdr + 24, (uint32_t)info.nframes);
    wr_le32(hdr + 28, 0u);

    lp_buf out = { 0 };
    lp_buf_put(&out, hdr, 32u);
    lp_buf_put(&out, frames_buf.b, frames_buf.n);
    lp_buf_free(&frames_buf);

    *ivf_len = out.n;
    *ivf_out = (uint8_t *)lp_buf_take(&out);
    return 1;
}

int lp_video_realize_ivf(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **ivf_out, size_t *ivf_len){
    return lp_video_realize_ivf_reader(root, t0, NULL, ivf_out, ivf_len);
}

int lp_video_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **video_out, size_t *video_len){
    *video_out = NULL;
    *video_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 6);
    VideoDagInfo info;
    int have = find_video_content(&cr, root, 0, &info);
    lp_codec_reader_close(&cr);
    if (!have) return 0;

    if (!strcmp(info.container, "y4m"))
        return lp_video_realize_y4m_reader(root, t0, rd, video_out, video_len);
    if (lp_video_realize_ivf_reader(root, t0, rd, video_out, video_len))
        return 1;
    return lp_video_realize_y4m_reader(root, t0, rd, video_out, video_len);
}

int lp_video_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **video_out, size_t *video_len){
    return lp_video_realize_reader(root, t0, NULL, video_out, video_len);
}

const NativeGrammar video_grammar = {
    "video", video_says, video_done, video_read, NULL, NULL, NULL
};
