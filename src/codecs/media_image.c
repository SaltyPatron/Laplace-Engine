#include "codecs.h"
#include "laplace/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* Forward declarations matching vendored stb_image.h (compiled in media_impl.c) */
extern unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len,
                                            int *x, int *y, int *channels_in_file,
                                            int desired_channels);
extern void stbi_image_free(void *retval_from_stbi_load);

#define IMAGE_MAGIC "lp-image-v1"

static lp_ref codecs_compose_sink(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier){
    (void)sink;
    return compose(ch, n, tier);
}

/* Note: returned pointer is valid within the active node-table epoch; callers that reset
 * the node table between batches should allocate a fresh lp_scalars table via codecs_scalars(). */
static pthread_mutex_t sc_mu = PTHREAD_MUTEX_INITIALIZER;
static lp_scalars *sc_cached;
static const lp_tier0_record *sc_t0;
lp_scalars *codecs_scalars(void){
    pthread_mutex_lock(&sc_mu);
    if (!sc_cached || sc_t0 != T0) {
        if (sc_cached) lp_scalars_free(sc_cached);
        sc_t0 = T0;
        sc_cached = lp_scalars_of(T0, codecs_compose_sink, NULL);
    }
    lp_scalars *s = sc_cached;
    pthread_mutex_unlock(&sc_mu);
    return s;
}

void lp_codec_reader_init(LpCodecReader *cr, const lp_tier0_record *t0, Reader *rd){
    memset(cr, 0, sizeof *cr);
    if (!T0) {
        if (t0) T0 = t0;
        else tier0_open(NULL);
    }
    cr->t0 = t0 ? t0 : T0;
    cr->rd = rd;
    if (cr->t0) {
        cr->u8_map = lp_idmap_new();
        for (uint32_t v = 0; v < 256u; v++) {
            lp_id id;
            if (lp_id_u64(cr->t0, v, &id)) {
                bool fresh = false;
                size_t idx = lp_idmap_put(cr->u8_map, &id, &fresh);
                *lp_idmap_value(cr->u8_map, idx) = v;
            }
        }
    }
}

void lp_codec_reader_close(LpCodecReader *cr){
    if (!cr) return;
    if (cr->u8_map) lp_idmap_free(cr->u8_map);
    if (cr->i16_map) lp_idmap_free(cr->i16_map);
    if (cr->owned_rd && cr->rd) reader_free(cr->rd);
    if (cr->owned_pg) PQfinish(cr->owned_pg);
    memset(cr, 0, sizeof *cr);
}

Reader *lp_codec_reader_db(LpCodecReader *cr){
    if (!cr) return NULL;
    if (cr->rd) return cr->rd;
    if (cr->tried_auto_db) return NULL;
    cr->tried_auto_db = 1;
    const char *conninfo = ingest_database();
    if (!conninfo || !*conninfo) return NULL;
    cr->owned_pg = db_try(conninfo);
    if (!cr->owned_pg) return NULL;
    cr->rd = reader_new(cr->owned_pg);
    cr->owned_rd = (cr->rd != NULL);
    return cr->rd;
}

