#include "codecs.h"
#include "laplace/os.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forward declarations matching vendored dr_wav.h / dr_flac.h / dr_mp3.h / stb_vorbis.c */
#define DR_WAV_NO_STDIO
#include "third_party/dr_wav.h"
#define DR_FLAC_NO_STDIO
#include "third_party/dr_flac.h"
#define DR_MP3_NO_STDIO
#include "third_party/dr_mp3.h"
#define STB_VORBIS_HEADER_ONLY
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_STDIO
#include "third_party/stb_vorbis.c"

#define AUDIO_MAGIC      "lp-audio-v1"
#define OPUS_MAGIC       "lp-opus-v1"
#define AUDIO_FRAME_SIZE 1024u

static lp_ref audio_compose_sink(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier){
    (void)sink;
    return compose(ch, n, tier);
}

static uint16_t au_rd_le16(const uint8_t *p){
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t au_rd_le32(const uint8_t *p){
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t au_rd_le64(const uint8_t *p){
    return (uint64_t)au_rd_le32(p) | ((uint64_t)au_rd_le32(p + 4) << 32);
}
static void put_le16(uint8_t *p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_le64(uint8_t *p, uint64_t v){
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

typedef struct {
    int  mode;
    int  nrefer;
    char refer[4][64];
    char relation[64];
} AudioRecipe;

const char *lp_audio_recipe_refers(const Recipe *r, int i){
    if (!r || !r->native_recipe || i < 0) return NULL;
    const AudioRecipe *ar = r->native_recipe;
    return i < ar->nrefer ? ar->refer[i] : NULL;
}

static int audio_says(Recipe *r, const char *path, char *tok){
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(AudioRecipe));
    AudioRecipe *ar = r->native_recipe;
    if (!strcmp(tok, "records")) {
        char *v = strtok(NULL, " \t\r\n");
        if (!v || (strcmp(v, "media") && strcmp(v, "audio") && strcmp(v, "samples"))) {
            fprintf(stderr, "%s: records media | audio | samples\n", path);
            return -1;
        }
        ar->mode = 1;
        return 1;
    }
    if (!strcmp(tok, "refer")) {
        char *field = strtok(NULL, " \t\r\n");
        if (!field || (strcmp(field, "{name}") && strcmp(field, "{file}"))) {
            fprintf(stderr, "%s: refer {name} TARGET...\n", path);
            return -1;
        }
        int added = 0;
        char *target = NULL;
        while ((target = strtok(NULL, " \t\r\n"))) {
            if (ar->nrefer >= 4 || strlen(target) >= sizeof ar->refer[0]) {
                fprintf(stderr, "%s: too many or overlong audio refer targets\n", path);
                return -1;
            }
            snprintf(ar->refer[ar->nrefer++], sizeof ar->refer[0], "%s", target);
            added++;
        }
        if (!added) {
            fprintf(stderr, "%s: refer {name} TARGET...\n", path);
            return -1;
        }
        if (!ar->relation[0]) snprintf(ar->relation, sizeof ar->relation, "audio");
        return 1;
    }
    if (!strcmp(tok, "relation")) {
        char *rest = strtok(NULL, "\r\n");
        while (rest && (*rest == ' ' || *rest == '\t')) rest++;
        if (!rest || *rest != '"') {
            fprintf(stderr, "%s: relation \"TEXT\" {name}\n", path);
            return -1;
        }
        const char *endq = strchr(rest + 1, '"');
        if (!endq || endq == rest + 1 || (size_t)(endq - (rest + 1)) >= sizeof ar->relation) {
            fprintf(stderr, "%s: relation \"TEXT\" {name}\n", path);
            return -1;
        }
        size_t rlen = (size_t)(endq - (rest + 1));
        memcpy(ar->relation, rest + 1, rlen);
        ar->relation[rlen] = 0;
        return 1;
    }
    fprintf(stderr, "%s: \"%s\" is not something an audio recipe says\n", path, tok);
    return -1;
}

static int audio_done(Recipe *r, const char *path){
    (void)path;
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(AudioRecipe));
    r->curated = 1;
    return 1;
}

static Ref audio_block_tree(Ref *items, size_t n){
    if (!n) return (Ref){ 0 };
    if (n == 1) return items[0];
    if (n <= 4096) return compose(items, (uint32_t)n, ref_above(items, n));
    size_t nup = (n + 4095) / 4096;
    Ref *up = malloc(sizeof *up * nup);
    for (size_t i = 0; i < nup; i++) {
        size_t a = i * 4096;
        size_t k = n - a < 4096 ? n - a : 4096;
        up[i] = k == 1 ? items[a] : compose(items + a, (uint32_t)k, ref_above(items + a, k));
    }
    Ref res = audio_block_tree(up, nup);
    free(up);
    return res;
}

static Ref audio_u8_tree(const lp_scalars *sc, const uint8_t *bytes, size_t n){
    if (!n) return (Ref){ 0 };
    if (n == 1u) return lp_scalar_u8(sc, bytes[0]);
    size_t nblk = (n + 4095u) / 4096u;
    Ref *blks = malloc(sizeof *blks * nblk);
    Ref *brefs = malloc(sizeof *brefs * (n < 4096u ? n : 4096u));
    for (size_t b = 0; b < nblk; b++) {
        size_t off = b * 4096u;
        size_t cnt = n - off < 4096u ? n - off : 4096u;
        for (size_t k = 0; k < cnt; k++) brefs[k] = lp_scalar_u8(sc, bytes[off + k]);
        blks[b] = cnt == 1u ? brefs[0] : compose(brefs, (uint32_t)cnt, ref_above(brefs, cnt));
    }
    free(brefs);
    Ref root = audio_block_tree(blks, nblk);
    free(blks);
    return root;
}

typedef lp_vec(Ref) AudioRefVec;

static void audio_attach_stem_claims(const Recipe *r, const File *f, const Ref *content, AudioRefVec *claims){
    if (!r || !r->native_recipe || !f || !f->path) return;
    const AudioRecipe *ar = r->native_recipe;
    if (!ar->nrefer) return;

    const char *base = f->path;
    for (const char *p = f->path; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    char stem[256];
    snprintf(stem, sizeof stem, "%s", base);
    size_t slen = strlen(stem);
    if (slen > 3 && !strcasecmp(stem + slen - 3, ".gz")) {
        slen -= 3;
        stem[slen] = 0;
    }
    char *dot = strrchr(stem, '.');
    if (dot && dot > stem) {
        *dot = 0;
        slen = (size_t)(dot - stem);
    }
    if (!slen) return;

    const char *rel_str = ar->relation[0] ? ar->relation : "audio";
    Ref rel = text_ref(CTX[0], (const uint8_t *)rel_str, strlen(rel_str));
    for (int i = 0; i < ar->nrefer; i++) {
        lp_id dom;
        keys_domain(ar->refer[i], "", 0, &dom);
        const KeyField *kf = keys_field_get(&dom, (const uint8_t *)stem, slen);
        if (kf && kf->has_value) {
            Ref subj = kf->value;
            subj.said = subj.outcome = subj.position = subj.spare = 0;
            Ref p[3] = { subj, rel, *content };
            lp_push(claims, compose(p, 3, ref_above(p, 3)));
            break;
        }
    }
}

/* ---- RFC 3533 Ogg + RFC 7845 Ogg Opus + RFC 6716 Opus packet framing ---- */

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

/* RFC 6716 Section 3.1-3.2: validate packet TOC, frame count, and VBR/padding bounds;
 * returns decoded 48 kHz sample count in [120, 5760], or 0 on any framing corruption. */
static uint32_t opus_packet_samples_48k(const uint8_t *pkt, size_t len){
    static const uint16_t cfg_samples[32] = {
        480, 960, 1920, 2880,       /* SILK NB: 10, 20, 40, 60 ms */
        480, 960, 1920, 2880,       /* SILK MB */
        480, 960, 1920, 2880,       /* SILK WB */
        480, 960,                   /* Hybrid SWB: 10, 20 ms */
        480, 960,                   /* Hybrid FB: 10, 20 ms */
        120, 240, 480, 960,         /* CELT NB: 2.5, 5, 10, 20 ms */
        120, 240, 480, 960,         /* CELT WB */
        120, 240, 480, 960,         /* CELT SWB */
        120, 240, 480, 960          /* CELT FB */
    };
    if (!pkt || len < 1u) return 0;
    uint8_t toc = pkt[0];
    uint32_t fsamp = cfg_samples[toc >> 3];
    uint8_t code = toc & 0x03u;

    if (code == 0u) {
        return fsamp;
    }
    if (code == 1u) {
        if (((len - 1u) & 1u) != 0u) return 0;
        return fsamp * 2u;
    }
    if (code == 2u) {
        if (len < 2u) return 0;
        size_t pos = 1u;
        uint32_t n1 = pkt[pos++];
        if (n1 >= 252u) {
            if (pos >= len) return 0;
            n1 = 252u + 4u * (uint32_t)pkt[pos++];
        }
        if (pos + n1 > len) return 0;
        return fsamp * 2u;
    }

    /* code == 3: signaled frame count M in [1, 48], total <= 120 ms (5760 samples @ 48 kHz) */
    if (len < 2u) return 0;
    uint8_t chdr = pkt[1];
    uint32_t m = chdr & 0x3Fu;
    int vbr = (chdr & 0x80u) != 0;
    int pad = (chdr & 0x40u) != 0;
    if (m < 1u || m > 48u || m * fsamp > 5760u) return 0;

    size_t pos = 2u;
    size_t pad_bytes = 0;
    if (pad) {
        for (;;) {
            if (pos >= len) return 0;
            uint8_t p = pkt[pos++];
            pad_bytes += (p == 255u) ? 254u : (size_t)p;
            if (p < 255u) break;
        }
    }
    if (pos + pad_bytes > len) return 0;
    size_t payload_end = len - pad_bytes;

    if (!vbr) {
        size_t rem = payload_end - pos;
        if ((rem % m) != 0u) return 0;
    } else {
        for (uint32_t fi = 0; fi + 1u < m; fi++) {
            if (pos >= payload_end) return 0;
            uint32_t flen = pkt[pos++];
            if (flen >= 252u) {
                if (pos >= payload_end) return 0;
                flen = 252u + 4u * (uint32_t)pkt[pos++];
            }
            if (flen > payload_end - pos) return 0;
            pos += flen;
        }
    }
    return m * fsamp;
}

typedef struct {
    uint8_t        header_type;
    uint64_t       granule;
    uint8_t        nsegs;
    const uint8_t *segs;
    const uint8_t *body;
    size_t         body_len;
} OggPageView;

static int is_valid_utf8_span(const uint8_t *s, size_t n){
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        if (!lp_utf8_next(s, n, &i, &cp)) return 0;
        if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;
    }
    return 1;
}

static int ingest_opus_stream(const Recipe *r, File *f, const uint8_t *src, size_t n){
    lp_vec(OggPageView) pages = { 0 };
    lp_buf pkt = { 0 };
    lp_vec(Ref) tag_tuples = { 0 };

    uint32_t serial = 0;
    uint32_t expected_seq = 0;
    int saw_eos = 0;
    int pkt_open = 0;
    size_t pkt_index = 0;

    uint8_t channels = 0;
    uint16_t pre_skip = 0;
    uint32_t input_sr = 0;
    int16_t output_gain = 0;
    uint64_t total_pkt_samples = 0;
    uint64_t last_granule = 0;
    int have_audio_granule = 0;

    size_t pos = 0;
    int ok = 1;

    while (pos < n) {
        if (saw_eos || n - pos < 27u || memcmp(src + pos, "OggS", 4) != 0 || src[pos + 4] != 0u) {
            ok = 0; break;
        }
        uint8_t htype = src[pos + 5];
        if ((htype & ~0x07u) != 0u) { ok = 0; break; }
        uint64_t granule = au_rd_le64(src + pos + 6);
        uint32_t pg_serial = au_rd_le32(src + pos + 14);
        uint32_t pg_seq = au_rd_le32(src + pos + 18);
        uint32_t pg_crc = au_rd_le32(src + pos + 22);
        uint8_t nsegs = src[pos + 26];

        if (n - pos < 27u + (size_t)nsegs) { ok = 0; break; }
        const uint8_t *segs = src + pos + 27u;
        size_t body_len = 0;
        for (uint8_t i = 0; i < nsegs; i++) body_len += segs[i];
        if (n - pos < 27u + (size_t)nsegs + body_len) { ok = 0; break; }
        const uint8_t *body = segs + nsegs;

        if (ogg_page_crc(src + pos, segs, nsegs, body, body_len) != pg_crc) {
            ok = 0; break;
        }

        if (expected_seq == 0u) {
            if ((htype & 0x02u) == 0u || (htype & 0x01u) != 0u || granule != 0u) { ok = 0; break; }
            serial = pg_serial;
        } else {
            if ((htype & 0x02u) != 0u || pg_serial != serial || pg_seq != expected_seq) { ok = 0; break; }
            if (pkt_open != ((htype & 0x01u) != 0u)) { ok = 0; break; }
        }
        expected_seq++;

        OggPageView pv = {
            .header_type = htype, .granule = granule,
            .nsegs = nsegs, .segs = segs,
            .body = body, .body_len = body_len
        };
        lp_push(&pages, pv);

        size_t bpos = 0;
        for (uint8_t si = 0; si < nsegs; si++) {
            uint8_t sl = segs[si];
            if (sl) lp_buf_put(&pkt, body + bpos, sl);
            bpos += sl;
            pkt_open = (sl == 255u);
            if (!pkt_open) {
                if (pkt_index == 0u) {
                    /* OpusHead (RFC 7845 Section 5.1): must end alone on BOS page 0 */
                    if (pages.n != 1u || si + 1u != nsegs || (htype & 0x04u) != 0u || pkt.n < 19u
                        || memcmp(pkt.b, "OpusHead", 8) != 0) {
                        ok = 0; break;
                    }
                    uint8_t ver = pkt.b[8];
                    channels = pkt.b[9];
                    pre_skip = au_rd_le16(pkt.b + 10);
                    input_sr = au_rd_le32(pkt.b + 12);
                    output_gain = (int16_t)au_rd_le16(pkt.b + 16);
                    uint8_t map_fam = pkt.b[18];
                    if ((ver & 0xF0u) != 0u || channels == 0u) { ok = 0; break; }
                    if (map_fam == 0u) {
                        if (channels > 2u || pkt.n != 19u) { ok = 0; break; }
                    } else if (map_fam == 1u || map_fam == 255u) {
                        if (pkt.n != 21u + (size_t)channels) { ok = 0; break; }
                        uint8_t nb_streams = pkt.b[19], nb_coupled = pkt.b[20];
                        if (nb_streams == 0u || nb_coupled > nb_streams
                            || (uint32_t)nb_streams + (uint32_t)nb_coupled > 255u) {
                            ok = 0; break;
                        }
                        uint32_t max_idx = (uint32_t)nb_streams + (uint32_t)nb_coupled;
                        for (uint8_t ci = 0; ci < channels; ci++) {
                            uint8_t mv = pkt.b[21u + ci];
                            if (mv != 255u && mv >= max_idx) { ok = 0; break; }
                        }
                        if (!ok) break;
                    } else {
                        ok = 0; break;
                    }
                } else if (pkt_index == 1u) {
                    /* OpusTags (RFC 7845 Section 5.2) */
                    if (pkt.n < 16u || memcmp(pkt.b, "OpusTags", 8) != 0) { ok = 0; break; }
                    uint32_t vlen = au_rd_le32(pkt.b + 8);
                    if (vlen > pkt.n - 16u) { ok = 0; break; }
                    size_t tpos = 12u + (size_t)vlen;
                    uint32_t ncomm = au_rd_le32(pkt.b + tpos);
                    tpos += 4u;
                    for (uint32_t ci = 0; ci < ncomm; ci++) {
                        if (pkt.n - tpos < 4u) { ok = 0; break; }
                        uint32_t clen = au_rd_le32(pkt.b + tpos);
                        tpos += 4u;
                        if (clen > pkt.n - tpos) { ok = 0; break; }
                        const uint8_t *cm = pkt.b + tpos;
                        const uint8_t *eq = memchr(cm, '=', clen);
                        if (eq && eq > cm && (size_t)(eq - cm) + 1u < clen
                            && is_valid_utf8_span(cm, clen)) {
                            size_t kl = (size_t)(eq - cm);
                            size_t vl = clen - kl - 1u;
                            Ref kv[2] = {
                                text_ref(CTX[0], cm, kl),
                                text_ref(CTX[0], eq + 1, vl)
                            };
                            lp_push(&tag_tuples, said_tuple(compose(kv, 2, ref_above(kv, 2))));
                        }
                        tpos += clen;
                    }
                    if (!ok) break;
                } else {
                    uint32_t psamp = opus_packet_samples_48k(pkt.b, pkt.n);
                    if (!psamp) { ok = 0; break; }
                    total_pkt_samples += psamp;
                }
                pkt_index++;
                lp_buf_clear(&pkt);
            }
        }
        if (!ok) break;

        if (pkt_index > 2u && granule != UINT64_C(0xFFFFFFFFFFFFFFFF)) {
            if (have_audio_granule && granule < last_granule) { ok = 0; break; }
            last_granule = granule;
            have_audio_granule = 1;
        }
        if ((htype & 0x04u) != 0u) {
            saw_eos = 1;
            if (pkt_open) { ok = 0; break; }
        }
        pos += 27u + (size_t)nsegs + body_len;
    }

    lp_buf_free(&pkt);

    uint64_t raw_end = have_audio_granule ? last_granule : total_pkt_samples;
    if (!ok || pos != n || !saw_eos || pkt_index < 3u || total_pkt_samples == 0u
        || raw_end <= (uint64_t)pre_skip || raw_end > total_pkt_samples + 5760u) {
        lp_vec_free(&pages);
        lp_vec_free(&tag_tuples);
        return 0;
    }
    uint64_t pcm_frames = raw_end - (uint64_t)pre_skip;

    lp_scalars *sc = lp_scalars_of(T0, audio_compose_sink, NULL);
    Ref *page_refs = malloc(sizeof *page_refs * pages.n);
    for (size_t pi = 0; pi < pages.n; pi++) {
        const OggPageView *pv = &pages.v[pi];
        Ref pparts[5];
        uint32_t np = 0;
        pparts[np++] = lp_scalar_u8(sc, pv->header_type);
        pparts[np++] = lp_ref_u64(T0, pv->granule, audio_compose_sink, NULL);
        pparts[np++] = lp_scalar_u8(sc, pv->nsegs);
        if (pv->nsegs > 0u) {
            pparts[np++] = audio_u8_tree(sc, pv->segs, pv->nsegs);
            if (pv->body_len > 0u) {
                pparts[np++] = audio_u8_tree(sc, pv->body, pv->body_len);
            }
        }
        page_refs[pi] = compose(pparts, np, ref_above(pparts, np));
    }
    Ref pages_root = audio_block_tree(page_refs, pages.n);
    free(page_refs);

    Ref hdr_parts[9] = {
        text_ref(CTX[0], (const uint8_t *)OPUS_MAGIC, sizeof OPUS_MAGIC - 1),
        lp_ref_u64(T0, 48000u, audio_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)channels, audio_compose_sink, NULL),
        lp_ref_u64(T0, pcm_frames, audio_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)pre_skip, audio_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)(input_sr ? input_sr : 48000u), audio_compose_sink, NULL),
        lp_scalar_i16(sc, output_gain),
        lp_ref_u64(T0, (uint64_t)serial, audio_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)pages.n, audio_compose_sink, NULL)
    };
    Ref hdr = compose(hdr_parts, 9, ref_above(hdr_parts, 9));
    Ref root_parts[2] = { hdr, pages_root };
    Ref content = compose(root_parts, 2, ref_above(root_parts, 2));

    AudioRefVec claims = { 0 };
    Ref fmt_parts[3] = {
        content,
        text_ref(CTX[0], (const uint8_t *)"audio_format", 12),
        text_ref(CTX[0], (const uint8_t *)"opus", 4)
    };
    lp_push(&claims, compose(fmt_parts, 3, ref_above(fmt_parts, 3)));
    for (size_t i = 0; i < tag_tuples.n; i++) {
        Ref p[2] = { content, tag_tuples.v[i] };
        lp_push(&claims, compose(p, 2, ref_above(p, 2)));
    }
    audio_attach_stem_claims(r, f, &content, &claims);
    lp_codec_emit_claim_record(f, &content, claims.v, claims.n);

    lp_vec_free(&claims);
    lp_vec_free(&tag_tuples);
    lp_vec_free(&pages);
    lp_scalars_free(sc);

    f->trunk = content;
    f->laid = 0;
    f->records += 1;
    return 1;
}

