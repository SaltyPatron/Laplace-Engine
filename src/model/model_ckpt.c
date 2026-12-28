/* Checkpoint loader (GGUF & single/sharded SafeTensors), vocabulary piece decoding, and MKL/Gram-Schmidt tensor helpers. */
#include "model_internal.h"
#include "mold_profile.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>

char *lp_model_slurp(const char *path, size_t *len){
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

int lp_model_ckpt_open_checked(const char *path, Ckpt *out){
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
    size_t len = 0; out->idx_buf = lp_model_slurp(idxp, &len);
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

Ckpt lp_model_ckpt_open(const char *path){
    Ckpt c;
    if (lp_model_ckpt_open_checked(path, &c) != 0) exit(1);
    return c;
}

void lp_model_ckpt_close(Ckpt *c){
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

int lp_model_ckpt_find_tensor(Ckpt *c, const char *hf_name, Tensor *out){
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
        sh = st_open_shard(c, file, 0);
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

Tensor lp_model_ckpt_get(Ckpt *c, const char *hf_name){
    Tensor t;
    if (!lp_model_ckpt_find_tensor(c, hf_name, &t)) {
        fprintf(stderr, "tensor %s missing\n", hf_name);
        exit(1);
    }
    return t;
}

float *lp_model_decode_f32(const Tensor *t){
    float *o = malloc(sizeof(float) * (t->n_elements ? t->n_elements : 1u));
    if (!o) { perror("malloc"); exit(1); }
    if (lp_tensor_decode_f32(t->data, t->n_elements, t->dtype, o) != 0) {
        fprintf(stderr, "tensor dtype %s decode failed\n", lp_dtype_name(t->dtype));
        exit(1);
    }
    return o;
}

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
Ref lp_model_blocks_of(Ref *r, size_t n){
    if (n == 1) return r[0];
    if (n <= M_BLOCK) return m_block(r, n);
    Ref *up = malloc(sizeof(Ref) * n);
    size_t m = 0, from = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t b; memcpy(&b, r[i].id.b + 8, 8);
        if ((b & (M_BLOCK - 1)) == 0 || i == n - 1) { up[m++] = m_block(r + from, i - from + 1); from = i + 1; }
    }
    Ref out = m == n ? m_block(r, n) : lp_model_blocks_of(up, m);
    free(up);
    return out;
}

static int gpt2_bpe_unicode_to_byte(uint32_t cp){
    if ((cp >= 0x21u && cp <= 0x7Eu) || (cp >= 0xA1u && cp <= 0xACu) || (cp >= 0xAEu && cp <= 0xFFu)) return (int)cp;
    if (cp < 0x100u || cp > 0x143u) return -1;
    uint32_t idx = cp - 0x100u;
    if (idx <= 0x20u) return (int)idx;
    if (idx <= 0x42u) return (int)(0x7Fu + (idx - 0x21u));
    return 0xAD;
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
            if (w > 1u && raw[0] == ' ') memmove(raw, raw + 1u, w);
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

Tok *lp_model_load_vocab(const Ckpt *c, const char *dir, lp_text *tx, int do_ingest, size_t *nv, Ref *vocab_trunk){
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
            if (is_hex_byte_tok(s, L)) { t[i].text = strndup(s, L); t[i].kind = 1; continue; }
            if (is_special_bracket_tok(s, L)) { t[i].text = strndup(s, L); t[i].kind = 2; continue; }
            int raw_byte = 0;
            t[i].text = lp_model_decode_vocab_piece(s, L, is_gpt2, &raw_byte);
            if (raw_byte) t[i].kind = 1;
            else if (!t[i].text || !t[i].text[0]) t[i].kind = 2;
            else token_id(tx, t[i].text, strlen(t[i].text), do_ingest, &t[i].id, &t[i].ref);
        }
    } else {
        char p[4096]; snprintf(p, sizeof p, "%s/tokenizer.json", dir); size_t len = 0; char *b = lp_model_slurp(p, &len);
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
            if (is_hex_byte_tok(s, L)) { t[id].text = strndup(s, L); t[id].kind = 1; continue; }
            if (is_special_bracket_tok(s, L)) { t[id].text = strndup(s, L); t[id].kind = 2; continue; }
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
        *vocab_trunk = nvr ? lp_model_blocks_of(vr, nvr) : (Ref){ 0 };
        free(vr);
    }
    return t;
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

int lp_model_read_ckpt_geometry(Ckpt *ckpt, const char *dir,
                                size_t *D, size_t *NH, size_t *NKV, size_t *NL, size_t *FF, size_t *HD, double *eps, double *rope){
    *D = *NH = *NKV = *NL = *FF = *HD = 0;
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
        *eps = gguf_arch_f64(ckpt->gguf, abuf, "attention.layer_norm_rms_epsilon", MOLD_PROFILE_RMS_NORM_EPS);
        *rope = gguf_arch_f64(ckpt->gguf, abuf, "rope.freq_base", MOLD_PROFILE_ROPE_THETA);
    } else {
        char p[4096]; size_t len = 0;
        snprintf(p, sizeof p, "%s/config.json", ckpt->dir[0] ? ckpt->dir : dir);
        char *cb = lp_model_slurp(p, &len);
        if (!cb) { perror(p); return -1; }
        lp_json *cfg = lp_json_parse(cb, len);
        if (!cfg) { fprintf(stderr, "%s: malformed\n", p); free(cb); return -1; }
        *D = (size_t)jnum(cfg, LP_JSON_ROOT, "hidden_size", 0);
        *NH = (size_t)jnum(cfg, LP_JSON_ROOT, "num_attention_heads", 0);
        *NKV = (size_t)jnum(cfg, LP_JSON_ROOT, "num_key_value_heads", (double)*NH);
        *NL = (size_t)jnum(cfg, LP_JSON_ROOT, "num_hidden_layers", 0);
        *FF = (size_t)jnum(cfg, LP_JSON_ROOT, "intermediate_size", 0);
        *HD = (size_t)jnum(cfg, LP_JSON_ROOT, "head_dim", 0);
        *eps = jnum(cfg, LP_JSON_ROOT, "rms_norm_eps", MOLD_PROFILE_RMS_NORM_EPS);
        *rope = jnum(cfg, LP_JSON_ROOT, "rope_theta", MOLD_PROFILE_ROPE_THETA);
        lp_json_free(cfg);
        free(cb);
    }
    if (!*NH || !*D || !isfinite(*eps) || *eps<=0 || !isfinite(*rope) || *rope<=0) return -1;
    if (!*HD) *HD = *D / *NH;
    return 0;
}

void lp_model_rmsnorm_rows(const float *x, float *y, size_t m, size_t d, const float *g, double eps){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) {
        const float *r = x + i * d; float *o = y + i * d; double s = 0;
        for (size_t k = 0; k < d; k++) s += (double)r[k] * r[k];
        float inv = (float)(1.0 / sqrt(s / (double)d + eps));
        for (size_t k = 0; k < d; k++) o[k] = r[k] * inv * (g ? g[k] : 1.0f);
    }
}

void lp_model_unit_rows(float *x, size_t m, size_t d){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) {
        double s = 0;
        for (size_t k = 0; k < d; k++) s += (double)x[i * d + k] * x[i * d + k];
        float inv = s > 0 ? (float)(1.0 / sqrt(s)) : 0.0f;
        for (size_t k = 0; k < d; k++) x[i * d + k] *= inv;
    }
}

void lp_model_mm_abt(const float *A, const float *B, float *C, size_t m, size_t n, size_t k){
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)m, (MKL_INT)n, (MKL_INT)k,
                1.0f, A, (MKL_INT)k, B, (MKL_INT)k, 0.0f, C, (MKL_INT)n);
}

void lp_model_cols(const float *src, size_t m, size_t ld, size_t c0, size_t w, float *dst){
    #pragma omp parallel for
    for (size_t i = 0; i < m; i++) memcpy(dst + i * w, src + i * ld + c0, w * sizeof(float));
}

size_t lp_model_orthonormalize_factor_basis(double *V, size_t m, size_t d){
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

void lp_model_ffn_connected(const float *X, const float *Wg, const float *Wu, const float *Wd,
                            float *Y, size_t NT, size_t D, size_t FF){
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

int lp_model_cmp_f64_asc(const void *a, const void *b){
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}