void lp_codec_reader_prefetch_dag(LpCodecReader *cr, const lp_id *root, int max_levels){
    if (!cr || !root || !cr->t0 || max_levels <= 0) return;
    if (NODE && table_find(root)) {
        /* Still allow partial subtrees if root is in NODE and children are in DB,
         * or skip DB connection completely if the entire top-level is local. */
    }
    lp_idmap *seen = lp_idmap_new();
    Ids cur = { 0 }, next = { 0 }, need_db = { 0 }, parts = { 0 };
    lp_push(&cur, *root);

    for (int lvl = 0; lvl < max_levels && cur.n > 0; lvl++) {
        next.n = 0;
        need_db.n = 0;
        for (size_t i = 0; i < cur.n; i++) {
            const lp_id *id = &cur.v[i];
            if (lp_tier0_codepoint(cr->t0, id) >= 0) continue;
            if (cr->u8_map && lp_idmap_find(cr->u8_map, id) >= 0) continue;
            bool fresh = false;
            lp_idmap_put(seen, id, &fresh);
            if (!fresh) continue;
            Node *x = NODE ? table_find(id) : NULL;
            if (x) {
                for (uint32_t v = 0; v < x->nv; v++) {
                    uint32_t said = VSAID(VTX[x->voff + v].m);
                    if (said == LP_SAID_CLAIM || said == LP_SAID_VOICE) continue;
                    lp_push(&next, VTX[x->voff + v].id);
                }
            } else {
                lp_push(&need_db, *id);
            }
        }
        if (need_db.n > 0) {
            Reader *rd = lp_codec_reader_db(cr);
            if (rd) {
                reader_prefetch_direct(rd, need_db.v, need_db.n);
                for (size_t i = 0; i < need_db.n; i++) {
                    size_t np = reader_parts(rd, &need_db.v[i], NULL, 0);
                    if (!np) continue;
                    lp_vec_reserve(&parts, np);
                    size_t got = reader_parts(rd, &need_db.v[i], parts.v, np);
                    for (size_t k = 0; k < got; k++) {
                        if (k == 0 || !lp_id_eq(&parts.v[k], &parts.v[k - 1]))
                            lp_push(&next, parts.v[k]);
                    }
                }
            }
        }
        Ids tmp = cur;
        cur = next;
        next = tmp;
    }

    lp_vec_free(&cur);
    lp_vec_free(&next);
    lp_vec_free(&need_db);
    lp_vec_free(&parts);
    lp_idmap_free(seen);
}

int lp_codec_node_runs(LpCodecReader *cr, const lp_id *id, lp_realize_child **out_runs, size_t *out_n){
    *out_runs = NULL;
    *out_n = 0;
    if (!cr || !id || !cr->t0) return 0;
    Node *x = NODE ? table_find(id) : NULL;
    if (x) {
        lp_realize_child *ch = malloc(sizeof *ch * (x->nv ? x->nv : 1u));
        if (!ch) return 0;
        size_t nr = 0;
        for (uint32_t v = 0; v < x->nv; v++) {
            const Vtx *vt = &VTX[x->voff + v];
            uint32_t said = VSAID(vt->m);
            if (said == LP_SAID_CLAIM || said == LP_SAID_VOICE) continue;
            ch[nr].id = vt->id;
            ch[nr].run = VRUN(vt->m);
            ch[nr].said = said;
            nr++;
        }
        *out_runs = ch;
        *out_n = nr;
        return 1;
    }
    if (lp_tier0_codepoint(cr->t0, id) >= 0) return 0;
    Reader *rd = lp_codec_reader_db(cr);
    if (!rd) return 0;
    size_t total = reader_parts(rd, id, NULL, 0);
    if (!total) return 0;
    lp_id *exp = malloc(sizeof *exp * total);
    if (!exp) return 0;
    size_t got = reader_parts(rd, id, exp, total);
    if (!got) { free(exp); return 0; }
    lp_realize_child *ch = malloc(sizeof *ch * got);
    if (!ch) { free(exp); return 0; }
    size_t nr = 0;
    for (size_t i = 0; i < got; ) {
        size_t j = i + 1;
        while (j < got && lp_id_eq(&exp[j], &exp[i]) && (j - i) < ((1u << LP_M_RUN_BITS) - 1u)) j++;
        ch[nr].id = exp[i];
        ch[nr].run = (uint32_t)(j - i);
        ch[nr].said = 0;
        nr++;
        i = j;
    }
    free(exp);
    *out_runs = ch;
    *out_n = nr;
    return 1;
}

typedef struct {
    LpCodecReader      *cr;
    lp_buf              out;
    lp_realize_child  **allocs;
    size_t              nalloc, calloc_;
    lp_idmap           *prefetched;
    lp_vec(lp_id)       pending;
    int                 missing;
} CodecRealizeCtx;

static void codec_realize_free_allocs(CodecRealizeCtx *c){
    for (size_t i = 0; i < c->nalloc; i++) free(c->allocs[i]);
    free(c->allocs);
    c->allocs = NULL;
    c->nalloc = c->calloc_ = 0;
}

