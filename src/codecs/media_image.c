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

#define IMAGE_MAGIC_V1 "lp-image-v1"
#define IMAGE_MAGIC_V2 "lp-image-v2"
#define IMAGE_PATCH_DIM 8u
#define IMAGE_REGION_PATCHES 8u
#define IMAGE_REGION_DIM (IMAGE_PATCH_DIM * IMAGE_REGION_PATCHES)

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
    if (!NODE && cr->rd) {
        reader_prefetch_closure(cr->rd,root,1,max_levels,LP_SAID_SKIP_DEFAULT);
        return;
    }
    lp_idmap *seen = lp_idmap_new();
    Ids cur = { 0 }, next = { 0 }, need_db = { 0 };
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
                    size_t n=0;
                    const lp_realize_child *v=reader_children(rd,&need_db.v[i],&n,NULL);
                    for(size_t k=0;k<n;k++)
                        if(reader_part_visible(v+k))lp_push(&next,v[k].id);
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
    size_t count=0;
    const lp_realize_child *v=reader_children(rd,id,&count,NULL);
    if(!v || !count)return 0;
    /* Binary codec callers retain these across further Reader fetches. */
    lp_realize_child *runs=malloc(count*sizeof *runs);
    if(!runs)return 0;
    for(size_t i=0;i<count;i++)
        if(reader_part_visible(v+i))runs[(*out_n)++]=v[i];
    if(!*out_n){free(runs);return 0;}
    *out_runs=runs;
    return 1;
}

static int stage_codec_children(Reader *r,const lp_id *id){
    const Node *x=NODE?table_find(id):NULL;
    if(!x || !x->nv)return 0;
    lp_realize_child *v=reader_stage_children(r,id,x->nv);
    if(!v)return 0;
    for(uint32_t i=0;i<x->nv;i++){
        const Vtx *vertex=VTX+x->voff+i;
        v[i]=(lp_realize_child){vertex->id,VRUN(vertex->m),VSAID(vertex->m)};
    }
    return 1;
}
static Reader *codec_backing(void *context){return lp_codec_reader_db(context);}

