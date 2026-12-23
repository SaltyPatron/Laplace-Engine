#include "codecs.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AUDIO_MAGIC      "lp-audio-v1"
#define OPUS_MAGIC       "lp-opus-v1"
#define AUDIO_FRAME_SIZE 1024u

static inline void put_le16(uint8_t *p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void put_le32(uint8_t *p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_le64(uint8_t *p, uint64_t v){
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (i * 8));
}
static uint32_t ogg_crc_step(uint32_t crc, const uint8_t *p, size_t n){
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint32_t)p[i] << 24;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
    }
    return crc;
}

static uint32_t ogg_page_crc(const uint8_t *hdr27, const uint8_t *segs, uint8_t nsegs,
                             const uint8_t *body, size_t body_len){
    static const uint8_t zero4[4] = { 0, 0, 0, 0 };
    uint32_t crc = ogg_crc_step(0u, hdr27, 22u);
    crc = ogg_crc_step(crc, zero4, 4u);
    crc = ogg_crc_step(crc, hdr27 + 26u, 1u);
    if (nsegs) crc = ogg_crc_step(crc, segs, nsegs);
    if (body_len) crc = ogg_crc_step(crc, body, body_len);
    return crc;
}

/* ---- Reader-backed PCM16 WAV & Ogg Opus Realizers ---- */

static int expand_node_ids(LpCodecReader *cr, const lp_id *id, lp_id *out, size_t max_out, size_t *count_out){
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

static int find_audio_content(LpCodecReader *cr, const lp_id *id, int depth,
                              uint32_t *sr_out, uint32_t *ch_out, uint64_t *nf_out,
                              lp_id *blocks_root_out){
    if (depth > 4) return 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch == 2 && ch[0].run == 1 && ch[1].run == 1) {
        lp_id hp[4]; size_t hn = 0;
        if (expand_node_ids(cr, &ch[0].id, hp, 4, &hn) && hn == 4) {
            char *magic = NULL; size_t ml = 0;
            if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml)
                && ml == sizeof AUDIO_MAGIC - 1 && !memcmp(magic, AUDIO_MAGIC, ml)) {
                free(magic);
                uint64_t sr = 0, ch_cnt = 0, nf = 0;
                if (lp_codec_decode_u64_cr(cr, &hp[1], &sr)
                    && lp_codec_decode_u64_cr(cr, &hp[2], &ch_cnt)
                    && lp_codec_decode_u64_cr(cr, &hp[3], &nf)
                    && sr > 0 && ch_cnt > 0 && nf > 0) {
                    *sr_out = (uint32_t)sr;
                    *ch_out = (uint32_t)ch_cnt;
                    *nf_out = nf;
                    *blocks_root_out = ch[1].id;
                    free(ch);
                    return 1;
                }
            }
            free(magic);
        }
    }

    for (size_t v = 0; v < nch; v++) {
        if (find_audio_content(cr, &ch[v].id, depth + 1, sr_out, ch_out, nf_out, blocks_root_out)) {
            free(ch);
            return 1;
        }
    }
    free(ch);
    return 0;
}

static int collect_frame_samples(LpCodecReader *cr, const lp_id *frame_id,
                                 size_t block_samples_cap, size_t total_samples,
                                 size_t *cursor, int16_t *pcm){
    size_t rem = total_samples - *cursor;
    size_t expected = rem < block_samples_cap ? rem : block_samples_cap;
    if (expected == 1u) {
        int16_t s = 0;
        if (!lp_codec_decode_i16_cr(cr, frame_id, &s)) return 0;
        pcm[(*cursor)++] = s;
        return 1;
    }

    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, frame_id, &ch, &nch)) return 0;
    size_t got = 0;
    for (size_t v = 0; v < nch; v++) {
        int16_t s = 0;
        if (!lp_codec_decode_i16_cr(cr, &ch[v].id, &s) || *cursor + ch[v].run > total_samples) {
            free(ch);
            return 0;
        }
        for (uint32_t k = 0; k < ch[v].run; k++) {
            pcm[(*cursor)++] = s;
            got++;
        }
    }
    free(ch);
    return got == expected;
}

