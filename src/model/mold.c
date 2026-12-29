/* CPU Mold-a-Model Analytic Per-Layer/Per-Head Operator Compiler & GGUF/SafeTensors Exporter (Export.md §25.2-25.7). */
#include "mold_internal.h"
#include "gguf_writer.h"
#include "safetensors_writer.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>


typedef struct {
    size_t toks[MOLD_CHAIN_HORIZON + 1];
    size_t len;
    int    ends_in_eos;
} CausalChain;

void rows_rmsnorm_f32(const float *x, float *y, size_t n, size_t d, double eps);
void apply_llama_rope_f32(float *vec, size_t n_heads, size_t hd, size_t pos, double rope_base);
void propagate_sequence_layer(float *H_seq, size_t seq_len, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
                              double eps, double rope_base,
                              const float *wq, const float *wk, const float *wv, const float *wo,
                              const float *fg, const float *fu, const float *fd,
                              float *norm_buf, float *q_buf, float *k_buf, float *v_buf,
                              float *vf_buf, float *out_buf, float *g_buf, float *u_buf);
size_t lp_mold_build_causal_chains(const CompactPlane *lm_plane, size_t n, size_t bos_id, size_t eos_id,
                                   CausalChain **chains_out, size_t *total_extra_states);
void lp_mold_synthesize_readout(const LpMoldSpec *spec, const CompactPlane *lm_plane,
                                const float *X_pos1,
                                const float *X_chain, const size_t *chain_tok, const uint8_t *chain_force_eos, size_t n_chain_states,
                                size_t n, size_t D, float *head_out);
int lp_mold_emit_tensor(lp_gguf_writer *gw, lp_st_writer *sw, const char *name,
                        const uint64_t *gguf_dims, uint32_t ndim,
                        const float *f32, int use_f16);
void lp_mold_compile_layer_per_head(size_t L, size_t NL, size_t n, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
                                    size_t eos_id, double fw_lambda, const double *Xd,
                                    const CompactPlane *planes, size_t n_planes,
                                    const size_t *head_planes, size_t ffn_plane,
                                    float *wq, float *wk, float *wv, float *wo,
                                    float *fg, float *fu, float *fd);

int lp_mold_valid_geometry(const LpMoldSpec *spec){
    return spec && spec->out_path && spec->tokens && spec->n_vocab >= 4u
        && spec->hidden_dim >= 8u && spec->n_layers && spec->n_heads && spec->n_kv_heads
        && spec->ffn_dim && spec->n_heads % spec->n_kv_heads == 0
        && spec->hidden_dim % spec->n_heads == 0 && (spec->hidden_dim / spec->n_heads) % 2u == 0
        && isfinite(spec->rms_eps) && spec->rms_eps > 0.0
        && isfinite(spec->rope_base) && spec->rope_base > 0.0
        && (spec->format == 0 || spec->format == 1);
}

bool lp_mold_vocab_refs(const LpMoldSpec *spec,const lp_tier0_record *t0,uint8_t *ids16,double *anchors){
    if (!ids16 || !anchors) return false;
    lp_text *tx = NULL;
    for (size_t i = 0; i < spec->n_vocab; i++) {
        static const lp_id zero = { { 0 } };
        bool identified = spec->token_ids && !lp_id_eq(&spec->token_ids[i], &zero);
        lp_ref tr = {0};
        if (!identified || !spec->coords4d) {
            if (!tx && !(tx = lp_text_new(t0))) return false;
            const char *ts = spec->tokens[i] ? spec->tokens[i] : "";
            tr = lp_text_decompose(tx, (const uint8_t *)ts, strlen(ts), NULL, NULL);
        }
        memcpy(ids16 + i * 16u, identified ? spec->token_ids[i].b : tr.id.b, 16u);
        if (spec->coords4d) memcpy(anchors + i * 4u,spec->coords4d + i * 4u,4u*sizeof(double));
        else lp_coord_xyzm(&tr.c, anchors + i * 4u);
    }
    lp_text_free(tx);
    return true;
}

int lp_mold_export(const LpMoldSpec *spec){
    return lp_mold_export_prepared(spec,NULL);
}

