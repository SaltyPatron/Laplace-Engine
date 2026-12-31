#include "codecs.h"
#include "model/model.h"
#include "model/mold_internal.h"
#include "model/safetensors_writer.h"
#include "laplace_config.h"
#include "laplace/json.h"
#include "laplace/os.h"
#include "laplace/tensor.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static const char *env_or(const char *name, const char *dflt){ const char *v = getenv(name); return v && *v ? v : dflt; }
const char *laplace_recipes(void){ return env_or("LAPLACE_RECIPES", LAPLACE_RECIPES_DEFAULT); }
const char *laplace_grammars(void){ return env_or("LAPLACE_GRAMMARS", LAPLACE_GRAMMARS_DEFAULT); }
const char *laplace_ucd(void){ return env_or("LAPLACE_UCD", LAPLACE_UCD_DEFAULT); }

extern unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len,
                                            int *x, int *y, int *channels_in_file,
                                            int desired_channels);
extern void stbi_image_free(void *retval_from_stbi_load);

/* Defined in src/ingest/ingest.c for CLI error prefix; set harmlessly when testing codecs directly */
static void make_png(int w, int h, const uint8_t *rgba, const char *comment,
                     uint8_t **out_buf, size_t *out_len){
    size_t raw_len = (size_t)h * (1u + (size_t)w * 4u);
    uint8_t *raw = malloc(raw_len);
    for (int y = 0; y < h; y++) {
        raw[(size_t)y * (1u + (size_t)w * 4u)] = 0;
        memcpy(raw + (size_t)y * (1u + (size_t)w * 4u) + 1u,
               rgba + (size_t)y * (size_t)w * 4u, (size_t)w * 4u);
    }
    uLongf zcap = compressBound((uLong)raw_len);
    uint8_t *zbuf = malloc(zcap);
    assert(compress2(zbuf, &zcap, raw, (uLong)raw_len, Z_DEFAULT_COMPRESSION) == Z_OK);
    free(raw);

    lp_buf b = { 0 };
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    lp_buf_put(&b, sig, 8);

    uint8_t ihdr[13] = {
        (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
        8, 6, 0, 0, 0
    };
    uint8_t len4[4];
    #define CHUNK(T, D, L) do { \
        len4[0] = (uint8_t)((L) >> 24); len4[1] = (uint8_t)((L) >> 16); \
        len4[2] = (uint8_t)((L) >> 8);  len4[3] = (uint8_t)(L); \
        lp_buf_put(&b, len4, 4); lp_buf_put(&b, T, 4); \
        if ((L) && (D)) lp_buf_put(&b, D, L); \
        uLong c = crc32(0L, Z_NULL, 0); c = crc32(c, (const Bytef *)(T), 4); \
        if ((L) && (D)) c = crc32(c, (const Bytef *)(D), (uInt)(L)); \
        len4[0] = (uint8_t)(c >> 24); len4[1] = (uint8_t)(c >> 16); \
        len4[2] = (uint8_t)(c >> 8);  len4[3] = (uint8_t)c; \
        lp_buf_put(&b, len4, 4); \
    } while (0)

    CHUNK("IHDR", ihdr, 13u);
    if (comment) {
        size_t cl = strlen(comment);
        uint8_t *tx = malloc(8u + cl);
        memcpy(tx, "Comment", 8);
        memcpy(tx + 8, comment, cl);
        CHUNK("tEXt", tx, 8u + (uint32_t)cl);
        free(tx);
    }
    CHUNK("IDAT", zbuf, (uint32_t)zcap);
    CHUNK("IEND", NULL, 0u);
    #undef CHUNK

    free(zbuf);
    *out_len = b.n;
    *out_buf = (uint8_t *)lp_buf_take(&b);
}

static int find_vrun_gt_1(const lp_id *id, int depth){
    if (depth > 8) return 0;
    Node *n = table_find(id);
    if (!n) return 0;
    for (uint32_t v = 0; v < n->nv; v++) {
        if (VRUN(VTX[n->voff + v].m) > 1u) return 1;
        if (find_vrun_gt_1(&VTX[n->voff + v].id, depth + 1)) return 1;
    }
    return 0;
}

static void test_image_codec(void){
    const int W = 16, H = 8;
    uint8_t *rgba = malloc((size_t)W * (size_t)H * 4u);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t *p = rgba + ((size_t)y * W + x) * 4u;
            if (y == 0) {
                /* Solid white run collapses via VRUN > 1 at both pixel level (255x4) and row level */
                p[0] = 255; p[1] = 255; p[2] = 255; p[3] = 255;
            } else {
                p[0] = (uint8_t)(x * 16); p[1] = (uint8_t)(y * 32);
                p[2] = (uint8_t)((x ^ y) * 11); p[3] = 255;
            }
        }
    }
    uint8_t *png = NULL; size_t png_len = 0;
    make_png(W, H, rgba, "laplace-test", &png, &png_len);

    /* Parity check: decimal scalar 255 == UAX #29 "255" ID (zero ByteAtoms) */
    lp_scalars *sc = codecs_scalars();
    Ref u8_255 = lp_scalar_u8(sc, 255u);
    Ref tx_255 = text_ref(CTX[0], (const uint8_t *)"255", 3);
    assert(lp_id_eq(&u8_255.id, &tx_255.id));

    File f = { .path = "synthetic.png", .trust = 0.8 };
    image_grammar.read(NULL, &f, png, png_len);
    assert(!f.invalid && f.records == 1 && f.ev.n == 2 && f.nsaid == 1 && f.said[0].said == LP_SAID_RECORD);
    assert(find_vrun_gt_1(&f.trunk.id, 0));

    uint8_t *out_png = NULL; size_t out_len = 0;
    assert(lp_image_realize_png(&f.trunk.id, T0, &out_png, &out_len));
    int rw = 0, rh = 0, rcomp = 0;
    uint8_t *dec = stbi_load_from_memory(out_png, (int)out_len, &rw, &rh, &rcomp, 4);
    assert(dec && rw == W && rh == H);
    assert(memcmp(dec, rgba, (size_t)W * H * 4u) == 0);

    stbi_image_free(dec);
    free(out_png); free(png); free(rgba); free(f.ev.e); free(f.said);

    /* Verify lp-image-v2 2D 8x8 patch / 64x64 region lossless round-trip + O(patch) thumbnail */
    const int W2 = 144, H2 = 128;
    uint8_t *rgba2 = malloc((size_t)W2 * (size_t)H2 * 4u);
    for (int y = 0; y < H2; y++) {
        for (int x = 0; x < W2; x++) {
            uint8_t *p = rgba2 + ((size_t)y * W2 + x) * 4u;
            if (x < 64 && y < 64) {
                /* Solid 64x64 region collapses to 1 patch entity + 1 region entity */
                p[0] = 250; p[1] = 250; p[2] = 250; p[3] = 255;
            } else {
                p[0] = (uint8_t)((x * 3) & 255); p[1] = (uint8_t)((y * 2) & 255);
                p[2] = (uint8_t)(((x + y) * 5) & 255); p[3] = 255;
            }
        }
    }
    uint8_t *png2 = NULL; size_t png2_len = 0;
    make_png(W2, H2, rgba2, "laplace-v2-test", &png2, &png2_len);
    File f2 = { .path = "synthetic-v2.png", .trust = 0.8 };
    image_grammar.read(NULL, &f2, png2, png2_len);
    assert(!f2.invalid && f2.records == 1);
    uint8_t *out2 = NULL; size_t out2_len = 0;
    assert(lp_image_realize_png(&f2.trunk.id, T0, &out2, &out2_len));
    int rw2 = 0, rh2 = 0, rc2 = 0;
    uint8_t *dec2 = stbi_load_from_memory(out2, (int)out2_len, &rw2, &rh2, &rc2, 4);
    assert(dec2 && rw2 == W2 && rh2 == H2 && memcmp(dec2, rgba2, (size_t)W2 * H2 * 4u) == 0);
    stbi_image_free(dec2);
    free(out2);
    /* Verify O(patch) 1/8-scale thumbnail (144/8 = 18 x 128/8 = 16) */
    uint8_t *th = NULL; size_t th_len = 0;
    assert(lp_image_realize_thumb_png_reader(&f2.trunk.id, T0, NULL, &th, &th_len));
    int tw = 0, thh = 0, tc = 0;
    uint8_t *tdec = stbi_load_from_memory(th, (int)th_len, &tw, &thh, &tc, 4);
    assert(tdec && tw == 18 && thh == 16);
    assert(tdec[0] == 250 && tdec[1] == 250 && tdec[2] == 250 && tdec[3] == 255);
    stbi_image_free(tdec);
    free(th); free(png2); free(rgba2); free(f2.ev.e); free(f2.said);
    printf("[PASS] image_grammar lp-image-v2 8x8/64x64 roundtrip + O(patch) thumb + scalar '255' parity\n");
}