int lp_codec_realize_text_cr(LpCodecReader *cr,const lp_id *id,char **out,size_t *len){
    *out=NULL;
    size_t bytes=0;
    if(len)*len=0;
    if(!cr || !id || !cr->t0)return 0;
    if(!NODE && cr->rd)
        *out=reader_full_text(cr->rd,id,&bytes);
    else
        *out=reader_staged_text(cr->t0,id,&bytes,stage_codec_children,codec_backing,cr);
    if(len)*len=bytes;
    return *out!=NULL;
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
    if (!zbuf || compress2(zbuf, &zcap, raw, (uLong)raw_len, Z_BEST_SPEED) != Z_OK) {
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

    /* Tier 2 (RGBA pixel) -> Tier 3 (8x8 patch) -> Tier 4 (64x64 region) -> Tier 5 (regions_root).
     * Identical solid/repeated 8x8 patches and 64x64 regions collapse to one BLAKE3 entity across
     * the entire image and across all ingested images in the substrate. */
    uint32_t uw = (uint32_t)w, uh = (uint32_t)h;
    uint32_t px_cols = (uw + IMAGE_PATCH_DIM - 1u) / IMAGE_PATCH_DIM;
    uint32_t py_rows = (uh + IMAGE_PATCH_DIM - 1u) / IMAGE_PATCH_DIM;
    uint32_t rx_cols = (px_cols + IMAGE_REGION_PATCHES - 1u) / IMAGE_REGION_PATCHES;
    uint32_t ry_rows = (py_rows + IMAGE_REGION_PATCHES - 1u) / IMAGE_REGION_PATCHES;
    size_t n_regions = (size_t)rx_cols * (size_t)ry_rows;

    Ref *regions = malloc(sizeof *regions * n_regions);
    Ref patch_pix[IMAGE_PATCH_DIM * IMAGE_PATCH_DIM];
    Ref region_patches[IMAGE_REGION_PATCHES * IMAGE_REGION_PATCHES];

    for (uint32_t ry = 0; ry < ry_rows; ry++) {
        uint32_t py0 = ry * IMAGE_REGION_PATCHES;
        uint32_t rph = py_rows - py0 < IMAGE_REGION_PATCHES ? py_rows - py0 : IMAGE_REGION_PATCHES;
        for (uint32_t rx = 0; rx < rx_cols; rx++) {
            uint32_t px0 = rx * IMAGE_REGION_PATCHES;
            uint32_t rpw = px_cols - px0 < IMAGE_REGION_PATCHES ? px_cols - px0 : IMAGE_REGION_PATCHES;
            size_t rpi = 0;
            for (uint32_t dpy = 0; dpy < rph; dpy++) {
                uint32_t y0 = (py0 + dpy) * IMAGE_PATCH_DIM;
                uint32_t ph = uh - y0 < IMAGE_PATCH_DIM ? uh - y0 : IMAGE_PATCH_DIM;
                for (uint32_t dpx = 0; dpx < rpw; dpx++) {
                    uint32_t x0 = (px0 + dpx) * IMAGE_PATCH_DIM;
                    uint32_t pw = uw - x0 < IMAGE_PATCH_DIM ? uw - x0 : IMAGE_PATCH_DIM;
                    size_t pi = 0;
                    for (uint32_t dy = 0; dy < ph; dy++) {
                        const uint8_t *rp = rgba + ((size_t)(y0 + dy) * (size_t)uw + (size_t)x0) * 4u;
                        for (uint32_t dx = 0; dx < pw; dx++) {
                            const uint8_t *px = rp + (size_t)dx * 4u;
                            Ref ch[4] = {
                                lp_scalar_u8(sc, px[0]),
                                lp_scalar_u8(sc, px[1]),
                                lp_scalar_u8(sc, px[2]),
                                lp_scalar_u8(sc, px[3])
                            };
                            patch_pix[pi++] = compose(ch, 4, ref_above(ch, 4));
                        }
                    }
                    region_patches[rpi++] = pi == 1u
                        ? patch_pix[0]
                        : compose(patch_pix, (uint32_t)pi, ref_above(patch_pix, pi));
                }
            }
            regions[(size_t)ry * (size_t)rx_cols + (size_t)rx] = rpi == 1u
                ? region_patches[0]
                : compose(region_patches, (uint32_t)rpi, ref_above(region_patches, rpi));
        }
    }
    stbi_image_free(rgba);

    Ref regions_root = codec_block_tree(regions, n_regions);
    free(regions);

    Ref hdr_parts[6] = {
        text_ref(CTX[0], (const uint8_t *)IMAGE_MAGIC_V2, sizeof IMAGE_MAGIC_V2 - 1),
        lp_ref_u64(T0, (uint64_t)w, codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)h, codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)(comp > 0 ? comp : 4), codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)IMAGE_PATCH_DIM, codecs_compose_sink, NULL),
        lp_ref_u64(T0, (uint64_t)IMAGE_REGION_DIM, codecs_compose_sink, NULL)
    };
    Ref hdr = compose(hdr_parts, 6, ref_above(hdr_parts, 6));
    Ref root_parts[2] = { hdr, regions_root };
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

typedef struct {
    int      version;     /* 1 = lp-image-v1 scanlines, 2 = lp-image-v2 2D patches/regions */
    uint64_t w;
    uint64_t h;
    uint64_t patch_dim;
    uint64_t region_dim;
    lp_id    payload_root;
} ImageSpec;