static int codecs_hybrid_reader(void *context, const lp_id *id, lp_realize_node *out){
    CodecRealizeCtx *c = context;
    Node *x = NODE ? table_find(id) : NULL;
    if (x) {
        lp_realize_child *ch = malloc(sizeof *ch * (x->nv ? x->nv : 1u));
        if (!ch) { c->missing = 1; return LP_REALIZE_ABSENT; }
        for (uint32_t v = 0; v < x->nv; v++) {
            const Vtx *vt = &VTX[x->voff + v];
            ch[v].id = vt->id;
            ch[v].run = VRUN(vt->m);
            ch[v].said = VSAID(vt->m);
        }
        if (c->nalloc == c->calloc_) {
            c->calloc_ = c->calloc_ ? c->calloc_ * 2u : 64u;
            c->allocs = xrealloc(c->allocs, sizeof *c->allocs * c->calloc_);
        }
        c->allocs[c->nalloc++] = ch;
        out->child = ch;
        out->n = x->nv;
        out->flags = 0;
        return LP_REALIZE_KNOWN;
    }

    Reader *rd = lp_codec_reader_db(c->cr);
    if (!rd) {
        c->missing = 1;
        return LP_REALIZE_ABSENT;
    }
    if (lp_idmap_find(c->prefetched, id) < 0) {
        bool fresh = false;
        lp_idmap_put(c->prefetched, id, &fresh);
        lp_push(&c->pending, *id);
        return LP_REALIZE_PENDING;
    }

    lp_realize_child *ch = NULL;
    size_t nr = 0;
    if (!lp_codec_node_runs(c->cr, id, &ch, &nr)) {
        c->missing = 1;
        return LP_REALIZE_ABSENT;
    }
    if (c->nalloc == c->calloc_) {
        c->calloc_ = c->calloc_ ? c->calloc_ * 2u : 64u;
        c->allocs = xrealloc(c->allocs, sizeof *c->allocs * c->calloc_);
    }
    c->allocs[c->nalloc++] = ch;
    out->child = ch;
    out->n = nr;
    out->flags = 0;
    return LP_REALIZE_KNOWN;
}

static int codecs_realize_sink(void *context, const uint8_t *bytes, size_t n){
    CodecRealizeCtx *c = context;
    lp_buf_put(&c->out, bytes, n);
    return 0;
}

int lp_codec_realize_text_cr(LpCodecReader *cr, const lp_id *id, char **out, size_t *len){
    *out = NULL;
    if (len) *len = 0;
    if (!cr || !id || !cr->t0) return 0;

    int64_t cp = lp_tier0_codepoint(cr->t0, id);
    if (cp >= 0) {
        char *buf = malloc(5);
        if (!buf) return 0;
        size_t n = lp_utf8_put((uint32_t)cp, (uint8_t *)buf);
        buf[n] = 0;
        *out = buf;
        if (len) *len = n;
        return 1;
    }

    CodecRealizeCtx ctx = { .cr = cr, .prefetched = lp_idmap_new() };
    lp_realizer *rl = lp_realizer_new();
    lp_realize_result res = { 0 };
    bool ok = false;

    for (int pass = 0; pass < 64; pass++) {
        lp_buf_clear(&ctx.out);
        ctx.pending.n = 0;
        ctx.missing = 0;
        codec_realize_free_allocs(&ctx);
        lp_realizer_forget(rl);
        memset(&res, 0, sizeof res);
        ok = lp_realize(rl, cr->t0, id, LP_REALIZE_TEXT, codecs_hybrid_reader, codecs_realize_sink, &ctx, &res);
        if (!ok || ctx.missing) { ok = false; break; }
        if (!res.pending && ctx.pending.n == 0) break;
        Reader *rd = lp_codec_reader_db(cr);
        if (!rd || ctx.pending.n == 0) { ok = false; break; }
        reader_prefetch_direct(rd, ctx.pending.v, ctx.pending.n);
    }

    codec_realize_free_allocs(&ctx);
    lp_vec_free(&ctx.pending);
    lp_idmap_free(ctx.prefetched);
    lp_realizer_free(rl);

    if (!ok || res.pending || ctx.missing) {
        lp_buf_free(&ctx.out);
        return 0;
    }
    size_t n = ctx.out.n;
    lp_buf_byte(&ctx.out, 0);
    *out = (char *)lp_buf_take(&ctx.out);
    if (len) *len = n;
    return 1;
}

int lp_codec_realize_text_reader(const lp_id *id, const lp_tier0_record *t0, Reader *rd, char **out, size_t *len){
    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    int rc = lp_codec_realize_text_cr(&cr, id, out, len);
    lp_codec_reader_close(&cr);
    return rc;
}