static int ogg_starts_with_opus_head(const uint8_t *src, size_t n){
    if (n < 28u || memcmp(src, "OggS", 4) != 0 || src[4] != 0u) return 0;
    uint8_t nsegs = src[26];
    if (n < 27u + (size_t)nsegs + 8u || nsegs == 0u || src[27] < 8u) return 0;
    return memcmp(src + 27u + nsegs, "OpusHead", 8) == 0;
}

static int decode_audio_pcm16(const uint8_t *src, size_t n, int16_t **pcm_out,
                              uint32_t *sr_out, uint32_t *ch_out, uint64_t *frames_out,
                              const char **fmt_out){
    *pcm_out = NULL;
    *sr_out = 0;
    *ch_out = 0;
    *frames_out = 0;
    *fmt_out = "unknown";

    if (n >= 12u && (!memcmp(src, "RIFF", 4) || !memcmp(src, "RF64", 4))) {
        drwav wav;
        if (drwav_init_memory(&wav, src, n, NULL)) {
            uint64_t nf = wav.totalPCMFrameCount;
            uint32_t ch = wav.channels, sr = wav.sampleRate;
            if (ch > 0 && sr > 0 && nf > 0 && nf <= SIZE_MAX / ch / sizeof(int16_t)) {
                int16_t *pcm = malloc((size_t)nf * ch * sizeof(int16_t));
                if (pcm) {
                    drwav_uint64 got = drwav_read_pcm_frames_s16(&wav, nf, pcm);
                    drwav_uninit(&wav);
                    if (got > 0) {
                        *pcm_out = pcm; *sr_out = sr; *ch_out = ch; *frames_out = (uint64_t)got;
                        *fmt_out = "wav";
                        return 1;
                    }
                    free(pcm);
                    return 0;
                }
            }
            drwav_uninit(&wav);
        }
        return 0;
    }

    if (n >= 4u && !memcmp(src, "fLaC", 4)) {
        drflac *fl = drflac_open_memory(src, n, NULL);
        if (fl) {
            uint64_t nf = fl->totalPCMFrameCount;
            uint32_t ch = fl->channels, sr = fl->sampleRate;
            if (ch > 0 && sr > 0 && nf > 0 && nf <= SIZE_MAX / ch / sizeof(int16_t)) {
                int16_t *pcm = malloc((size_t)nf * ch * sizeof(int16_t));
                if (pcm) {
                    drflac_uint64 got = drflac_read_pcm_frames_s16(fl, nf, pcm);
                    drflac_close(fl);
                    if (got > 0) {
                        *pcm_out = pcm; *sr_out = sr; *ch_out = ch; *frames_out = (uint64_t)got;
                        *fmt_out = "flac";
                        return 1;
                    }
                    free(pcm);
                    return 0;
                }
            }
            drflac_close(fl);
        }
        return 0;
    }

    if (n >= 4u && !memcmp(src, "OggS", 4)) {
        int ch = 0, sr = 0;
        short *pcm = NULL;
        int got = stb_vorbis_decode_memory(src, n > (size_t)INT_MAX ? INT_MAX : (int)n, &ch, &sr, &pcm);
        if (got > 0 && pcm && ch > 0 && sr > 0) {
            *pcm_out = pcm; *sr_out = (uint32_t)sr; *ch_out = (uint32_t)ch; *frames_out = (uint64_t)got;
            *fmt_out = "ogg";
            return 1;
        }
        free(pcm);
        return 0;
    }

    drmp3 mp3;
    if (drmp3_init_memory(&mp3, src, n, NULL)) {
        drmp3_uint64 total = drmp3_get_pcm_frame_count(&mp3);
        uint32_t ch = mp3.channels, sr = mp3.sampleRate;
        if (ch > 0 && sr > 0 && total > 0 && total <= SIZE_MAX / ch / sizeof(int16_t)) {
            int16_t *pcm = malloc((size_t)total * ch * sizeof(int16_t));
            if (pcm) {
                drmp3_uint64 got = drmp3_read_pcm_frames_s16(&mp3, total, pcm);
                drmp3_uninit(&mp3);
                if (got > 0) {
                    *pcm_out = pcm; *sr_out = sr; *ch_out = ch; *frames_out = (uint64_t)got;
                    *fmt_out = "mp3";
                    return 1;
                }
                free(pcm);
                return 0;
            }
        }
        drmp3_uninit(&mp3);
    }
    return 0;
}