static void put_le16(uint8_t *p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void test_audio_and_video(void){
    const uint32_t nf = 1500, sr = 8000, ch = 1;
    size_t wlen = 44u + (size_t)nf * 2u;
    uint8_t *wav = malloc(wlen);
    memcpy(wav, "RIFF", 4); put_le32(wav + 4, (uint32_t)(wlen - 8u));
    memcpy(wav + 8, "WAVEfmt ", 8); put_le32(wav + 16, 16u);
    put_le16(wav + 20, 1u); put_le16(wav + 22, (uint16_t)ch);
    put_le32(wav + 24, sr); put_le32(wav + 28, sr * 2u);
    put_le16(wav + 32, 2u); put_le16(wav + 34, 16u);
    memcpy(wav + 36, "data", 4); put_le32(wav + 40, nf * 2u);
    int16_t *pcm = (int16_t *)(wav + 44u);
    for (uint32_t i = 0; i < nf; i++) pcm[i] = i < 400 ? 0 : (int16_t)((int)(i % 64) * 512 - 16384);

    File fa = { .path = "synthetic.wav", .trust = 0.8 };
    audio_grammar.read(NULL, &fa, wav, wlen);
    assert(!fa.invalid && fa.records == 1 && fa.ev.n == 1 && fa.nsaid == 1 && fa.said[0].said == LP_SAID_RECORD);
    assert(find_vrun_gt_1(&fa.trunk.id, 0));

    uint8_t *rw = NULL; size_t rwl = 0;
    assert(lp_audio_realize_wav(&fa.trunk.id, T0, &rw, &rwl));
    assert(rwl == wlen && memcmp(rw, wav, wlen) == 0);
    free(rw); free(wav); free(fa.ev.e); free(fa.said);

    /* Minimal valid IVF video container (DKIF + 2 frames) */
    uint8_t ivf[32 + 2 * (12 + 4)];
    memset(ivf, 0, sizeof ivf);
    memcpy(ivf, "DKIF", 4); put_le16(ivf + 6, 32u); memcpy(ivf + 8, "VP80", 4);
    put_le16(ivf + 12, 64u); put_le16(ivf + 14, 48u);
    put_le32(ivf + 16, 30u); put_le32(ivf + 20, 1u); put_le32(ivf + 24, 2u);
    put_le32(ivf + 32, 4u); put_le32(ivf + 48, 4u);
    File fv = { .path = "synthetic.ivf", .trust = 0.8 };
    video_grammar.read(NULL, &fv, ivf, sizeof ivf);
    assert(!fv.invalid && fv.records == 1 && fv.ev.n == 1 && fv.nsaid == 1 && fv.said[0].said == LP_SAID_RECORD);
    free(fv.ev.e); free(fv.said);
    printf("[PASS] audio_grammar WAV roundtrip + VRUN>1 + video_grammar IVF\n");
}

/* Emit Compact Thrift helpers for portable Parquet fixture */
static void c_uvarint(lp_buf *b, uint64_t v){
    while (v >= 0x80u) { lp_buf_byte(b, (uint8_t)((v & 0x7Fu) | 0x80u)); v >>= 7; }
    lp_buf_byte(b, (uint8_t)v);
}
static void c_i32(lp_buf *b, int32_t v){
    c_uvarint(b, ((uint32_t)v << 1) ^ (uint32_t)(v >> 31));
}
static void c_i64(lp_buf *b, int64_t v){
    c_uvarint(b, ((uint64_t)v << 1) ^ (uint64_t)(v >> 63));
}
static void c_field(lp_buf *b, int16_t *last, int16_t id, uint8_t ft){
    int16_t d = id - *last;
    if (d > 0 && d <= 15) lp_buf_byte(b, (uint8_t)(((uint8_t)d << 4) | ft));
    else { lp_buf_byte(b, ft); c_i32(b, id); }
    *last = id;
}

static void snappy_store_raw(lp_buf *out, const uint8_t *src, size_t n){
    c_uvarint(out, n);
    if (!n) return;
    if (n <= 60u) {
        lp_buf_byte(out, (uint8_t)((n - 1u) << 2));
    } else {
        lp_buf_byte(out, (uint8_t)(60u << 2));
        lp_buf_byte(out, (uint8_t)((n - 1u) & 0xFFu));
        lp_buf_byte(out, (uint8_t)(((n - 1u) >> 8) & 0xFFu));
    }
    lp_buf_put(out, src, n);
}

static size_t read_decoder_sample(const InputDecoder *dec, void *h, char *buf, size_t cap){
    size_t tot = 0;
    while (tot + 1 < cap) {
        size_t got = dec->read(h, (uint8_t *)buf + tot, cap - 1 - tot);
        if (!got) break;
        tot += got;
    }
    buf[tot] = 0;
    return tot;
}

static void test_parquet_and_shapefile(void){
    /* 1. Portable SNAPPY-compressed Parquet fixture (2 columns: id INT32, txt BYTE_ARRAY; 2 rows) */
    const char *pq_path = "laplace_codec_test.parquet";
    lp_buf pg0_raw = { 0 }, pg1_raw = { 0 };
    int32_t v0 = 42, v1 = 99;
    uint8_t le4[4];
    put_le32(le4, (uint32_t)v0); lp_buf_put(&pg0_raw, le4, 4);
    put_le32(le4, (uint32_t)v1); lp_buf_put(&pg0_raw, le4, 4);

    const char *s0 = "alpha", *s1 = "be\tta\r\n\\t\\";
    put_le32(le4, (uint32_t)strlen(s0)); lp_buf_put(&pg1_raw, le4, 4); lp_buf_cstr(&pg1_raw, s0);
    put_le32(le4, (uint32_t)strlen(s1)); lp_buf_put(&pg1_raw, le4, 4); lp_buf_cstr(&pg1_raw, s1);

    lp_buf pg0_sn = { 0 }, pg1_sn = { 0 };
    snappy_store_raw(&pg0_sn, pg0_raw.b, pg0_raw.n);
    snappy_store_raw(&pg1_sn, pg1_raw.b, pg1_raw.n);

    lp_buf pq = { 0 };
    lp_buf_put(&pq, "PAR1", 4);

    size_t col0_off = pq.n;
    lp_buf h0 = { 0 }; int16_t l = 0;
    c_field(&h0, &l, 1, 5); c_i32(&h0, 0);
    c_field(&h0, &l, 2, 5); c_i32(&h0, (int32_t)pg0_raw.n);
    c_field(&h0, &l, 3, 5); c_i32(&h0, (int32_t)pg0_sn.n);
    c_field(&h0, &l, 5, 12);
    { int16_t l2 = 0; c_field(&h0, &l2, 1, 5); c_i32(&h0, 2); c_field(&h0, &l2, 2, 5); c_i32(&h0, 0); lp_buf_byte(&h0, 0); }
    lp_buf_byte(&h0, 0);
    lp_buf_put(&pq, h0.b, h0.n); lp_buf_put(&pq, pg0_sn.b, pg0_sn.n);
    size_t col0_sz = pq.n - col0_off;

    size_t col1_off = pq.n;
    lp_buf h1 = { 0 }; l = 0;
    c_field(&h1, &l, 1, 5); c_i32(&h1, 0);
    c_field(&h1, &l, 2, 5); c_i32(&h1, (int32_t)pg1_raw.n);
    c_field(&h1, &l, 3, 5); c_i32(&h1, (int32_t)pg1_sn.n);
    c_field(&h1, &l, 5, 12);
    { int16_t l2 = 0; c_field(&h1, &l2, 1, 5); c_i32(&h1, 2); c_field(&h1, &l2, 2, 5); c_i32(&h1, 0); lp_buf_byte(&h1, 0); }
    lp_buf_byte(&h1, 0);
    lp_buf_put(&pq, h1.b, h1.n); lp_buf_put(&pq, pg1_sn.b, pg1_sn.n);
    size_t col1_sz = pq.n - col1_off;

    lp_buf ftr = { 0 }; l = 0;
    c_field(&ftr, &l, 1, 5); c_i32(&ftr, 1);
    c_field(&ftr, &l, 2, 9); lp_buf_byte(&ftr, (3u << 4) | 12u); /* 3 SchemaElements */
    { int16_t ls = 0; c_field(&ftr, &ls, 4, 8); c_uvarint(&ftr, 6); lp_buf_cstr(&ftr, "schema"); c_field(&ftr, &ls, 5, 5); c_i32(&ftr, 2); lp_buf_byte(&ftr, 0); }
    { int16_t ls = 0; c_field(&ftr, &ls, 1, 5); c_i32(&ftr, 1); c_field(&ftr, &ls, 3, 5); c_i32(&ftr, 0); c_field(&ftr, &ls, 4, 8); c_uvarint(&ftr, 2); lp_buf_cstr(&ftr, "id"); lp_buf_byte(&ftr, 0); }
    { int16_t ls = 0; c_field(&ftr, &ls, 1, 5); c_i32(&ftr, 6); c_field(&ftr, &ls, 3, 5); c_i32(&ftr, 0); c_field(&ftr, &ls, 4, 8); c_uvarint(&ftr, 3); lp_buf_cstr(&ftr, "txt"); lp_buf_byte(&ftr, 0); }
    c_field(&ftr, &l, 3, 6); c_i64(&ftr, 2);
    c_field(&ftr, &l, 4, 9); lp_buf_byte(&ftr, (1u << 4) | 12u); /* 1 RowGroup */
    {
        int16_t lrg = 0;
        c_field(&ftr, &lrg, 1, 9); lp_buf_byte(&ftr, (2u << 4) | 12u);
        for (int ci = 0; ci < 2; ci++) {
            int16_t lcc = 0; c_field(&ftr, &lcc, 2, 6); c_i64(&ftr, ci ? (int64_t)col1_off : (int64_t)col0_off);
            c_field(&ftr, &lcc, 3, 12);
            {
                int16_t lm = 0;
                c_field(&ftr, &lm, 1, 5); c_i32(&ftr, ci ? 6 : 1);
                c_field(&ftr, &lm, 3, 9); lp_buf_byte(&ftr, (1u << 4) | 8u);
                const char *cn = ci ? "txt" : "id"; c_uvarint(&ftr, strlen(cn)); lp_buf_cstr(&ftr, cn);
                c_field(&ftr, &lm, 4, 5); c_i32(&ftr, 1); /* SNAPPY */
                c_field(&ftr, &lm, 5, 6); c_i64(&ftr, 2);
                c_field(&ftr, &lm, 7, 6); c_i64(&ftr, ci ? (int64_t)col1_sz : (int64_t)col0_sz);
                c_field(&ftr, &lm, 9, 6); c_i64(&ftr, ci ? (int64_t)col1_off : (int64_t)col0_off);
                lp_buf_byte(&ftr, 0);
            }
            lp_buf_byte(&ftr, 0);
        }
        c_field(&ftr, &lrg, 3, 6); c_i64(&ftr, 2);
        lp_buf_byte(&ftr, 0);
    }
    lp_buf_byte(&ftr, 0);

    lp_buf_put(&pq, ftr.b, ftr.n);
    put_le32(le4, (uint32_t)ftr.n);
    lp_buf_put(&pq, le4, 4);
    lp_buf_put(&pq, "PAR1", 4);

    FILE *fp = fopen(pq_path, "wb"); assert(fp);
    assert(fwrite(pq.b, 1, pq.n, fp) == pq.n); fclose(fp);

    void *pd = parquet_decoder.open(pq_path);
    assert(pd != NULL);
    char tsv[1024];
    read_decoder_sample(&parquet_decoder, pd, tsv, sizeof tsv);
    assert(!parquet_decoder.error(pd));
    assert(!strcmp(tsv, "id\ttxt\n42\talpha\n99\tbe\\\tta\\\r\\\n\\\\t\\\\\n"));
    parquet_decoder.close(pd);
    remove(pq_path);

    lp_buf_free(&pg0_raw); lp_buf_free(&pg1_raw); lp_buf_free(&pg0_sn); lp_buf_free(&pg1_sn);
    lp_buf_free(&h0); lp_buf_free(&h1); lp_buf_free(&ftr); lp_buf_free(&pq);

    /* 2. Real corpus MeasuringHateSpeech Parquet verification when present locally */
    const char *mhs = "E:/Data/Ingest/Safety/MeasuringHateSpeech/measuring-hate-speech-5468f6e118396646b02a2f691e771f6b6d9502ea/measuring-hate-speech.parquet";
    if (os_exists(mhs)) {
        void *rp = parquet_decoder.open(mhs);
        assert(rp != NULL);
        char *rb = malloc(65536);
        size_t rn = read_decoder_sample(&parquet_decoder, rp, rb, 65536);
        assert(!parquet_decoder.error(rp) && rn > 2000);
        assert(strstr(rb, "comment_id") && strstr(rb, "hate_speech_score"));
        char *nl = strchr(rb, '\n');
        assert(nl && nl[1] != 0);
        free(rb);
        parquet_decoder.close(rp);
        printf("[PASS] parquet_decoder portable SNAPPY fixture + real MeasuringHateSpeech Parquet (%zu sample bytes)\n", rn);
    } else {
        printf("[PASS] parquet_decoder portable SNAPPY fixture\n");
    }

    /* 3. Synthetic Shapefile (.shp + .dbf) verification */
    const char *shp_path = "laplace_codec_test.shp", *dbf_path = "laplace_codec_test.dbf";
    uint8_t shp[100 + 8 + 20];
    memset(shp, 0, sizeof shp);
    shp[2] = 0x27; shp[3] = 0x0A; /* BE 9994 */
    shp[27] = sizeof shp / 2;     /* BE words */
    put_le32(shp + 28, 1000u);
    put_le32(shp + 32, 1u);       /* Point */
    /* Record 1 */
    shp[103] = 1u; shp[107] = 10u; /* rec 1, 10 words */
    put_le32(shp + 108, 1u);
    double x = -97.7431, y = 30.2672;
    memcpy(shp + 112, &x, 8); memcpy(shp + 120, &y, 8);
    fp = fopen(shp_path, "wb"); assert(fp); assert(fwrite(shp, 1, sizeof shp, fp) == sizeof shp); fclose(fp);

    uint8_t dbf[32 + 32 + 1 + 11];
    memset(dbf, 0, sizeof dbf);
    dbf[0] = 3; put_le32(dbf + 4, 1u); put_le16(dbf + 8, 65u); put_le16(dbf + 10, 11u);
    memcpy(dbf + 32, "CITY", 4); dbf[32 + 11] = 'C'; dbf[32 + 16] = 10;
    dbf[64] = 0x0D;
    dbf[65] = ' '; memcpy(dbf + 66, "Austin    ", 10);
    fp = fopen(dbf_path, "wb"); assert(fp); assert(fwrite(dbf, 1, sizeof dbf, fp) == sizeof dbf); fclose(fp);

    void *sd = shapefile_decoder.open(shp_path);
    assert(sd != NULL);
    char sout[512];
    read_decoder_sample(&shapefile_decoder, sd, sout, sizeof sout);
    assert(!shapefile_decoder.error(sd));
    assert(strstr(sout, "shape_type\twkt\tCITY\nPoint\tPOINT (-97.7431 30.2672)\tAustin\n"));
    shapefile_decoder.close(sd);
    remove(shp_path); remove(dbf_path);
    printf("[PASS] shapefile_decoder .shp + .dbf -> WKT TSV\n");
}

static void test_git_and_toolchain(void){
    /* Loose zlib-compressed git blob passed to git_grammar.read */
    const char payload[] = "blob 5\0hello";
    uLongf zlen = compressBound(sizeof payload - 1);
    uint8_t *zbuf = malloc(zlen);
    assert(compress2(zbuf, &zlen, (const uint8_t *)payload, sizeof payload - 1, Z_DEFAULT_COMPRESSION) == Z_OK);
    File fg = { .path = "loose_obj", .trust = 0.8 };
    git_grammar.read(NULL, &fg, zbuf, zlen);
    Ref hello = text_ref(CTX[0], (const uint8_t *)"hello", 5);
    assert(lp_id_eq(&fg.trunk.id, &hello.id));
    free(zbuf); free(fg.ev.e);

    /* ToolchainVerification witness (0.90) offline emission check */
    const lp_trust_class *tc = lp_trust_class_named("ToolchainVerification");
    assert(tc && fabs(tc->prior - 0.90) < 1e-9);
    Ref subj = text_ref(CTX[0], (const uint8_t *)"fn_foo", 6);
    Ref dep = text_ref(CTX[0], (const uint8_t *)"datatype_X", 10);
    lp_id fail_id = { { 0 } }, pass_id = { { 0 } };
    LpToolchainReport r_fail = {
        .pg = NULL, .witness_name = "icx", .target_label = "compile",
        .subject = &subj, .constituents = &dep, .nconstituents = 1, .passed = 0, .position = 1
    };
    LpToolchainReport r_pass = r_fail;
    r_pass.passed = 1;
    assert(lp_toolchain_witness(&r_fail, &fail_id, NULL) == 0);
    assert(lp_toolchain_witness(&r_pass, &pass_id, NULL) == 0);
    /* PASS and FAIL must share one canonical claim ID so WIN/LOSS outcomes compete directly in Glicko-2. */
    assert(lp_id_eq(&fail_id, &pass_id));
    printf("[PASS] git_grammar + lp_toolchain_witness (ToolchainVerification = 0.90)\n");
}

static void test_mold_gguf_export(void){
    const size_t V = 16;
    static const char *WORDS[16] = {
        "<s>", "</s>", "dog", "god", "gamma", "delta", "epsilon", "zeta",
        "eta", "theta", "iota", "kappa", "lambda", "mu", "nu", "xi"
    };
    static const int ROWS[12] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const int COLS[12] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 2 };
    static const double W[12] = { 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 3 };
    static const char *EW[12] = { "W0","W0","W0","W1","W1","W1","W2","W2","W2","W1","W1","W0" };
    static const char *EL[12] = { "L_A","L_A","L_A","L_B","L_B","L_B","L_B","L_B","L_B","L_A","L_A","L_A" };

    const char *gguf_path = "laplace_mold_test.gguf";
    LpMoldSpec sp = {
        .name = "mold-test",
        .out_path = gguf_path,
        .n_vocab = V,
        .tokens = WORDS,
        .bos_id = 0,
        .eos_id = 1,
        .n_edges = 12,
        .rows = ROWS,
        .cols = COLS,
        .weights = W,
        .edge_witnesses = EW,
        .edge_lineages = EL,
        .hidden_dim = 16,
        .n_layers = 2,
        .n_heads = 4,
        .n_kv_heads = 2,
        .ffn_dim = 32,
        .rms_eps = 1e-5,
        .rope_base = 10000.0,
        .f16_weights = 0,
        .format = 0,
        .tied_embeddings = 0
    };
    LpMoldSpec invalid = sp;
    invalid.ffn_dim = 0;
    assert(lp_mold_export(&invalid) != 0);
    invalid = sp;
    invalid.rms_eps = 0;
    assert(lp_mold_export(&invalid) != 0);
    invalid = sp;
    invalid.rope_base = -1;
    assert(lp_mold_export(&invalid) != 0);
    assert(lp_mold_export(&sp) == 0);

    size_t gsz = 0;
    const uint8_t *gb = lp_map_file(gguf_path, 0, &gsz);
    assert(gb && gsz > 256);
    lp_gguf *g = lp_gguf_open(gb, gsz);
    assert(g != NULL);

    int64_t ti = lp_gguf_find_kv(g, "tokenizer.ggml.model");
    size_t tl = 0; const char *tm = lp_gguf_kv_str(g, (size_t)ti, &tl);
    assert(ti >= 0 && tm && tl == 2 && !memcmp(tm, "t5", 2));

    int64_t lsi = lp_gguf_find_kv(g, "laplace.tokenizer.scheme");
    size_t lsl = 0; const char *lsm = lp_gguf_kv_str(g, (size_t)lsi, &lsl);
    assert(lsi >= 0 && lsm && lsl == 17 && !memcmp(lsm, "laplace-blake3-v1", 17));

    int64_t vsi = lp_gguf_find_kv(g, "laplace.vocab.size");
    uint64_t vs = 0; assert(vsi >= 0 && lp_gguf_kv_u64(g, (size_t)vsi, &vs) && vs == V);

    int64_t sci = lp_gguf_find_kv(g, "tokenizer.ggml.scores");
    assert(sci >= 0 && lp_gguf_kv_array_type(g, (size_t)sci) == LP_GGUF_TYPE_FLOAT32);
    assert(lp_gguf_kv_array_len(g, (size_t)sci) == V);

    int64_t tti = lp_gguf_find_kv(g, "tokenizer.ggml.token_type");
    assert(tti >= 0 && lp_gguf_kv_array_type(g, (size_t)tti) == LP_GGUF_TYPE_INT32);
    assert(lp_gguf_kv_array_len(g, (size_t)tti) == V);

    int64_t bi = lp_gguf_find_kv(g, "laplace.vocab.blake3_ids");
    assert(bi >= 0 && lp_gguf_kv_array_type(g, (size_t)bi) == LP_GGUF_TYPE_UINT8);
    assert(lp_gguf_kv_array_len(g, (size_t)bi) == 16u * V);

    int64_t ri = lp_gguf_find_kv(g, "laplace.mold.embedding_rank");
    uint64_t rank = 0; assert(ri >= 0 && lp_gguf_kv_u64(g, (size_t)ri, &rank) && rank > 4u);

    int64_t fi = lp_gguf_find_kv(g, "laplace.mold.fisher_total_bp");
    uint64_t fbp = 0; assert(fi >= 0 && lp_gguf_kv_u64(g, (size_t)fi, &fbp) && fbp == 10000u);

    int64_t sbi = lp_gguf_find_kv(g, "laplace.mold.share_bp");
    assert(sbi >= 0);
    size_t nsh = lp_gguf_kv_array_len(g, (size_t)sbi);
    int64_t sum_bp = 0;
    for (size_t k = 0; k < nsh; k++) {
        int32_t v = 0;
        assert(lp_gguf_kv_array_i32(g, (size_t)sbi, k, &v) && v >= 0);
        sum_bp += v;
    }
    assert(sum_bp == 10000);

    int64_t rwbi = lp_gguf_find_kv(g, "laplace.mold.raw_weight_bytes_retained");
    uint64_t rwb = 999; assert(rwbi >= 0 && lp_gguf_kv_u64(g, (size_t)rwbi, &rwb) && rwb == 0u);

    int64_t ei = lp_gguf_find_tensor(g, "token_embd.weight");
    assert(ei >= 0 && lp_gguf_tensor_dtype(g, (size_t)ei) == LP_DTYPE_F32);
    uint64_t edims[LP_TENSOR_MAX_DIMS];
    assert(lp_gguf_tensor_dims(g, (size_t)ei, edims, LP_TENSOR_MAX_DIMS) == 2 && edims[0] == 16 && edims[1] == V);

    float *ebuf = malloc(sizeof(float) * V * 16u);
    const uint8_t *ep = gb + lp_gguf_data_offset(g) + lp_gguf_tensor_offset(g, (size_t)ei);
    assert(lp_tensor_decode_f32(ep, V * 16u, LP_DTYPE_F32, ebuf) == 0);
    double anag_diff2 = 0.0;
    for (size_t d = 0; d < 16u; d++) {
        double df = (double)ebuf[2u * 16u + d] - (double)ebuf[3u * 16u + d];
        anag_diff2 += df * df;
    }
    assert(sqrt(anag_diff2) > 1e-4); /* "dog" vs "god" strictly separated */
    free(ebuf);

    /* Verify per-layer distinct operators and non-diagonal attention weights */
    int64_t q0i = lp_gguf_find_tensor(g, "blk.0.attn_q.weight");
    int64_t q1i = lp_gguf_find_tensor(g, "blk.1.attn_q.weight");
    int64_t g0i = lp_gguf_find_tensor(g, "blk.0.ffn_gate.weight");
    int64_t g1i = lp_gguf_find_tensor(g, "blk.1.ffn_gate.weight");
    assert(q0i >= 0 && q1i >= 0 && g0i >= 0 && g1i >= 0);

    float *q0 = malloc(sizeof(float) * 16u * 16u);
    float *q1 = malloc(sizeof(float) * 16u * 16u);
    assert(lp_tensor_decode_f32(gb + lp_gguf_data_offset(g) + lp_gguf_tensor_offset(g, (size_t)q0i), 256u, LP_DTYPE_F32, q0) == 0);
    assert(lp_tensor_decode_f32(gb + lp_gguf_data_offset(g) + lp_gguf_tensor_offset(g, (size_t)q1i), 256u, LP_DTYPE_F32, q1) == 0);
    double off_diag = 0.0, q_layer_diff = 0.0;
    for (size_t r = 0; r < 16u; r++) {
        for (size_t c = 0; c < 16u; c++) {
            size_t idx = r * 16u + c;
            if (r != c) off_diag += (double)q0[idx] * (double)q0[idx];
            double df = (double)q0[idx] - (double)q1[idx];
            q_layer_diff += df * df;
        }
    }
    assert(sqrt(off_diag) > 1e-4);
    assert(sqrt(q_layer_diff) > 1e-4);
    free(q0); free(q1);

    float *g0 = malloc(sizeof(float) * 32u * 16u);
    float *g1 = malloc(sizeof(float) * 32u * 16u);
    assert(lp_tensor_decode_f32(gb + lp_gguf_data_offset(g) + lp_gguf_tensor_offset(g, (size_t)g0i), 512u, LP_DTYPE_F32, g0) == 0);
    assert(lp_tensor_decode_f32(gb + lp_gguf_data_offset(g) + lp_gguf_tensor_offset(g, (size_t)g1i), 512u, LP_DTYPE_F32, g1) == 0);
    double g_layer_diff = 0.0;
    for (size_t i = 0; i < 512u; i++) {
        double df = (double)g0[i] - (double)g1[i];
        g_layer_diff += df * df;
    }
    assert(sqrt(g_layer_diff) > 1e-4);
    free(g0); free(g1);

    lp_gguf_close(g);
    lp_unmap_file(gb, gsz);

    char *m_argv[] = { "model", (char *)gguf_path, "--cap", "8", "--z", "1.5", NULL };
    assert(cmd_model(6, m_argv) == 0);
    assert(remove(gguf_path) == 0);
    printf("[PASS] Mold-a-Model GGUF export (laplace-blake3-v1, rank %llu > 4, dog!=god, per-layer/head ops, Fisher %zu lineages SUM == 10000) + cmd_model assimilation\n",
           (unsigned long long)rank, nsh);
}

