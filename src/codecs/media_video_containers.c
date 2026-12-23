#include "media_video_internal.h"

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

int lp_video_parse_isobmff(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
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

int lp_video_parse_avi(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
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

int lp_video_parse_ebml(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames){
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