static void audio_read(const Recipe *r, File *f, const uint8_t *src, size_t n){
    if (n >= 4u && !memcmp(src, "OggS", 4) && ogg_starts_with_opus_head(src, n)) {
        if (!ingest_opus_stream(r, f, src, n)) f->invalid = 1;
        return;
    }

    int16_t *pcm = NULL;
    uint32_t sr = 0, ch = 0;
    uint64_t nf = 0;
    const char *fmt = "unknown";
    if (!decode_audio_pcm16(src, n, &pcm, &sr, &ch, &nf, &fmt)) {
        free(pcm);
        f->invalid = 1;
        return;
    }

    lp_scalars *sc = lp_scalars_of(T0, audio_compose_sink, NULL);
    size_t nblocks = (size_t)((nf + AUDIO_FRAME_SIZE - 1u) / AUDIO_FRAME_SIZE);
    Ref *blocks = malloc(sizeof *blocks * (nblocks ? nblocks : 1u));
    Ref *srefs = malloc(sizeof *srefs * AUDIO_FRAME_SIZE * ch);

    for (size_t bi = 0; bi < nblocks; bi++) {
        uint64_t f0 = (uint64_t)bi * AUDIO_FRAME_SIZE;
        uint64_t fc = nf - f0 < AUDIO_FRAME_SIZE ? nf - f0 : AUDIO_FRAME_SIZE;
        size_t ns = (size_t)(fc * ch);
        const int16_t *sp = pcm + f0 * ch;
        for (size_t i = 0; i < ns; i++) srefs[i] = lp_scalar_i16(sc, sp[i]);
        blocks[bi] = compose(srefs, (uint32_t)ns, ref_above(srefs, ns));
    }
    free(srefs);
    free(pcm);

    Ref blocks_root = audio_block_tree(blocks, nblocks);
    free(blocks);

    Ref hdr_parts[4] = {
        text_ref(CTX[0], (const uint8_t *)AUDIO_MAGIC, sizeof AUDIO_MAGIC - 1),
        lp_ref_u64(T0, (uint64_t)sr, audio_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)ch, audio_compose_sink, NULL),
        lp_ref_u64(T0, nf, audio_compose_sink, NULL)
    };
    Ref hdr = compose(hdr_parts, 4, ref_above(hdr_parts, 4));
    Ref root_parts[2] = { hdr, blocks_root };
    Ref content = compose(root_parts, 2, ref_above(root_parts, 2));

    AudioRefVec claims = { 0 };
    Ref meta_parts[3] = {
        content,
        text_ref(CTX[0], (const uint8_t *)"audio_format", 12),
        text_ref(CTX[0], (const uint8_t *)fmt, strlen(fmt))
    };
    lp_push(&claims, compose(meta_parts, 3, ref_above(meta_parts, 3)));
    audio_attach_stem_claims(r, f, &content, &claims);
    lp_codec_emit_claim_record(f, &content, claims.v, claims.n);
    lp_vec_free(&claims);

    f->trunk = content;
    f->laid = 0;
    f->records += 1;
    lp_scalars_free(sc);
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

