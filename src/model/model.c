/* laplace model: assimilate a transformer checkpoint (Safetensors single/sharded OR GGUF quantized/float)
 * into empirically calibrated two-sided entity-pair circuits + orthonormalized factor bases (lp_gram_schmidt)
 * with structured per-layer/per-head provenance and zero raw weight bytes retained, export via Mold-a-Model,
 * or compare two checkpoints / substrate states via Procrustes alignment (`laplace model diff`, lp_procrustes). */

#include "engine.h"
#include "codecs.h"
#include "model.h"
#include "laplace/json.h"
#include "laplace/linalg.h"
#include "laplace/os.h"
#include "laplace/tensor.h"
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

static char *slurp(const char *path, size_t *len){
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    int64_t sz = os_fsize(f);
    if (sz < 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)sz + 1u);
    if (!b || (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz)) { fclose(f); free(b); return NULL; }
    fclose(f);
    b[sz] = 0;
    *len = (size_t)sz;
    return b;
}

typedef struct {
    char            path[4096];
    const uint8_t  *base;
    size_t          size;
    lp_safetensors *st;
} STShard;

typedef struct {
    char           dir[4096];
    int            is_gguf;
    lp_gguf       *gguf;
    const uint8_t *gguf_base;
    size_t         gguf_size;
    STShard        shard[64];
    int            nshard;
    char          *idx_buf;
    lp_json       *idx;
    uint32_t       wmap;
} Ckpt;

typedef struct {
    lp_dtype       dtype;
    size_t         shape[LP_TENSOR_MAX_DIMS];
    uint32_t       nd;
    const uint8_t *data;
    size_t         n_elements;
} Tensor;

static double jnum(const lp_json *j, uint32_t node, const char *key, double dflt){
    double v; return lp_json_number(j, lp_json_get(j, node, key), &v) ? v : dflt;
}
static double jat(const lp_json *j, uint32_t array, uint32_t i){
    double v = 0; lp_json_number(j, lp_json_item(j, array, i), &v); return v;
}

static int find_gguf_in_dir(const char *dir, char *out, size_t cap){
    size_t dl = strlen(dir);
    if (dl > 5 && !strcasecmp(dir + dl - 5, ".gguf") && os_exists(dir)) {
        snprintf(out, cap, "%s", dir);
        return 1;
    }
    os_list ls = { 0 };
    if (os_list_dir(dir, &ls) != 0) return 0;
    int found = 0;
    for (size_t i = 0; i < ls.n; i++) {
        size_t l = strlen(ls.item[i]);
        if (l > 5 && !strcasecmp(ls.item[i] + l - 5, ".gguf")) {
            snprintf(out, cap, "%s/%s", dir, ls.item[i]);
            found = 1;
            break;
        }
    }
    os_list_free(&ls);
    return found;
}

static STShard *st_open_shard(Ckpt *c, const char *rel, int fatal_on_err){
    char full[4352];
    if (rel[0] == '/' || (rel[0] && rel[1] == ':')) snprintf(full, sizeof full, "%s", rel);
    else snprintf(full, sizeof full, "%s/%s", c->dir, rel);
    for (int i = 0; i < c->nshard; i++) if (!strcmp(c->shard[i].path, full)) return &c->shard[i];
    if (c->nshard >= 64) {
        fprintf(stderr, "too many safetensors shards\n");
        if (fatal_on_err) exit(1);
        return NULL;
    }
    STShard *sh = &c->shard[c->nshard];
    snprintf(sh->path, sizeof sh->path, "%s", full);
    sh->base = lp_map_file(full, 0, &sh->size);
    sh->st = sh->base ? lp_safetensors_open(sh->base, sh->size) : NULL;
    if (!sh->st) {
        if (sh->base) lp_unmap_file(sh->base, sh->size);
        memset(sh, 0, sizeof *sh);
        if (fatal_on_err) { fprintf(stderr, "%s: failed to open safetensors\n", full); exit(1); }
        return NULL;
    }
    c->nshard++;
    return sh;
}

static int ckpt_open_checked(const char *path, Ckpt *out){
    memset(out, 0, sizeof *out);
    snprintf(out->dir, sizeof out->dir, "%s", path);
    out->wmap = LP_JSON_NONE;
    char gpath[4352];
    if (find_gguf_in_dir(path, gpath, sizeof gpath)) {
        out->is_gguf = 1;
        out->gguf_base = lp_map_file(gpath, 0, &out->gguf_size);
        out->gguf = out->gguf_base ? lp_gguf_open(out->gguf_base, out->gguf_size) : NULL;
        if (!out->gguf) {
            if (out->gguf_base) lp_unmap_file(out->gguf_base, out->gguf_size);
            memset(out, 0, sizeof *out);
            fprintf(stderr, "%s: failed to open GGUF checkpoint\n", gpath);
            return -1;
        }
        return 0;
    }
    size_t pl = strlen(path);
    if (pl > 12 && !strcasecmp(path + pl - 12, ".safetensors") && os_exists(path)) {
        const char *sl = strrchr(path, '/'), *bs = strrchr(path, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
        if (sl) snprintf(out->dir, sizeof out->dir, "%.*s", (int)(sl - path), path);
        else snprintf(out->dir, sizeof out->dir, ".");
        if (!st_open_shard(out, path, 0)) {
            fprintf(stderr, "%s: failed to open safetensors file\n", path);
            return -1;
        }
        return 0;
    }
    char idxp[4352]; snprintf(idxp, sizeof idxp, "%s/model.safetensors.index.json", path);
    size_t len = 0; out->idx_buf = slurp(idxp, &len);
    if (out->idx_buf) {
        if (!(out->idx = lp_json_parse(out->idx_buf, len))) {
            fprintf(stderr, "%s: malformed\n", idxp);
            free(out->idx_buf); out->idx_buf = NULL;
            return -1;
        }
        out->wmap = lp_json_get(out->idx, LP_JSON_ROOT, "weight_map");
        return 0;
    }
    if (!st_open_shard(out, "model.safetensors", 0)) {
        fprintf(stderr, "%s: failed to open checkpoint\n", path);
        return -1;
    }
    return 0;
}

static Ckpt ckpt_open(const char *path){
    Ckpt c;
    if (ckpt_open_checked(path, &c) != 0) exit(1);
    return c;
}

static void ckpt_close(Ckpt *c){
    if (!c) return;
    if (c->is_gguf) {
        if (c->gguf) lp_gguf_close(c->gguf);
        if (c->gguf_base) lp_unmap_file(c->gguf_base, c->gguf_size);
        c->gguf = NULL; c->gguf_base = NULL; c->gguf_size = 0;
        return;
    }
    for (int i = 0; i < c->nshard; i++) {
        if (c->shard[i].st) lp_safetensors_close(c->shard[i].st);
        if (c->shard[i].base) lp_unmap_file(c->shard[i].base, c->shard[i].size);
    }
    if (c->idx) lp_json_free(c->idx);
    free(c->idx_buf);
    c->idx = NULL; c->idx_buf = NULL; c->nshard = 0;
}

static int ckpt_find_tensor(Ckpt *c, const char *hf_name, Tensor *out){
    if (c->is_gguf) {
        char ggml[256];
        int64_t ti = lp_gguf_find_tensor(c->gguf, hf_name);
        if (ti < 0 && lp_gguf_hf_to_ggml_name(hf_name, ggml, sizeof ggml) > 0) {
            ti = lp_gguf_find_tensor(c->gguf, ggml);
        }
        if (ti < 0) return 0;
        memset(out, 0, sizeof *out);
        out->dtype = lp_gguf_tensor_dtype(c->gguf, (size_t)ti);
        uint64_t dims[LP_TENSOR_MAX_DIMS];
        out->nd = lp_gguf_tensor_dims(c->gguf, (size_t)ti, dims, LP_TENSOR_MAX_DIMS);
        if (out->nd == 2) {
            out->shape[0] = (size_t)dims[1];
            out->shape[1] = (size_t)dims[0];
        } else {
            for (uint32_t i = 0; i < out->nd; i++) out->shape[i] = (size_t)dims[i];
        }
        size_t nel = 1u;
        for (uint32_t i = 0; i < out->nd; i++) nel *= out->shape[i];
        out->n_elements = nel;
        uint64_t off = lp_gguf_data_offset(c->gguf) + lp_gguf_tensor_offset(c->gguf, (size_t)ti);
        out->data = c->gguf_base + off;
        return 1;
    }

    STShard *sh = NULL;
    int64_t si = -1;
    if (c->wmap != LP_JSON_NONE) {
        const char *file = lp_json_string(c->idx, lp_json_get(c->idx, c->wmap, hf_name), NULL);
        if (!file) return 0;
        sh = st_open_shard(c, file, 1);
        si = sh ? lp_safetensors_find(sh->st, hf_name) : -1;
    } else if (c->nshard > 0) {
        sh = &c->shard[0];
        si = lp_safetensors_find(sh->st, hf_name);
    }
    if (!sh || si < 0) return 0;
    memset(out, 0, sizeof *out);
    out->dtype = lp_safetensors_dtype(sh->st, (size_t)si);
    uint64_t dims[LP_TENSOR_MAX_DIMS];
    out->nd = lp_safetensors_dims(sh->st, (size_t)si, dims, LP_TENSOR_MAX_DIMS);
    size_t nel = 1u;
    for (uint32_t i = 0; i < out->nd; i++) {
        out->shape[i] = (size_t)dims[i];
        nel *= out->shape[i];
    }
    out->n_elements = nel;
    uint64_t s0 = 0, s1 = 0;
    lp_safetensors_span(sh->st, (size_t)si, &s0, &s1);
    out->data = sh->base + lp_safetensors_data_offset(sh->st) + s0;
    return 1;
}

static Tensor ckpt_get(Ckpt *c, const char *hf_name){
    Tensor t;
    if (!ckpt_find_tensor(c, hf_name, &t)) {
        fprintf(stderr, "tensor %s missing\n", hf_name);
        exit(1);
    }
    return t;
}

static float *decode_f32(const Tensor *t){
    float *o = malloc(sizeof(float) * (t->n_elements ? t->n_elements : 1u));
    if (!o) { perror("malloc"); exit(1); }
    if (lp_tensor_decode_f32(t->data, t->n_elements, t->dtype, o) != 0) {
        fprintf(stderr, "tensor dtype %s decode failed\n", lp_dtype_name(t->dtype));
        exit(1);
    }
    return o;
}

/* ---- tokens: the model's vocabulary as canonical UTF-8 text entities ---- */
#define M_BLOCK 4096
static int any_rec(const Ref *r, size_t n){
    for (size_t i = 0; i < n; i++) if (r[i].said == LP_SAID_RECORD || r[i].said == LP_SAID_HOLDS) return 1;
    return 0;
}
static Ref m_block(Ref *r, size_t n){
    if (n == 1) return r[0];
    Ref x = compose(r, (uint32_t)n, ref_above(r, n));
    x.said = any_rec(r, n) ? LP_SAID_HOLDS : 0;
    return x;
}
static Ref blocks_of(Ref *r, size_t n){
    if (n == 1) return r[0];
    if (n <= M_BLOCK) return m_block(r, n);
    Ref *up = malloc(sizeof(Ref) * n);
    size_t m = 0, from = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t b; memcpy(&b, r[i].id.b + 8, 8);
        if ((b & (M_BLOCK - 1)) == 0 || i == n - 1) { up[m++] = m_block(r + from, i - from + 1); from = i + 1; }
    }
    Ref out = m == n ? m_block(r, n) : blocks_of(up, m);
    free(up);
    return out;
}

typedef struct { char *text; int kind; lp_id id; Ref ref; } Tok; /* kind: 0 text, 1 byte, 2 special */

/* Inverse of OpenAI/HuggingFace GPT-2 bytes_to_unicode() bijection for byte-level BPE (Llama-3/Qwen/DeepSeek/GPT-2). */
static int gpt2_bpe_unicode_to_byte(uint32_t cp){
    if ((cp >= 0x21u && cp <= 0x7Eu) || (cp >= 0xA1u && cp <= 0xACu) || (cp >= 0xAEu && cp <= 0xFFu)) return (int)cp;
    if (cp < 0x100u || cp > 0x143u) return -1;
    uint32_t idx = cp - 0x100u;
    if (idx <= 0x20u) return (int)idx;                   /* 0x00..0x20 (' ' = U+0120 'Ġ', '\n' = U+010A 'Ċ') */
    if (idx <= 0x42u) return (int)(0x7Fu + (idx - 0x21u));/* 0x7F..0xA0 */
    return 0xAD;                                         /* U+0143 -> 0xAD */
}