static void check_safetensors_file(const char *path, int expect_tied){
    size_t fsz = 0;
    const uint8_t *mapped = lp_map_file(path, 0, &fsz);
    assert(mapped != NULL && fsz > 16);

    /* Validate structurally via canonical Native SafeTensors + JSON parsers (zero strstr shortcuts). */
    lp_safetensors *st = lp_safetensors_open(mapped, fsz);
    assert(st != NULL);
    assert(lp_safetensors_find(st, "model.embed_tokens.weight") >= 0);
    assert(lp_safetensors_find(st, "model.layers.0.self_attn.q_proj.weight") >= 0);
    assert(lp_safetensors_find(st, "model.layers.1.mlp.gate_proj.weight") >= 0);
    if (expect_tied) assert(lp_safetensors_find(st, "lm_head.weight") < 0);
    else assert(lp_safetensors_find(st, "lm_head.weight") >= 0);

    uint64_t hlen = 0;
    for (int k = 0; k < 8; k++) hlen |= ((uint64_t)mapped[k]) << (k * 8);
    assert(hlen > 64 && (hlen % 8u) == 0 && 8u + hlen <= fsz);

    lp_json *j = lp_json_parse((const char *)(mapped + 8), (size_t)hlen);
    assert(j != NULL && lp_json_kind(j, LP_JSON_ROOT) == LP_JSON_OBJECT);
    uint32_t meta = lp_json_get(j, LP_JSON_ROOT, "__metadata__");
    assert(meta != LP_JSON_NONE && lp_json_kind(j, meta) == LP_JSON_OBJECT);
    const char *fbp = lp_json_string(j, lp_json_get(j, meta, "laplace.mold.fisher_total_bp"), NULL);
    const char *rwb = lp_json_string(j, lp_json_get(j, meta, "laplace.mold.raw_weight_bytes_retained"), NULL);
    assert(fbp && strcmp(fbp, "10000") == 0);
    assert(rwb && strcmp(rwb, "0") == 0);

    uint64_t max_end = 0;
    size_t nt = lp_safetensors_count(st);
    for (size_t i = 0; i < nt; i++) {
        uint64_t s = 0, e = 0;
        lp_safetensors_span(st, i, &s, &e);
        assert(e > s);
        if (e > max_end) max_end = e;
    }
    assert(fsz == (size_t)(8u + hlen + max_end));

    lp_json_free(j);
    lp_safetensors_close(st);
    lp_unmap_file(mapped, fsz);

    /* Guard checks: duplicate tensor names and overflow dimensions must be rejected. */
    lp_st_writer *gw = lp_st_writer_create("lp_st_guard_tmp.safetensors");
    assert(gw != NULL);
    float dummy[4] = { 1, 2, 3, 4 };
    uint64_t d2[2] = { 2, 2 };
    uint64_t ovf[2] = { (uint64_t)1 << 33, (uint64_t)1 << 33 };
    assert(lp_st_writer_add_tensor(gw, "w", LP_DTYPE_F32, d2, 2, dummy) == 0);
    assert(lp_st_writer_add_tensor(gw, "w", LP_DTYPE_F32, d2, 2, dummy) != 0);
    assert(lp_st_writer_add_tensor(gw, "__metadata__", LP_DTYPE_F32, d2, 2, dummy) != 0);
    assert(lp_st_writer_add_tensor(gw, "huge", LP_DTYPE_F32, ovf, 2, dummy) != 0);
    lp_st_writer_free(gw);
}

