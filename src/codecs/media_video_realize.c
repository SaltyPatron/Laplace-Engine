#include "codecs.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIDEO_MAGIC        "lp-video-v1"
#define VIDEO_RASTER_MAGIC "lp-video-raster-v1"
#define VIDEO_PACKET_MAGIC "lp-video-packet-v1"
#define VIDEO_TILE_DIM     16u

static inline uint8_t clamp_u8_int(int v){ return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static inline void wr_le16(uint8_t *p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr_le32(uint8_t *p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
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