static int is_valid_utf8_scalar(const uint8_t *b, size_t n){
    if (!n) return 0;
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        if (!lp_utf8_next(b, n, &i, &cp)) return 0;
        if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;
    }
    return i == n;
}

static int has_gpt2_shifted_marker(const char *s, size_t L){
    size_t i = 0;
    while (i < L) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)s, L, &i, &cp)) return 0;
        if (cp == 0x0120u || cp == 0x010Au) return 1;
    }
    return 0;
}

char *lp_model_decode_vocab_piece(const char *s, size_t L, int force_gpt2, int *is_raw_byte_out){
    if (is_raw_byte_out) *is_raw_byte_out = 0;
    if (!s) return NULL;

    /* Detect GPT-2 byte-level BPE pieces: every codepoint lies in the 256-entry GPT-2 bijection AND
     * either force_gpt2 is active, a shifted U+0100..U+0143 codepoint is present, or UTF-8 multi-byte
     * lead bytes in Latin-1 U+00C2..U+00F4 (e.g. 'é' = "Ã©" = U+00C3 U+00A9, '漢' = "æ¼¢" = U+00E6 U+00BC U+00A2)
     * decode to valid canonical UTF-8 without requiring any >= U+0100 codepoint. */
    int all_gpt2 = (L > 0), has_shifted = 0, has_utf8_lead = 0;
    size_t p = 0;
    while (p < L) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)s, L, &p, &cp)) { all_gpt2 = 0; break; }
        if (gpt2_bpe_unicode_to_byte(cp) < 0) { all_gpt2 = 0; break; }
        if (cp >= 0x100u && cp <= 0x143u) has_shifted = 1;
        if (cp >= 0xC2u && cp <= 0xF4u) has_utf8_lead = 1;
    }
    if (all_gpt2 && (force_gpt2 || has_shifted || has_utf8_lead)) {
        char *raw = malloc(L + 1u);
        size_t w = 0, i = 0;
        while (i < L) {
            uint32_t cp = 0;
            if (!lp_utf8_next((const uint8_t *)s, L, &i, &cp)) break;
            raw[w++] = (char)(unsigned char)gpt2_bpe_unicode_to_byte(cp);
        }
        raw[w] = 0;
        if (is_valid_utf8_scalar((const uint8_t *)raw, w)) {
            if (w > 1u && raw[0] == ' ') {
                memmove(raw, raw + 1u, w);
            }
            return raw;
        }
        if (force_gpt2 || has_shifted) {
            if (is_raw_byte_out) *is_raw_byte_out = 1;
            return raw;
        }
        free(raw);
    }

    char *o = malloc(L + 1u), *q = o;
    size_t k = 0;
    /* Strip leading SentencePiece ▁ (U+2581) word-boundary marker when followed by content. */
    if (L > 3u && (unsigned char)s[0] == 0xE2u && (unsigned char)s[1] == 0x96u && (unsigned char)s[2] == 0x81u) k = 3u;
    for (; k < L; ) {
        if (k + 2u < L && (unsigned char)s[k] == 0xE2u && (unsigned char)s[k + 1u] == 0x96u && (unsigned char)s[k + 2u] == 0x81u) {
            *q++ = ' ';
            k += 3u;
        } else {
            *q++ = s[k++];
        }
    }
    *q = 0;
    if (L > 0 && !is_valid_utf8_scalar((const uint8_t *)o, (size_t)(q - o))) {
        if (is_raw_byte_out) *is_raw_byte_out = 1;
    }
    return o;
}

static void token_id(lp_text *tx, const char *s, size_t sl, int do_ingest, lp_id *out, Ref *rout){
    if (do_ingest && sl > 0) { *rout = text_ref(CTX[0], (const uint8_t *)s, sl); *out = rout->id; }
    else { *rout = lp_text_decompose(tx, (const uint8_t *)s, sl, NULL, NULL); *out = rout->id; }
}

static int is_hex_byte_tok(const char *s, size_t L){
    if (L != 6u || s[0] != '<' || s[1] != '0' || (s[2] != 'x' && s[2] != 'X') || s[5] != '>') return 0;
    for (int i = 3; i <= 4; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static int is_special_bracket_tok(const char *s, size_t L){
    return L > 2u && ((s[0] == '<' && s[L - 1u] == '>') || (s[0] == '[' && s[L - 1u] == ']'));
}

static Tok *load_vocab(const Ckpt *c, const char *dir, lp_text *tx, int do_ingest, size_t *nv, Ref *vocab_trunk){
    Tok *t = NULL;
    if (c->is_gguf) {
        int64_t ti = lp_gguf_find_kv(c->gguf, "tokenizer.ggml.tokens");
        if (ti < 0) { fprintf(stderr, "GGUF missing tokenizer.ggml.tokens\n"); exit(1); }
        size_t nvocab = lp_gguf_kv_array_len(c->gguf, (size_t)ti);
        *nv = nvocab;
        int is_gpt2 = 0;
        int64_t tmi = lp_gguf_find_kv(c->gguf, "tokenizer.ggml.model");
        if (tmi >= 0) {
            size_t tml = 0;
            const char *tms = lp_gguf_kv_str(c->gguf, (size_t)tmi, &tml);
            if (tms && tml == 4u && !memcmp(tms, "gpt2", 4u)) is_gpt2 = 1;
        }
        if (!is_gpt2) {
            for (size_t i = 0; i < nvocab && !is_gpt2; i++) {
                size_t L = 0;
                const char *s = lp_gguf_kv_array_str(c->gguf, (size_t)ti, i, &L);
                if (s && has_gpt2_shifted_marker(s, L)) is_gpt2 = 1;
            }
        }
        t = calloc(nvocab ? nvocab : 1u, sizeof(Tok));
        for (size_t i = 0; i < nvocab; i++) {
            size_t L = 0;
            const char *s = lp_gguf_kv_array_str(c->gguf, (size_t)ti, i, &L);
            if (!s) { t[i].kind = 2; continue; }
            if (is_hex_byte_tok(s, L)) {
                t[i].text = strndup(s, L);
                t[i].kind = 1;
                continue;
            }
            if (is_special_bracket_tok(s, L)) {
                t[i].text = strndup(s, L);
                t[i].kind = 2;
                continue;
            }
            int raw_byte = 0;
            t[i].text = lp_model_decode_vocab_piece(s, L, is_gpt2, &raw_byte);
            if (raw_byte) t[i].kind = 1;
            else if (!t[i].text || !t[i].text[0]) t[i].kind = 2;
            else token_id(tx, t[i].text, strlen(t[i].text), do_ingest, &t[i].id, &t[i].ref);
        }
    } else {
        char p[4096]; snprintf(p, sizeof p, "%s/tokenizer.json", dir); size_t len = 0; char *b = slurp(p, &len);
        if (!b) { perror(p); exit(1); }
        lp_json *d = lp_json_parse(b, len);
        if (!d) { fprintf(stderr, "%s: malformed\n", p); exit(1); }
        int is_gpt2 = (strstr(b, "\"ByteLevel\"") != NULL);
        uint32_t vocab = lp_json_get(d, lp_json_get(d, LP_JSON_ROOT, "model"), "vocab"), nvocab = lp_json_count(d, vocab);
        size_t maxid = 0;
        for (uint32_t i = 0; i < nvocab; i++) {
            const char *s = lp_json_key(d, vocab, i);
            if (!is_gpt2 && s && has_gpt2_shifted_marker(s, strlen(s))) is_gpt2 = 1;
            size_t id = (size_t)jat(d, vocab, i);
            if (id > maxid) maxid = id;
        }
        t = calloc(maxid + 1u, sizeof(Tok)); *nv = maxid + 1u;
        for (uint32_t i = 0; i < nvocab; i++) {
            const char *s = lp_json_key(d, vocab, i); size_t id = (size_t)jat(d, vocab, i);
            size_t L = strlen(s);
            if (is_hex_byte_tok(s, L)) {
                t[id].text = strndup(s, L);
                t[id].kind = 1;
                continue;
            }
            if (is_special_bracket_tok(s, L)) {
                t[id].text = strndup(s, L);
                t[id].kind = 2;
                continue;
            }
            int raw_byte = 0;
            t[id].text = lp_model_decode_vocab_piece(s, L, is_gpt2, &raw_byte);
            if (raw_byte) t[id].kind = 1;
            else if (!t[id].text || !t[id].text[0]) t[id].kind = 2;
            else token_id(tx, t[id].text, strlen(t[id].text), do_ingest, &t[id].id, &t[id].ref);
        }
        lp_json_free(d); free(b);
    }

    if (do_ingest && vocab_trunk) {
        Ref *vr = malloc(sizeof(Ref) * (*nv ? *nv : 1u)); size_t nvr = 0;
        for (size_t i = 0; i < *nv; i++) if (t[i].text && t[i].kind == 0) { vr[nvr] = t[i].ref; vr[nvr++].said = 0; }
        *vocab_trunk = nvr ? blocks_of(vr, nvr) : (Ref){ 0 };
        free(vr);
    }
    return t;
}

/* ---- linear algebra & orthonormal factor basis helpers ---- */
static void rmsnorm_rows(const float *x, float *y, size_t m, size_t d, const float *g, double eps){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) {
        const float *r = x + i * d; float *o = y + i * d; double s = 0;
        for (size_t k = 0; k < d; k++) s += (double)r[k] * r[k];
        float inv = (float)(1.0 / sqrt(s / (double)d + eps));
        for (size_t k = 0; k < d; k++) o[k] = r[k] * inv * (g ? g[k] : 1.0f);
    }
}
static void unit_rows(float *x, size_t m, size_t d){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) {
        double s = 0;
        for (size_t k = 0; k < d; k++) s += (double)x[i * d + k] * x[i * d + k];
        float inv = s > 0 ? (float)(1.0 / sqrt(s)) : 0.0f;
        for (size_t k = 0; k < d; k++) x[i * d + k] *= inv;
    }
}
static void mm_abt(const float *A, const float *B, float *C, size_t m, size_t n, size_t k){
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)m, (MKL_INT)n, (MKL_INT)k,
                1.0f, A, (MKL_INT)k, B, (MKL_INT)k, 0.0f, C, (MKL_INT)n);
}
static void cols(const float *src, size_t m, size_t ld, size_t c0, size_t w, float *dst){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) memcpy(dst + i * w, src + i * ld + c0, w * sizeof(float));
}

/* Orthonormalize up to m factor vectors in R^d via Native's locked-128-bit lp_gram_schmidt (Householder QR).
 * If V is rank-deficient (-4), compacts linearly independent rows first so lp_gram_schmidt succeeds cleanly. */
static size_t orthonormalize_factor_basis(double *V, size_t m, size_t d){
    if (!V || !m || !d) return 0;
    size_t want = m <= d ? m : d;
    if (lp_gram_schmidt(V, want, d) == 0) return want;

    double *work = malloc(sizeof(double) * want * d);
    double *keep_raw = malloc(sizeof(double) * want * d);
    size_t kept = 0;
    double max_norm = 0.0;
    for (size_t i = 0; i < m; i++) {
        double ss = 0.0;
        for (size_t j = 0; j < d; j++) ss += V[i * d + j] * V[i * d + j];
        double nm = sqrt(ss);
        if (nm > max_norm) max_norm = nm;
    }
    double tol = (double)(m > d ? m : d) * max_norm * 1e-12;
    for (size_t i = 0; i < m && kept < want; i++) {
        double *cand = work + kept * d;
        memcpy(cand, V + i * d, sizeof(double) * d);
        for (int pass = 0; pass < 2; pass++) {
            for (size_t prev = 0; prev < kept; prev++) {
                const double *q = work + prev * d;
                double dot = 0.0;
                for (size_t j = 0; j < d; j++) dot += cand[j] * q[j];
                for (size_t j = 0; j < d; j++) cand[j] -= dot * q[j];
            }
        }
        double ss = 0.0;
        for (size_t j = 0; j < d; j++) ss += cand[j] * cand[j];
        double nm = sqrt(ss);
        if (nm > tol && nm > 0.0) {
            double inv = 1.0 / nm;
            for (size_t j = 0; j < d; j++) cand[j] *= inv;
            memcpy(keep_raw + kept * d, V + i * d, sizeof(double) * d);
            kept++;
        }
    }
    if (kept > 0) {
        memcpy(V, keep_raw, sizeof(double) * kept * d);
        if (lp_gram_schmidt(V, kept, d) != 0) {
            memcpy(V, work, sizeof(double) * kept * d);
        }
    }
    free(work);
    free(keep_raw);
    return kept;
}