int lp_mold_export_prepared(const LpMoldSpec *spec,const MoldCurves *curves){
    if (!lp_mold_valid_geometry(spec)) {
        return -1;
    }
    if (!lp_mkl_reproducible()) return -1;

    const size_t n = spec->n_vocab, D = spec->hidden_dim, NL = spec->n_layers;
    const size_t NH = spec->n_heads, NKV = spec->n_kv_heads, HD = D / NH;
    const size_t FF = spec->ffn_dim;
    const double eps = spec->rms_eps, rope_base = spec->rope_base;

    const lp_tier0_record *t0 = T0 ? T0 : lp_tier0_map(NULL);
    if (!t0) return -1;
    uint8_t *ids16 = malloc(16u * n);
    double *anchors = malloc(sizeof(double) * 4u * n);
    if (!lp_mold_vocab_refs(spec,t0,ids16,anchors)) {
        free(ids16); free(anchors);
        return -1;
    }

    size_t n_planes = (spec->n_planes > 0 && spec->planes) ? spec->n_planes : 1u;
    CompactPlane *cplanes = calloc(n_planes, sizeof(CompactPlane));
    if (spec->n_planes > 0 && spec->planes) {
        for (size_t p = 0; p < n_planes; p++) {
            const LpMoldPlane *pl = &spec->planes[p];
            cplanes[p] = lp_mold_compact_plane_from_raw(pl->kind, pl->tag, pl->rows, pl->cols, pl->weights,
                                                        pl->n_edges, n, pl->n_features);
            cplanes[p].plane_weight = (pl->plane_weight > 0.0) ? pl->plane_weight : 1.0;
        }
    } else {
        cplanes[0] = lp_mold_compact_plane_from_raw(LP_MOLD_PLANE_TRAJECTORY, "trajectory",
                                                    spec->rows, spec->cols, spec->weights,
                                                    spec->n_edges, n, n);
    }
    size_t lm_pi = (spec->lm_head_plane < n_planes) ? spec->lm_head_plane : 0u;

    char **witnesses = NULL;
    int32_t *share_bp = NULL;
    size_t n_witness = 0;
    lp_mold_compute_fisher_bp(spec, &witnesses, &share_bp, &n_witness);

    float *E = calloc(n * D, sizeof(float));
    float *X = calloc(n * D, sizeof(float));
    float *H_cal = calloc(n * D, sizeof(float));
    float *H_norm = calloc(n * D, sizeof(float));
    float *head = calloc(n * D, sizeof(float));
    size_t rank = 0;
    lp_mold_build_multiplane_embedding(spec, cplanes, n_planes, t0, n, D, anchors, E, &rank, curves);
    rows_rmsnorm_f32(E, X, n, D, eps);
    memcpy(H_cal, E, sizeof(float) * n * D);
    free(anchors);

    lp_gguf_writer *gw = NULL;
    lp_st_writer *sw = NULL;
    if (spec->format == 0) {
        gw = lp_gguf_writer_create(spec->out_path);
        if (!gw) goto fail_writers;
    } else {
        sw = lp_st_writer_create(spec->out_path);
        if (!sw) goto fail_writers;
    }

    const char *mname = (spec->name && *spec->name) ? spec->name : "laplace-molded";
    int rc = 0;

    const int is_handle_mode = (spec->mode && !strcmp(spec->mode, "handle"));
    const char *tok_scheme = is_handle_mode ? "laplace-blake3-handle-v1" : "laplace-blake3-v1";

    if (gw) {
        const char **ggml_tokens = malloc(sizeof(char *) * n);
        char **owned_tokens = calloc(n, sizeof(char *));
        float *scores = malloc(sizeof(float) * n);
        int32_t *tok_types = malloc(sizeof(int32_t) * n);
        lp_strmap *seen_tok = lp_strmap_sized(sizeof(uint8_t));
        uint32_t unk_id = (spec->bos_id != 0) ? 0u : (uint32_t)spec->eos_id;
        int found_unk = 0;
        for (size_t i = 0; i < n; i++) {
            const char *raw = (spec->tokens && spec->tokens[i] && *spec->tokens[i]) ? spec->tokens[i] : NULL;
            const char *chosen = raw;
            int is_ctrl_slot = (i == (size_t)spec->bos_id || i == (size_t)spec->eos_id
                                || (raw && (!strcmp(raw, "<s>") || !strcmp(raw, "</s>")
                                            || !strcmp(raw, "<bos>") || !strcmp(raw, "<eos>"))));
            int is_unk_slot = ((raw && !strcmp(raw, "<unk>"))
                               || (spec->bos_id != 0 && i == 0u && !is_ctrl_slot));
            if (is_handle_mode && !is_ctrl_slot && !is_unk_slot) {
                /* Pure BLAKE3-128 handle token: zero raw surface text inside checkpoint. */
                lp_id hid;
                memcpy(hid.b, ids16 + i * 16u, 16u);
                char hex[33], hbuf[40];
                lp_id_hex(&hid, hex);
                snprintf(hbuf, sizeof hbuf, "<lp:%s>", hex);
                owned_tokens[i] = strdup(hbuf);
                chosen = owned_tokens[i];
            } else if (!chosen) {
                lp_id hid;
                memcpy(hid.b, ids16 + i * 16u, 16u);
                char hex[33], hbuf[40];
                lp_id_hex(&hid, hex);
                snprintf(hbuf, sizeof hbuf, "<lp:%s>", hex);
                owned_tokens[i] = strdup(hbuf);
                chosen = owned_tokens[i];
            }
            size_t clen = strlen(chosen);
            int is_byte = (!is_handle_mode && clen == 6 && chosen[0] == '<' && chosen[1] == '0' && chosen[2] == 'x' && chosen[5] == '>');
            int is_ctrl = is_ctrl_slot;
            int is_unk = is_unk_slot;
            if (!is_handle_mode && !is_unk && !is_ctrl && !is_byte && chosen[0] != '<') {
                int has_lead = (clen >= 3 && (uint8_t)chosen[0] == 0xE2 && (uint8_t)chosen[1] == 0x96 && (uint8_t)chosen[2] == 0x81);
                size_t nspaces = 0;
                for (size_t k = 0; k < clen; k++) if (chosen[k] == ' ') nspaces++;
                if (!has_lead || nspaces > 0) {
                    char *sp = malloc(clen + (has_lead ? 0u : 3u) + nspaces * 2u + 1u);
                    size_t w = 0;
                    if (!has_lead) { sp[w++] = (char)0xE2; sp[w++] = (char)0x96; sp[w++] = (char)0x81; }
                    for (size_t k = 0; k < clen; k++) {
                        if (chosen[k] == ' ') { sp[w++] = (char)0xE2; sp[w++] = (char)0x96; sp[w++] = (char)0x81; }
                        else sp[w++] = chosen[k];
                    }
                    sp[w] = 0;
                    free(owned_tokens[i]);
                    owned_tokens[i] = sp;
                    chosen = sp;
                }
            }
            bool fresh = false;
            lp_strmap_get(seen_tok, chosen, strlen(chosen), &fresh);
            if (!fresh) {
                char uniq[96];
                snprintf(uniq, sizeof uniq, "%s#%zu", chosen, i);
                for (size_t salt = 0; ; salt++) {
                    bool ufresh = false;
                    lp_strmap_get(seen_tok, uniq, strlen(uniq), &ufresh);
                    if (ufresh) break;
                    snprintf(uniq, sizeof uniq, "<lp:%zu:%zu>", i, salt);
                }
                free(owned_tokens[i]);
                owned_tokens[i] = strdup(uniq);
                chosen = owned_tokens[i];
            }
            ggml_tokens[i] = chosen;
            if (!found_unk && !strcmp(chosen, "<unk>")) {
                unk_id = (uint32_t)i;
                found_unk = 1;
            }
            if (is_unk) { tok_types[i] = 2; scores[i] = -1000.0f; }
            else if (is_ctrl) { tok_types[i] = 3; scores[i] = 0.0f; }
            else if (is_handle_mode) { tok_types[i] = 4; scores[i] = 0.0f; } /* LLAMA_TOKEN_TYPE_USER_DEFINED: atomic handle */
            else if (is_byte) { tok_types[i] = 6; scores[i] = -100.0f; }
            else { tok_types[i] = 1; scores[i] = -1.0f - (float)i / (float)(n + 1u); }
        }
        lp_strmap_free(seen_tok);

        const char **ptags = malloc(sizeof(char *) * n_planes);
        for (size_t p = 0; p < n_planes; p++) ptags[p] = cplanes[p].tag;

        rc |= lp_gguf_writer_add_str(gw, "general.architecture", "llama");
        rc |= lp_gguf_writer_add_str(gw, "general.name", mname);
        rc |= lp_gguf_writer_add_u32(gw, "general.file_type", spec->f16_weights ? 1u : 0u);
        rc |= lp_gguf_writer_add_str(gw, "tokenizer.ggml.model", "t5");
        rc |= lp_gguf_writer_add_str_array(gw, "tokenizer.ggml.tokens", ggml_tokens, n);
        rc |= lp_gguf_writer_add_f32_array(gw, "tokenizer.ggml.scores", scores, n);
        rc |= lp_gguf_writer_add_i32_array(gw, "tokenizer.ggml.token_type", tok_types, n);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.unknown_token_id", unk_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.bos_token_id", (uint32_t)spec->bos_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.eos_token_id", (uint32_t)spec->eos_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.padding_token_id", (uint32_t)spec->eos_id);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_bos_token", 1);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_eos_token", 0);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_space_prefix", is_handle_mode ? 0 : 1);
        rc |= lp_gguf_writer_add_str(gw, "laplace.tokenizer.scheme", tok_scheme);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.vocab.size", (uint32_t)n);
        rc |= lp_gguf_writer_add_u8_array(gw, "laplace.vocab.blake3_ids", ids16, 16u * n);
        rc |= lp_gguf_writer_add_str(gw, "laplace.mold.mode", (spec->mode && *spec->mode) ? spec->mode : "auto");
        if (spec->firmware_id && *spec->firmware_id)
            rc |= lp_gguf_writer_add_str(gw, "laplace.mold.firmware_id", spec->firmware_id);
        if (spec->firmware_name && *spec->firmware_name)
            rc |= lp_gguf_writer_add_str(gw, "laplace.mold.firmware_name", spec->firmware_name);
        rc |= lp_gguf_writer_add_str_array(gw, "laplace.mold.planes", ptags, n_planes);
        rc |= lp_gguf_writer_add_str(gw, "laplace.mold.lm_head_plane", cplanes[lm_pi].tag);
        free(ptags);
        for (size_t i = 0; i < n; i++) free(owned_tokens[i]);
        free(owned_tokens); free(ggml_tokens); free(scores); free(tok_types);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.embedding_rank", (uint32_t)rank);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.fisher_total_bp", 10000u);
        rc |= lp_gguf_writer_add_str_array(gw, "laplace.mold.witnesses", (const char *const *)witnesses, n_witness);
        rc |= lp_gguf_writer_add_i32_array(gw, "laplace.mold.share_bp", share_bp, n_witness);
        rc |= lp_gguf_writer_add_u64(gw, "laplace.mold.raw_weight_bytes_retained", 0u);
        rc |= lp_gguf_writer_add_bool(gw, "laplace.mold.tied_embeddings", spec->tied_embeddings ? 1 : 0);
        rc |= lp_gguf_writer_add_u32(gw, "llama.vocab_size", (uint32_t)n);
        rc |= lp_gguf_writer_add_u32(gw, "llama.embedding_length", (uint32_t)D);
        rc |= lp_gguf_writer_add_u32(gw, "llama.block_count", (uint32_t)NL);
        rc |= lp_gguf_writer_add_u32(gw, "llama.attention.head_count", (uint32_t)NH);
        rc |= lp_gguf_writer_add_u32(gw, "llama.attention.head_count_kv", (uint32_t)NKV);
        rc |= lp_gguf_writer_add_u32(gw, "llama.feed_forward_length", (uint32_t)FF);
        rc |= lp_gguf_writer_add_u32(gw, "llama.context_length", 2048u);
        rc |= lp_gguf_writer_add_u32(gw, "llama.rope.dimension_count", (uint32_t)HD);
        rc |= lp_gguf_writer_add_f32(gw, "llama.rope.freq_base", (float)rope_base);
        rc |= lp_gguf_writer_add_f32(gw, "llama.attention.layer_norm_rms_epsilon", (float)eps);
    } else if (sw) {
        char numbuf[64];
        rc |= lp_st_writer_add_meta(sw, "format", "pt");
        rc |= lp_st_writer_add_meta(sw, "general.architecture", "llama");
        rc |= lp_st_writer_add_meta(sw, "general.name", mname);
        rc |= lp_st_writer_add_meta(sw, "laplace.tokenizer.scheme", tok_scheme);
        snprintf(numbuf, sizeof numbuf, "%zu", n);
        rc |= lp_st_writer_add_meta(sw, "laplace.vocab.size", numbuf);
        snprintf(numbuf, sizeof numbuf, "%zu", rank);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.embedding_rank", numbuf);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.fisher_total_bp", "10000");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.raw_weight_bytes_retained", "0");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.tied_embeddings", spec->tied_embeddings ? "true" : "false");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.mode", (spec->mode && *spec->mode) ? spec->mode : "auto");
        if (spec->firmware_id && *spec->firmware_id)
            rc |= lp_st_writer_add_meta(sw, "laplace.mold.firmware_id", spec->firmware_id);
        if (spec->firmware_name && *spec->firmware_name)
            rc |= lp_st_writer_add_meta(sw, "laplace.mold.firmware_name", spec->firmware_name);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.lm_head_plane", cplanes[lm_pi].tag);

        size_t wlen_est = 16;
        for (size_t i = 0; i < n_witness; i++) wlen_est += strlen(witnesses[i]) + 24u;
        char *wlist = calloc(1, wlen_est), *slist = calloc(1, n_witness * 24u + 16u);
        for (size_t i = 0; i < n_witness; i++) {
            if (i > 0) { strcat(wlist, ","); strcat(slist, ","); }
            strcat(wlist, witnesses[i]);
            char sb[24]; snprintf(sb, sizeof sb, "%d", share_bp[i]);
            strcat(slist, sb);
        }
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.witnesses", wlist);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.share_bp", slist);
        free(wlist); free(slist);
    }

    uint64_t emb_dims[2] = { (uint64_t)D, (uint64_t)n };
    rc |= lp_mold_emit_tensor(gw, sw, gw ? "token_embd.weight" : "model.embed_tokens.weight",
                      emb_dims, 2, E, spec->f16_weights);

    size_t bos_idx = ((size_t)spec->bos_id < n) ? (size_t)spec->bos_id : 0u;
    size_t eos_idx = ((size_t)spec->eos_id < n) ? (size_t)spec->eos_id : 0u;

    CausalChain *chains = NULL;
    size_t n_extra_states = 0;
    size_t n_chains = lp_mold_build_causal_chains(&cplanes[lm_pi], n, bos_idx, eos_idx, &chains, &n_extra_states);
    size_t seq_stride = MOLD_CHAIN_HORIZON + 1u;
    float *H_seqs = n_chains ? calloc(n_chains * seq_stride * D, sizeof(float)) : NULL;
    for (size_t ci = 0; ci < n_chains; ci++) {
        for (size_t p = 0; p <= chains[ci].len; p++) {
            memcpy(H_seqs + (ci * seq_stride + p) * D, E + chains[ci].toks[p] * D, sizeof(float) * D);
        }
    }

    double *Xd = malloc(sizeof(double) * n * D);
    float *ones = malloc(sizeof(float) * D);
    for (size_t c = 0; c < D; c++) ones[c] = 1.0f;

    size_t qdim = NH * HD, kdim = NKV * HD;
    float *wq = calloc(qdim * D, sizeof(float));
    float *wk = calloc(kdim * D, sizeof(float));
    float *wv = calloc(kdim * D, sizeof(float));
    float *wo = calloc(D * qdim, sizeof(float));
    float *fg = calloc(FF * D, sizeof(float));
    float *fu = calloc(FF * D, sizeof(float));
    float *fd = calloc(D * FF, sizeof(float));
    float *cal_q = malloc(sizeof(float) * n * qdim);
    float *cal_k = malloc(sizeof(float) * n * kdim);
    float *cal_v = malloc(sizeof(float) * n * kdim);
    float *cal_vfull = malloc(sizeof(float) * n * qdim);
    float *cal_out = malloc(sizeof(float) * n * D);
    float *cal_g = malloc(sizeof(float) * n * FF);
    float *cal_u = malloc(sizeof(float) * n * FF);
    float *h_bos = malloc(sizeof(float) * D);
    float *h_bos_norm = malloc(sizeof(float) * D);
    float *k_bos = malloc(sizeof(float) * kdim);
    float *v_bos = malloc(sizeof(float) * kdim);
    float *v_bos_full = malloc(sizeof(float) * qdim);
    float *bos_out = malloc(sizeof(float) * D);
    float *bos_g = malloc(sizeof(float) * FF);
    float *bos_u = malloc(sizeof(float) * FF);
    memcpy(h_bos, E + bos_idx * D, sizeof(float) * D);

    float *seq_norm = n_chains ? malloc(sizeof(float) * seq_stride * D) : NULL;
    float *seq_q = n_chains ? malloc(sizeof(float) * seq_stride * qdim) : NULL;
    float *seq_k = n_chains ? malloc(sizeof(float) * seq_stride * kdim) : NULL;
    float *seq_v = n_chains ? malloc(sizeof(float) * seq_stride * kdim) : NULL;
    float *seq_vf = n_chains ? malloc(sizeof(float) * seq_stride * qdim) : NULL;
    float *seq_out = n_chains ? malloc(sizeof(float) * seq_stride * D) : NULL;
    float *seq_g = n_chains ? malloc(sizeof(float) * seq_stride * FF) : NULL;
    float *seq_u = n_chains ? malloc(sizeof(float) * seq_stride * FF) : NULL;

    for (size_t L = 0; L < NL; L++) {
        rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
        for (size_t i = 0; i < n * D; i++) Xd[i] = (double)H_norm[i];

        const size_t *hp = (spec->layer_specs && spec->layer_specs[L].head_planes) ? spec->layer_specs[L].head_planes : NULL;
        size_t fp = spec->layer_specs ? spec->layer_specs[L].ffn_plane : (L + 1u == NL ? lm_pi : (L % n_planes));

        lp_mold_compile_layer_per_head(L, NL, n, D, NH, NKV, HD, FF, eos_idx,
                               spec->fw_lambda, Xd, cplanes, n_planes, hp, fp,
                               wq, wk, wv, wo, fg, fu, fd);

        rows_rmsnorm_f32(h_bos, h_bos_norm, 1u, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, wk, (MKL_INT)D, 0.0f, k_bos, (MKL_INT)kdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, wv, (MKL_INT)D, 0.0f, v_bos, (MKL_INT)kdim);

        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)qdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wq, (MKL_INT)D, 0.0f, cal_q, (MKL_INT)qdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wk, (MKL_INT)D, 0.0f, cal_k, (MKL_INT)kdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wv, (MKL_INT)D, 0.0f, cal_v, (MKL_INT)kdim);

        size_t gqa_g = NH / NKV;
        double inv_sqrt_hd = 1.0 / sqrt((double)HD);
        for (size_t h = 0; h < NH; h++) {
            size_t kv = h / gqa_g;
            memcpy(v_bos_full + h * HD, v_bos + kv * HD, sizeof(float) * HD);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)D, (MKL_INT)qdim,
                    1.0f, v_bos_full, (MKL_INT)qdim, wo, (MKL_INT)qdim, 0.0f, bos_out, (MKL_INT)D);
        for (size_t c = 0; c < D; c++) h_bos[c] += bos_out[c];

        for (size_t i = 0; i < n; i++) {
            float *qi = cal_q + i * qdim;
            float *ki = cal_k + i * kdim;
            float *vi = cal_v + i * kdim;
            apply_llama_rope_f32(qi, NH, HD, 1u, rope_base);
            apply_llama_rope_f32(ki, NKV, HD, 1u, rope_base);
            for (size_t h = 0; h < NH; h++) {
                size_t kv = h / gqa_g;
                const float *qh = qi + h * HD;
                const float *k0 = k_bos + kv * HD;
                const float *k1 = ki + kv * HD;
                const float *v0 = v_bos + kv * HD;
                const float *v1 = vi + kv * HD;
                double s0 = 0.0, s1 = 0.0;
                for (size_t j = 0; j < HD; j++) {
                    s0 += (double)qh[j] * (double)k0[j];
                    s1 += (double)qh[j] * (double)k1[j];
                }
                s0 *= inv_sqrt_hd;
                s1 *= inv_sqrt_hd;
                double sm = s0 > s1 ? s0 : s1;
                double e0 = exp(s0 - sm), e1 = exp(s1 - sm);
                double w0 = e0 / (e0 + e1), w1 = e1 / (e0 + e1);
                float *dst = cal_vfull + i * qdim + h * HD;
                for (size_t j = 0; j < HD; j++) dst[j] = (float)(w0 * (double)v0[j] + w1 * (double)v1[j]);
            }
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)D, (MKL_INT)qdim,
                    1.0f, cal_vfull, (MKL_INT)qdim, wo, (MKL_INT)qdim, 0.0f, cal_out, (MKL_INT)D);
        for (size_t i = 0; i < n * D; i++) H_cal[i] += cal_out[i];

        rows_rmsnorm_f32(h_bos, h_bos_norm, 1u, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, fg, (MKL_INT)D, 0.0f, bos_g, (MKL_INT)FF);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, fu, (MKL_INT)D, 0.0f, bos_u, (MKL_INT)FF);
        for (size_t j = 0; j < FF; j++) {
            double gv = (double)bos_g[j];
            bos_g[j] = (float)((gv / (1.0 + exp(-gv))) * (double)bos_u[j]);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)D, (MKL_INT)FF,
                    1.0f, bos_g, (MKL_INT)FF, fd, (MKL_INT)FF, 0.0f, bos_out, (MKL_INT)D);
        for (size_t c = 0; c < D; c++) h_bos[c] += bos_out[c];

        rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, fg, (MKL_INT)D, 0.0f, cal_g, (MKL_INT)FF);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, fu, (MKL_INT)D, 0.0f, cal_u, (MKL_INT)FF);
        for (size_t i = 0; i < n * FF; i++) {
            double gv = (double)cal_g[i];
            double silu = gv / (1.0 + exp(-gv));
            cal_g[i] = (float)(silu * (double)cal_u[i]);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)D, (MKL_INT)FF,
                    1.0f, cal_g, (MKL_INT)FF, fd, (MKL_INT)FF, 0.0f, cal_out, (MKL_INT)D);
        for (size_t i = 0; i < n * D; i++) H_cal[i] += cal_out[i];

        for (size_t ci = 0; ci < n_chains; ci++) {
            propagate_sequence_layer(H_seqs + ci * seq_stride * D, chains[ci].len + 1u, D, NH, NKV, HD, FF,
                                     eps, rope_base, wq, wk, wv, wo, fg, fu, fd,
                                     seq_norm, seq_q, seq_k, seq_v, seq_vf, seq_out, seq_g, seq_u);
        }

        char tname[160];
        uint64_t norm_d[1] = { (uint64_t)D };
        uint64_t qd[2] = { (uint64_t)D, (uint64_t)qdim };
        uint64_t kd[2] = { (uint64_t)D, (uint64_t)kdim };
        uint64_t od[2] = { (uint64_t)qdim, (uint64_t)D };
        uint64_t fgd[2] = { (uint64_t)D, (uint64_t)FF };
        uint64_t fdd[2] = { (uint64_t)FF, (uint64_t)D };

        if (gw) {
            snprintf(tname, sizeof tname, "blk.%zu.attn_norm.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "blk.%zu.attn_q.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, qd, 2, wq, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_k.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, kd, 2, wk, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_v.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, kd, 2, wv, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_output.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, od, 2, wo, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_norm.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_gate.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, fgd, 2, fg, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_up.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, fgd, 2, fu, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_down.weight", L);
            rc |= lp_mold_emit_tensor(gw, NULL, tname, fdd, 2, fd, spec->f16_weights);
        } else {
            snprintf(tname, sizeof tname, "model.layers.%zu.input_layernorm.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.q_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, qd, 2, wq, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.k_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, kd, 2, wk, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.v_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, kd, 2, wv, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.o_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, od, 2, wo, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.post_attention_layernorm.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.gate_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, fgd, 2, fg, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.up_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, fgd, 2, fu, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.down_proj.weight", L);
            rc |= lp_mold_emit_tensor(NULL, sw, tname, fdd, 2, fd, spec->f16_weights);
        }
    }

    float *X_chain = n_extra_states ? malloc(sizeof(float) * n_extra_states * D) : NULL;
    size_t *chain_tok = n_extra_states ? malloc(sizeof(size_t) * n_extra_states) : NULL;
    uint8_t *chain_eos = n_extra_states ? calloc(n_extra_states, 1u) : NULL;
    size_t c_at = 0;
    for (size_t ci = 0; ci < n_chains; ci++) {
        rows_rmsnorm_f32(H_seqs + ci * seq_stride * D, seq_norm, chains[ci].len + 1u, D, eps);
        for (size_t p = 2u; p <= chains[ci].len && c_at < n_extra_states; p++) {
            memcpy(X_chain + c_at * D, seq_norm + p * D, sizeof(float) * D);
            chain_tok[c_at] = chains[ci].toks[p];
            chain_eos[c_at] = (p == chains[ci].len && chains[ci].ends_in_eos) ? 1u : 0u;
            c_at++;
        }
    }

    rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
    lp_mold_synthesize_readout(spec, &cplanes[lm_pi], H_norm, X_chain, chain_tok, chain_eos, c_at, n, D, head);

    free(X_chain); free(chain_tok); free(chain_eos);
    free(chains); free(H_seqs);
    free(seq_norm); free(seq_q); free(seq_k); free(seq_v); free(seq_vf); free(seq_out); free(seq_g); free(seq_u);

    uint64_t out_norm_d[1] = { (uint64_t)D };
    rc |= lp_mold_emit_tensor(gw, sw, gw ? "output_norm.weight" : "model.norm.weight", out_norm_d, 1, ones, 0);
    if (!spec->tied_embeddings) {
        rc |= lp_mold_emit_tensor(gw, sw, gw ? "output.weight" : "lm_head.weight", emb_dims, 2, head, spec->f16_weights);
    }

    if (gw) { rc |= lp_gguf_writer_finalize(gw); lp_gguf_writer_free(gw); }
    if (sw) {
        rc |= lp_st_writer_finalize(sw);
        lp_st_writer_free(sw);
        if (rc == 0) {
            const char *sep = strrchr(spec->out_path, '/');
            const char *bsep = strrchr(spec->out_path, '\\');
            if (bsep && (!sep || bsep > sep)) sep = bsep;
            size_t dlen = sep ? (size_t)(sep - spec->out_path + 1) : 0u;
            char cfg_path[4096], tok_path[4096];
            if (dlen + 32u < sizeof cfg_path) {
                memcpy(cfg_path, spec->out_path, dlen); strcpy(cfg_path + dlen, "config.json");
                memcpy(tok_path, spec->out_path, dlen); strcpy(tok_path + dlen, "tokenizer.json");
                FILE *cf = fopen(cfg_path, "wb");
                if (cf) {
                    fprintf(cf,
                            "{\n"
                            "  \"architectures\": [\"LlamaForCausalLM\"],\n"
                            "  \"model_type\": \"llama\",\n"
                            "  \"vocab_size\": %zu,\n"
                            "  \"hidden_size\": %zu,\n"
                            "  \"intermediate_size\": %zu,\n"
                            "  \"num_hidden_layers\": %zu,\n"
                            "  \"num_attention_heads\": %zu,\n"
                            "  \"num_key_value_heads\": %zu,\n"
                            "  \"rms_norm_eps\": %.17g,\n"
                            "  \"rope_theta\": %.17g,\n"
                            "  \"bos_token_id\": %d,\n"
                            "  \"eos_token_id\": %d,\n"
                            "  \"tie_word_embeddings\": %s,\n"
                            "  \"laplace_tokenizer_scheme\": \"laplace-blake3-v1\",\n"
                            "  \"laplace_raw_weight_bytes_retained\": 0\n"
                            "}\n",
                            n, D, FF, NL, NH, NKV, eps, rope_base,
                            spec->bos_id, spec->eos_id,
                            spec->tied_embeddings ? "true" : "false");
                    fclose(cf);
                }
                FILE *tf = fopen(tok_path, "wb");
                if (tf) {
                    fputs("{\"version\":\"1.0\",\"model\":{\"type\":\"WordLevel\",\"vocab\":{", tf);
                    for (size_t i = 0; i < n; i++) {
                        if (i > 0) fputc(',', tf);
                        lp_fput_json(tf, spec->tokens[i] ? spec->tokens[i] : "<unk>");
                        fprintf(tf, ":%zu", i);
                    }
                    fputs("},\"unk_token\":\"<unk>\"}}", tf);
                    fclose(tf);
                }
            }
        }
    }

    printf("exported %s (%s, mode %s): vocab %zu, dim %zu, rank %zu, planes %zu, chains %zu, fisher_bp 10000 (%zu witnesses), raw_weight_bytes_retained = 0\n",
           spec->out_path, spec->format == 1 ? "safetensors" : "gguf",
           (spec->mode && *spec->mode) ? spec->mode : "auto", n, D, rank, n_planes, n_chains, n_witness);

    free(Xd); free(ones); free(wq); free(wk); free(wv); free(wo); free(fg); free(fu); free(fd);
    free(cal_q); free(cal_k); free(cal_v); free(cal_vfull); free(cal_out); free(cal_g); free(cal_u);
    free(h_bos); free(h_bos_norm); free(k_bos); free(v_bos); free(v_bos_full); free(bos_out); free(bos_g); free(bos_u);
    for (size_t p = 0; p < n_planes; p++) lp_mold_compact_plane_free(&cplanes[p]);
    free(cplanes);
    free(ids16); free(E); free(X); free(H_cal); free(H_norm); free(head);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    return rc ? 1 : 0;

fail_writers:
    for (size_t p = 0; p < n_planes; p++) lp_mold_compact_plane_free(&cplanes[p]);
    free(cplanes);
    free(ids16); free(E); free(X); free(H_cal); free(H_norm); free(head);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    return -1;
}