static void test_mold_safetensors_export(void){
    const size_t V = 16;
    static const char *WORDS[16] = {
        "<s>", "</s>", "dog", "god", "gamma", "delta", "epsilon", "zeta",
        "eta", "theta", "iota", "kappa", "lambda", "mu", "nu", "xi"
    };
    static const int ROWS[12] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const int COLS[12] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 2 };
    static const double W[12] = { 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 3 };
    static const char *EW[12] = { "W0","W0","W0","W1","W1","W1","W2","W2","W2","W1","W1","W0" };
    static const char *EL[12] = { "L_A","L_A","L_A","L_B","L_B","L_B","L_B","L_B","L_B","L_A","L_A","L_A" };

    const char *st_untied = "laplace_mold_untied.safetensors";
    const char *st_tied = "laplace_mold_tied.safetensors";
    LpMoldSpec sp = {
        .name = "mold-st",
        .out_path = st_untied,
        .n_vocab = V, .tokens = WORDS, .bos_id = 0, .eos_id = 1,
        .n_edges = 12, .rows = ROWS, .cols = COLS, .weights = W,
        .edge_witnesses = EW, .edge_lineages = EL,
        .hidden_dim = 16, .n_layers = 2, .n_heads = 4, .n_kv_heads = 2, .ffn_dim = 32,
        .rms_eps = 1e-5, .rope_base = 10000.0, .f16_weights = 1, .format = 1, .tied_embeddings = 0
    };
    assert(lp_mold_export(&sp) == 0);
    check_safetensors_file(st_untied, 0);
    assert(remove(st_untied) == 0);

    sp.out_path = st_tied;
    sp.tied_embeddings = 1;
    assert(lp_mold_export(&sp) == 0);
    check_safetensors_file(st_tied, 1);
    assert(remove(st_tied) == 0);
    printf("[PASS] Mold-a-Model native SafeTensors export (untied + tied, exact byte offsets & metadata)\n");
}

static void test_gpt2_bpe_and_procrustes_diff(void){
    /* 1. GPT-2 byte-level BPE Latin-1 high-byte decode ("Ã©" -> "é", "ĠcafÃ©" -> " café") */
    int raw_flag = 0;
    char *d1 = lp_model_decode_vocab_piece("\xC3\x83\xC2\xA9", 4, 0, &raw_flag);
    assert(d1 != NULL && raw_flag == 0 && strcmp(d1, "\xC3\xA9") == 0);
    free(d1);

    char *d2 = lp_model_decode_vocab_piece("\xC4\xA0""caf\xC3\x83\xC2\xA9", 9, 0, &raw_flag);
    assert(d2 != NULL && raw_flag == 0 && strcmp(d2, "caf\xC3\xA9") == 0);
    free(d2);

    /* 2. Procrustes cross-model diff (`lp_model_diff`) isolates shifted concept across two GGUFs */
    const size_t V = 16;
    static const char *WORDS[16] = {
        "<s>", "</s>", "dog", "hound", "wolf", "Paris", "France", "capital",
        "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta"
    };
    static const int ROWS_A[12] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const int COLS_A[12] = { 3, 4, 2, 6, 7, 5, 9, 10, 11, 12, 13, 8 };
    static const double W_A[12] = { 4, 4, 4, 5, 5, 5, 2, 2, 2, 2, 2, 2 };
    /* Model B keeps alpha..theta identical and flips Paris/France -> wolf/dog */
    static const int ROWS_B[12] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const int COLS_B[12] = { 3, 4, 2, 4, 2, 3, 9, 10, 11, 12, 13, 8 };
    static const double W_B[12] = { 4, 4, 4, 9, 9, 9, 2, 2, 2, 2, 2, 2 };

    const char *ga = "laplace_diff_a.gguf";
    const char *gb = "laplace_diff_b.gguf";
    LpMoldSpec spa = {
        .name = "diff-a", .out_path = ga, .n_vocab = V, .tokens = WORDS, .bos_id = 0, .eos_id = 1,
        .n_edges = 12, .rows = ROWS_A, .cols = COLS_A, .weights = W_A,
        .hidden_dim = 16, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 32,
        .rms_eps = 1e-5, .rope_base = 10000.0, .f16_weights = 0, .format = 0
    };
    LpMoldSpec spb = spa;
    spb.name = "diff-b"; spb.out_path = gb; spb.rows = ROWS_B; spb.cols = COLS_B; spb.weights = W_B;
    assert(lp_mold_export(&spa) == 0);
    assert(lp_mold_export(&spb) == 0);

    LpModelDiffReport self_rep = { 0 };
    assert(lp_model_diff(ga, ga, NULL, 1, 8, &self_rep) == 0);
    assert(self_rep.n_shared >= 12 && self_rep.frobenius_rel < 1e-5);
    lp_model_diff_free(&self_rep);

    LpModelDiffReport diff_rep = { 0 };
    assert(lp_model_diff(ga, gb, NULL, 1, 8, &diff_rep) == 0);
    assert(diff_rep.n_shared >= 12 && diff_rep.frobenius_rel > 1e-3);
    assert(diff_rep.entries[0].residual >= diff_rep.median_residual);
    lp_model_diff_free(&diff_rep);

    remove(ga); remove(gb);
    printf("[PASS] GPT-2 BPE Latin-1 high-byte decode + Procrustes lp_model_diff verified\n");
}