/* ---- Empirical two-sided significance calibration (Sequence 24.7) ---- */
typedef struct {
    float  z_pos;
    float  z_neg;
    double excess_pos;
    double excess_neg;
    double r_eff;
} TwoSidedCal;

static int cmp_f64_asc(const void *a, const void *b){
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Exact quantile Phi^-1(3/4) from CORE-MATH erf via bisection (zero magic constants). */
static double half_normal_median_unit(void){
    static double cached = 0.0;
    if (cached > 0.0) return cached;
    double lo = 0.0, hi = 2.0, inv_s2 = 1.0 / sqrt(2.0);
    for (int it = 0; it < 60; it++) {
        double mid = 0.5 * (lo + hi);
        if (erf(mid * inv_s2) < 0.5) lo = mid;
        else hi = mid;
    }
    cached = 0.5 * (lo + hi);
    return cached;
}

static TwoSidedCal calibrate_two_sided(const float *A, size_t m, const float *B, size_t n, size_t r,
                                       float scale, float user_zmin){
    TwoSidedCal cal = { .z_pos = user_zmin, .z_neg = user_zmin, .excess_pos = 1.0, .excess_neg = 1.0, .r_eff = 1.0 };
    if (!m || !n || !r) return cal;

    size_t nsamp = m < 64u ? m : (m / 64u > 64u ? (m / 64u < 256u ? m / 64u : 256u) : 64u);
    if (nsamp > m) nsamp = m;

    float *As = malloc(sizeof(float) * nsamp * r);
    for (size_t s = 0; s < nsamp; s++) {
        size_t ri = (s * m) / nsamp;
        memcpy(As + s * r, A + ri * r, sizeof(float) * r);
    }

    /* Effective spectral rank r_eff = exp(H(sigma^2)) of the operator's r x r Gram matrix. */
    if (r <= 512u) {
        double *Ad = malloc(sizeof(double) * nsamp * r);
        double *G = calloc(r * r, sizeof(double));
        double *ev = malloc(sizeof(double) * r);
        for (size_t i = 0; i < nsamp * r; i++) Ad[i] = (double)As[i];
        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans, (MKL_INT)r, (MKL_INT)r, (MKL_INT)nsamp,
                    1.0 / (double)nsamp, Ad, (MKL_INT)r, Ad, (MKL_INT)r, 0.0, G, (MKL_INT)r);
        if (LAPACKE_dsyevd(LAPACK_ROW_MAJOR, 'N', 'U', (lapack_int)r, G, (lapack_int)r, ev) == 0) {
            double tr = 0.0;
            for (size_t k = 0; k < r; k++) if (ev[k] > 0.0) tr += ev[k];
            if (tr > 0.0) {
                double H = 0.0;
                for (size_t k = 0; k < r; k++) {
                    if (ev[k] > 0.0) {
                        double p = ev[k] / tr;
                        H -= p * log(p);
                    }
                }
                cal.r_eff = exp(H);
            }
        }
        free(Ad); free(G); free(ev);
    } else {
        cal.r_eff = sqrt((double)r);
    }

    float *tile = malloc(sizeof(float) * nsamp * n);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)nsamp, (MKL_INT)n, (MKL_INT)r,
                scale, As, (MKL_INT)r, B, (MKL_INT)r, 0.0f, tile, (MKL_INT)n);

    size_t max_pts = nsamp * n;
    size_t stride_c = max_pts > 65536u ? (max_pts / 65536u) : 1u;
    size_t cap_dev = max_pts / stride_c + nsamp + 16u;
    double *pos_u = malloc(sizeof(double) * cap_dev);
    double *neg_u = malloc(sizeof(double) * cap_dev);
    size_t np = 0, nn = 0;

    for (size_t s = 0; s < nsamp; s++) {
        size_t ri = (s * m) / nsamp;
        const float *row = tile + s * n;
        double s1 = 0.0, s2 = 0.0;
        for (size_t j = 0; j < n; j++) { s1 += row[j]; s2 += (double)row[j] * row[j]; }
        double mean = s1 / (double)n;
        double var = s2 / (double)n - mean * mean;
        if (!(var > 0.0)) continue;
        double inv_sd = 1.0 / sqrt(var);
        for (size_t j = s % stride_c; j < n; j += stride_c) {
            if (m == n && j == ri) continue;
            double z = ((double)row[j] - mean) * inv_sd;
            if (z > 0.0 && np < cap_dev) pos_u[np++] = z;
            else if (z < 0.0 && nn < cap_dev) neg_u[nn++] = -z;
        }
    }

    double q75 = half_normal_median_unit();
    double n_eff = cal.r_eff + 1.0;
    double sq_n = sqrt((double)n);
    if (sq_n > n_eff) n_eff = sq_n;
    if (n_eff < 2.0) n_eff = 2.0;
    double ev_base = sqrt(2.0 * log(n_eff));

    if (np > 0) lp_sort(pos_u, np, sizeof(double), cmp_f64_asc);
    if (nn > 0) lp_sort(neg_u, nn, sizeof(double), cmp_f64_asc);

    if (user_zmin <= 0.0f) {
        double rho_p = np > 2u ? (pos_u[np / 2u] / q75) : 1.0;
        double rho_n = nn > 2u ? (neg_u[nn / 2u] / q75) : 1.0;
        if (!(rho_p > 0.0) || !isfinite(rho_p)) rho_p = 1.0;
        if (!(rho_n > 0.0) || !isfinite(rho_n)) rho_n = 1.0;
        cal.z_pos = (float)(rho_p * ev_base);
        cal.z_neg = (float)(rho_n * ev_base);
    }

    /* Empirical Pickands-Balkema-de Haan mean tail excess above z_pos / z_neg. */
    if (np > 0) {
        double sum_ex = 0.0; size_t cnt_ex = 0;
        for (size_t i = np; i > 0; i--) {
            if (pos_u[i - 1u] <= (double)cal.z_pos) break;
            sum_ex += pos_u[i - 1u] - (double)cal.z_pos;
            cnt_ex++;
        }
        if (cnt_ex > 0 && sum_ex > 0.0) cal.excess_pos = sum_ex / (double)cnt_ex;
        else if (pos_u[np - 1u] > 0.0) cal.excess_pos = pos_u[np / 2u] / q75;
    }
    if (nn > 0) {
        double sum_ex = 0.0; size_t cnt_ex = 0;
        for (size_t i = nn; i > 0; i--) {
            if (neg_u[i - 1u] <= (double)cal.z_neg) break;
            sum_ex += neg_u[i - 1u] - (double)cal.z_neg;
            cnt_ex++;
        }
        if (cnt_ex > 0 && sum_ex > 0.0) cal.excess_neg = sum_ex / (double)cnt_ex;
        else if (neg_u[nn - 1u] > 0.0) cal.excess_neg = neg_u[nn / 2u] / q75;
    }
    if (!(cal.excess_pos > 0.0) || !isfinite(cal.excess_pos)) cal.excess_pos = 1.0;
    if (!(cal.excess_neg > 0.0) || !isfinite(cal.excess_neg)) cal.excess_neg = 1.0;

    free(pos_u); free(neg_u); free(tile); free(As);
    return cal;
}

static size_t rowsig_calibrated(const float *A, size_t m, const float *B, size_t n, size_t r,
                                float scale, float user_zmin, uint32_t cap,
                                lp_rowsig_hit *pos, size_t hcap, lp_rowsig_stats *pst,
                                lp_rowsig_hit *neg, size_t *nneg_out, lp_rowsig_stats *nst,
                                TwoSidedCal *cal_out){
    TwoSidedCal cal = calibrate_two_sided(A, m, B, n, r, scale, user_zmin);
    if (cal_out) *cal_out = cal;
    size_t npos = lp_rowsig(A, m, B, n, r, scale, cal.z_pos, cap, pos, hcap, pst);
    *nneg_out = neg ? lp_rowsig(A, m, B, n, r, -scale, cal.z_neg, cap, neg, hcap, nst) : 0;
    return npos;
}

/* ---- reporting, provenance & per-plane export buffers ---- */
static Tok *V; static size_t NV;
static double FLOPS_TOTAL, SECS_TOTAL;
static uint64_t KEPT_TOTAL, ROWS_TOTAL;
static int sample_rows[16]; static int nsample;

static void report(const char *name, const lp_rowsig_stats *pst, const lp_rowsig_stats *nst,
                   const TwoSidedCal *cal, double secs,
                   const lp_rowsig_hit *pos, size_t npos, const lp_rowsig_hit *neg, size_t nneg,
                   int rows_are_tokens){
    double flops = pst->flops + (nst ? nst->flops : 0.0);
    FLOPS_TOTAL += flops; SECS_TOTAL += secs; KEPT_TOTAL += npos + nneg; ROWS_TOTAL += pst->rows;
    printf("  %-12s %7.2f s %7.1f GFLOP/s   z+(%.2f) %'7zu  z-(%.2f) %'7zu  r_eff %5.1f\n",
           name, secs, secs > 0 ? flops / secs / 1e9 : 0.0,
           cal->z_pos, npos, cal->z_neg, nneg, cal->r_eff);
    if (!rows_are_tokens) return;
    for (int q = 0; q < nsample; q++) {
        int row = sample_rows[q];
        printf("      %-10s ->", V[row].text);
        int shown = 0;
        for (size_t i = 0; i < npos && shown < 6; i++) {
            if ((int)pos[i].row == row) { printf(" +%s(%.1f)", V[pos[i].col].text, pos[i].z); shown++; }
        }
        for (size_t i = 0; i < nneg && shown < 10; i++) {
            if ((int)neg[i].row == row) { printf(" -%s(%.1f)", V[neg[i].col].text, neg[i].z); shown++; }
        }
        putchar('\n');
    }
}

static Ref r_num_scalar(size_t val){
    char vb[32]; int vl = snprintf(vb, sizeof vb, "%zu", val);
    Ref r = text_ref(CTX[0], (const uint8_t *)vb, (size_t)vl);
    r.said = 0;
    return r;
}

static Ref record_scalar_fact(File *mf, Ref subj, const char *key, size_t val){
    Ref kr = text_ref(CTX[0], (const uint8_t *)key, strlen(key));
    Ref vr = r_num_scalar(val);
    Ref p3[3] = { subj, kr, vr }; p3[0].said = p3[1].said = p3[2].said = 0;
    Ref cl = said_claim(compose(p3, 3, ref_above(p3, 3)));
    cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare);
    Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f, .enter_rating = 1500.0f, .kind = EV_CLAIM };
    ev_push(&mf->ev, &ev);
    return cl;
}

typedef struct {
    LpMoldPlaneKind kind;
    char            tag[64];
    int            *rows;
    int            *cols;
    double         *weights;
    size_t          n, cap;
} AssimPlane;

typedef struct {
    AssimPlane *planes;
    size_t      n_planes, cap_planes;
    size_t     *head_planes; /* n_layers * n_heads */
    size_t     *ffn_planes;  /* n_layers */
    size_t      lm_plane;
} AssimExport;

static size_t assim_export_plane(AssimExport *ae, LpMoldPlaneKind kind, const char *tag){
    for (size_t i = 0; i < ae->n_planes; i++) {
        if (ae->planes[i].kind == kind && !strcmp(ae->planes[i].tag, tag)) return i;
    }
    if (ae->n_planes == ae->cap_planes) {
        ae->cap_planes = ae->cap_planes ? ae->cap_planes * 2u : 16u;
        ae->planes = xrealloc(ae->planes, sizeof(*ae->planes) * ae->cap_planes);
    }
    size_t idx = ae->n_planes++;
    AssimPlane *p = &ae->planes[idx];
    memset(p, 0, sizeof *p);
    p->kind = kind;
    snprintf(p->tag, sizeof p->tag, "%s", tag);
    return idx;
}

static void assim_push_edge(AssimPlane *ap, int r, int c, double w){
    if (!ap || r == c || !isfinite(w) || w == 0.0) return;
    if (ap->n == ap->cap) {
        ap->cap = ap->cap ? ap->cap * 2u : 512u;
        ap->rows = xrealloc(ap->rows, sizeof *ap->rows * ap->cap);
        ap->cols = xrealloc(ap->cols, sizeof *ap->cols * ap->cap);
        ap->weights = xrealloc(ap->weights, sizeof *ap->weights * ap->cap);
    }
    ap->rows[ap->n] = r;
    ap->cols[ap->n] = c;
    ap->weights[ap->n] = w;
    ap->n++;
}

static void assim_export_free(AssimExport *ae){
    if (!ae) return;
    for (size_t i = 0; i < ae->n_planes; i++) {
        free(ae->planes[i].rows);
        free(ae->planes[i].cols);
        free(ae->planes[i].weights);
    }
    free(ae->planes);
    free(ae->head_planes);
    free(ae->ffn_planes);
    memset(ae, 0, sizeof *ae);
}