static int collect_audio_blocks(LpCodecReader *cr, const lp_id *id, int depth,
                                size_t block_samples_cap, size_t total_samples,
                                size_t *cursor, int16_t *pcm){
    if (*cursor >= total_samples) return 0;
    if (depth == 0) return collect_frame_samples(cr, id, block_samples_cap, total_samples, cursor, pcm);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t v = 0; v < nch; v++) {
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (!collect_audio_blocks(cr, &ch[v].id, depth - 1, block_samples_cap, total_samples, cursor, pcm)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

int lp_audio_realize_wav_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **wav_out, size_t *wav_len){
    *wav_out = NULL;
    *wav_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 10);

    uint32_t sr = 0, ch = 0;
    uint64_t nf = 0;
    lp_id blocks_root = { 0 };
    if (!find_audio_content(&cr, root, 0, &sr, &ch, &nf, &blocks_root)
        || nf > (uint64_t)((SIZE_MAX - 44u) / ch / 2u)) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &blocks_root, 10);

    size_t total_samples = (size_t)nf * ch;
    size_t data_bytes = total_samples * 2u;
    uint8_t *buf = malloc(44u + data_bytes);
    if (!buf) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    uint64_t nb = (nf + AUDIO_FRAME_SIZE - 1u) / AUDIO_FRAME_SIZE;
    int block_depth = 0;
    while (nb > 1u) { block_depth++; nb = (nb + 4095u) / 4096u; }

    int16_t *pcm = (int16_t *)(buf + 44u);
    size_t cursor = 0;
    int ok = collect_audio_blocks(&cr, &blocks_root, block_depth, (size_t)AUDIO_FRAME_SIZE * ch,
                                  total_samples, &cursor, pcm) && cursor == total_samples;
    lp_codec_reader_close(&cr);
    if (!ok) {
        free(buf);
        return 0;
    }

    memcpy(buf, "RIFF", 4);
    put_le32(buf + 4, (uint32_t)(36u + data_bytes));
    memcpy(buf + 8, "WAVE", 4);
    memcpy(buf + 12, "fmt ", 4);
    put_le32(buf + 16, 16u);
    put_le16(buf + 20, 1u); /* PCM */
    put_le16(buf + 22, (uint16_t)ch);
    put_le32(buf + 24, sr);
    put_le32(buf + 28, sr * ch * 2u);
    put_le16(buf + 32, (uint16_t)(ch * 2u));
    put_le16(buf + 34, 16u);
    memcpy(buf + 36, "data", 4);
    put_le32(buf + 40, (uint32_t)data_bytes);

    *wav_out = buf;
    *wav_len = 44u + data_bytes;
    return 1;
}

int lp_audio_realize_wav(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **wav_out, size_t *wav_len){
    return lp_audio_realize_wav_reader(root, t0, NULL, wav_out, wav_len);
}

static int find_opus_content(LpCodecReader *cr, const lp_id *id, int depth,
                             uint32_t *serial_out, uint64_t *npages_out, lp_id *pages_root_out){
    if (depth > 4) return 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch == 2 && ch[0].run == 1 && ch[1].run == 1) {
        lp_id hp[9]; size_t hn = 0;
        if (expand_node_ids(cr, &ch[0].id, hp, 9, &hn) && hn == 9) {
            char *magic = NULL; size_t ml = 0;
            if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml)
                && ml == sizeof OPUS_MAGIC - 1 && !memcmp(magic, OPUS_MAGIC, ml)) {
                free(magic);
                uint64_t serial = 0, npages = 0;
                if (lp_codec_decode_u64_cr(cr, &hp[7], &serial)
                    && lp_codec_decode_u64_cr(cr, &hp[8], &npages)
                    && serial <= UINT32_MAX && npages > 0) {
                    *serial_out = (uint32_t)serial;
                    *npages_out = npages;
                    *pages_root_out = ch[1].id;
                    free(ch);
                    return 1;
                }
            }
            free(magic);
        }
    }

    for (size_t v = 0; v < nch; v++) {
        if (find_opus_content(cr, &ch[v].id, depth + 1, serial_out, npages_out, pages_root_out)) {
            free(ch);
            return 1;
        }
    }
    free(ch);
    return 0;
}

