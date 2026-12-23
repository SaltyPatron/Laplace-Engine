#include "media_video_internal.h"
extern unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len,
                                            int *x, int *y, int *channels_in_file,
                                            int desired_channels);
extern void stbi_image_free(void *retval_from_stbi_load);

static lp_ref video_compose_sink(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier){
    (void)sink;
    return compose(ch, n, tier);
}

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

uint8_t *try_decode_frame_rgba(const VideoMeta *meta, const uint8_t *pay, size_t len){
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
        return lp_video_parse_isobmff(src, n, meta, frames);
    }

    if (n >= 12u && !memcmp(src, "RIFF", 4) && !memcmp(src + 8, "AVI ", 4)) {
        return lp_video_parse_avi(src, n, meta, frames);
    }

    if (n >= 4u && src[0] == 0x1Au && src[1] == 0x45u && src[2] == 0xDFu && src[3] == 0xA3u) {
        return lp_video_parse_ebml(src, n, meta, frames);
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

const NativeGrammar video_grammar = {
    "video", video_says, video_done, video_read, NULL, NULL, NULL
};