static const char *canonical_circuit_relation(const char *plane){
    if (!plane) return "cooccurs";
    if (!strcmp(plane, "qk")) return "attends";
    if (!strcmp(plane, "ov")) return "projects";
    if (!strcmp(plane, "ffn")) return "transforms";
    if (!strcmp(plane, "direct")) return "predicts";
    return "cooccurs";
}

/* Build structured provenance metadata [plane, "layer", L, "head", h] per Sequence 24.6 (never inside claim ID). */
static Ref build_provenance_meta(const char *plane, int layer, int head){
    Ref pr = text_ref(CTX[0], (const uint8_t *)plane, strlen(plane)); pr.said = 0;
    if (layer < 0) return pr;
    Ref lk = text_ref(CTX[0], (const uint8_t *)"layer", 5); lk.said = 0;
    Ref lv = r_num_scalar((size_t)layer);
    if (head < 0) {
        Ref p3[3] = { pr, lk, lv };
        Ref t = compose(p3, 3, ref_above(p3, 3));
        t.said = LP_SAID_TUPLE;
        return t;
    }
    Ref hk = text_ref(CTX[0], (const uint8_t *)"head", 4); hk.said = 0;
    Ref hv = r_num_scalar((size_t)head);
    Ref p5[5] = { pr, lk, lv, hk, hv };
    Ref t = compose(p5, 5, ref_above(p5, 5));
    t.said = LP_SAID_TUPLE;
    return t;
}

/* Extract orthonormal factor basis (lp_gram_schmidt) of an operator's weight matrix (m_rows x D) and build
 * ordered top-token factor trajectories in physicality.path (Sequence 24.6). */
static size_t build_orthonormal_factor_trajectories(const float *W_rows, size_t m_rows, size_t D,
                                                    const float *E_norm, size_t NT,
                                                    Ref *out_trajs, size_t max_trajs){
    if (!W_rows || !E_norm || !m_rows || !D || !NT || !max_trajs) return 0;
    size_t take = m_rows < max_trajs ? m_rows : max_trajs;
    if (take > D) take = D;

    /* Select highest-energy rows of W_rows (m_rows x D) and orthonormalize them via lp_gram_schmidt. */
    typedef struct { size_t idx; double n2; } RowE;
    RowE *re = malloc(sizeof(RowE) * m_rows);
    for (size_t i = 0; i < m_rows; i++) {
        const float *r = W_rows + i * D;
        double s = 0.0;
        for (size_t k = 0; k < D; k++) s += (double)r[k] * r[k];
        re[i] = (RowE){ i, s };
    }
    for (size_t i = 0; i < take; i++) {
        size_t best = i;
        for (size_t j = i + 1u; j < m_rows; j++) if (re[j].n2 > re[best].n2) best = j;
        if (best != i) { RowE tmp = re[i]; re[i] = re[best]; re[best] = tmp; }
    }

    double *basis = malloc(sizeof(double) * take * D);
    for (size_t i = 0; i < take; i++) {
        const float *src = W_rows + re[i].idx * D;
        for (size_t k = 0; k < D; k++) basis[i * D + k] = (double)src[k];
    }
    free(re);

    size_t rank = orthonormalize_factor_basis(basis, take, D);
    if (!rank) { free(basis); return 0; }

    float *Bf = malloc(sizeof(float) * rank * D);
    float *proj = malloc(sizeof(float) * rank * NT);
    for (size_t i = 0; i < rank * D; i++) Bf[i] = (float)basis[i];
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)rank, (MKL_INT)NT, (MKL_INT)D,
                1.0f, Bf, (MKL_INT)D, E_norm, (MKL_INT)D, 0.0f, proj, (MKL_INT)NT);

    size_t n_built = 0;
    enum { FAC_SPAN = 8 };
    for (size_t f = 0; f < rank; f++) {
        const float *sc = proj + f * NT;
        size_t top_idx[FAC_SPAN];
        float top_val[FAC_SPAN];
        size_t nt = 0;
        for (size_t t = 0; t < NT; t++) {
            if (!V[t].text || V[t].kind != 0) continue;
            float v = sc[t];
            if (nt < FAC_SPAN) {
                size_t pos = nt++;
                while (pos > 0 && top_val[pos - 1u] < v) {
                    top_val[pos] = top_val[pos - 1u]; top_idx[pos] = top_idx[pos - 1u]; pos--;
                }
                top_val[pos] = v; top_idx[pos] = t;
            } else if (v > top_val[FAC_SPAN - 1u]) {
                size_t pos = FAC_SPAN - 1u;
                while (pos > 0 && top_val[pos - 1u] < v) {
                    top_val[pos] = top_val[pos - 1u]; top_idx[pos] = top_idx[pos - 1u]; pos--;
                }
                top_val[pos] = v; top_idx[pos] = t;
            }
        }
        if (nt >= 2u) {
            Ref parts[FAC_SPAN];
            size_t u = 0;
            for (size_t k = 0; k < nt; k++) {
                int dup = 0;
                for (size_t prev = 0; prev < u; prev++) if (lp_id_eq(&parts[prev].id, &V[top_idx[k]].ref.id)) { dup = 1; break; }
                if (!dup) { parts[u] = V[top_idx[k]].ref; parts[u++].said = 0; }
            }
            if (u >= 2u) {
                Ref tr = compose(parts, (uint32_t)u, ref_above(parts, u));
                tr.said = LP_SAID_TUPLE;
                out_trajs[n_built++] = tr;
            }
        }
    }

    free(proj); free(Bf); free(basis);
    return n_built;
}

static Ref record_circuit_polarity(File *mf, const char *plane, int layer, int head,
                                   const lp_rowsig_hit *pos, size_t npos,
                                   const lp_rowsig_hit *neg, size_t nneg,
                                   const TwoSidedCal *cal,
                                   const Ref *factor_trajs, size_t n_factors,
                                   AssimPlane *export_plane){
    const char *sem_rel = canonical_circuit_relation(plane);
    Ref rel = mf ? text_ref(CTX[0], (const uint8_t *)sem_rel, strlen(sem_rel)) : (Ref){ 0 };
    Ref prov = mf ? build_provenance_meta(plane, layer, head) : (Ref){ 0 };
    size_t total = npos + nneg;
    Ref *claims = mf ? malloc(sizeof(Ref) * (total ? total : 1u)) : NULL;
    size_t nc = 0;

    for (int side = 0; side < 2; side++) {
        const lp_rowsig_hit *h = side == 0 ? pos : neg;
        size_t nh = side == 0 ? npos : nneg;
        float z_thr = side == 0 ? cal->z_pos : cal->z_neg;
        double ex_scale = side == 0 ? cal->excess_pos : cal->excess_neg;
        for (size_t i = 0; i < nh; i++) {
            uint32_t r = h[i].row, c = h[i].col;
            if (r >= NV || c >= NV || r == c || !V[r].text || !V[c].text || V[r].kind != 0 || V[c].kind != 0) continue;
            if (lp_id_eq(&V[r].ref.id, &V[c].ref.id)) continue;
            double dz = (double)h[i].z - (double)z_thr;
            if (dz < 0.0) dz = 0.0;
            double tail_p = 1.0 - exp(-dz / ex_scale);
            /* Strict interior mapping into (0.5, 1.0) for excitatory and (0.0, 0.5) for inhibitory via tail survival. */
            double half_span = 0.5 * (tail_p > 0.0 ? tail_p : (1.0 - exp(-1.0 / (ex_scale + 1.0))));
            double sc = side == 0 ? (0.5 + half_span) : (0.5 - half_span);
            if (export_plane) {
                double signed_w = side == 0 ? sc : -(1.0 - sc);
                assim_push_edge(export_plane, (int)r, (int)c, signed_w);
            }
            if (!mf) continue;
            Ref p3[3] = { V[r].ref, rel, V[c].ref }; p3[0].said = p3[1].said = p3[2].said = 0;
            Ref cl = said_claim(compose(p3, 3, ref_above(p3, 3)));
            cl.outcome = (uint8_t)lp_outcome_of(sc, &cl.spare);
            Event ev = { .claim = cl.id, .witnessed = cl.id, .score = (float)sc, .enter_rating = 1500.0f, .kind = EV_CLAIM };
            ev_push(&mf->ev, &ev);
            claims[nc++] = cl;
        }
    }

    Ref out = prov;
    if (mf && (nc || n_factors)) {
        Ref items[3];
        size_t ni = 0;
        items[ni++] = said_metadata(prov);
        if (n_factors > 0) {
            Ref fblk = n_factors == 1u ? factor_trajs[0] : compose(factor_trajs, (uint32_t)n_factors, ref_above(factor_trajs, n_factors));
            fblk.said = LP_SAID_TUPLE;
            items[ni++] = fblk;
        }
        if (nc > 0) items[ni++] = blocks_of(claims, nc);
        out = said_record(compose(items, (uint32_t)ni, ref_above(items, ni)));
    }
    free(claims);
    return out;
}

static void ffn_connected(const float *X, const float *Wg, const float *Wu, const float *Wd, float *Y, size_t NT, size_t D, size_t FF){
    size_t tile = 2048; if (tile > NT) tile = NT;
    float *G = malloc(sizeof(float) * tile * FF), *U = malloc(sizeof(float) * tile * FF);
    for (size_t r0 = 0; r0 < NT; r0 += tile) {
        size_t b = r0 + tile <= NT ? tile : NT - r0;
        const float *Xb = X + r0 * D; float *Yb = Y + r0 * D;
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)b, (MKL_INT)FF, (MKL_INT)D, 1.0f, Xb, (MKL_INT)D, Wg, (MKL_INT)D, 0.0f, G, (MKL_INT)FF);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)b, (MKL_INT)FF, (MKL_INT)D, 1.0f, Xb, (MKL_INT)D, Wu, (MKL_INT)D, 0.0f, U, (MKL_INT)FF);
        size_t n = b * FF;
        #pragma omp parallel for
        for (size_t i = 0; i < n; i++) { float g = G[i]; G[i] = (g / (1.0f + expf(-g))) * U[i]; }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)b, (MKL_INT)D, (MKL_INT)FF, 1.0f, G, (MKL_INT)FF, Wd, (MKL_INT)FF, 0.0f, Yb, (MKL_INT)D);
    }
    free(G); free(U);
}

static size_t gguf_arch_u64(const lp_gguf *g, const char *arch, const char *suffix, uint64_t dflt){
    char k[128]; uint64_t v = 0;
    snprintf(k, sizeof k, "%s.%s", arch, suffix);
    int64_t idx = lp_gguf_find_kv(g, k);
    if (idx >= 0 && lp_gguf_kv_u64(g, (size_t)idx, &v)) return (size_t)v;
    return (size_t)dflt;
}

static double gguf_arch_f64(const lp_gguf *g, const char *arch, const char *suffix, double dflt){
    char k[128]; double v = 0;
    snprintf(k, sizeof k, "%s.%s", arch, suffix);
    int64_t idx = lp_gguf_find_kv(g, k);
    if (idx >= 0 && lp_gguf_kv_f64(g, (size_t)idx, &v)) return v;
    return dflt;
}

static int read_ckpt_geometry(Ckpt *ckpt, const char *dir,
                              size_t *D, size_t *NH, size_t *NKV, size_t *NL, size_t *FF, size_t *HD, double *eps){
    *D = *NH = *NKV = *NL = *FF = *HD = 0;
    *eps = 1e-5;
    if (ckpt->is_gguf) {
        int64_t ai = lp_gguf_find_kv(ckpt->gguf, "general.architecture");
        char abuf[64] = "llama";
        if (ai >= 0) {
            size_t al = 0;
            const char *as = lp_gguf_kv_str(ckpt->gguf, (size_t)ai, &al);
            if (as && al > 0) snprintf(abuf, sizeof abuf, "%.*s", (int)al, as);
        }
        *D = gguf_arch_u64(ckpt->gguf, abuf, "embedding_length", 0);
        *NH = gguf_arch_u64(ckpt->gguf, abuf, "attention.head_count", 0);
        *NKV = gguf_arch_u64(ckpt->gguf, abuf, "attention.head_count_kv", *NH);
        *NL = gguf_arch_u64(ckpt->gguf, abuf, "block_count", 0);
        *FF = gguf_arch_u64(ckpt->gguf, abuf, "feed_forward_length", 0);
        *HD = gguf_arch_u64(ckpt->gguf, abuf, "attention.key_length", 0);
        *eps = gguf_arch_f64(ckpt->gguf, abuf, "attention.layer_norm_rms_epsilon", 1e-5);
    } else {
        char p[4096]; size_t len = 0;
        snprintf(p, sizeof p, "%s/config.json", ckpt->dir[0] ? ckpt->dir : dir);
        char *cb = slurp(p, &len);
        if (!cb) { perror(p); return -1; }
        lp_json *cfg = lp_json_parse(cb, len);
        if (!cfg) { fprintf(stderr, "%s: malformed\n", p); free(cb); return -1; }
        *D = (size_t)jnum(cfg, LP_JSON_ROOT, "hidden_size", 0);
        *NH = (size_t)jnum(cfg, LP_JSON_ROOT, "num_attention_heads", 0);
        *NKV = (size_t)jnum(cfg, LP_JSON_ROOT, "num_key_value_heads", (double)*NH);
        *NL = (size_t)jnum(cfg, LP_JSON_ROOT, "num_hidden_layers", 0);
        *FF = (size_t)jnum(cfg, LP_JSON_ROOT, "intermediate_size", 0);
        *HD = (size_t)jnum(cfg, LP_JSON_ROOT, "head_dim", 0);
        *eps = jnum(cfg, LP_JSON_ROOT, "rms_norm_eps", 1e-5);
        lp_json_free(cfg);
        free(cb);
    }
    if (!*NH || !*D) return -1;
    if (!*HD) *HD = *D / *NH;
    return 0;
}