static void gguf_rmsnorm(const float *x, const float *w, float *y, size_t D, double eps){
    double ss = 0.0;
    for (size_t c = 0; c < D; c++) ss += (double)x[c] * (double)x[c];
    double inv = 1.0 / sqrt(ss / (double)D + eps);
    for (size_t c = 0; c < D; c++) y[c] = (float)((double)x[c] * inv * (double)w[c]);
}

static void gguf_rope_vec(float *v, size_t nh, size_t hd, size_t pos, double theta){
    if (pos == 0) return;
    for (size_t h = 0; h < nh; h++) {
        float *p = v + h * hd;
        for (size_t j = 0; j + 1u < hd; j += 2u) {
            double ang = (double)pos * pow(theta, -(double)j / (double)hd);
            double c = cos(ang), s = sin(ang);
            double x0 = p[j], x1 = p[j + 1u];
            p[j] = (float)(x0 * c - x1 * s);
            p[j + 1u] = (float)(x0 * s + x1 * c);
        }
    }
}

static void gguf_matvec(const float *W, const float *x, float *y, size_t rows, size_t cols){
    for (size_t r = 0; r < rows; r++) {
        double s = 0.0;
        const float *wr = W + r * cols;
        for (size_t c = 0; c < cols; c++) s += (double)wr[c] * (double)x[c];
        y[r] = (float)s;
    }
}

static void test_mold_v_gt_d_non_collapse(void){
    /* Realistic V >> D compression falsification test (V=256, D=32, NL=4, NH=4)
     * with a dominant hub target (in-degree 96) and dangling leaf tokens.
     * Proves zero path-locking, zero layer norm explosion, zero W_lm floor lock,
     * and prompt-differentiated predictions through the full exported GGUF forward pass. */
    const size_t V = 256, D = 32, NL = 4, NH = 4, NKV = 4, HD = D / NH, FF = 64;
    const size_t HUB = 3; /* high-in-degree filler hub ("is") */
    char **words = calloc(V, sizeof(char *));
    words[0] = strdup("<unk>");
    words[1] = strdup("<s>");
    words[2] = strdup("</s>");
    words[HUB] = strdup("is");
    for (size_t i = 4; i < V; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "tok_%03zu_%c%c", i, (char)('a' + (i % 26)), (char)('a' + ((i * 7) % 26)));
        words[i] = strdup(buf);
    }

    /* 200 distinct specific directed transitions + 96 hub edges into HUB, leaving 52 dangling leaves. */
    size_t cap = 512, ne = 0;
    int *rows = malloc(sizeof(int) * cap);
    int *cols = malloc(sizeof(int) * cap);
    double *wts = malloc(sizeof(double) * cap);
    int *gt_next = malloc(sizeof(int) * V);
    for (size_t i = 0; i < V; i++) gt_next[i] = -1;
    for (size_t i = 4; i < 204; i++) {
        int tgt = (int)(4u + ((i - 4u + 37u) % 200u));
        rows[ne] = (int)i; cols[ne] = tgt; wts[ne] = 5.0; ne++;
        gt_next[i] = tgt;
        if ((i % 2u) == 0u && i < 196u) {
            rows[ne] = (int)i; cols[ne] = (int)HUB; wts[ne] = 1.0; ne++;
        }
    }

    const char *path = "laplace_mold_v256_d32_test.gguf";
    LpMoldSpec sp = {
        .name = "mold-v256-d32", .out_path = path, .n_vocab = V,
        .tokens = (const char **)words, .bos_id = 1, .eos_id = 2,
        .n_edges = ne, .rows = rows, .cols = cols, .weights = wts,
        .hidden_dim = D, .n_layers = NL, .n_heads = NH, .n_kv_heads = NKV, .ffn_dim = FF,
        .rms_eps = 1e-5, .rope_base = 10000.0, .f16_weights = 0, .format = 0, .tied_embeddings = 0
    };
    assert(lp_mold_export(&sp) == 0);

    size_t gsz = 0;
    const uint8_t *gb = lp_map_file(path, 0, &gsz);
    assert(gb && gsz > 1024);
    lp_gguf *g = lp_gguf_open(gb, gsz);
    assert(g != NULL);
    const uint8_t *base = gb + lp_gguf_data_offset(g);

    #define LOAD_T(NAME, BUF, NEL) do { \
        int64_t ti_ = lp_gguf_find_tensor(g, (NAME)); assert(ti_ >= 0); \
        assert(lp_tensor_decode_f32(base + lp_gguf_tensor_offset(g, (size_t)ti_), (NEL), LP_DTYPE_F32, (BUF)) == 0); \
    } while (0)

    float *E = malloc(sizeof(float) * V * D);
    float *Wlm = malloc(sizeof(float) * V * D);
    float *out_norm = malloc(sizeof(float) * D);
    LOAD_T("token_embd.weight", E, V * D);
    LOAD_T("output.weight", Wlm, V * D);
    LOAD_T("output_norm.weight", out_norm, D);

    float *an[4], *wq[4], *wk[4], *wv[4], *wo[4], *fn[4], *fg[4], *fu[4], *fd[4];
    for (size_t l = 0; l < NL; l++) {
        char tn[64];
        an[l] = malloc(sizeof(float) * D); wq[l] = malloc(sizeof(float) * D * D);
        wk[l] = malloc(sizeof(float) * D * D); wv[l] = malloc(sizeof(float) * D * D);
        wo[l] = malloc(sizeof(float) * D * D); fn[l] = malloc(sizeof(float) * D);
        fg[l] = malloc(sizeof(float) * FF * D); fu[l] = malloc(sizeof(float) * FF * D);
        fd[l] = malloc(sizeof(float) * D * FF);
        snprintf(tn, sizeof tn, "blk.%zu.attn_norm.weight", l); LOAD_T(tn, an[l], D);
        snprintf(tn, sizeof tn, "blk.%zu.attn_q.weight", l); LOAD_T(tn, wq[l], D * D);
        snprintf(tn, sizeof tn, "blk.%zu.attn_k.weight", l); LOAD_T(tn, wk[l], D * D);
        snprintf(tn, sizeof tn, "blk.%zu.attn_v.weight", l); LOAD_T(tn, wv[l], D * D);
        snprintf(tn, sizeof tn, "blk.%zu.attn_output.weight", l); LOAD_T(tn, wo[l], D * D);
        snprintf(tn, sizeof tn, "blk.%zu.ffn_norm.weight", l); LOAD_T(tn, fn[l], D);
        snprintf(tn, sizeof tn, "blk.%zu.ffn_gate.weight", l); LOAD_T(tn, fg[l], FF * D);
        snprintf(tn, sizeof tn, "blk.%zu.ffn_up.weight", l); LOAD_T(tn, fu[l], FF * D);
        snprintf(tn, sizeof tn, "blk.%zu.ffn_down.weight", l); LOAD_T(tn, fd[l], D * FF);
    }
    #undef LOAD_T

    /* 1. Check W_lm is NOT dominated by a constant rank-1 floor vector. */
    double w_mean[32] = { 0 };
    for (size_t i = 4; i < V; i++) for (size_t c = 0; c < D; c++) w_mean[c] += Wlm[i * D + c];
    for (size_t c = 0; c < D; c++) w_mean[c] /= (double)(V - 4u);
    double wm_n = 0.0; for (size_t c = 0; c < D; c++) wm_n += w_mean[c] * w_mean[c];
    wm_n = sqrt(wm_n);
    double sum_wcos = 0.0;
    for (size_t i = 4; i < V; i++) {
        double d = 0.0, ni = 0.0;
        for (size_t c = 0; c < D; c++) { d += Wlm[i * D + c] * w_mean[c]; ni += Wlm[i * D + c] * Wlm[i * D + c]; }
        ni = sqrt(ni);
        if (ni > 1e-9 && wm_n > 1e-9) sum_wcos += d / (ni * wm_n);
    }
    double mean_wcos = sum_wcos / (double)(V - 4u);
    assert(mean_wcos < 0.50);

    /* 2. Run full 4-layer causal forward pass on [BOS, tid] for 64 distinct tokens. */
    const size_t NTEST = 64;
    float *finals = malloc(sizeof(float) * NTEST * D);
    float *logits = malloc(sizeof(float) * V);
    uint8_t *seen_top1 = calloc(V, 1);
    size_t unique_top1 = 0, hub_wins = 0, exact_hits = 0;
    double max_norm = 0.0, sum_norm = 0.0;

    for (size_t ti = 0; ti < NTEST; ti++) {
        size_t tid = 4u + ti * 3u;
        float H[2][32];
        memcpy(H[0], E + 1u * D, sizeof(float) * D);
        memcpy(H[1], E + tid * D, sizeof(float) * D);
        for (size_t l = 0; l < NL; l++) {
            float xn[2][32], q[2][32], k[2][32], v[2][32], vf[2][32], ao[2][32];
            for (size_t t = 0; t < 2; t++) {
                gguf_rmsnorm(H[t], an[l], xn[t], D, 1e-5);
                gguf_matvec(wq[l], xn[t], q[t], D, D);
                gguf_matvec(wk[l], xn[t], k[t], D, D);
                gguf_matvec(wv[l], xn[t], v[t], D, D);
                gguf_rope_vec(q[t], NH, HD, t, 10000.0);
                gguf_rope_vec(k[t], NKV, HD, t, 10000.0);
            }
            memcpy(vf[0], v[0], sizeof(float) * D);
            for (size_t h = 0; h < NH; h++) {
                double s0 = 0.0, s1 = 0.0;
                for (size_t j = 0; j < HD; j++) {
                    s0 += q[1][h * HD + j] * k[0][h * HD + j];
                    s1 += q[1][h * HD + j] * k[1][h * HD + j];
                }
                s0 /= sqrt((double)HD); s1 /= sqrt((double)HD);
                double sm = s0 > s1 ? s0 : s1;
                double e0 = exp(s0 - sm), e1 = exp(s1 - sm);
                double p0 = e0 / (e0 + e1), p1 = e1 / (e0 + e1);
                for (size_t j = 0; j < HD; j++)
                    vf[1][h * HD + j] = (float)(p0 * v[0][h * HD + j] + p1 * v[1][h * HD + j]);
            }
            for (size_t t = 0; t < 2; t++) {
                gguf_matvec(wo[l], vf[t], ao[t], D, D);
                for (size_t c = 0; c < D; c++) H[t][c] += ao[t][c];
                float fx[32], gv[64], uv[64], fo[32];
                gguf_rmsnorm(H[t], fn[l], fx, D, 1e-5);
                gguf_matvec(fg[l], fx, gv, FF, D);
                gguf_matvec(fu[l], fx, uv, FF, D);
                for (size_t j = 0; j < FF; j++) {
                    double x = gv[j];
                    gv[j] = (float)((x / (1.0 + exp(-x))) * uv[j]);
                }
                gguf_matvec(fd[l], gv, fo, D, FF);
                for (size_t c = 0; c < D; c++) H[t][c] += fo[c];
            }
        }
        double hnorm = 0.0;
        for (size_t c = 0; c < D; c++) hnorm += (double)H[1][c] * H[1][c];
        hnorm = sqrt(hnorm);
        if (hnorm > max_norm) max_norm = hnorm;
        sum_norm += hnorm;

        float hf[32];
        gguf_rmsnorm(H[1], out_norm, hf, D, 1e-5);
        memcpy(finals + ti * D, hf, sizeof(float) * D);
        gguf_matvec(Wlm, hf, logits, V, D);

        size_t best = 0;
        for (size_t j = 1; j < V; j++) if (logits[j] > logits[best]) best = j;
        if (!seen_top1[best]) { seen_top1[best] = 1; unique_top1++; }
        if (best == HUB) hub_wins++;
        if ((int)best == gt_next[tid]) exact_hits++;
    }

    double sum_hcos = 0.0; size_t npairs = 0;
    for (size_t a = 0; a < NTEST; a++) {
        for (size_t b = a + 1u; b < NTEST; b++) {
            double d = 0.0, na = 0.0, nb = 0.0;
            for (size_t c = 0; c < D; c++) {
                d += finals[a * D + c] * finals[b * D + c];
                na += finals[a * D + c] * finals[a * D + c];
                nb += finals[b * D + c] * finals[b * D + c];
            }
            sum_hcos += d / (sqrt(na) * sqrt(nb) + 1e-12);
            npairs++;
        }
    }
    double mean_hcos = sum_hcos / (double)npairs;
    double mean_norm = sum_norm / (double)NTEST;

    assert(mean_hcos < 0.35);             /* no hidden-state collapse across 4 layers */
    assert(max_norm / mean_norm < 4.0);   /* no norm explosion or one-hot spikes */
    assert(unique_top1 >= 48u);           /* strong prompt differentiation (no path locking!) */
    assert(hub_wins == 0u);               /* hub token cannot hijack specific edges */
    assert(exact_hits >= 16u);            /* real compressed next-token recall under 8x V/D compression */

    for (size_t l = 0; l < NL; l++) {
        free(an[l]); free(wq[l]); free(wk[l]); free(wv[l]); free(wo[l]);
        free(fn[l]); free(fg[l]); free(fu[l]); free(fd[l]);
    }
    free(E); free(Wlm); free(out_norm); free(finals); free(logits); free(seen_top1);
    lp_gguf_close(g);
    lp_unmap_file(gb, gsz);
    remove(path);
    for (size_t i = 0; i < V; i++) free(words[i]);
    free(words); free(rows); free(cols); free(wts); free(gt_next);
    printf("[PASS] Mold-a-Model V=256>>D=32 non-collapse (mean_wcos=%.3f, mean_hcos=%.3f, unique_top1=%zu/64, hub_wins=%zu, exact_hits=%zu/64)\n",
           mean_wcos, mean_hcos, unique_top1, hub_wins, exact_hits);
}