static int collect_u8_leaf_block(LpCodecReader *cr, const lp_id *id,
                                 size_t expected_cap, size_t total_len,
                                 size_t *cursor, uint8_t *dst){
    size_t rem = total_len - *cursor;
    size_t expected = rem < expected_cap ? rem : expected_cap;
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

static int collect_u8_tree(LpCodecReader *cr, const lp_id *id, int depth,
                           size_t total_len, size_t *cursor, uint8_t *dst){
    if (*cursor >= total_len) return 0;
    if (depth == 0) return collect_u8_leaf_block(cr, id, 4096u, total_len, cursor, dst);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (!collect_u8_tree(cr, &ch[i].id, depth - 1, total_len, cursor, dst)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

static int unpack_u8_tree(LpCodecReader *cr, const lp_id *id, size_t total_len, uint8_t *dst){
    if (!total_len) return 1;
    if (total_len == 1u) return lp_codec_decode_u8_cr(cr, id, dst);
    uint64_t nb = (total_len + 4095u) / 4096u;
    int depth = 0;
    while (nb > 1u) { depth++; nb = (nb + 4095u) / 4096u; }
    size_t cur = 0;
    return collect_u8_tree(cr, id, depth, total_len, &cur, dst) && cur == total_len;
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
        if (np < 4u || !unpack_u8_tree(cr, &pp[3], nsegs, segs)) return 0;
        for (uint8_t i = 0; i < nsegs; i++) body_len += segs[i];
    } else if (np != 3u) {
        return 0;
    }

    uint8_t *body = NULL;
    if (body_len > 0u) {
        if (np != 5u) return 0;
        body = malloc(body_len);
        if (!body) return 0;
        if (!unpack_u8_tree(cr, &pp[4], body_len, body)) {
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

const NativeGrammar audio_grammar = {
    "audio", audio_says, audio_done, audio_read, NULL, NULL, NULL
};