/* ---- Cross-Model & Substrate Procrustes Diff (`laplace model diff`) ---- */
typedef struct {
    lp_id   *ids;
    char   **texts;
    double  *vecs; /* n * dim */
    size_t   n;
    size_t   dim;
} DiffState;

static void diff_state_free(DiffState *s){
    if (!s) return;
    if (s->texts) for (size_t i = 0; i < s->n; i++) free(s->texts[i]);
    free(s->texts);
    free(s->ids);
    free(s->vecs);
    memset(s, 0, sizeof *s);
}

static int is_substrate_spec(const char *spec){
    if (!spec || !*spec) return 0;
    if (os_exists(spec)) return 0;
    return !strcmp(spec, "substrate") || !strcmp(spec, "db") || !strncmp(spec, "witness:", 8);
}

static int load_ckpt_diff_state(const char *path, lp_text *tx, int layers, DiffState *out){
    memset(out, 0, sizeof *out);
    Ckpt ckpt;
    if (ckpt_open_checked(path, &ckpt) != 0) return -1;

    size_t D = 0, NH = 0, NKV = 0, NL = 0, FF = 0, HD = 0; double eps = 1e-5;
    if (read_ckpt_geometry(&ckpt, path, &D, &NH, &NKV, &NL, &FF, &HD, &eps) != 0) {
        fprintf(stderr, "%s: missing model geometry\n", path);
        ckpt_close(&ckpt);
        return -1;
    }
    size_t QDIM = NH * HD;
    int run_layers = layers < 0 ? (int)NL : (layers > (int)NL ? (int)NL : layers);

    size_t nv = 0;
    Tok *voc = load_vocab(&ckpt, ckpt.dir, tx, 0, &nv, NULL);
    Tensor te;
    if (!ckpt_find_tensor(&ckpt, "model.embed_tokens.weight", &te)) {
        fprintf(stderr, "%s: missing embedding tensor\n", path);
        for (size_t i = 0; i < nv; i++) free(voc[i].text);
        free(voc);
        ckpt_close(&ckpt);
        return -1;
    }
    size_t NT = te.shape[0];
    float *H = decode_f32(&te);

    if (run_layers > 0) {
        float *X = malloc(sizeof(float) * NT * D);
        float *Q = malloc(sizeof(float) * NT * (QDIM > FF ? QDIM : FF));
        float *Vv = malloc(sizeof(float) * NT * NKV * HD);
        float *Vfull = malloc(sizeof(float) * NT * QDIM);
        float *Oproj = malloc(sizeof(float) * NT * D);
        for (int L = 0; L < run_layers; L++) {
            char nm[256], ng_nm[256], nu_nm[256];
            Tensor tg, tv, to, td, tpn, twg, twu;
            snprintf(nm, sizeof nm, "model.layers.%d.input_layernorm.weight", L);
            if (!ckpt_find_tensor(&ckpt, nm, &tg)) break;
            snprintf(nm, sizeof nm, "model.layers.%d.self_attn.v_proj.weight", L);
            if (!ckpt_find_tensor(&ckpt, nm, &tv)) break;
            snprintf(nm, sizeof nm, "model.layers.%d.self_attn.o_proj.weight", L);
            if (!ckpt_find_tensor(&ckpt, nm, &to)) break;
            float *g = decode_f32(&tg), *Wv = decode_f32(&tv), *Wo = decode_f32(&to);
            rmsnorm_rows(H, X, NT, D, g, eps);
            mm_abt(X, Wv, Vv, NT, NKV * HD, D);
            for (size_t h = 0; h < NH; h++) {
                size_t kv = h / (NH / NKV);
                #pragma omp parallel for
                for (size_t i = 0; i < NT; i++)
                    memcpy(Vfull + i * QDIM + h * HD, Vv + i * (NKV * HD) + kv * HD, HD * sizeof(float));
            }
            mm_abt(Vfull, Wo, Oproj, NT, D, QDIM);
            #pragma omp parallel for
            for (size_t i = 0; i < NT * D; i++) H[i] += Oproj[i];
            free(g); free(Wv); free(Wo);

            snprintf(nm, sizeof nm, "model.layers.%d.mlp.down_proj.weight", L);
            snprintf(ng_nm, sizeof ng_nm, "model.layers.%d.mlp.gate_proj.weight", L);
            snprintf(nu_nm, sizeof nu_nm, "model.layers.%d.mlp.up_proj.weight", L);
            char pn_nm[256];
            snprintf(pn_nm, sizeof pn_nm, "model.layers.%d.post_attention_layernorm.weight", L);
            if (ckpt_find_tensor(&ckpt, pn_nm, &tpn) && ckpt_find_tensor(&ckpt, ng_nm, &twg) &&
                ckpt_find_tensor(&ckpt, nu_nm, &twu) && ckpt_find_tensor(&ckpt, nm, &td)) {
                float *gp = decode_f32(&tpn), *Wg = decode_f32(&twg), *Wu = decode_f32(&twu), *Wd = decode_f32(&td);
                rmsnorm_rows(H, X, NT, D, gp, eps);
                ffn_connected(X, Wg, Wu, Wd, Q, NT, D, FF);
                #pragma omp parallel for
                for (size_t i = 0; i < NT * D; i++) H[i] += Q[i];
                free(gp); free(Wg); free(Wu); free(Wd);
            }
        }
        free(X); free(Q); free(Vv); free(Vfull); free(Oproj);

        Tensor tn;
        if (ckpt_find_tensor(&ckpt, "model.norm.weight", &tn)) {
            float *gf = decode_f32(&tn);
            float *Hn = malloc(sizeof(float) * NT * D);
            rmsnorm_rows(H, Hn, NT, D, gf, eps);
            free(gf); free(H); H = Hn;
        }
    }

    /* Deduplicate tokens onto canonical lp_id handles (averaging representations when "king" and " king" collide). */
    size_t limit_v = nv < NT ? nv : NT;
    lp_idmap *umap = lp_idmap_sized(sizeof(size_t));
    size_t *counts = calloc(limit_v ? limit_v : 1u, sizeof(size_t));
    out->ids = malloc(sizeof(lp_id) * (limit_v ? limit_v : 1u));
    out->texts = calloc(limit_v ? limit_v : 1u, sizeof(char *));
    out->vecs = calloc((limit_v ? limit_v : 1u) * D, sizeof(double));
    out->dim = D;

    for (size_t i = 0; i < limit_v; i++) {
        if (!voc[i].text || voc[i].kind != 0) continue;
        bool fresh = false;
        size_t *slot = lp_idmap_get(umap, &voc[i].id, &fresh);
        size_t idx = 0;
        if (fresh) {
            idx = out->n++;
            *slot = idx;
            out->ids[idx] = voc[i].id;
            out->texts[idx] = strdup(voc[i].text);
        } else {
            idx = *slot;
        }
        counts[idx]++;
        const float *hr = H + i * D;
        double *dst = out->vecs + idx * D;
        for (size_t k = 0; k < D; k++) dst[k] += (double)hr[k];
    }
    for (size_t u = 0; u < out->n; u++) {
        if (counts[u] > 1u) {
            double inv = 1.0 / (double)counts[u];
            for (size_t k = 0; k < D; k++) out->vecs[u * D + k] *= inv;
        }
    }

    free(counts);
    lp_idmap_free(umap);
    free(H);
    for (size_t i = 0; i < nv; i++) free(voc[i].text);
    free(voc);
    ckpt_close(&ckpt);
    return out->n > 0 ? 0 : -1;
}

/* Walk down from a witness trunk via LP_SQL_PHYSICALITY_BATCH to collect attested claim IDs (zero inline SQL). */
static size_t collect_witness_claims(PGconn *pg, const lp_id *trunk, lp_id **out_ids){
    *out_ids = NULL;
    lp_idmap *seen = lp_idmap_new();
    lp_idmap *claims = lp_idmap_new();
    Ids frontier = { 0 };
    lp_idmap_put(seen, trunk, NULL);
    lp_push(&frontier, *trunk);

    while (frontier.n > 0 && lp_idmap_count(seen) < 65536u) {
        Ids next = { 0 };
        for (size_t o = 0; o < frontier.n; o += DB_ID_WINDOW) {
            size_t chunk = frontier.n - o < DB_ID_WINDOW ? frontier.n - o : DB_ID_WINDOW;
            Args a = { 0 };
            arg_ids(&a, frontier.v + o, chunk);
            PGresult *q = db_call_try(pg, LP_SQL_PHYSICALITY_BATCH, &a, NULL, 0);
            args_free(&a);
            if (!q) continue;
            int nr = PQntuples(q);
            for (int r = 0; r < nr; r++) {
                const lp_id *eid = col_id(q, r, 0);
                uint64_t mask = (uint64_t)col_i64(q, r, 2);
                if (mask & (UINT64_C(1) << LP_KIND_CLAIM)) {
                    lp_idmap_put(claims, eid, NULL);
                    continue;
                }
                lp_path p = col_path(q, r, 1);
                for (size_t v = 0; v < p.n; v++) {
                    lp_id cid = lp_path_id(p, v);
                    if (lp_tier0_codepoint(T0, &cid) >= 0) continue;
                    bool fresh = false;
                    lp_idmap_put(seen, &cid, &fresh);
                    if (fresh && lp_idmap_count(seen) < 65536u) lp_push(&next, cid);
                }
            }
            PQclear(q);
        }
        lp_vec_free(&frontier);
        frontier = next;
    }
    lp_vec_free(&frontier);
    lp_idmap_free(seen);

    size_t nc = lp_idmap_count(claims);
    if (nc > 0) {
        *out_ids = malloc(sizeof(lp_id) * nc);
        memcpy(*out_ids, lp_idmap_keys(claims), sizeof(lp_id) * nc);
    }
    lp_idmap_free(claims);
    return nc;
}

static int resolve_witness_trunk(PGconn *pg, const char *wspec, lp_id *out_id){
    if (strlen(wspec) == 32u && lp_id_unhex(wspec, out_id)) return 0;
    Args a = { 0 };
    PGresult *q = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &a, NULL, 0);
    args_free(&a);
    if (!q) return -1;
    int found = -1;
    for (int r = 0; r < PQntuples(q); r++) {
        const char *nm = col_str(q, r, 4);
        if (nm && !strcmp(nm, wspec)) {
            *out_id = *col_id(q, r, 0);
            found = 0;
            break;
        }
    }
    PQclear(q);
    return found;
}