static void test_mold_handle_mode(void){
    const size_t V = 12;
    static const char *WORDS[12] = {
        "<unk>", "<s>", "</s>",
        "dog", "a domesticated carnivorous mammal",
        "France", "Paris is the capital of France",
        "water", "binary compound that occurs at room temperature as a clear colorless liquid",
        "light", "electromagnetic radiation visible to the human eye",
        "kung fu"
    };
    static const int ROWS[8] = { 3, 5, 7, 9, 4, 6, 8, 10 };
    static const int COLS[8] = { 4, 6, 8, 10, 2, 2, 2, 2 };
    static const double W[8] = { 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0 };
    static const char *EW[8] = { "W0","W1","W0","W1","W0","W1","W0","W1" };
    static const char *EL[8] = { "L0","L1","L0","L1","L0","L1","L0","L1" };

    const char *gguf_path = "laplace_mold_handle_test.gguf";
    LpMoldSpec sp = {
        .name = "mold-handle-test",
        .out_path = gguf_path,
        .n_vocab = V,
        .tokens = WORDS,
        .bos_id = 1,
        .eos_id = 2,
        .n_edges = 8,
        .rows = ROWS,
        .cols = COLS,
        .weights = W,
        .edge_witnesses = EW,
        .edge_lineages = EL,
        .hidden_dim = 16,
        .n_layers = 2,
        .n_heads = 4,
        .n_kv_heads = 2,
        .ffn_dim = 32,
        .rms_eps = 1e-5,
        .rope_base = 10000.0,
        .f16_weights = 0,
        .format = 0,
        .tied_embeddings = 0,
        .mode = "handle"
    };
    assert(lp_mold_export(&sp) == 0);

    size_t gsz = 0;
    const uint8_t *gb = lp_map_file(gguf_path, 0, &gsz);
    assert(gb && gsz > 256);
    lp_gguf *g = lp_gguf_open(gb, gsz);
    assert(g != NULL);

    int64_t lsi = lp_gguf_find_kv(g, "laplace.tokenizer.scheme");
    size_t lsl = 0; const char *lsm = lp_gguf_kv_str(g, (size_t)lsi, &lsl);
    assert(lsi >= 0 && lsm && lsl == 24 && !memcmp(lsm, "laplace-blake3-handle-v1", 24));

    int64_t mi = lp_gguf_find_kv(g, "laplace.mold.mode");
    size_t ml = 0; const char *mm = lp_gguf_kv_str(g, (size_t)mi, &ml);
    assert(mi >= 0 && mm && ml == 6 && !memcmp(mm, "handle", 6));

    int64_t tki = lp_gguf_find_kv(g, "tokenizer.ggml.tokens");
    int64_t tti = lp_gguf_find_kv(g, "tokenizer.ggml.token_type");
    int64_t bi = lp_gguf_find_kv(g, "laplace.vocab.blake3_ids");
    assert(tki >= 0 && tti >= 0 && bi >= 0);
    assert(lp_gguf_kv_array_len(g, (size_t)tki) == V);

    for (size_t i = 3; i < V; i++) {
        size_t slen = 0;
        const char *tok = lp_gguf_kv_array_str(g, (size_t)tki, i, &slen);
        int32_t ttype = 0;
        assert(lp_gguf_kv_array_i32(g, (size_t)tti, i, &ttype) && ttype == 4);
        assert(tok && slen == 37u && !memcmp(tok, "<lp:", 4) && tok[36] == '>');
        /* Must match exact BLAKE3-128 of WORDS[i] and contain zero human surface text. */
        Ref expected = text_ref(CTX[0], (const uint8_t *)WORDS[i], strlen(WORDS[i]));
        char hex[33], want[40];
        lp_id_hex(&expected.id, hex);
        snprintf(want, sizeof want, "<lp:%s>", hex);
        assert(!memcmp(tok, want, 37u));
        assert(strstr(tok, "dog") == NULL && strstr(tok, "France") == NULL && strstr(tok, "kung") == NULL);
    }

    /* An engine export already knows IDs, coordinates and curves. Its
     * handle-only tokenizer labels must not enter the spectral basis. */
    Reader *rd = reader_new(NULL);
    lp_text *tx = lp_text_new(T0);
    lp_id ids[12];
    double coords[12*4];
    char *labels[12] = {0};
    for (size_t i = 0; i < V; i++) {
        lp_ref ref = reader_cache_input(rd,tx,(const uint8_t *)WORDS[i],strlen(WORDS[i]));
        ids[i] = ref.id;
        lp_coord_xyzm(&ref.c,coords+4*i);
        if (i < 3) labels[i] = strdup(WORDS[i]);
    }
    MoldCurves curves = {0};
    assert(lp_mold_project_curves(&curves,rd,ids,V));
    assert(lp_mold_realize_tokens(rd,ids,labels,3,V,true));
    LpMoldSpec prepared = sp;
    prepared.out_path = "laplace_mold_handle_cached.gguf";
    prepared.token_ids = ids;
    prepared.coords4d = coords;
    prepared.tokens = (const char **)labels;
    assert(lp_mold_export_prepared(&prepared,&curves) == 0);
    size_t cached_n = 0;
    const uint8_t *cached = lp_map_file(prepared.out_path,0,&cached_n);
    assert(cached && cached_n == gsz && !memcmp(gb,cached,gsz));
    assert(!reader_trips(rd) && !reader_render_trips(rd));
    lp_unmap_file(cached,cached_n);
    remove(prepared.out_path);
    lp_mold_free_curves(&curves,V);
    for (size_t i = 0; i < V; i++) free(labels[i]);
    lp_text_free(tx);
    reader_free(rd);

    lp_gguf_close(g);
    lp_unmap_file(gb, gsz);
    remove(gguf_path);
    printf("[PASS] Mold-a-Model --mode handle pure BLAKE3-128 GGUF (zero raw text, atomic USER_DEFINED tokens)\n");
}