int lp_codec_realize_text(const lp_id *id, const lp_tier0_record *t0, char **out, size_t *len){
    return lp_codec_realize_text_reader(id, t0, NULL, out, len);
}

int lp_codec_decode_u8_cr(LpCodecReader *cr, const lp_id *id, uint8_t *val){
    if (!cr || !id) return 0;
    if (cr->u8_map) {
        int64_t idx = lp_idmap_find(cr->u8_map, id);
        if (idx >= 0) {
            *val = (uint8_t)(*lp_idmap_value(cr->u8_map, (size_t)idx));
            return 1;
        }
    }
    uint64_t v = 0;
    if (!lp_codec_decode_u64_cr(cr, id, &v) || v > 255u) return 0;
    *val = (uint8_t)v;
    return 1;
}

int lp_codec_decode_u64_cr(LpCodecReader *cr, const lp_id *id, uint64_t *val){
    if (!cr || !id) return 0;
    if (cr->u8_map) {
        int64_t idx = lp_idmap_find(cr->u8_map, id);
        if (idx >= 0) {
            *val = (uint64_t)(*lp_idmap_value(cr->u8_map, (size_t)idx));
            return 1;
        }
    }
    char *s = NULL; size_t len = 0;
    if (!lp_codec_realize_text_cr(cr, id, &s, &len) || !len || len > 20u) { free(s); return 0; }
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') { free(s); return 0; }
    }
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    int ok = (end == s + len);
    free(s);
    if (!ok) return 0;
    *val = (uint64_t)v;
    return 1;
}

int lp_codec_decode_i16_cr(LpCodecReader *cr, const lp_id *id, int16_t *val){
    if (!cr || !id) return 0;
    if (cr->u8_map) {
        int64_t idx = lp_idmap_find(cr->u8_map, id);
        if (idx >= 0) {
            *val = (int16_t)(*lp_idmap_value(cr->u8_map, (size_t)idx));
            return 1;
        }
    }
    if (cr->i16_map) {
        int64_t idx = lp_idmap_find(cr->i16_map, id);
        if (idx >= 0) {
            *val = (int16_t)(uint16_t)(*lp_idmap_value(cr->i16_map, (size_t)idx));
            return 1;
        }
    }
    char *s = NULL; size_t len = 0;
    if (!lp_codec_realize_text_cr(cr, id, &s, &len) || !len || len > 8u) { free(s); return 0; }
    size_t p = (s[0] == '-') ? 1u : 0u;
    if (p >= len) { free(s); return 0; }
    for (size_t i = p; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') { free(s); return 0; }
    }
    char *end = NULL;
    long v = strtol(s, &end, 10);
    int ok = (end == s + len) && v >= -32768L && v <= 32767L;
    free(s);
    if (!ok) return 0;
    if (!cr->i16_map) cr->i16_map = lp_idmap_new();
    bool fresh = false;
    size_t slot = lp_idmap_put(cr->i16_map, id, &fresh);
    *lp_idmap_value(cr->i16_map, slot) = (uint32_t)(uint16_t)(int16_t)v;
    *val = (int16_t)v;
    return 1;
}

void lp_codec_emit_claim_record(File *f, const Ref *subject, const Ref *claims, size_t nclaims){
    if (!f || !subject || !claims || !nclaims) return;
    Ref *rparts = malloc((1u + nclaims) * sizeof *rparts);
    Ref subj = *subject;
    subj.said = subj.outcome = subj.position = subj.spare = 0;
    rparts[0] = subj;
    for (size_t i = 0; i < nclaims; i++) {
        Ref c = said_claim(claims[i]);
        c.outcome = (uint8_t)lp_outcome_of(1.0, &c.spare);
        c.position = (uint32_t)(i + 1u);
        Event ev = {
            .claim = c.id, .witnessed = c.id,
            .score = 1.0f, .enter_rating = 1500.0f,
            .position = c.position, .kind = EV_CLAIM, .run = 1
        };
        ev_push(&f->ev, &ev);
        rparts[1u + i] = c;
    }
    Ref R = compose(rparts, (uint32_t)(1u + nclaims), ref_above(rparts, 1u + nclaims));
    R.said = LP_SAID_RECORD;
    R.outcome = R.position = R.spare = 0;
    free(rparts);
    if (f->nsaid == f->csaid) {
        f->csaid = f->csaid ? f->csaid * 2u : 4u;
        f->said = xrealloc(f->said, f->csaid * sizeof *f->said);
    }
    f->said[f->nsaid++] = R;
}