static int load_substrate_diff_state(const char *spec, const char *conninfo,
                                     const lp_id *hint_ids, char *const *hint_texts, size_t n_hint,
                                     DiffState *out){
    memset(out, 0, sizeof *out);
    PGconn *pg = db_try(conninfo ? conninfo : laplace_db());
    if (!pg) {
        fprintf(stderr, "laplace model diff: cannot connect to PostgreSQL substrate (%s)\n",
                conninfo ? conninfo : laplace_db());
        return -1;
    }

    int scoped = 0;
    lp_id wit_id = { { 0 } };
    if (!strncmp(spec, "witness:", 8)) {
        if (resolve_witness_trunk(pg, spec + 8, &wit_id) != 0) {
            fprintf(stderr, "laplace model diff: witness '%s' not found in substrate\n", spec + 8);
            PQfinish(pg);
            return -1;
        }
        scoped = 1;
    }

    lp_id *cand_ids = NULL;
    size_t ncand = 0;
    if (hint_ids && n_hint > 0) {
        cand_ids = malloc(sizeof(lp_id) * n_hint);
        memcpy(cand_ids, hint_ids, sizeof(lp_id) * n_hint);
        ncand = n_hint;
    } else if (scoped) {
        ncand = collect_witness_claims(pg, &wit_id, &cand_ids);
    }
    if (!ncand) {
        free(cand_ids);
        PQfinish(pg);
        return -1;
    }

    double *c4 = calloc(ncand * 4u, sizeof(double));
    uint8_t *has_c = calloc(ncand, 1u);
    coords_of(pg, cand_ids, (int)ncand, c4, has_c);

    lp_rating *rats = NULL;
    int64_t *matches = NULL;
    uint8_t *has_s = NULL;
    size_t dim = scoped ? 6u : 4u;
    if (scoped) {
        rats = calloc(ncand, sizeof(lp_rating));
        matches = calloc(ncand, sizeof(int64_t));
        has_s = calloc(ncand, 1u);
        standings_of_ids(pg, cand_ids, (int)ncand, &wit_id, 1, 1, rats, matches, has_s);
    }

    Reader *rd = hint_texts ? NULL : reader_new(pg);
    if (rd && ncand > 0) reader_prefetch(rd, cand_ids, ncand, 128);

    out->ids = malloc(sizeof(lp_id) * ncand);
    out->texts = calloc(ncand, sizeof(char *));
    out->vecs = calloc(ncand * dim, sizeof(double));
    out->dim = dim;

    for (size_t i = 0; i < ncand; i++) {
        if (!has_c[i]) continue;
        if (scoped && !has_s[i] && hint_ids == NULL) continue;
        size_t u = out->n++;
        out->ids[u] = cand_ids[i];
        if (hint_texts && hint_texts[i]) out->texts[u] = strdup(hint_texts[i]);
        else if (rd) out->texts[u] = reader_text(rd, &cand_ids[i], 128);
        if (!out->texts[u]) { out->texts[u] = malloc(33); lp_id_hex(&cand_ids[i], out->texts[u]); }
        for (size_t d = 0; d < 4u; d++) out->vecs[u * dim + d] = c4[i * 4u + d];
        if (scoped) {
            double mu = has_s[i] ? (rats[i].rating - LP_GLICKO_RATING) / LP_GLICKO_SCALE : 0.0;
            double cert = has_s[i] ? (LP_GLICKO_DEVIATION - rats[i].deviation) / LP_GLICKO_DEVIATION : 0.0;
            out->vecs[u * dim + 4u] = mu;
            out->vecs[u * dim + 5u] = cert;
        }
    }

    if (rd) reader_free(rd);
    free(rats); free(matches); free(has_s);
    free(c4); free(has_c); free(cand_ids);
    PQfinish(pg);
    return out->n > 0 ? 0 : -1;
}

/* Project centered X (n x D) onto its top-d principal subspace, with the d basis vectors orthonormalized via lp_gram_schmidt. */
static void project_centered_subspace(const double *X, size_t n, size_t D, size_t d, double *out_nd){
    double *Xc = malloc(sizeof(double) * n * D);
    for (size_t c = 0; c < D; c++) {
        double mean = 0.0;
        for (size_t i = 0; i < n; i++) mean += X[i * D + c];
        mean /= (double)n;
        for (size_t i = 0; i < n; i++) Xc[i * D + c] = X[i * D + c] - mean;
    }
    if (D == d) {
        memcpy(out_nd, Xc, sizeof(double) * n * d);
        free(Xc);
        return;
    }

    double *C = calloc(D * D, sizeof(double));
    double *ev = malloc(sizeof(double) * D);
    cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans, (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                1.0 / (double)n, Xc, (MKL_INT)D, Xc, (MKL_INT)D, 0.0, C, (MKL_INT)D);
    int rc = LAPACKE_dsyevd(LAPACK_ROW_MAJOR, 'V', 'U', (lapack_int)D, C, (lapack_int)D, ev);
    double *basis = calloc(d * D, sizeof(double));
    if (rc == 0) {
        /* Columns of C in ascending eigenvalue order -> take top d eigenvectors (columns D-1 down to D-d). */
        for (size_t k = 0; k < d; k++) {
            size_t col = D - 1u - k;
            for (size_t j = 0; j < D; j++) basis[k * D + j] = C[j * D + col];
        }
    } else {
        for (size_t k = 0; k < d; k++) basis[k * D + k] = 1.0;
    }
    (void)orthonormalize_factor_basis(basis, d, D);
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)d, (MKL_INT)D,
                1.0, Xc, (MKL_INT)D, basis, (MKL_INT)D, 0.0, out_nd, (MKL_INT)d);

    /* Ensure projected output is mean-zero across the n shared anchors. */
    for (size_t c = 0; c < d; c++) {
        double mean = 0.0;
        for (size_t i = 0; i < n; i++) mean += out_nd[i * d + c];
        mean /= (double)n;
        for (size_t i = 0; i < n; i++) out_nd[i * d + c] -= mean;
    }
    free(basis); free(ev); free(C); free(Xc);
}

typedef struct { lp_id id; size_t idx_a, idx_b; } SharedAnchor;
static int cmp_shared_anchor(const void *a, const void *b){
    return lp_id_cmp(&((const SharedAnchor *)a)->id, &((const SharedAnchor *)b)->id);
}
static int cmp_diff_entry_desc(const void *a, const void *b){
    const LpModelDiffEntry *x = a, *y = b;
    if (x->residual != y->residual) return x->residual > y->residual ? -1 : 1;
    return lp_id_cmp(&x->id, &y->id);
}

int lp_model_diff(const char *src_a, const char *src_b, const char *conninfo,
                  int layers, size_t max_dim, LpModelDiffReport *out){
    if (!src_a || !src_b || !out) return -1;
    memset(out, 0, sizeof *out);
    if (!lp_mkl_reproducible()) return -1;
    tier0_open(NULL);
    lp_text *tx = lp_text_new(T0);
    if (!tx) return -1;

    DiffState sa = { 0 }, sb = { 0 };
    int a_sub = is_substrate_spec(src_a), b_sub = is_substrate_spec(src_b);
    int rc = 0;
    if (!a_sub) {
        rc = load_ckpt_diff_state(src_a, tx, layers, &sa);
        if (rc == 0) {
            rc = b_sub ? load_substrate_diff_state(src_b, conninfo, sa.ids, sa.texts, sa.n, &sb)
                       : load_ckpt_diff_state(src_b, tx, layers, &sb);
        }
    } else if (!b_sub) {
        rc = load_ckpt_diff_state(src_b, tx, layers, &sb);
        if (rc == 0) rc = load_substrate_diff_state(src_a, conninfo, sb.ids, sb.texts, sb.n, &sa);
    } else {
        rc = load_substrate_diff_state(src_a, conninfo, NULL, NULL, 0, &sa);
        if (rc == 0) rc = load_substrate_diff_state(src_b, conninfo, sa.ids, sa.texts, sa.n, &sb);
    }
    lp_text_free(tx);
    if (rc != 0) { diff_state_free(&sa); diff_state_free(&sb); return -1; }

    lp_idmap *map_b = lp_idmap_sized(sizeof(size_t));
    for (size_t i = 0; i < sb.n; i++) *(size_t *)lp_idmap_get(map_b, &sb.ids[i], NULL) = i;

    SharedAnchor *sh = malloc(sizeof(SharedAnchor) * (sa.n ? sa.n : 1u));
    size_t nsh = 0;
    for (size_t i = 0; i < sa.n; i++) {
        size_t *bi = lp_idmap_lookup(map_b, &sa.ids[i]);
        if (bi) sh[nsh++] = (SharedAnchor){ sa.ids[i], i, *bi };
    }
    lp_idmap_free(map_b);

    if (nsh < 2u) {
        free(sh); diff_state_free(&sa); diff_state_free(&sb);
        return -2;
    }
    lp_sort(sh, nsh, sizeof(SharedAnchor), cmp_shared_anchor);

    size_t d = sa.dim < sb.dim ? sa.dim : sb.dim;
    if (d > nsh) d = nsh;
    if (max_dim > 0 && d > max_dim) d = max_dim;
    if (d == 0) { free(sh); diff_state_free(&sa); diff_state_free(&sb); return -2; }

    double *Ar = malloc(sizeof(double) * nsh * sa.dim);
    double *Br = malloc(sizeof(double) * nsh * sb.dim);
    for (size_t i = 0; i < nsh; i++) {
        memcpy(Ar + i * sa.dim, sa.vecs + sh[i].idx_a * sa.dim, sizeof(double) * sa.dim);
        memcpy(Br + i * sb.dim, sb.vecs + sh[i].idx_b * sb.dim, sizeof(double) * sb.dim);
    }

    double *A = malloc(sizeof(double) * nsh * d);
    double *B = malloc(sizeof(double) * nsh * d);
    project_centered_subspace(Ar, nsh, sa.dim, d, A);
    project_centered_subspace(Br, nsh, sb.dim, d, B);
    free(Ar); free(Br);

    /* Normalize B to unit RMS per anchor row so pointwise residuals ||s A_i R - B_i||_2 are scale-free across checkpoints. */
    double b_frob2 = 0.0;
    for (size_t i = 0; i < nsh * d; i++) b_frob2 += B[i] * B[i];
    if (b_frob2 > 0.0) {
        double inv_rms = sqrt((double)nsh / b_frob2);
        for (size_t i = 0; i < nsh * d; i++) B[i] *= inv_rms;
        b_frob2 = (double)nsh;
    }

    double *R = malloc(sizeof(double) * d * d);
    double scale = 1.0;
    int prc = lp_procrustes(A, B, nsh, d, R, &scale);
    if (prc != 0) {
        free(R); free(A); free(B); free(sh);
        diff_state_free(&sa); diff_state_free(&sb);
        return prc;
    }

    double *AR = malloc(sizeof(double) * nsh * d);
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (MKL_INT)nsh, (MKL_INT)d, (MKL_INT)d,
                scale, A, (MKL_INT)d, R, (MKL_INT)d, 0.0, AR, (MKL_INT)d);

    out->n_shared = nsh;
    out->dim = d;
    out->scale = scale;
    out->entries = calloc(nsh, sizeof(LpModelDiffEntry));

    double *rvals = malloc(sizeof(double) * nsh);
    double sum_r = 0.0, sum_r2 = 0.0;
    for (size_t i = 0; i < nsh; i++) {
        double d2 = 0.0;
        for (size_t k = 0; k < d; k++) {
            double df = AR[i * d + k] - B[i * d + k];
            d2 += df * df;
        }
        double ri = sqrt(d2);
        rvals[i] = ri;
        sum_r += ri;
        sum_r2 += d2;
        out->entries[i].id = sh[i].id;
        const char *txt = sa.texts[sh[i].idx_a] ? sa.texts[sh[i].idx_a] : sb.texts[sh[i].idx_b];
        out->entries[i].text = strdup(txt ? txt : "");
        out->entries[i].residual = ri;
    }
    lp_sort(rvals, nsh, sizeof(double), cmp_f64_asc);
    out->mean_residual = sum_r / (double)nsh;
    out->median_residual = (nsh & 1u) ? rvals[nsh / 2u] : 0.5 * (rvals[nsh / 2u - 1u] + rvals[nsh / 2u]);
    out->frobenius_rel = b_frob2 > 0.0 ? sqrt(sum_r2 / b_frob2) : 0.0;
    lp_sort(out->entries, nsh, sizeof(LpModelDiffEntry), cmp_diff_entry_desc);

    free(rvals); free(AR); free(R); free(A); free(B); free(sh);
    diff_state_free(&sa); diff_state_free(&sb);
    return 0;
}

void lp_model_diff_free(LpModelDiffReport *rep){
    if (!rep) return;
    if (rep->entries) {
        for (size_t i = 0; i < rep->n_shared; i++) free(rep->entries[i].text);
        free(rep->entries);
    }
    memset(rep, 0, sizeof *rep);
}