static int find_image_content(LpCodecReader *cr, const lp_id *id, int depth, ImageSpec *spec){
    if (depth > 4) return 0;
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch == 2 && ch[0].run == 1 && ch[1].run == 1) {
        lp_realize_child *hch = NULL; size_t nh = 0;
        if (lp_codec_node_runs(cr, &ch[0].id, &hch, &nh)) {
            size_t hexp = 0;
            lp_id hp[6];
            if (nh >= 2 && nh <= 8) {
                for (size_t i = 0; i < nh && hexp < 6; i++) {
                    for (uint32_t r = 0; r < hch[i].run && hexp < 6; r++) {
                        hp[hexp++] = hch[i].id;
                    }
                }
            }
            free(hch);
            if (hexp >= 4) {
                char *magic = NULL; size_t ml = 0;
                if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml) && magic) {
                    int ver = 0;
                    if (ml == sizeof IMAGE_MAGIC_V1 - 1 && !memcmp(magic, IMAGE_MAGIC_V1, ml)) ver = 1;
                    else if (ml == sizeof IMAGE_MAGIC_V2 - 1 && !memcmp(magic, IMAGE_MAGIC_V2, ml)) ver = 2;
                    free(magic);
                    if (ver > 0) {
                        uint64_t w = 0, h = 0, pdim = IMAGE_PATCH_DIM, rdim = IMAGE_REGION_DIM;
                        if (lp_codec_decode_u64_cr(cr, &hp[1], &w)
                            && lp_codec_decode_u64_cr(cr, &hp[2], &h)
                            && w > 0 && h > 0) {
                            if (ver == 2 && hexp >= 6) {
                                (void)lp_codec_decode_u64_cr(cr, &hp[4], &pdim);
                                (void)lp_codec_decode_u64_cr(cr, &hp[5], &rdim);
                                if (!pdim || pdim > 64u || !rdim || (rdim % pdim) != 0) {
                                    free(ch);
                                    return 0;
                                }
                            }
                            *spec = (ImageSpec){
                                .version = ver, .w = w, .h = h,
                                .patch_dim = pdim, .region_dim = rdim,
                                .payload_root = ch[1].id
                            };
                            free(ch);
                            return 1;
                        }
                    }
                } else {
                    free(magic);
                }
            }
        }
    }

    if (nch <= 8) {
        for (size_t v = 0; v < nch; v++) {
            if (find_image_content(cr, &ch[v].id, depth + 1, spec)) {
                free(ch);
                return 1;
            }
        }
    }
    free(ch);
    return 0;
}

static int decode_pixel_rgba_fast(LpCodecReader *cr, lp_idmap *px_cache, const lp_id *px_id, uint8_t rgba[4]){
    if (px_cache) {
        int64_t hit = lp_idmap_find(px_cache, px_id);
        if (hit >= 0) {
            uint64_t packed = *lp_idmap_value(px_cache, (size_t)hit);
            rgba[0] = (uint8_t)(packed & 0xFFu);
            rgba[1] = (uint8_t)((packed >> 8) & 0xFFu);
            rgba[2] = (uint8_t)((packed >> 16) & 0xFFu);
            rgba[3] = (uint8_t)((packed >> 24) & 0xFFu);
            return 1;
        }
    }
    const lp_realize_child *cached = NULL;
    size_t nch = 0;
    lp_realize_child *owned = NULL;
    const lp_realize_child *ch = NULL;
    if (!NODE && cr->rd && reader_cached_children(cr->rd, px_id, &cached, &nch) && cached && nch > 0) {
        ch = cached;
    } else {
        if (!lp_codec_node_runs(cr, px_id, &owned, &nch)) return 0;
        ch = owned;
    }
    size_t nc = 0;
    for (size_t v = 0; v < nch; v++) {
        uint8_t val = 0;
        if (!lp_codec_decode_u8_cr(cr, &ch[v].id, &val)) { free(owned); return 0; }
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (nc >= 4u) { free(owned); return 0; }
            rgba[nc++] = val;
        }
    }
    free(owned);
    if (nc != 4u) return 0;
    if (px_cache) {
        bool fresh = false;
        size_t idx = lp_idmap_put(px_cache, px_id, &fresh);
        *lp_idmap_value(px_cache, idx) = (uint64_t)rgba[0]
            | ((uint64_t)rgba[1] << 8)
            | ((uint64_t)rgba[2] << 16)
            | ((uint64_t)rgba[3] << 24);
    }
    return 1;
}

static int emit_row_pixels(LpCodecReader *cr, lp_idmap *px_cache, const lp_id *row_id, uint64_t w, uint8_t *dst_row){
    if (w == 1u) return decode_pixel_rgba_fast(cr, px_cache, row_id, dst_row);
    const lp_realize_child *cached = NULL;
    size_t nch = 0;
    lp_realize_child *owned = NULL;
    const lp_realize_child *ch = NULL;
    if (!NODE && cr->rd && reader_cached_children(cr->rd, row_id, &cached, &nch) && cached && nch > 0) {
        ch = cached;
    } else {
        if (!lp_codec_node_runs(cr, row_id, &owned, &nch)) return 0;
        ch = owned;
    }
    uint64_t col = 0;
    for (size_t v = 0; v < nch; v++) {
        uint8_t rgba[4];
        if (!decode_pixel_rgba_fast(cr, px_cache, &ch[v].id, rgba)) { free(owned); return 0; }
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (col >= w) { free(owned); return 0; }
            memcpy(dst_row + col * 4u, rgba, 4);
            col++;
        }
    }
    free(owned);
    return col == w;
}