static float *qa_load_f32(lp_gguf *g, const uint8_t *base, const char *name, size_t nel){
    int64_t ti = lp_gguf_find_tensor(g, name);
    assert(ti >= 0);
    float *buf = malloc(sizeof(float) * nel);
    assert(lp_tensor_decode_f32(base + lp_gguf_tensor_offset(g, (size_t)ti), nel, LP_DTYPE_F32, buf) == 0);
    return buf;
}

static size_t qa_forward_top1(lp_gguf *g, const uint8_t *base, size_t V, size_t D, size_t NL, size_t NH, size_t NKV, size_t FF,
                              const size_t *seq, size_t seq_len){
    const size_t HD = D / NH, qdim = NH * HD, kdim = NKV * HD, grp = NH / NKV;
    float *E = qa_load_f32(g, base, "token_embd.weight", D * V);
    float *Wlm = qa_load_f32(g, base, "output.weight", D * V);
    float *out_norm = qa_load_f32(g, base, "output_norm.weight", D);
    float *H = malloc(sizeof(float) * seq_len * D);
    for (size_t t = 0; t < seq_len; t++) memcpy(H + t * D, E + seq[t] * D, sizeof(float) * D);

    float *xn = malloc(sizeof(float) * seq_len * D);
    float *Q = malloc(sizeof(float) * seq_len * qdim);
    float *K = malloc(sizeof(float) * seq_len * kdim);
    float *Vv = malloc(sizeof(float) * seq_len * kdim);
    float *Vf = malloc(sizeof(float) * seq_len * qdim);
    float *ao = malloc(sizeof(float) * D);
    float *gv = malloc(sizeof(float) * FF);
    float *uv = malloc(sizeof(float) * FF);
    float *fo = malloc(sizeof(float) * D);

    for (size_t l = 0; l < NL; l++) {
        char nm[64];
        snprintf(nm, sizeof nm, "blk.%zu.attn_norm.weight", l);   float *an = qa_load_f32(g, base, nm, D);
        snprintf(nm, sizeof nm, "blk.%zu.attn_q.weight", l);      float *wq = qa_load_f32(g, base, nm, D * qdim);
        snprintf(nm, sizeof nm, "blk.%zu.attn_k.weight", l);      float *wk = qa_load_f32(g, base, nm, D * kdim);
        snprintf(nm, sizeof nm, "blk.%zu.attn_v.weight", l);      float *wv = qa_load_f32(g, base, nm, D * kdim);
        snprintf(nm, sizeof nm, "blk.%zu.attn_output.weight", l); float *wo = qa_load_f32(g, base, nm, qdim * D);
        snprintf(nm, sizeof nm, "blk.%zu.ffn_norm.weight", l);    float *fn = qa_load_f32(g, base, nm, D);
        snprintf(nm, sizeof nm, "blk.%zu.ffn_gate.weight", l);    float *fg = qa_load_f32(g, base, nm, D * FF);
        snprintf(nm, sizeof nm, "blk.%zu.ffn_up.weight", l);      float *fu = qa_load_f32(g, base, nm, D * FF);
        snprintf(nm, sizeof nm, "blk.%zu.ffn_down.weight", l);    float *fd = qa_load_f32(g, base, nm, FF * D);

        for (size_t t = 0; t < seq_len; t++) {
            gguf_rmsnorm(H + t * D, an, xn + t * D, D, 1e-5);
            gguf_matvec(wq, xn + t * D, Q + t * qdim, qdim, D);
            gguf_matvec(wk, xn + t * D, K + t * kdim, kdim, D);
            gguf_matvec(wv, xn + t * D, Vv + t * kdim, kdim, D);
            gguf_rope_vec(Q + t * qdim, NH, HD, t, 10000.0);
            gguf_rope_vec(K + t * kdim, NKV, HD, t, 10000.0);
        }
        for (size_t t = 0; t < seq_len; t++) {
            for (size_t h = 0; h < NH; h++) {
                size_t kv = h / grp;
                double sc[32], mx = -1e300;
                for (size_t s = 0; s <= t; s++) {
                    double dot = 0.0;
                    for (size_t j = 0; j < HD; j++) dot += Q[t * qdim + h * HD + j] * K[s * kdim + kv * HD + j];
                    sc[s] = dot / sqrt((double)HD);
                    if (sc[s] > mx) mx = sc[s];
                }
                double es = 0.0;
                for (size_t s = 0; s <= t; s++) { sc[s] = exp(sc[s] - mx); es += sc[s]; }
                for (size_t j = 0; j < HD; j++) {
                    double acc = 0.0;
                    for (size_t s = 0; s <= t; s++) acc += (sc[s] / es) * Vv[s * kdim + kv * HD + j];
                    Vf[t * qdim + h * HD + j] = (float)acc;
                }
            }
            gguf_matvec(wo, Vf + t * qdim, ao, D, qdim);
            for (size_t c = 0; c < D; c++) H[t * D + c] += ao[c];

            gguf_rmsnorm(H + t * D, fn, xn + t * D, D, 1e-5);
            gguf_matvec(fg, xn + t * D, gv, FF, D);
            gguf_matvec(fu, xn + t * D, uv, FF, D);
            for (size_t z = 0; z < FF; z++) {
                double x = gv[z];
                gv[z] = (float)((x / (1.0 + exp(-x))) * uv[z]);
            }
            gguf_matvec(fd, gv, fo, D, FF);
            for (size_t c = 0; c < D; c++) H[t * D + c] += fo[c];
        }
        free(an); free(wq); free(wk); free(wv); free(wo);
        free(fn); free(fg); free(fu); free(fd);
    }

    float *hf = malloc(sizeof(float) * D);
    float *logits = malloc(sizeof(float) * V);
    gguf_rmsnorm(H + (seq_len - 1u) * D, out_norm, hf, D, 1e-5);
    gguf_matvec(Wlm, hf, logits, V, D);
    size_t best = 0;
    for (size_t j = 1; j < V; j++) if (logits[j] > logits[best]) best = j;

    free(hf); free(logits);
    free(H); free(xn); free(Q); free(K); free(Vv); free(Vf); free(ao); free(gv); free(uv); free(fo);
    free(E); free(Wlm); free(out_norm);
    return best;
}

static void test_mold_qa_multiword(void){
    /* Full exact Llama forward pass (RMSNorm + RoPE + Causal Attn + SwiGLU + output.weight)
     * verifying multi-word QA, paraphrase invariance, 1-shot self-stop (</s>), K=1 definition,
     * unattested multi-anchor abstention (Mars, domesticated canine), and <unk> abstention! */
    enum {
        T_UNK = 0, T_BOS = 1, T_EOS = 2,
        T_WHAT = 3, T_IS = 4, T_THE = 5, T_A = 6, T_OF = 7, T_QMARK = 8,
        T_CAPITAL = 9, T_FRANCE = 10, T_PARIS = 11,
        T_LANGUAGE = 12, T_FRENCH = 13,
        T_DOG = 14, T_DOG_DEF = 15,
        T_MARS = 16, T_DOMEST = 17, T_CANINE = 18,
        T_HAMLET = 19, T_AUTHOR = 20, T_SHAKES = 21,
        V_QA = 22
    };
    static const char *TOKS[V_QA] = {
        "<unk>", "<s>", "</s>",
        "What", "is", "the", "a", "of", "?",
        "capital", "France", "Paris",
        "language", "French",
        "dog", "a domesticated carnivorous mammal",
        "Mars", "domesticated", "canine",
        "Hamlet", "author", "William Shakespeare"
    };
    static const double SALS[V_QA] = {
        1.0, 0.0, 0.0,
        0.04, 0.02, 0.02, 0.02, 0.03, 0.0,
        0.95, 0.98, 0.96,
        0.90, 0.94,
        0.96, 0.99,
        0.95, 0.92, 0.93,
        0.99, 0.85, 0.99
    };
    static const LpMoldFact FACTS[4] = {
        { T_FRANCE, T_CAPITAL,  T_PARIS,   1.2, 0, { { 0 } } },
        { T_FRANCE, T_LANGUAGE, T_FRENCH,  1.2, 0, { { 0 } } },
        { T_HAMLET, T_AUTHOR,   T_SHAKES,  1.2, 0, { { 0 } } },
        { T_DOG,    -1,         T_DOG_DEF, 1.0, 0, { { 0 } } }
    };
    static const int ROWS[4] = { T_FRANCE, T_FRANCE, T_HAMLET, T_DOG };
    static const int COLS[4] = { T_PARIS, T_FRENCH, T_SHAKES, T_DOG_DEF };
    static const double W[4] = { 1.2, 1.2, 1.2, 1.0 };
    static const char *EW[4] = { "Wikidata", "Wikidata", "Wikidata", "WordNet" };

    const char *path = "laplace_mold_qa_test.gguf";
    const size_t D = 192, NL = 2, NH = 6, NKV = 6, FF = 64;
    LpMoldSpec sp = {
        .name = "mold-qa-test", .out_path = path, .n_vocab = V_QA,
        .tokens = TOKS, .bos_id = T_BOS, .eos_id = T_EOS,
        .n_edges = 4, .rows = ROWS, .cols = COLS, .weights = W, .edge_witnesses = EW,
        .hidden_dim = D, .n_layers = NL, .n_heads = NH, .n_kv_heads = NKV, .ffn_dim = FF,
        .rms_eps = 1e-5, .rope_base = 10000.0, .f16_weights = 0, .format = 0, .tied_embeddings = 0,
        .mode = "qa", .token_salience = SALS, .facts = FACTS, .n_facts = 4
    };
    assert(lp_mold_export_qa(&sp) == 0);

    size_t gsz = 0;
    const uint8_t *gb = lp_map_file(path, 0, &gsz);
    assert(gb && gsz > 256);
    lp_gguf *g = lp_gguf_open(gb, gsz);
    assert(g != NULL);
    const uint8_t *base = gb + lp_gguf_data_offset(g);

    /* 1. Multi-word question: "What is the capital of France?" -> Paris, then Step 2 -> </s> */
    const size_t q_fr1[] = { T_BOS, T_WHAT, T_IS, T_THE, T_CAPITAL, T_OF, T_FRANCE, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_fr1, 8) == T_PARIS);
    const size_t q_fr1_s2[] = { T_BOS, T_WHAT, T_IS, T_THE, T_CAPITAL, T_OF, T_FRANCE, T_QMARK, T_PARIS };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_fr1_s2, 9) == T_EOS);

    /* 2. Paraphrase & reversed anchor order: "France capital?" -> Paris */
    const size_t q_fr2[] = { T_BOS, T_FRANCE, T_CAPITAL, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_fr2, 4) == T_PARIS);

    /* 3. Distinct relation on same subject: "What is the language of France?" -> French */
    const size_t q_lang[] = { T_BOS, T_WHAT, T_IS, T_THE, T_LANGUAGE, T_OF, T_FRANCE, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_lang, 8) == T_FRENCH);

    /* 4. Single-anchor definition: "What is a dog?" -> T_DOG_DEF, then Step 2 -> </s> */
    const size_t q_dog[] = { T_BOS, T_WHAT, T_IS, T_A, T_DOG, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_dog, 6) == T_DOG_DEF);
    const size_t q_dog_s2[] = { T_BOS, T_WHAT, T_IS, T_A, T_DOG, T_QMARK, T_DOG_DEF };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_dog_s2, 7) == T_EOS);

    /* 5. Honest abstentions inside unmodified Llama architecture: Mars, <unk>, domesticated canine -> </s> */
    const size_t q_mars[] = { T_BOS, T_WHAT, T_IS, T_THE, T_CAPITAL, T_OF, T_MARS, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_mars, 8) == T_EOS);
    const size_t q_unk[] = { T_BOS, T_WHAT, T_IS, T_THE, T_CAPITAL, T_OF, T_UNK, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_unk, 8) == T_EOS);
    const size_t q_dom[] = { T_BOS, T_WHAT, T_IS, T_A, T_DOMEST, T_CANINE, T_QMARK };
    assert(qa_forward_top1(g, base, V_QA, D, NL, NH, NKV, FF, q_dom, 7) == T_EOS);

    /* 6. Firmware governance divergence in --mode qa (enough, salience_floor, plane balance) */
    {
        const char *fw_path = "laplace_mold_qa_fw_test.gguf";
        LpMoldSpec sp_fw = sp;
        sp_fw.out_path = fw_path;
        sp_fw.firmware_name = "adversarial.firmware";
        sp_fw.fw_salience_floor = 0.25;
        sp_fw.fw_enough = 0.25;
        sp_fw.fw_bin_plane_w = 1.4;
        sp_fw.fw_def_plane_w = 0.6;
        assert(lp_mold_export_qa(&sp_fw) == 0);

        size_t fsz = 0;
        const uint8_t *fb = lp_map_file(fw_path, 0, &fsz);
        assert(fb && fsz > 256);
        lp_gguf *gf = lp_gguf_open(fb, fsz);
        assert(gf != NULL);
        const uint8_t *fbase = fb + lp_gguf_data_offset(gf);

        assert(qa_forward_top1(gf, fbase, V_QA, D, NL, NH, NKV, FF, q_fr1, 8) == T_PARIS);
        assert(qa_forward_top1(gf, fbase, V_QA, D, NL, NH, NKV, FF, q_dog, 6) == T_DOG_DEF);
        assert(qa_forward_top1(gf, fbase, V_QA, D, NL, NH, NKV, FF, q_mars, 8) == T_EOS);

        float *h1 = qa_load_f32(g,  base,  "output.weight", V_QA * D);
        float *h2 = qa_load_f32(gf, fbase, "output.weight", V_QA * D);
        float *d1 = qa_load_f32(g,  base,  "blk.1.ffn_down.weight", D * FF);
        float *d2 = qa_load_f32(gf, fbase, "blk.1.ffn_down.weight", D * FF);
        double h_l2 = 0.0, d_l2 = 0.0;
        for (size_t i = 0; i < V_QA * D; i++) { double x = h1[i] - h2[i]; h_l2 += x * x; }
        for (size_t i = 0; i < D * FF; i++) { double x = d1[i] - d2[i]; d_l2 += x * x; }
        free(h1); free(h2); free(d1); free(d2);
        assert(sqrt(h_l2) > 1e-3 && sqrt(d_l2) > 1e-3);

        lp_gguf_close(gf);
        lp_unmap_file(fb, fsz);
        remove(fw_path);
        printf("[PASS] Mold-a-Model --mode qa firmware governance verified (head_L2=%.4f, ffn_down_L2=%.4f)\n",
               sqrt(h_l2), sqrt(d_l2));
    }

    lp_gguf_close(g);
    lp_unmap_file(gb, gsz);
    remove(path);
    printf("[PASS] Mold-a-Model --mode qa multi-word RoPE+SwiGLU QA (paraphrases, 1-shot stop, 0%% hallucination abstention)\n");
}