static int cmd_model_diff(int argc, char **argv){
    if (argc < 4) {
        fprintf(stderr, "usage: laplace model diff <model_or_substrate_A> <model_or_substrate_B> [-d conninfo] [--layers N] [--dim D] [--top K] [--json]\n");
        return 2;
    }
    const char *src_a = argv[2], *src_b = argv[3], *conninfo = laplace_db();
    int layers = 0, json = 0;
    size_t max_dim = 0, top_k = 20u;
    for (int a = 4; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--layers") && a + 1 < argc) layers = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--dim") && a + 1 < argc) {
            int d = atoi(argv[++a]);
            if (d <= 0) { fprintf(stderr, "laplace model diff: --dim must be positive\n"); return 2; }
            max_dim = (size_t)d;
        } else if (!strcmp(argv[a], "--top") && a + 1 < argc) {
            int k = atoi(argv[++a]);
            if (k <= 0) { fprintf(stderr, "laplace model diff: --top must be positive\n"); return 2; }
            top_k = (size_t)k;
        } else if (!strcmp(argv[a], "--json")) json = 1;
        else {
            fprintf(stderr, "laplace model diff: unrecognized option '%s'\n", argv[a]);
            return 2;
        }
    }

    LpModelDiffReport rep = { 0 };
    int rc = lp_model_diff(src_a, src_b, conninfo, layers, max_dim, &rep);
    if (rc != 0) {
        fprintf(stderr, "laplace model diff failed (rc=%d)\n", rc);
        return 1;
    }

    size_t show = top_k < rep.n_shared ? top_k : rep.n_shared;
    if (json) {
        printf("{\"source_a\":"); lp_fput_json(stdout, src_a);
        printf(",\"source_b\":"); lp_fput_json(stdout, src_b);
        printf(",\"shared_anchors\":%zu,\"dim\":%zu,\"scale\":%.9g,\"frobenius_rel\":%.9g,"
               "\"mean_residual\":%.9g,\"median_residual\":%.9g,\"top\":[",
               rep.n_shared, rep.dim, rep.scale, rep.frobenius_rel, rep.mean_residual, rep.median_residual);
        for (size_t i = 0; i < show; i++) {
            char hex[33]; lp_id_hex(&rep.entries[i].id, hex);
            if (i > 0) putchar(',');
            printf("{\"id\":\"%s\",\"text\":", hex);
            lp_fput_json(stdout, rep.entries[i].text);
            printf(",\"residual\":%.9g}", rep.entries[i].residual);
        }
        printf("]}\n");
    } else {
        printf("laplace model diff: %s vs %s\n", src_a, src_b);
        printf("  shared anchors %zu, subspace dim %zu, Procrustes scale %.6f, rel Frobenius %.6f, mean residual %.6f, median %.6f\n",
               rep.n_shared, rep.dim, rep.scale, rep.frobenius_rel, rep.mean_residual, rep.median_residual);
        for (size_t i = 0; i < show; i++) {
            char hex[33]; lp_id_hex(&rep.entries[i].id, hex);
            printf("  %3zu. %.6f  %s  %s\n", i + 1u, rep.entries[i].residual, hex, rep.entries[i].text);
        }
    }

    lp_model_diff_free(&rep);
    return 0;
}