static int emit_rows_tree(LpCodecReader *cr, lp_idmap *px_cache, const lp_id *node_id, int depth,
                          uint64_t w, uint64_t h, uint64_t *cur_y, uint8_t *rgba_buf){
    if (*cur_y >= h) return 0;
    if (depth == 0) {
        uint8_t *row_buf = rgba_buf + (*cur_y) * w * 4u;
        if (!emit_row_pixels(cr, px_cache, node_id, w, row_buf)) return 0;
        (*cur_y)++;
        return 1;
    }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, node_id, &ch, &nch)) return 0;
    for (size_t v = 0; v < nch; v++) {
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (!emit_rows_tree(cr, px_cache, &ch[v].id, depth - 1, w, h, cur_y, rgba_buf)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

typedef struct {
    lp_idmap *px_cache;
    lp_idmap *patch_map;     /* full patch_id -> tile offset in patch_arena */
    uint8_t  *patch_arena;
    size_t    patch_used;
    size_t    patch_cap;
    size_t    full_patch_bytes;
} PatchDecodeCache;

static int emit_v2_patch(LpCodecReader *cr, PatchDecodeCache *pc, const lp_id *patch_id,
                         uint32_t x0, uint32_t y0, uint32_t pw, uint32_t ph,
                         uint32_t w, uint32_t pdim, uint8_t *rgba_buf){
    size_t expect = (size_t)pw * (size_t)ph;
    bool is_full = (pw == pdim && ph == pdim);
    if (is_full && pc->patch_map) {
        int64_t hit = lp_idmap_find(pc->patch_map, patch_id);
        if (hit >= 0) {
            size_t off = (size_t)(*lp_idmap_value(pc->patch_map, (size_t)hit));
            const uint8_t *tile = pc->patch_arena + off;
            for (uint32_t dy = 0; dy < ph; dy++) {
                memcpy(rgba_buf + ((size_t)(y0 + dy) * (size_t)w + (size_t)x0) * 4u,
                       tile + (size_t)dy * (size_t)pw * 4u, (size_t)pw * 4u);
            }
            return 1;
        }
    }
    uint8_t tile_tmp[64u * 64u * 4u];
    if (expect == 1u) {
        if (!decode_pixel_rgba_fast(cr, pc->px_cache, patch_id, tile_tmp)) return 0;
    } else {
        const lp_realize_child *cached = NULL;
        size_t nch = 0;
        lp_realize_child *owned = NULL;
        const lp_realize_child *ch = NULL;
        if (!NODE && cr->rd && reader_cached_children(cr->rd, patch_id, &cached, &nch) && cached && nch > 0) {
            ch = cached;
        } else {
            if (!lp_codec_node_runs(cr, patch_id, &owned, &nch)) return 0;
            ch = owned;
        }
        size_t pi = 0;
        for (size_t v = 0; v < nch; v++) {
            uint8_t rgba[4];
            if (!decode_pixel_rgba_fast(cr, pc->px_cache, &ch[v].id, rgba)) { free(owned); return 0; }
            for (uint32_t k = 0; k < ch[v].run; k++) {
                if (pi >= expect) { free(owned); return 0; }
                memcpy(tile_tmp + pi * 4u, rgba, 4);
                pi++;
            }
        }
        free(owned);
        if (pi != expect) return 0;
    }
    for (uint32_t dy = 0; dy < ph; dy++) {
        memcpy(rgba_buf + ((size_t)(y0 + dy) * (size_t)w + (size_t)x0) * 4u,
               tile_tmp + (size_t)dy * (size_t)pw * 4u, (size_t)pw * 4u);
    }
    if (is_full && pc->patch_map && pc->full_patch_bytes <= sizeof tile_tmp) {
        if (pc->patch_used + pc->full_patch_bytes > pc->patch_cap) {
            size_t ncap = pc->patch_cap ? pc->patch_cap * 2u : 262144u;
            while (ncap < pc->patch_used + pc->full_patch_bytes) ncap *= 2u;
            uint8_t *nb = realloc(pc->patch_arena, ncap);
            if (nb) { pc->patch_arena = nb; pc->patch_cap = ncap; }
        }
        if (pc->patch_arena && pc->patch_used + pc->full_patch_bytes <= pc->patch_cap) {
            size_t off = pc->patch_used;
            memcpy(pc->patch_arena + off, tile_tmp, pc->full_patch_bytes);
            pc->patch_used += pc->full_patch_bytes;
            bool fresh = false;
            size_t idx = lp_idmap_put(pc->patch_map, patch_id, &fresh);
            *lp_idmap_value(pc->patch_map, idx) = (uint64_t)off;
        }
    }
    return 1;
}

static int emit_v2_region(LpCodecReader *cr, PatchDecodeCache *pc, const lp_id *region_id,
                          uint32_t rx, uint32_t ry, uint32_t px_cols, uint32_t py_rows,
                          uint32_t w, uint32_t h, uint32_t pdim, uint32_t rpatches, uint8_t *rgba_buf){
    uint32_t px0 = rx * rpatches;
    uint32_t py0 = ry * rpatches;
    uint32_t rpw = px_cols - px0 < rpatches ? px_cols - px0 : rpatches;
    uint32_t rph = py_rows - py0 < rpatches ? py_rows - py0 : rpatches;
    size_t expect = (size_t)rpw * (size_t)rph;
    if (expect == 1u) {
        uint32_t x0 = px0 * pdim, y0 = py0 * pdim;
        uint32_t pw = w - x0 < pdim ? w - x0 : pdim;
        uint32_t ph = h - y0 < pdim ? h - y0 : pdim;
        return emit_v2_patch(cr, pc, region_id, x0, y0, pw, ph, w, pdim, rgba_buf);
    }
    const lp_realize_child *cached = NULL;
    size_t nch = 0;
    lp_realize_child *owned = NULL;
    const lp_realize_child *ch = NULL;
    if (!NODE && cr->rd && reader_cached_children(cr->rd, region_id, &cached, &nch) && cached && nch > 0) {
        ch = cached;
    } else {
        if (!lp_codec_node_runs(cr, region_id, &owned, &nch)) return 0;
        ch = owned;
    }
    size_t ri = 0;
    for (size_t v = 0; v < nch; v++) {
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (ri >= expect) { free(owned); return 0; }
            uint32_t dpy = (uint32_t)(ri / rpw);
            uint32_t dpx = (uint32_t)(ri % rpw);
            uint32_t x0 = (px0 + dpx) * pdim;
            uint32_t y0 = (py0 + dpy) * pdim;
            uint32_t pw = w - x0 < pdim ? w - x0 : pdim;
            uint32_t ph = h - y0 < pdim ? h - y0 : pdim;
            if (!emit_v2_patch(cr, pc, &ch[v].id, x0, y0, pw, ph, w, pdim, rgba_buf)) {
                free(owned);
                return 0;
            }
            ri++;
        }
    }
    free(owned);
    return ri == expect;
}

static int collect_block_leaves(LpCodecReader *cr, const lp_id *node_id, int depth, Ids *out){
    if (depth == 0) { lp_push(out, *node_id); return 1; }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, node_id, &ch, &nch)) return 0;
    for (size_t v = 0; v < nch; v++) {
        for (uint32_t k = 0; k < ch[v].run; k++) {
            if (!collect_block_leaves(cr, &ch[v].id, depth - 1, out)) { free(ch); return 0; }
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

    ImageSpec spec = { 0 };
    if (!find_image_content(&cr, root, 0, &spec)
        || spec.w > 65535u || spec.h > 65535u || (spec.h && spec.w > (SIZE_MAX / 4u - 1u) / spec.h)) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    uint8_t *rgba = malloc((size_t)spec.w * (size_t)spec.h * 4u);
    if (!rgba) {
        lp_codec_reader_close(&cr);
        return 0;
    }

    int ok = 0;
    if (spec.version == 1) {
        uint64_t nr = spec.h; int row_depth = 0;
        while (nr > 1u) { row_depth++; nr = (nr + 4095u) / 4096u; }
        lp_codec_reader_prefetch_dag(&cr, &spec.payload_root, row_depth + 2);
        lp_idmap *px_cache = lp_idmap_new();
        uint64_t cur_y = 0;
        ok = emit_rows_tree(&cr, px_cache, &spec.payload_root, row_depth, spec.w, spec.h, &cur_y, rgba) && cur_y == spec.h;
        lp_idmap_free(px_cache);
    } else {
        uint32_t w = (uint32_t)spec.w, h = (uint32_t)spec.h;
        uint32_t pdim = (uint32_t)spec.patch_dim;
        uint32_t rpatches = (uint32_t)(spec.region_dim / spec.patch_dim);
        uint32_t px_cols = (w + pdim - 1u) / pdim;
        uint32_t py_rows = (h + pdim - 1u) / pdim;
        uint32_t rx_cols = (px_cols + rpatches - 1u) / rpatches;
        uint32_t ry_rows = (py_rows + rpatches - 1u) / rpatches;
        uint64_t nreg = (uint64_t)rx_cols * (uint64_t)ry_rows;
        uint64_t nr = nreg; int reg_depth = 0;
        while (nr > 1u) { reg_depth++; nr = (nr + 4095u) / 4096u; }
        /* Exact-depth prefetch: regions_root -> regions -> patches -> unique pixels (skips u8 scalars). */
        lp_codec_reader_prefetch_dag(&cr, &spec.payload_root, reg_depth + 3);
        Ids reg_ids = { 0 };
        PatchDecodeCache pc = {
            .px_cache = lp_idmap_new(),
            .patch_map = lp_idmap_new(),
            .full_patch_bytes = (size_t)pdim * (size_t)pdim * 4u
        };
        if (collect_block_leaves(&cr, &spec.payload_root, reg_depth, &reg_ids) && reg_ids.n == (size_t)nreg) {
            ok = 1;
            for (uint32_t ry = 0; ry < ry_rows && ok; ry++) {
                for (uint32_t rx = 0; rx < rx_cols && ok; rx++) {
                    ok = emit_v2_region(&cr, &pc, &reg_ids.v[(size_t)ry * (size_t)rx_cols + (size_t)rx],
                                        rx, ry, px_cols, py_rows, w, h, pdim, rpatches, rgba);
                }
            }
        }
        lp_vec_free(&reg_ids);
        lp_idmap_free(pc.px_cache);
        lp_idmap_free(pc.patch_map);
        free(pc.patch_arena);
    }
    lp_codec_reader_close(&cr);

    if (!ok) {
        free(rgba);
        return 0;
    }
    int encoded = lp_rgba_encode_png(rgba, (uint32_t)spec.w, (uint32_t)spec.h, png_out, png_len);
    free(rgba);
    return encoded;
}

/* True O(patch) thumbnail realizer for lp-image-v2: samples 1 representative pixel per 8x8 patch
 * without fetching the other 63 pixels of each patch, delivering 1/8-scale PNG previews in milliseconds. */
int lp_image_realize_thumb_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                      uint8_t **png_out, size_t *png_len){
    *png_out = NULL;
    *png_len = 0;
    if (!root) return 0;

    LpCodecReader cr;
    lp_codec_reader_init(&cr, t0, rd);
    ImageSpec spec = { 0 };
    if (!find_image_content(&cr, root, 0, &spec) || spec.w > 65535u || spec.h > 65535u) {
        lp_codec_reader_close(&cr);
        return 0;
    }
    if (spec.w < 128u || spec.h < 128u) {
        lp_codec_reader_close(&cr);
        return lp_image_realize_png_reader(root, t0, rd, png_out, png_len);
    }

    if (spec.version == 1) {
        /* True O(h/8) row-strided thumbnail realizer for lp-image-v1: fetches only 1/8 of rows
         * and 1/8 of columns per sampled row instead of realizing all scanlines at full resolution. */
        uint32_t w = (uint32_t)spec.w, h = (uint32_t)spec.h;
        uint32_t stride = IMAGE_PATCH_DIM;
        uint32_t tw = (w + stride - 1u) / stride;
        uint32_t th = (h + stride - 1u) / stride;
        uint64_t nh = spec.h; int rows_depth = 0;
        while (nh > 1u) { rows_depth++; nh = (nh + 4095u) / 4096u; }

        lp_codec_reader_prefetch_dag(&cr, &spec.payload_root, rows_depth);
        Ids row_ids = { 0 };
        if (!collect_block_leaves(&cr, &spec.payload_root, rows_depth, &row_ids) || row_ids.n != (size_t)h) {
            lp_vec_free(&row_ids);
            lp_codec_reader_close(&cr);
            return 0;
        }

        lp_id *sampled_rows = malloc((size_t)th * sizeof *sampled_rows);
        if (!sampled_rows) {
            lp_vec_free(&row_ids);
            lp_codec_reader_close(&cr);
            return 0;
        }
        for (uint32_t ty = 0; ty < th; ty++) sampled_rows[ty] = row_ids.v[(size_t)ty * stride];
        lp_vec_free(&row_ids);

        if (!NODE && cr.rd && th > 0) {
            reader_prefetch_direct(cr.rd, sampled_rows, (size_t)th);
        }

        lp_id *px_grid = calloc((size_t)tw * (size_t)th, sizeof *px_grid);
        lp_idmap *uniq_px = lp_idmap_new();
        int ok = (px_grid != NULL);
        for (uint32_t ty = 0; ty < th && ok; ty++) {
            const lp_id *rid = &sampled_rows[ty];
            if (w == 1u) {
                px_grid[(size_t)ty * tw] = *rid;
                lp_idmap_put(uniq_px, rid, NULL);
                continue;
            }
            const lp_realize_child *cached = NULL;
            size_t nch = 0;
            lp_realize_child *owned = NULL;
            const lp_realize_child *ch = NULL;
            if (!NODE && cr.rd && reader_cached_children(cr.rd, rid, &cached, &nch) && cached && nch > 0) {
                ch = cached;
            } else {
                if (!lp_codec_node_runs(&cr, rid, &owned, &nch)) { ok = 0; break; }
                ch = owned;
            }
            uint64_t col = 0;
            uint32_t tx = 0;
            for (size_t v = 0; v < nch && ok; v++) {
                uint64_t run_end = col + (uint64_t)ch[v].run;
                if (run_end > w) { ok = 0; break; }
                while (tx < tw && (uint64_t)tx * stride < run_end) {
                    px_grid[(size_t)ty * tw + tx] = ch[v].id;
                    lp_idmap_put(uniq_px, &ch[v].id, NULL);
                    tx++;
                }
                col = run_end;
            }
            free(owned);
            if (col != w || tx != tw) ok = 0;
        }
        free(sampled_rows);

        if (ok && !NODE && cr.rd && lp_idmap_count(uniq_px) > 0) {
            reader_prefetch_direct(cr.rd, lp_idmap_keys(uniq_px), lp_idmap_count(uniq_px));
        }

        uint8_t *rgba = ok ? malloc((size_t)tw * (size_t)th * 4u) : NULL;
        if (!rgba) ok = 0;
        lp_idmap *px_cache = lp_idmap_new();
        for (size_t i = 0; i < (size_t)tw * (size_t)th && ok; i++) {
            if (!decode_pixel_rgba_fast(&cr, px_cache, &px_grid[i], rgba + i * 4u)) ok = 0;
        }
        lp_idmap_free(px_cache);
        lp_idmap_free(uniq_px);
        free(px_grid);
        lp_codec_reader_close(&cr);
        if (!ok) { free(rgba); return 0; }
        int encoded = lp_rgba_encode_png(rgba, tw, th, png_out, png_len);
        free(rgba);
        return encoded;
    }

    if (spec.version != 2) {
        lp_codec_reader_close(&cr);
        return lp_image_realize_png_reader(root, t0, rd, png_out, png_len);
    }

    uint32_t w = (uint32_t)spec.w, h = (uint32_t)spec.h;
    uint32_t pdim = (uint32_t)spec.patch_dim;
    uint32_t rpatches = (uint32_t)(spec.region_dim / spec.patch_dim);
    uint32_t tw = (w + pdim - 1u) / pdim;
    uint32_t th = (h + pdim - 1u) / pdim;
    uint32_t rx_cols = (tw + rpatches - 1u) / rpatches;
    uint32_t ry_rows = (th + rpatches - 1u) / rpatches;
    uint64_t nreg = (uint64_t)rx_cols * (uint64_t)ry_rows;
    uint64_t nr = nreg; int reg_depth = 0;
    while (nr > 1u) { reg_depth++; nr = (nr + 4095u) / 4096u; }

    /* Prefetch only down to patch nodes (NOT all 64 pixels per patch!). */
    lp_codec_reader_prefetch_dag(&cr, &spec.payload_root, reg_depth + 2);
    Ids reg_ids = { 0 };
    if (!collect_block_leaves(&cr, &spec.payload_root, reg_depth, &reg_ids) || reg_ids.n != (size_t)nreg) {
        lp_vec_free(&reg_ids);
        lp_codec_reader_close(&cr);
        return 0;
    }

    /* Pass 1: collect the single representative (leading) pixel ID of every unique patch. */
    lp_id *patch_grid = calloc((size_t)tw * (size_t)th, sizeof *patch_grid);
    lp_idmap *rep_px_ids = lp_idmap_new();
    int ok = (patch_grid != NULL);
    for (uint32_t ry = 0; ry < ry_rows && ok; ry++) {
        uint32_t py0 = ry * rpatches;
        uint32_t rph = th - py0 < rpatches ? th - py0 : rpatches;
        for (uint32_t rx = 0; rx < rx_cols && ok; rx++) {
            uint32_t px0 = rx * rpatches;
            uint32_t rpw = tw - px0 < rpatches ? tw - px0 : rpatches;
            const lp_id *rid = &reg_ids.v[(size_t)ry * (size_t)rx_cols + (size_t)rx];
            size_t expect = (size_t)rpw * (size_t)rph;
            if (expect == 1u) {
                patch_grid[(size_t)py0 * (size_t)tw + (size_t)px0] = *rid;
            } else {
                lp_realize_child *ch = NULL; size_t nch = 0;
                if (!lp_codec_node_runs(&cr, rid, &ch, &nch)) { ok = 0; break; }
                size_t ri = 0;
                for (size_t v = 0; v < nch && ok; v++) {
                    for (uint32_t k = 0; k < ch[v].run; k++) {
                        if (ri >= expect) { ok = 0; break; }
                        uint32_t dpy = (uint32_t)(ri / rpw), dpx = (uint32_t)(ri % rpw);
                        patch_grid[(size_t)(py0 + dpy) * (size_t)tw + (size_t)(px0 + dpx)] = ch[v].id;
                        ri++;
                    }
                }
                free(ch);
                if (ri != expect) ok = 0;
            }
        }
    }
    lp_vec_free(&reg_ids);

    lp_idmap *patch_to_px = lp_idmap_sized(sizeof(lp_id));
    for (size_t i = 0; i < (size_t)tw * (size_t)th && ok; i++) {
        const lp_id *pid = &patch_grid[i];
        if (lp_idmap_find(patch_to_px, pid) >= 0) continue;
        lp_id px_id = *pid;
        const lp_realize_child *cached = NULL;
        size_t nch = 0;
        lp_realize_child *owned = NULL;
        if (!NODE && cr.rd && reader_cached_children(cr.rd, pid, &cached, &nch) && cached && nch > 0) {
            /* If patch collapsed to a single pixel (1x1 edge), ch[0] is a u8 scalar in u8_map; else ch[0] is a pixel. */
            if (!cr.u8_map || lp_idmap_find(cr.u8_map, &cached[0].id) < 0) px_id = cached[0].id;
        } else if (lp_codec_node_runs(&cr, pid, &owned, &nch) && nch > 0) {
            if (!cr.u8_map || lp_idmap_find(cr.u8_map, &owned[0].id) < 0) px_id = owned[0].id;
            free(owned);
        } else {
            free(owned);
        }
        *(lp_id *)lp_idmap_get(patch_to_px, pid, NULL) = px_id;
        lp_idmap_put(rep_px_ids, &px_id, NULL);
    }

    if (ok && !NODE && cr.rd && lp_idmap_count(rep_px_ids) > 0) {
        reader_prefetch_direct(cr.rd, lp_idmap_keys(rep_px_ids), lp_idmap_count(rep_px_ids));
    }

    uint8_t *rgba = ok ? malloc((size_t)tw * (size_t)th * 4u) : NULL;
    if (!rgba) ok = 0;
    lp_idmap *px_cache = lp_idmap_new();
    for (size_t i = 0; i < (size_t)tw * (size_t)th && ok; i++) {
        const lp_id *px_id = (const lp_id *)lp_idmap_lookup(patch_to_px, &patch_grid[i]);
        if (!px_id || !decode_pixel_rgba_fast(&cr, px_cache, px_id, rgba + i * 4u)) ok = 0;
    }

    lp_idmap_free(px_cache);
    lp_idmap_free(patch_to_px);
    lp_idmap_free(rep_px_ids);
    free(patch_grid);
    lp_codec_reader_close(&cr);

    if (!ok) {
        free(rgba);
        return 0;
    }
    int encoded = lp_rgba_encode_png(rgba, tw, th, png_out, png_len);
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