static uint32_t be32(const uint8_t *p){
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be32(lp_buf *b, uint32_t v){
    uint8_t u[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    lp_buf_put(b, u, 4);
}

static void write_png_chunk(lp_buf *out, const char type[4], const uint8_t *data, uint32_t len){
    put_be32(out, len);
    lp_buf_put(out, type, 4);
    if (len && data) lp_buf_put(out, data, len);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef *)type, 4);
    if (len && data) crc = crc32(crc, (const Bytef *)data, len);
    put_be32(out, (uint32_t)crc);
}

int lp_rgba_encode_png(const uint8_t *rgba, uint32_t w, uint32_t h, uint8_t **png_out, size_t *png_len){
    *png_out = NULL;
    *png_len = 0;
    if (!rgba || !w || !h || w > 65535u || h > 65535u || w > (SIZE_MAX / 4u - 1u) / h) return 0;

    size_t stride = (size_t)w * 4u;
    size_t raw_len = (size_t)h * (1u + stride);
    uint8_t *raw = malloc(raw_len);
    if (!raw) return 0;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * (1u + stride);
        dst[0] = 0;
        memcpy(dst + 1u, rgba + (size_t)y * stride, stride);
    }

    uLongf zcap = compressBound((uLong)raw_len);
    uint8_t *zbuf = malloc(zcap);
    if (!zbuf || compress2(zbuf, &zcap, raw, (uLong)raw_len, Z_DEFAULT_COMPRESSION) != Z_OK) {
        free(raw);
        free(zbuf);
        return 0;
    }
    free(raw);

    lp_buf out = { 0 };
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    lp_buf_put(&out, sig, 8);
    uint8_t ihdr[13] = {
        (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
        8, 6, 0, 0, 0
    };
    write_png_chunk(&out, "IHDR", ihdr, 13);
    write_png_chunk(&out, "IDAT", zbuf, (uint32_t)zcap);
    free(zbuf);
    write_png_chunk(&out, "IEND", NULL, 0);

    *png_len = out.n;
    *png_out = (uint8_t *)lp_buf_take(&out);
    return 1;
}

typedef struct {
    int mode;
} ImageRecipe;

static int image_says(Recipe *r, const char *path, char *tok){
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(ImageRecipe));
    ImageRecipe *ir = r->native_recipe;
    if (!strcmp(tok, "records")) {
        char *v = strtok(NULL, " \t\r\n");
        if (!v || (strcmp(v, "media") && strcmp(v, "pixels") && strcmp(v, "image"))) {
            fprintf(stderr, "%s: records media | pixels | image\n", path);
            return -1;
        }
        ir->mode = 1;
        return 1;
    }
    fprintf(stderr, "%s: \"%s\" is not something an image recipe says\n", path, tok);
    return -1;
}

static int image_done(Recipe *r, const char *path){
    (void)path;
    if (!r->native_recipe) r->native_recipe = calloc(1, sizeof(ImageRecipe));
    r->curated = 1;
    return 1;
}

/* Balanced block tree matching file_block() so ultra-large height scanline sets stay shallow. */
static Ref codec_block_tree(Ref *items, size_t n){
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
    Ref res = codec_block_tree(up, nup);
    free(up);
    return res;
}