int cmd_model(int argc, char **argv){
    setlocale(LC_NUMERIC, "en_US.UTF-8");
    if (argc >= 2 && !strcmp(argv[1], "diff")) return cmd_model_diff(argc, argv);
    if (argc < 2) {
        fprintf(stderr, "usage: laplace model <model_dir_or_gguf | diff A B> [-d conninfo] [--ingest] [--export out.gguf] [--witness name] [--layers N] [--z zmin] [--cap K] [--sample word ...]\n");
        return 2;
    }
    const char *dir = argv[1], *conninfo = laplace_db(), *wname = NULL, *export_path = NULL;
    int layers = -1, do_ingest = 0; float zmin = 0.0f; uint32_t cap = 64; const char *samples[16]; int nsamp = 0;
    for (int a = 2; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--ingest")) do_ingest = 1;
        else if (!strcmp(argv[a], "--export") && a + 1 < argc) export_path = argv[++a];
        else if (!strcmp(argv[a], "--witness") && a + 1 < argc) wname = argv[++a];
        else if (!strcmp(argv[a], "--layers") && a + 1 < argc) layers = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--z") && a + 1 < argc) zmin = (float)atof(argv[++a]);
        else if (!strcmp(argv[a], "--cap") && a + 1 < argc) cap = (uint32_t)atoi(argv[++a]);
        else if (!strcmp(argv[a], "--sample")) {
            while (a + 1 < argc && argv[a + 1][0] != '-' && nsamp < 16) samples[nsamp++] = argv[++a];
        } else {
            fprintf(stderr, "laplace model: unrecognized option '%s'\n", argv[a]);
            return 2;
        }
    }
    if (!nsamp) { static const char *d[] = { "king", "dog", "Paris", "happy", "run" }; for (int i = 0; i < 5; i++) samples[nsamp++] = d[i]; }
    V = NULL; NV = 0; nsample = 0;
    FLOPS_TOTAL = 0; SECS_TOTAL = 0; KEPT_TOTAL = 0; ROWS_TOTAL = 0;

    double T = now(), t = now();
    if (!lp_mkl_reproducible()) { fprintf(stderr, "laplace model: MKL refused reproducible mode (CNR AVX2, strict)\n"); return 1; }
    tier0_open(NULL);
    lp_text *tx = lp_text_new(T0);
    if (do_ingest) { table_init(); ctx_open(1); }
    printf("laplace model %s\ncpu: %s; MKL threads %d\n", dir, lp_cpu_describe(lp_cpu_features()), mkl_get_max_threads());

    Ckpt ckpt = ckpt_open(dir);
    size_t D = 0, NH = 0, NKV = 0, NL = 0, FF = 0, HD = 0; double eps = 1e-5;
    if (read_ckpt_geometry(&ckpt, dir, &D, &NH, &NKV, &NL, &FF, &HD, &eps) != 0) {
        fprintf(stderr, "%s: missing model geometry\n", dir);
        ckpt_close(&ckpt); lp_text_free(tx); return 1;
    }
    size_t QDIM = NH * HD;
    if (layers < 0 || (size_t)layers > NL) layers = (int)NL;

    Ref vocab_trunk = { 0 };
    V = load_vocab(&ckpt, dir, tx, do_ingest, &NV, &vocab_trunk);
    size_t ntext = 0, nbyte = 0, nspec = 0;
    for (size_t i = 0; i < NV; i++) {
        if (!V[i].text) continue;
        if (V[i].kind == 0) ntext++;
        else if (V[i].kind == 1) nbyte++;
        else nspec++;
    }
    for (int q = 0; q < nsamp; q++) {
        const char *want = samples[q][0] == ' ' ? samples[q] + 1 : samples[q];
        for (size_t i = 0; i < NV; i++) if (V[i].text && V[i].kind == 0 && !strcmp(V[i].text, want)) { sample_rows[nsample++] = (int)i; break; }
    }

    Tensor te = ckpt_get(&ckpt, "model.embed_tokens.weight");
    Tensor tu_tmp;
    int has_lm_head = ckpt_find_tensor(&ckpt, "lm_head.weight", &tu_tmp);
    Tensor tu = has_lm_head ? tu_tmp : te;
    Tensor tn = ckpt_get(&ckpt, "model.norm.weight");
    float *E = decode_f32(&te), *U = decode_f32(&tu), *gf = decode_f32(&tn);
    size_t NT = te.shape[0];
    printf("config: hidden %zu, heads %zu (kv %zu, dim %zu), layers %zu (running %d), ffn %zu; vocabulary %zu: text %zu, byte %zu, special %zu; calibration %s\n",
           D, NH, NKV, HD, NL, layers, FF, NV, ntext, nbyte, nspec, zmin > 0.0f ? "explicit" : "empirical-two-sided");
    printf("loaded embeddings and unembedding (%s, %s) in %.2f s\n\n", lp_dtype_name(te.dtype), has_lm_head ? "untied" : "tied", now() - t);

    File mf; memset(&mf, 0, sizeof mf);
    Ref *crecs = NULL; size_t ncrecs = 0, ccap = 0;
    if (!wname || !*wname) {
        const char *sl = strrchr(dir, '/'), *bs = strrchr(dir, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
        wname = (sl && sl[1]) ? sl + 1 : dir;
    }
    if (do_ingest) {
        const lp_trust_class *tc = lp_trust_class_named("AIModelProbe");
        mf.path = dir; mf.witness = text_ref(CTX[0], (const uint8_t *)wname, strlen(wname)); mf.trust = tc ? tc->prior : 0.50;
        ccap = (size_t)layers * (2u * NH + 2u) + 16u; crecs = malloc(sizeof(Ref) * ccap);
        if (vocab_trunk.tier) crecs[ncrecs++] = vocab_trunk;
        Ref cf[6];
        cf[0] = record_scalar_fact(&mf, mf.witness, "hidden_size", D);
        cf[1] = record_scalar_fact(&mf, mf.witness, "num_attention_heads", NH);
        cf[2] = record_scalar_fact(&mf, mf.witness, "num_key_value_heads", NKV);
        cf[3] = record_scalar_fact(&mf, mf.witness, "num_hidden_layers", NL);
        cf[4] = record_scalar_fact(&mf, mf.witness, "intermediate_size", FF);
        cf[5] = record_scalar_fact(&mf, mf.witness, "vocab_size", NT);
        crecs[ncrecs++] = said_record(blocks_of(cf, 6));
    }

    size_t hcap = NT * cap;
    lp_rowsig_hit *hits = malloc(sizeof(lp_rowsig_hit) * hcap);
    lp_rowsig_hit *nhits = malloc(sizeof(lp_rowsig_hit) * hcap);
    lp_rowsig_stats pst, nst;
    TwoSidedCal cal;
    size_t nneg = 0;

    AssimExport aexp; memset(&aexp, 0, sizeof aexp);
    size_t n_exp_layers = layers > 0 ? (size_t)layers : 1u;
    if (export_path) {
        aexp.head_planes = calloc(n_exp_layers * NH, sizeof(size_t));
        aexp.ffn_planes = calloc(n_exp_layers, sizeof(size_t));
        (void)assim_export_plane(&aexp, LP_MOLD_PLANE_METRIC, "metric:embed");
        aexp.lm_plane = assim_export_plane(&aexp, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
    }
    File *mfp = do_ingest ? &mf : NULL;

    float *X = malloc(sizeof(float) * NT * D), *Enorm = malloc(sizeof(float) * NT * D);
    float *H = malloc(sizeof(float) * NT * D), *Ug = malloc(sizeof(float) * NT * D);
    memcpy(H, E, sizeof(float) * NT * D);
    memcpy(Enorm, E, sizeof(float) * NT * D);
    unit_rows(Enorm, NT, D);
    #pragma omp parallel for
    for (size_t i = 0; i < NT; i++) for (size_t k = 0; k < D; k++) Ug[i * D + k] = U[i * D + k] * gf[k];

    printf("== circuits (empirically calibrated two-sided significance + lp_gram_schmidt orthonormal factor bases)\n");
    memcpy(X, Enorm, sizeof(float) * NT * D);
    t = now();
    size_t nh = rowsig_calibrated(X, NT, X, NT, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
    report("embed", &pst, &nst, &cal, now() - t, hits, nh, nhits, nneg, 1);
    if (do_ingest || export_path) {
        AssimPlane *ep = export_path ? &aexp.planes[assim_export_plane(&aexp, LP_MOLD_PLANE_METRIC, "metric:embed")] : NULL;
        Ref r = record_circuit_polarity(mfp, "embed", -1, -1, hits, nh, nhits, nneg, &cal, NULL, 0, ep);
        if (do_ingest && (nh || nneg)) crecs[ncrecs++] = r;
    }

    rmsnorm_rows(E, X, NT, D, NULL, eps);
    t = now();
    nh = rowsig_calibrated(X, NT, Ug, NT, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
    report("direct", &pst, &nst, &cal, now() - t, hits, nh, nhits, nneg, 1);
    if (do_ingest || export_path) {
        AssimPlane *ep = export_path ? &aexp.planes[aexp.lm_plane] : NULL;
        Ref r = record_circuit_polarity(mfp, "direct", -1, -1, hits, nh, nhits, nneg, &cal, NULL, 0, ep);
        if (do_ingest && (nh || nneg)) crecs[ncrecs++] = r;
    }

    float *Q = malloc(sizeof(float) * NT * (QDIM > FF ? QDIM : FF));
    float *K = malloc(sizeof(float) * NT * NKV * HD), *Vv = malloc(sizeof(float) * NT * NKV * HD);
    float *Ah = malloc(sizeof(float) * NT * HD), *Bh = malloc(sizeof(float) * NT * HD), *Mh = malloc(sizeof(float) * NT * HD);
    float *Wo_h = malloc(sizeof(float) * D * HD), *Wo_ht = malloc(sizeof(float) * HD * D);
    float *Vfull = malloc(sizeof(float) * NT * QDIM), *Oproj = malloc(sizeof(float) * NT * D);

    for (int L = 0; L < layers; L++) {
        char nm[256], cname[64], ptag[64];
        double tl = now();
        snprintf(nm, sizeof nm, "model.layers.%d.input_layernorm.weight", L); Tensor tg = ckpt_get(&ckpt, nm); float *g = decode_f32(&tg);
        rmsnorm_rows(H, X, NT, D, g, eps); free(g);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.q_proj.weight", L); Tensor tq = ckpt_get(&ckpt, nm); float *Wq = decode_f32(&tq);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.k_proj.weight", L); Tensor tk = ckpt_get(&ckpt, nm); float *Wk = decode_f32(&tk);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.v_proj.weight", L); Tensor tv = ckpt_get(&ckpt, nm); float *Wv = decode_f32(&tv);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.o_proj.weight", L); Tensor to = ckpt_get(&ckpt, nm); float *Wo = decode_f32(&to);
        mm_abt(X, Wq, Q, NT, QDIM, D); mm_abt(X, Wk, K, NT, NKV * HD, D); mm_abt(X, Wv, Vv, NT, NKV * HD, D);
        double tproj = now() - tl; uint64_t a4q = 0, a4o = 0, rq = 0; double sq = 0, so = 0, fq = 0, fo = 0;

        for (size_t h = 0; h < NH; h++) {
            size_t kv = h / (NH / NKV);
            cols(Q, NT, QDIM, h * HD, HD, Ah); cols(K, NT, NKV * HD, kv * HD, HD, Bh);
            t = now();
            nh = rowsig_calibrated(Ah, NT, Bh, NT, HD, 1.0f / sqrtf((float)HD), zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            double dt = now() - t;
            sq += dt; fq += pst.flops + nst.flops; a4q += pst.above[1] + nst.above[1]; rq += pst.rows;
            snprintf(cname, sizeof cname, "L%d.H%zu.qk", L, h);
            if (L == 0 && h < 2) { report(cname, &pst, &nst, &cal, dt, hits, nh, nhits, nneg, 1); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= dt; }

            size_t exp_hp = 0;
            if (export_path) {
                snprintf(ptag, sizeof ptag, "relation:L%d.H%zu", L, h);
                exp_hp = assim_export_plane(&aexp, LP_MOLD_PLANE_RELATION, ptag);
                aexp.head_planes[(size_t)L * NH + h] = exp_hp;
            }
            if ((do_ingest || export_path) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = do_ingest ? build_orthonormal_factor_trajectories(Wq + h * HD * D, HD, D, Enorm, NT, ftrajs, 4u) : 0u;
                AssimPlane *ep = export_path ? &aexp.planes[exp_hp] : NULL;
                Ref r = record_circuit_polarity(mfp, "qk", L, (int)h, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest) crecs[ncrecs++] = r;
            }

            cols(Vv, NT, NKV * HD, kv * HD, HD, Ah); cols(Wo, D, QDIM, h * HD, HD, Wo_h);
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (MKL_INT)NT, (MKL_INT)HD, (MKL_INT)D, 1.0f, Ug, (MKL_INT)D, Wo_h, (MKL_INT)HD, 0.0f, Mh, (MKL_INT)HD);
            t = now();
            nh = rowsig_calibrated(Ah, NT, Mh, NT, HD, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            dt = now() - t;
            so += dt; fo += pst.flops + nst.flops; a4o += pst.above[1] + nst.above[1];
            snprintf(cname, sizeof cname, "L%d.H%zu.ov", L, h);
            if (L == 0 && h < 2) { report(cname, &pst, &nst, &cal, dt, hits, nh, nhits, nneg, 1); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= dt; }
            if ((do_ingest || export_path) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = 0u;
                if (do_ingest) {
                    for (size_t r0 = 0; r0 < HD; r0++) for (size_t c0 = 0; c0 < D; c0++) Wo_ht[r0 * D + c0] = Wo_h[c0 * HD + r0];
                    nf = build_orthonormal_factor_trajectories(Wo_ht, HD, D, Enorm, NT, ftrajs, 4u);
                }
                AssimPlane *ep = export_path ? &aexp.planes[exp_hp] : NULL;
                Ref r = record_circuit_polarity(mfp, "ov", L, (int)h, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest) crecs[ncrecs++] = r;
            }
            #pragma omp parallel for
            for (size_t i = 0; i < NT; i++) memcpy(Vfull + i * QDIM + h * HD, Ah + i * HD, HD * sizeof(float));
        }
        mm_abt(Vfull, Wo, Oproj, NT, D, QDIM);
        #pragma omp parallel for
        for (size_t i = 0; i < NT * D; i++) H[i] += Oproj[i];
        FLOPS_TOTAL += fq + fo; SECS_TOTAL += sq + so;
        free(Wq); free(Wk); free(Wv); free(Wo);

        snprintf(nm, sizeof nm, "model.layers.%d.mlp.down_proj.weight", L); Tensor td = ckpt_get(&ckpt, nm); float *Wd = decode_f32(&td);
        snprintf(nm, sizeof nm, "model.layers.%d.post_attention_layernorm.weight", L);
        char ng_nm[256], nu_nm[256];
        snprintf(ng_nm, sizeof ng_nm, "model.layers.%d.mlp.gate_proj.weight", L);
        snprintf(nu_nm, sizeof nu_nm, "model.layers.%d.mlp.up_proj.weight", L);
        Tensor tpn, twg, twu;
        double sf = 0.0;
        memset(&pst, 0, sizeof pst); memset(&nst, 0, sizeof nst);
        if (ckpt_find_tensor(&ckpt, nm, &tpn) && ckpt_find_tensor(&ckpt, ng_nm, &twg) && ckpt_find_tensor(&ckpt, nu_nm, &twu)) {
            float *g_post = decode_f32(&tpn), *Wg = decode_f32(&twg), *Wu = decode_f32(&twu);
            rmsnorm_rows(H, X, NT, D, g_post, eps); free(g_post);
            ffn_connected(X, Wg, Wu, Wd, Q, NT, D, FF);
            #pragma omp parallel for
            for (size_t i = 0; i < NT * D; i++) H[i] += Q[i];
            t = now();
            nh = rowsig_calibrated(Q, NT, Ug, NT, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            sf = now() - t;
            FLOPS_TOTAL += pst.flops + nst.flops; SECS_TOTAL += sf;
            snprintf(cname, sizeof cname, "L%d.ffn", L);
            if (L == 0) { report(cname, &pst, &nst, &cal, sf, hits, nh, nhits, nneg, 1); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= sf; }
            size_t exp_fp = 0;
            if (export_path) {
                snprintf(ptag, sizeof ptag, "relation:L%d.ffn", L);
                exp_fp = assim_export_plane(&aexp, LP_MOLD_PLANE_RELATION, ptag);
                aexp.ffn_planes[(size_t)L] = exp_fp;
            }
            if ((do_ingest || export_path) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = do_ingest ? build_orthonormal_factor_trajectories(Wu, FF, D, Enorm, NT, ftrajs, 4u) : 0u;
                AssimPlane *ep = export_path ? &aexp.planes[exp_fp] : NULL;
                Ref r = record_circuit_polarity(mfp, "ffn", L, -1, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest) crecs[ncrecs++] = r;
            }
            free(Wg); free(Wu);
        }
        free(Wd);
        printf("  layer %-2d  projections %5.2f s | %zu heads qk %6.2f s, ov %6.2f s: per row |z|>=4 %.2f (qk) %.2f (ov) | ffn %zu %5.2f s | %.1f s\n",
               L, tproj, NH, sq, so, rq ? (double)a4q / rq : 0.0, rq ? (double)a4o / rq : 0.0, FF, sf, now() - tl);
        fflush(stdout);
    }
    printf("\n== total: %.1f s wall, kernel %.1f s at %.1f GFLOP/s (%.1f TFLOP)\n",
           now() - T, SECS_TOTAL, SECS_TOTAL > 0 ? FLOPS_TOTAL / SECS_TOTAL / 1e9 : 0.0, FLOPS_TOTAL / 1e12);

    if (do_ingest) {
        double ti = now();
        Ref body = ncrecs ? blocks_of(crecs, ncrecs) : mf.witness;
        Ref tp[2] = { said_metadata(mf.witness), body };
        mf.trunk = compose(tp, 2, ref_above(tp, 2));
        mf.file = mf.trunk; mf.has_file = 1;
        Fold *fold = fold_new(); fold_events(fold, &mf, 1);
        LoadStats ls = { 0 };
        LoadWitness lw = { .id = mf.trunk.id, .trust = mf.trust };
        int rc_ = load(conninfo, 2, &mf, 1, &ls); fold_free(fold);
        if (rc_ || load_register(conninfo, 2, &lw, 1, &mf, 1) || merge(conninfo, 2, &ls)) {
            free(crecs); free(mf.ev.e);
            assim_export_free(&aexp);
            ckpt_close(&ckpt);
            for (size_t i = 0; i < NV; i++) free(V[i].text);
            free(V); V = NULL; NV = 0;
            lp_text_free(tx);
            return 1;
        }
        char wid[33]; lp_id_hex(&mf.trunk.id, wid);
        printf("ingested witness %s (%s, trust %.2f): %zu claims attested, %llu entities new, raw_weight_bytes_retained = 0   (%.2f s)\n",
               wid, wname, mf.trust, mf.ev.n, (unsigned long long)ls.ent_rows, now() - ti);
        free(crecs); free(mf.ev.e);
    }

    int export_rc = 0;
    if (export_path) {
        const char **tok_strs = calloc(NV, sizeof(char *));
        lp_id *tok_ids = calloc(NV, sizeof(lp_id));
        for (size_t i = 0; i < NV; i++) {
            tok_strs[i] = V[i].text ? V[i].text : "<unk>";
            tok_ids[i] = V[i].id;
        }
        size_t max_pe = 1u;
        for (size_t p = 0; p < aexp.n_planes; p++) if (aexp.planes[p].n > max_pe) max_pe = aexp.planes[p].n;
        const char **ew = malloc(sizeof(char *) * max_pe);
        for (size_t i = 0; i < max_pe; i++) ew[i] = wname;

        LpMoldPlane *mplanes = calloc(aexp.n_planes ? aexp.n_planes : 1u, sizeof(LpMoldPlane));
        for (size_t p = 0; p < aexp.n_planes; p++) {
            mplanes[p].kind = aexp.planes[p].kind;
            mplanes[p].tag = aexp.planes[p].tag;
            mplanes[p].n_edges = aexp.planes[p].n;
            mplanes[p].rows = aexp.planes[p].rows;
            mplanes[p].cols = aexp.planes[p].cols;
            mplanes[p].weights = aexp.planes[p].weights;
            mplanes[p].witnesses = ew;
            mplanes[p].lineages = ew;
        }
        LpMoldLayerSpec *lspecs = calloc(n_exp_layers, sizeof(LpMoldLayerSpec));
        for (size_t L = 0; L < n_exp_layers; L++) {
            lspecs[L].n_heads = NH;
            lspecs[L].n_kv_heads = NKV;
            lspecs[L].head_planes = aexp.head_planes + L * NH;
            lspecs[L].ffn_plane = aexp.ffn_planes[L];
        }
        size_t el = strlen(export_path);
        int fmt = (el > 12u && !strcasecmp(export_path + el - 12u, ".safetensors")) ? 1 : 0;
        LpMoldSpec sp = {
            .name = wname,
            .out_path = export_path,
            .n_vocab = NV,
            .tokens = tok_strs,
            .token_ids = tok_ids,
            .bos_id = 0,
            .eos_id = NV > 1 ? 1 : 0,
            .hidden_dim = D,
            .n_layers = n_exp_layers,
            .n_heads = NH,
            .n_kv_heads = NKV,
            .ffn_dim = FF,
            .rms_eps = eps,
            .rope_base = 10000.0,
            .f16_weights = 0,
            .format = fmt,
            .n_planes = aexp.n_planes,
            .planes = mplanes,
            .layer_specs = lspecs,
            .lm_head_plane = aexp.lm_plane
        };
        export_rc = lp_mold_export(&sp);
        free(lspecs); free(mplanes); free((void *)ew);
        free(tok_ids); free((void *)tok_strs);
    }

    assim_export_free(&aexp);
    ckpt_close(&ckpt);
    for (size_t i = 0; i < NV; i++) free(V[i].text);
    free(V); V = NULL; NV = 0; nsample = 0;
    lp_text_free(tx);
    free(Q); free(K); free(Vv); free(Ah); free(Bh); free(Mh); free(Wo_h); free(Wo_ht); free(Vfull); free(Oproj);
    free(hits); free(nhits); free(X); free(Enorm); free(H); free(Ug); free(E); free(U); free(gf);
    return export_rc;
}