static void test_mold_seed_recipe(void){
    RecipeSchedule rs;
    assert(lp_mold_parse_recipe(NULL, &rs) && rs.n_seeds > 0);
    size_t n = rs.n_seeds;
    char seeds[sizeof rs.seeds];
    memcpy(seeds, rs.seeds, sizeof seeds);
    assert(lp_mold_parse_recipe("{\"vocab\":{\"seeds\":[],\"size\":47}}", &rs));
    assert(rs.vocab_size == 47 && rs.n_seeds == n && !memcmp(seeds, rs.seeds, sizeof seeds));
    assert(lp_mold_parse_recipe("{\"vocab\":{\"seeds\":[\"α\",\"Α\",\"α\"]}}", &rs));
    assert(rs.n_seeds == 3 && !strcmp(rs.seeds[0], "α") && !strcmp(rs.seeds[1], "Α") &&
           !strcmp(rs.seeds[2], "α"));
    assert(!lp_mold_parse_recipe("{\"vocab\":{\"seeds\":\"invalid\"}}", &rs));
    assert(!lp_mold_parse_recipe("{\"vocab\":{\"seeds\":[null]}}", &rs));
}

static void test_qa_literal_handles(void){
    const char *examples[]={"Au","H2O","\u0391\u03B2","\u062C\u0662", "2007","Q520","A+B","A","ABCDEFG"};
    Reader *rd=reader_new(NULL);
    lp_text *tx=lp_text_new(T0);
    for(size_t i=0;i<sizeof examples/sizeof *examples;i++){
        lp_ref v=reader_cache_input(rd,tx,(const uint8_t *)examples[i],strlen(examples[i]));
        assert(lp_mold_qa_literal(rd,&v.id)==(i<4));
    }
    assert(!reader_trips(rd) && !reader_render_trips(rd));
    lp_text_free(tx);
    reader_free(rd);
}

static void test_mold_metric_handles(void){
    Reader *rd=reader_new(NULL);
    lp_text *tx=lp_text_new(T0);
    const char *samples[]={"abaaba","\u03B2\u03B1\u03B2","a\U0001F680e\u0301"};
    lp_id ids[3];
    double coords[12];
    for(size_t i=0;i<3;i++){
        lp_ref ref=reader_cache_input(rd,tx,(const uint8_t *)samples[i],strlen(samples[i]));
        ids[i]=ref.id;
        lp_coord_xyzm(&ref.c,coords+4*i);
    }
    MoldCurves cache={0};
    EdgeBuf edges={0};
    assert(lp_mold_build_metric_plane(&edges,"frechet",rd,ids,coords,0,3,&cache));
    assert(edges.n==6);
    for(size_t i=0;i<3;i++){
        double expected[32];
        size_t len=lp_text_scalar_curve(T0,(const uint8_t *)samples[i],strlen(samples[i]),expected,8);
        assert(len && len==cache.lengths[i]);
        assert(!memcmp(cache.points[i],expected,4*len*sizeof(double)));
    }
    double **points=cache.points;
    lp_mold_eb_free(&edges);
    edges=(EdgeBuf){0};
    assert(lp_mold_build_metric_plane(&edges,"dtw",rd,ids,coords,0,3,&cache));
    assert(cache.points==points && edges.n==6);
    lp_mold_eb_free(&edges);
    lp_mold_free_curves(&cache,3);
    assert(!reader_trips(rd) && !reader_render_trips(rd));
    char *tokens[3]={0};
    assert(lp_mold_realize_tokens(rd,ids,tokens,0,3,false));
    for(size_t i=0;i<3;i++){
        assert(!strcmp(tokens[i],samples[i]));
        free(tokens[i]);
    }
    assert(lp_mold_realize_tokens(rd,ids,tokens,0,3,true));
    for(size_t i=0;i<3;i++){
        char hex[33];lp_id_hex(ids+i,hex);
        assert(strlen(tokens[i])==37 && !memcmp(tokens[i],"<lp:",4));
        assert(!memcmp(tokens[i]+4,hex,32) && tokens[i][36]=='>');
        free(tokens[i]);
    }
    lp_text_free(tx);
    reader_free(rd);
}

static void test_mold_profiles(void){
    const char *profiles[]={"deductive","adversarial","nonexistent_fw_xyz"};
    lp_id ids[2];
    Firmware *fw=calloc(1,sizeof *fw);
    assert(fw);
    for(size_t i=0;i<sizeof profiles/sizeof *profiles;i++){
        char json[512], error[512]="";
        snprintf(json,sizeof json,"{\"firmware\":\"%s\",\"hidden_size\":32,\"num_layers\":2,"
                "\"intermediate_size\":64,\"vocab\":{\"size\":64,\"hops\":2,\"fanout\":16,"
                "\"seeds\":[\"hound\",\"wolf\",\"dog\"]}}",profiles[i]);
        RecipeSchedule recipe;
        assert(lp_mold_parse_recipe(json,&recipe));
        assert(recipe.n_seeds==3 && !strcmp(recipe.firmware_path,profiles[i]));
        int rc=lp_mold_load_firmware(&recipe,NULL,fw,error,sizeof error);
        if((i<2) != !rc)
            fprintf(stderr,"[DIAG] mold profile=%s configured=%s rc=%d error=%s\n",profiles[i],firmware_path(),rc,error);
        if(i<2){
            assert(!rc && fw->id.ready);
            ids[i]=fw->id.image_id;
        }else assert(rc && strstr(error,profiles[i]));
    }
    RecipeSchedule recipe;
    assert(!lp_mold_parse_recipe("{\"firmware\":null}",&recipe));
    assert(!lp_mold_parse_recipe("{\"firmware\":\"deductive\\u0000-extra\"}",&recipe));
    assert(lp_mold_parse_recipe("{\"firmware\":\"adversarial\"}",&recipe));
    char error[512]="";
    assert(!lp_mold_load_firmware(&recipe,"deductive.firmware",fw,error,sizeof error));
    assert(lp_id_eq(ids,&fw->id.image_id));
    assert(!lp_id_eq(ids,ids+1));
    free(fw);
}

int main(void){
    test_mold_seed_recipe();
    tier0_open(NULL);
    table_init();
    ctx_open(1);
    test_mold_profiles();
    test_qa_literal_handles();
    test_mold_metric_handles();
    test_image_codec();
    test_audio_and_video();
    test_parquet_and_shapefile();
    test_git_and_toolchain();
    test_mold_gguf_export();
    test_mold_safetensors_export();
    test_gpt2_bpe_and_procrustes_diff();
    test_mold_v_gt_d_non_collapse();
    test_mold_handle_mode();
    test_mold_qa_multiword();
    return 0;
}