static void image_read(const Recipe *r, File *f, const uint8_t *src, size_t n){
    (void)r;
    int w = 0, h = 0, comp = 0;
    unsigned char *rgba = stbi_load_from_memory(src, n > (size_t)0x7FFFFFFF ? 0x7FFFFFFF : (int)n, &w, &h, &comp, 4);
    if (!rgba || w <= 0 || h <= 0) {
        if (rgba) stbi_image_free(rgba);
        f->invalid = 1;
        return;
    }
    lp_scalars *sc = lp_scalars_of(T0, codecs_compose_sink, NULL);

    /* Extract any PNG tEXt metadata chunks alongside the pixel raster */
    lp_vec(Ref) meta = { 0 };
    if (n >= 8 && !memcmp(src, "\x89PNG\r\n\x1a\n", 8)) {
        size_t pos = 8;
        while (pos + 12 <= n) {
            uint32_t clen = be32(src + pos);
            const char *ctype = (const char *)(src + pos + 4);
            pos += 8;
            if (clen > n - pos - 4) break;
            if (!memcmp(ctype, "tEXt", 4)) {
                const uint8_t *nul = memchr(src + pos, 0, clen);
                if (nul) {
                    size_t kl = (size_t)(nul - (src + pos));
                    size_t vl = clen - kl - 1;
                    Ref kv[2] = {
                        text_ref(CTX[0], src + pos, kl),
                        vl ? text_ref(CTX[0], nul + 1, vl) : text_ref(CTX[0], (const uint8_t *)"", 0)
                    };
                    if (vl) lp_push(&meta, said_tuple(compose(kv, 2, ref_above(kv, 2))));
                }
            }
            pos += clen + 4;
            if (!memcmp(ctype, "IEND", 4)) break;
        }
    }

    Ref *rows = malloc(sizeof *rows * (size_t)h);
    Ref *row_pix = malloc(sizeof *row_pix * (size_t)w);
    for (int y = 0; y < h; y++) {
        const uint8_t *rp = rgba + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x++) {
            const uint8_t *px = rp + (size_t)x * 4u;
            Ref ch[4] = {
                lp_scalar_u8(sc, px[0]),
                lp_scalar_u8(sc, px[1]),
                lp_scalar_u8(sc, px[2]),
                lp_scalar_u8(sc, px[3])
            };
            row_pix[x] = compose(ch, 4, ref_above(ch, 4));
        }
        rows[y] = compose(row_pix, (uint32_t)w, ref_above(row_pix, (size_t)w));
    }
    free(row_pix);
    stbi_image_free(rgba);

    Ref rows_root = codec_block_tree(rows, (size_t)h);
    free(rows);

    Ref hdr_parts[4] = {
        text_ref(CTX[0], (const uint8_t *)IMAGE_MAGIC, sizeof IMAGE_MAGIC - 1),
        lp_ref_u64(T0, (uint64_t)w, codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)h, codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)(comp > 0 ? comp : 4), codecs_compose_sink, NULL)
    };
    Ref hdr = compose(hdr_parts, 4, ref_above(hdr_parts, 4));
    Ref root_parts[2] = { hdr, rows_root };
    Ref content = compose(root_parts, 2, ref_above(root_parts, 2));

    lp_vec(Ref) claims = { 0 };
    Ref dim_parts[3] = {
        content,
        text_ref(CTX[0], (const uint8_t *)"dimensions", 10),
        hdr
    };
    lp_push(&claims, compose(dim_parts, 3, ref_above(dim_parts, 3)));
    for (size_t i = 0; i < meta.n; i++) {
        Ref p[2] = { content, meta.v[i] };
        lp_push(&claims, compose(p, 2, ref_above(p, 2)));
    }
    lp_vec_free(&meta);
    lp_codec_emit_claim_record(f, &content, claims.v, claims.n);
    lp_vec_free(&claims);

    f->trunk = content;
    f->laid = 0;
    f->records += 1;
    lp_scalars_free(sc);
}

static int find_image_content(LpCodecReader *cr, const lp_id *id, int depth,
                              uint64_t *w_out, uint64_t *h_out, lp_id *rows_root_out){
    if (depth > 4) return 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch == 2 && ch[0].run == 1 && ch[1].run == 1) {
        lp_realize_child *hch = NULL; size_t nh = 0;
        if (lp_codec_node_runs(cr, &ch[0].id, &hch, &nh)) {
            size_t hexp = 0;
            lp_id hp[4];
            for (size_t i = 0; i < nh && hexp <= 4; i++) {
                for (uint32_t r = 0; r < hch[i].run && hexp <= 4; r++) {
                    if (hexp < 4) hp[hexp] = hch[i].id;
                    hexp++;
                }
            }
            free(hch);
            if (hexp == 4) {
                char *magic = NULL; size_t ml = 0;
                if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml)
                    && ml == sizeof IMAGE_MAGIC - 1 && !memcmp(magic, IMAGE_MAGIC, ml)) {
                    free(magic);
                    uint64_t w = 0, h = 0;
                    if (lp_codec_decode_u64_cr(cr, &hp[1], &w)
                        && lp_codec_decode_u64_cr(cr, &hp[2], &h)
                        && w > 0 && h > 0) {
                        *w_out = w;
                        *h_out = h;
                        *rows_root_out = ch[1].id;
                        free(ch);
                        return 1;
                    }
                }
                free(magic);
            }
        }
    }

    for (size_t v = 0; v < nch; v++) {
        if (find_image_content(cr, &ch[v].id, depth + 1, w_out, h_out, rows_root_out)) {
            free(ch);
            return 1;
        }
    }
    free(ch);
    return 0;
}