static int emit_opus_page(LpCodecReader *cr, const lp_id *page_id, uint32_t serial,
                          uint32_t *seq_io, lp_buf *out){
    lp_id pp[5]; size_t np = 0;
    if (!expand_node_ids(cr, page_id, pp, 5, &np) || np < 3u || np > 5u) return 0;
    uint8_t htype = 0, nsegs = 0;
    uint64_t granule = 0;
    if (!lp_codec_decode_u8_cr(cr, &pp[0], &htype)
        || !lp_codec_decode_u64_cr(cr, &pp[1], &granule)
        || !lp_codec_decode_u8_cr(cr, &pp[2], &nsegs)) return 0;

    uint8_t segs[255];
    size_t body_len = 0;
    if (nsegs > 0u) {
        if (np < 4u || !lp_codec_unpack_bytes(cr, &pp[3], nsegs, segs)) return 0;
        for (uint8_t i = 0; i < nsegs; i++) body_len += segs[i];
    } else if (np != 3u) {
        return 0;
    }

    uint8_t *body = NULL;
    if (body_len > 0u) {
        if (np != 5u) return 0;
        body = malloc(body_len);
        if (!body) return 0;
        if (!lp_codec_unpack_bytes(cr, &pp[4], body_len, body)) {
            free(body);
            return 0;
        }
    } else if (nsegs > 0u && np != 4u) {
        return 0;
    }

    uint8_t hdr[27];
    memcpy(hdr, "OggS", 4);
    hdr[4] = 0u;
    hdr[5] = htype;
    put_le64(hdr + 6, granule);
    put_le32(hdr + 14, serial);
    put_le32(hdr + 18, (*seq_io)++);
    memset(hdr + 22, 0, 4);
    hdr[26] = nsegs;
    uint32_t crc = ogg_page_crc(hdr, segs, nsegs, body, body_len);
    put_le32(hdr + 22, crc);

    lp_buf_put(out, hdr, 27u);
    if (nsegs) lp_buf_put(out, segs, nsegs);
    if (body_len) lp_buf_put(out, body, body_len);
    free(body);
    return 1;
}

static int emit_opus_pages_tree(LpCodecReader *cr, const lp_id *id, int depth,
                                uint32_t serial, uint64_t npages, uint32_t *seq_io, lp_buf *out){
    if (*seq_io >= npages) return 0;
    if (depth == 0) return emit_opus_page(cr, id, serial, seq_io, out);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (!emit_opus_pages_tree(cr, &ch[i].id, depth - 1, serial, npages, seq_io, out)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

int lp_audio_realize_opus_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                 uint8_t **opus_out, size_t *opus_len){
    *opus_out = NULL;
    *opus_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 12);

    uint32_t serial = 0;
    uint64_t npages = 0;
    lp_id pages_root = { 0 };
    if (!find_opus_content(&cr, root, 0, &serial, &npages, &pages_root) || npages > UINT32_MAX) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &pages_root, 10);

    uint64_t nb = npages;
    int depth = 0;
    while (nb > 1u) { depth++; nb = (nb + 4095u) / 4096u; }

    lp_buf out = { 0 };
    uint32_t seq = 0;
    int ok = emit_opus_pages_tree(&cr, &pages_root, depth, serial, npages, &seq, &out) && seq == npages;
    lp_codec_reader_close(&cr);
    if (!ok) {
        lp_buf_free(&out);
        return 0;
    }

    *opus_len = out.n;
    *opus_out = (uint8_t *)lp_buf_take(&out);
    return 1;
}

int lp_audio_realize_opus(const lp_id *root, const lp_tier0_record *t0,
                          uint8_t **opus_out, size_t *opus_len){
    return lp_audio_realize_opus_reader(root, t0, NULL, opus_out, opus_len);
}

int lp_audio_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **audio_out, size_t *audio_len){
    if (lp_audio_realize_wav_reader(root, t0, rd, audio_out, audio_len)) return 1;
    return lp_audio_realize_opus_reader(root, t0, rd, audio_out, audio_len);
}

int lp_audio_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **audio_out, size_t *audio_len){
    return lp_audio_realize_reader(root, t0, NULL, audio_out, audio_len);
}