static int decode_pixel_rgba(LpCodecReader *cr, const lp_id *px_id, uint8_t rgba[4]){
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, px_id, &ch, &nch)) return 0;
    size_t nc = 0;
    for (size_t v = 0; v < nch; v++) {
        uint8_t val = 0;
        if (!lp_codec_decode_u8_cr(cr, &ch[v].id, &val)) { free(ch); return 0; }
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (nc >= 4u) { free(ch); return 0; }
            rgba[nc++] = val;
        }
    }
    free(ch);
    return nc == 4u;
}

static int emit_row_pixels(LpCodecReader *cr, const lp_id *row_id, uint64_t w, uint8_t *dst_row){
    if (w == 1u) return decode_pixel_rgba(cr, row_id, dst_row);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, row_id, &ch, &nch)) return 0;
    uint64_t col = 0;
    for (size_t v = 0; v < nch; v++) {
        uint8_t rgba[4];
        if (!decode_pixel_rgba(cr, &ch[v].id, rgba)) { free(ch); return 0; }
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (col >= w) { free(ch); return 0; }
            memcpy(dst_row + col * 4u, rgba, 4);
            col++;
        }
    }
    free(ch);
    return col == w;
}

static int emit_rows_tree(LpCodecReader *cr, const lp_id *node_id, int depth,
                          uint64_t w, uint64_t h, uint64_t *cur_y, uint8_t *rgba_buf){
    if (*cur_y >= h) return 0;
    if (depth == 0) {
        uint8_t *row_buf = rgba_buf + (*cur_y) * w * 4u;
        if (!emit_row_pixels(cr, node_id, w, row_buf)) return 0;
        (*cur_y)++;
        return 1;
    }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, node_id, &ch, &nch)) return 0;
    for (size_t v = 0; v < nch; v++) {
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (!emit_rows_tree(cr, &ch[v].id, depth - 1, w, h, cur_y, rgba_buf)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

int lp_image_realize_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **png_out, size_t *png_len){
    *png_out = NULL;
    *png_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    lp_codec_reader_prefetch_dag(&cr, root, 10);

    uint64_t w = 0, h = 0;
    lp_id rows_root = { 0 };
    if (!find_image_content(&cr, root, 0, &w, &h, &rows_root)
        || w > 65535u || h > 65535u || (h && w > (SIZE_MAX / 4u - 1u) / h)) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    lp_codec_reader_prefetch_dag(&cr, &rows_root, 8);

    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    uint64_t nr = h; int row_depth = 0;
    while (nr > 1u) { row_depth++; nr = (nr + 4095u) / 4096u; }
    uint64_t cur_y = 0;
    int ok = emit_rows_tree(&cr, &rows_root, row_depth, w, h, &cur_y, rgba) && cur_y == h;
    lp_codec_reader_close(&cr);

    if (!ok) {
        free(rgba);
        return 0;
    }
    int encoded = lp_rgba_encode_png(rgba, (uint32_t)w, (uint32_t)h, png_out, png_len);
    free(rgba);
    return encoded;
}

int lp_image_realize_png(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **png_out, size_t *png_len){
    return lp_image_realize_png_reader(root, t0, NULL, png_out, png_len);
}

int lp_image_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **png_out, size_t *png_len){
    return lp_image_realize_png_reader(root, t0, rd, png_out, png_len);
}

int lp_image_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **png_out, size_t *png_len){
    return lp_image_realize_png_reader(root, t0, NULL, png_out, png_len);
}

const NativeGrammar image_grammar = {
    "image", image_says, image_done, image_read, NULL, NULL, NULL
};
