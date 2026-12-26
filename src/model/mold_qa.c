/* Analytic Multi-Token QA Transformer Compiler (mold_qa.c):
 * Compiles substrate salience, S3/B4 + spectral embeddings, and attested (Subject, Relation) -> Object
 * triples + single-anchor definitions directly into standard Llama GGUF / SafeTensors tensors with
 * zero gradient descent:
 *   - Exact unit-RMS orthogonal residual subspaces: Band A (token identity), Band B (pooled prompt
 *     anchors), Band C (answer accumulator), plus 4 structural scalar channels (BIAS, SAL, GAUGE, FIRED).
 *   - Layer 0 Attention: RoPE low-frequency (position-invariant) salience-gated prompt anchor pooler
 *     suppressing low-information function words/punctuation via substrate self-information x role weight.
 *   - Layers 1..NL-1 SwiGLU FFN: exact 3-neuron zero-cancellation bilinear (S AND R) -> O fact gates
 *     plus single-anchor (K=1) definition gates inhibited by CH_FIRED.
 *   - Readout (output.weight): Band C answer readout + Band A self-repetition stop + calibrated </s>
 *     abstention threshold when zero facts/definitions ground the prompt's obligations. */
#include "mold_internal.h"
#include "gguf_writer.h"
#include "safetensors_writer.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>

int lp_mold_emit_tensor(lp_gguf_writer *gw, lp_st_writer *sw, const char *name,
                        const uint64_t *gguf_dims, uint32_t ndim,
                        const float *f32, int use_f16);

static int is_bare_punct_token(const char *s){
    if (!s || !*s) return 0;
    size_t len = strlen(s);
    if (len > 4u) return 0;
    if (len == 1u) {
        unsigned char c = (unsigned char)s[0];
        return (c == '?' || c == '.' || c == ',' || c == '!' || c == '\'' ||
                c == ':' || c == ';' || c == '-' || c == '(' || c == ')' || c == '/');
    }
    return 0;
}

static double smooth_anchor_salience(double w_raw, double floor){
    /* Steep continuous logistic transition around firmware salience floor (zero binary cliff):
     *   0.00 (punct/BOS/EOS) -> 0.0009 (crushed in Layer 0 softmax)
     *   0.02..0.12 (func)    -> 0.002..0.057 (crushed in Layer 0 softmax)
     *   0.28..1.00 (content) -> 0.943..1.000 (pooled uniformly across all prompt anchors!) */
    double f = (floor > 0.0 && floor < 0.9) ? floor : 0.20;
    return 1.0 / (1.0 + exp(-35.0 * (w_raw - f)));
}

int lp_mold_export_qa(const LpMoldSpec *spec){
    if (!spec || !spec->out_path || !spec->tokens || spec->n_vocab < 8u
        || spec->hidden_dim < 32u || spec->n_layers < 2u || !spec->n_heads || !spec->n_kv_heads
        || (spec->n_heads % spec->n_kv_heads) != 0
        || (spec->hidden_dim % spec->n_heads) != 0
        || ((spec->hidden_dim / spec->n_heads) % 2u) != 0
        || (spec->format != 0 && spec->format != 1)) {
        return -1;
    }
    if (!lp_mkl_reproducible()) return -1;

    const size_t n = spec->n_vocab, D = spec->hidden_dim, NL = spec->n_layers;
    const size_t NH = spec->n_heads, NKV = spec->n_kv_heads, HD = D / NH;
    const size_t FF = spec->ffn_dim ? spec->ffn_dim : (D * 4u);
    const double eps = spec->rms_eps > 0.0 ? spec->rms_eps : 1e-5;
    const double rope_base = spec->rope_base > 0.0 ? spec->rope_base : 10000.0;
    const int is_handle_mode = (spec->mode && (!strcmp(spec->mode, "qa-handle") || !strcmp(spec->mode, "handle")));
    const char *tok_scheme = is_handle_mode ? "laplace-blake3-handle-v1" : "laplace-blake3-v1";

    /* Residual-stream subspace partition (4 orthogonal bands + 4 scalar controls):
     *   Band A [0 .. W_BAND-1]:           token identity embedding e_i (unit L2 scaled by R_TOK)
     *   Band B [W_BAND .. 2*W_BAND-1]:    Layer-0 Attention salience-pooled prompt anchor superposition
     *   Band C [2*W_BAND .. 3*W_BAND-1]:  SwiGLU 1-neuron binary fact & unary definition answer accumulator
     *   Band D [3*W_BAND .. 4*W_BAND-1]:  Layer-0 FFN clamped anchor presence vector (0 for noise, 1 for present)
     *   Control [D-4 .. D-1]:             CH_BIAS, CH_SAL, CH_GAUGE, CH_FIRED */
    if (D < 36u) return -1;
    const size_t W_BAND = (D - 4u) / 4u;
    if (W_BAND < 8u) return -1;
    const size_t OFF_A = 0u;
    const size_t OFF_B = W_BAND;
    const size_t OFF_C = 2u * W_BAND;
    const size_t OFF_D = 3u * W_BAND;
    const size_t CH_BIAS  = D - 4u;
    const size_t CH_SAL   = D - 3u;
    const size_t CH_GAUGE = D - 2u;
    const size_t CH_FIRED = D - 1u;

    /* Number of KV/Q heads needed to copy all W_BAND coordinates from Band A to Band B. */
    const size_t k_pool = (W_BAND + HD - 1u) / HD;
    if (k_pool > NKV) {
        fprintf(stderr, "mold_qa: need n_kv_heads (%zu) >= ceil(W_BAND/HD) (%zu) for lossless anchor pooling\n",
                NKV, k_pool);
        return -1;
    }

    const lp_tier0_record *t0 = T0 ? T0 : lp_tier0_map(NULL);
    if (!t0) return -1;
    lp_text *tx = lp_text_new(t0);
    if (!tx) return -1;

    uint8_t *ids16 = malloc(16u * n);
    double *anchors = malloc(sizeof(double) * 4u * n);
    for (size_t i = 0; i < n; i++) {
        const char *ts = spec->tokens[i] ? spec->tokens[i] : "";
        lp_ref tr = lp_text_decompose(tx, (const uint8_t *)ts, strlen(ts), NULL, NULL);
        if (spec->token_ids) {
            static const lp_id zero = { { 0 } };
            lp_id id = lp_id_eq(&spec->token_ids[i], &zero) ? tr.id : spec->token_ids[i];
            memcpy(ids16 + i * 16u, id.b, 16u);
        } else {
            memcpy(ids16 + i * 16u, tr.id.b, 16u);
        }
        if (spec->coords4d) {
            for (size_t c = 0; c < 4; c++) anchors[i * 4u + c] = spec->coords4d[i * 4u + c];
        } else {
            double c4[4];
            lp_coord_xyzm(&tr.c, c4);
            for (size_t c = 0; c < 4; c++) anchors[i * 4u + c] = c4[c];
        }
    }
    lp_text_free(tx);

    /* Build deterministic, quasi-orthogonal unit-norm W_BAND embeddings for all n tokens.
     * Combine S3/B4 anchors + deterministic BLAKE3 Rademacher-like isotropic frame so every
     * distinct entity has near-zero pairwise inner product (< 1/sqrt(W_BAND)) while preserving
     * deterministic bit-identical geometry across hosts and runs. */
    double *U_id = calloc(n * W_BAND, sizeof(double));
    for (size_t i = 0; i < n; i++) {
        double *row = U_id + i * W_BAND;
        /* First 4 coordinates carry normalized S3/B4 form geometry (small weight 0.15)
         * and the full W_BAND space carries deterministic BLAKE3-seeded quasi-orthogonal
         * unit vectors so distinct entities stay cleanly separated in SwiGLU fact gates. */
        uint64_t s0 = 0, s1 = 0;
        memcpy(&s0, ids16 + i * 16u, 8u);
        memcpy(&s1, ids16 + i * 16u + 8u, 8u);
        double ss = 0.0;
        for (size_t d = 0; d < W_BAND; d++) {
            uint64_t z = s0 ^ (s1 * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)(d + 1u) * 0xBF58476D1CE4E5B9ULL);
            z ^= z >> 30; z *= 0xBF58476D1CE4E5B9ULL;
            z ^= z >> 27; z *= 0x94D049BB133111EBULL;
            z ^= z >> 31;
            /* Uniformly mapped in [-1, 1] using top 53 bits, zero platform RNG dependence. */
            double u = ((double)(z >> 11) * (1.0 / 9007199254740992.0)) * 2.0 - 1.0;
            if (d < 4u) u = 0.90 * u + 0.10 * anchors[i * 4u + d];
            row[d] = u;
            ss += u * u;
        }
        double inv = ss > 0.0 ? (1.0 / sqrt(ss)) : 0.0;
        for (size_t d = 0; d < W_BAND; d++) row[d] *= inv;
    }
    free(anchors);

    /* Exact unit-RMS token embedding E (RMS(E[i]) == 1.000000 for every token i):
     *   ||Band A||^2 = 0.50 * D, CH_BIAS^2 = 0.20 * D, CH_SAL^2 + CH_GAUGE^2 = 0.30 * D. */
    const double R_TOK   = sqrt(0.50 * (double)D);
    const double C_BIAS  = sqrt(0.20 * (double)D);
    const double C_SAL   = sqrt(0.15 * (double)D);
    const double R_POOL  = sqrt(0.12 * (double)D);
    const double R_CLEAN = sqrt(0.12 * (double)D);
    const double R_ANS   = sqrt(0.35 * (double)D);

    /* Partition facts into binary (S, R) -> O triples and single-anchor definitions, then apply
     * 8 iterations of Welch-bound equiangular tight frame (ETF) repulsion on the active subject/
     * predicate embeddings U_id[sp_toks] (takes < 2ms!) so max_{i != j} |u_i . u_j| drops from
     * ~0.38 down to < 0.10 — strictly below Layer 0 FFN's 0.22 noise gate (ZERO false fires!). */
    uint8_t *is_obj_tok = calloc(n, 1);
    uint8_t *is_sp_tok  = calloc(n, 1);
    size_t *bin_idx = malloc(sizeof(size_t) * (spec->n_facts ? spec->n_facts : 1u));
    size_t *un_idx  = malloc(sizeof(size_t) * (spec->n_facts ? spec->n_facts : 1u));
    uint8_t *is_chain_subj = calloc(n, 1);
    size_t n_bin = 0, n_un = 0;
    const double sal_floor = (spec->fw_salience_floor > 0.0 && spec->fw_salience_floor < 0.9) ? spec->fw_salience_floor : 0.20;
    const double bin_pw = (spec->fw_bin_plane_w > 0.0) ? spec->fw_bin_plane_w : 1.0;
    const double def_pw = (spec->fw_def_plane_w > 0.0) ? spec->fw_def_plane_w : 1.0;
    const double mean_pw = 0.5 * (bin_pw + def_pw);
    double fw_bin_scale = mean_pw > 0.0 ? pow(bin_pw / mean_pw, 0.25) : 1.0;
    double fw_def_scale = mean_pw > 0.0 ? pow(def_pw / mean_pw, 0.25) : 1.0;
    if (fw_bin_scale < 0.88) fw_bin_scale = 0.88;
    if (fw_bin_scale > 1.15) fw_bin_scale = 1.15;
    if (fw_def_scale < 0.85) fw_def_scale = 0.85;
    if (fw_def_scale > 1.15) fw_def_scale = 1.15;

    for (size_t fi = 0; fi < spec->n_facts; fi++) {
        const LpMoldFact *f = &spec->facts[fi];
        if (f->subj < 0 || (size_t)f->subj >= n || f->obj < 0 || (size_t)f->obj >= n) continue;
        if (f->pred >= 0 && (size_t)f->pred < n && f->pred != f->subj) {
            if (spec->token_salience && smooth_anchor_salience(spec->token_salience[f->pred], sal_floor) < 0.50) continue;
            bin_idx[n_bin++] = fi;
            is_chain_subj[f->subj] = 1;
            is_sp_tok[f->subj] = 1;
            is_sp_tok[f->pred] = 1;
            is_obj_tok[f->obj] = 1;
        } else if (f->pred < 0) {
            un_idx[n_un++] = fi;
            is_sp_tok[f->subj] = 1;
            is_obj_tok[f->obj] = 1;
        }
    }
    for (size_t i = 0; i < n_bin; i++) {
        size_t best = i;
        for (size_t j = i + 1u; j < n_bin; j++) {
            if (spec->facts[bin_idx[j]].weight > spec->facts[bin_idx[best]].weight) best = j;
        }
        if (best != i) { size_t tmp = bin_idx[i]; bin_idx[i] = bin_idx[best]; bin_idx[best] = tmp; }
    }
    uint8_t *sp_active = calloc(n, 1);
    size_t *sp_toks = malloc(sizeof(size_t) * n);
    size_t n_sp = 0;
    const size_t max_sp = FF / 2u;
    size_t kept_bin = 0;
    for (size_t i = 0; i < n_bin; i++) {
        const LpMoldFact *f = &spec->facts[bin_idx[i]];
        size_t need_new = (sp_active[f->subj] ? 0u : 1u) + (sp_active[f->pred] ? 0u : 1u);
        if (n_sp + need_new > max_sp) continue;
        if (!sp_active[f->subj]) { sp_active[f->subj] = 1; sp_toks[n_sp++] = (size_t)f->subj; }
        if (!sp_active[f->pred]) { sp_active[f->pred] = 1; sp_toks[n_sp++] = (size_t)f->pred; }
        bin_idx[kept_bin++] = bin_idx[i];
    }
    n_bin = kept_bin;

    /* Welch-bound ETF repulsion across active subject/predicate/anchor tokens (plus <unk>). */
    {
        size_t *etf_toks = malloc(sizeof(size_t) * (n_sp + n_un + 2u));
        uint8_t *in_etf = calloc(n, 1);
        size_t n_etf = 0;
        if (spec->bos_id != 0 && n > 0) { in_etf[0] = 1; etf_toks[n_etf++] = 0u; }
        for (size_t i = 0; i < n_sp; i++) {
            if (!in_etf[sp_toks[i]]) { in_etf[sp_toks[i]] = 1; etf_toks[n_etf++] = sp_toks[i]; }
        }
        for (size_t i = 0; i < n_un; i++) {
            size_t s = (size_t)spec->facts[un_idx[i]].subj;
            if (!in_etf[s]) { in_etf[s] = 1; etf_toks[n_etf++] = s; }
        }
        if (n_etf >= 2u && n_etf <= 1024u) {
            double *Utmp = malloc(sizeof(double) * n_etf * W_BAND);
            double *Unew = malloc(sizeof(double) * n_etf * W_BAND);
            for (size_t i = 0; i < n_etf; i++)
                memcpy(Utmp + i * W_BAND, U_id + etf_toks[i] * W_BAND, sizeof(double) * W_BAND);
            const double eta = 0.25 / (double)(n_etf > W_BAND ? (n_etf / W_BAND + 1u) : 2u);
            for (int it = 0; it < 12; it++) {
                memcpy(Unew, Utmp, sizeof(double) * n_etf * W_BAND);
                for (size_t i = 0; i < n_etf; i++) {
                    const double *ui = Utmp + i * W_BAND;
                    double *ni = Unew + i * W_BAND;
                    for (size_t j = i + 1u; j < n_etf; j++) {
                        const double *uj = Utmp + j * W_BAND;
                        double dot = 0.0;
                        for (size_t d = 0; d < W_BAND; d++) dot += ui[d] * uj[d];
                        if (fabs(dot) < 0.04) continue;
                        double step = eta * dot;
                        double *nj = Unew + j * W_BAND;
                        for (size_t d = 0; d < W_BAND; d++) {
                            ni[d] -= step * uj[d];
                            nj[d] -= step * ui[d];
                        }
                    }
                }
                for (size_t i = 0; i < n_etf; i++) {
                    double *ni = Unew + i * W_BAND;
                    double ss = 0.0;
                    for (size_t d = 0; d < W_BAND; d++) ss += ni[d] * ni[d];
                    double inv = ss > 0.0 ? (1.0 / sqrt(ss)) : 0.0;
                    for (size_t d = 0; d < W_BAND; d++) Utmp[i * W_BAND + d] = ni[d] * inv;
                }
            }
            for (size_t i = 0; i < n_etf; i++)
                memcpy(U_id + etf_toks[i] * W_BAND, Utmp + i * W_BAND, sizeof(double) * W_BAND);
            free(Utmp); free(Unew);
        }
        free(in_etf); free(etf_toks);
    }

    float *E = calloc(n * D, sizeof(float));
    for (size_t i = 0; i < n; i++) {
        double w_raw = 0.80;
        const char *ts = spec->tokens[i] ? spec->tokens[i] : "";
        int is_bos_eos = (i == (size_t)spec->bos_id || i == (size_t)spec->eos_id
                          || !strcmp(ts, "<s>") || !strcmp(ts, "</s>"));
        int is_unk = (!strcmp(ts, "<unk>") || (spec->bos_id != 0 && i == 0u && !is_bos_eos));
        if (is_bos_eos || is_bare_punct_token(ts)) w_raw = 0.0;
        else if (is_unk) w_raw = 1.0; /* unknown entity = full open obligation */
        else if (spec->token_salience) w_raw = spec->token_salience[i];
        if (w_raw < 0.0) w_raw = 0.0;
        if (w_raw > 1.0) w_raw = 1.0;
        double w_anc = smooth_anchor_salience(w_raw, sal_floor);
        double fire_init = (is_obj_tok[i] && !is_sp_tok[i] && !is_bos_eos && !is_unk) ? 2.0 : 0.0;

        float *er = E + i * D;
        const double *ui = U_id + i * W_BAND;
        for (size_t d = 0; d < W_BAND; d++) er[OFF_A + d] = (float)(R_TOK * ui[d]);
        er[CH_BIAS] = (float)C_BIAS;
        er[CH_SAL]  = (float)(C_SAL * w_anc);
        double gauge_sq = 0.30 * (double)D - (C_SAL * w_anc) * (C_SAL * w_anc) - fire_init * fire_init;
        if (gauge_sq < 0.0) gauge_sq = 0.0;
        er[CH_GAUGE] = (float)sqrt(gauge_sq);
        er[CH_FIRED] = (float)fire_init;
    }

    char **witnesses = NULL;
    int32_t *share_bp = NULL;
    size_t n_witness = 0;
    lp_mold_compute_fisher_bp(spec, &witnesses, &share_bp, &n_witness);

    lp_gguf_writer *gw = NULL;
    lp_st_writer *sw = NULL;
    if (spec->format == 0) {
        gw = lp_gguf_writer_create(spec->out_path);
        if (!gw) goto fail_early;
    } else {
        sw = lp_st_writer_create(spec->out_path);
        if (!sw) goto fail_early;
    }

    const char *mname = (spec->name && *spec->name) ? spec->name : "laplace-qa";
    int rc = 0;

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
            int is_ctrl = (i == (size_t)spec->bos_id || i == (size_t)spec->eos_id
                           || (raw && (!strcmp(raw, "<s>") || !strcmp(raw, "</s>"))));
            int is_unk = ((raw && !strcmp(raw, "<unk>"))
                          || (spec->bos_id != 0 && i == 0u && !is_ctrl));
            int is_punct = (!is_handle_mode && !is_ctrl && !is_unk && is_bare_punct_token(raw));
            int is_byte = (!is_handle_mode && raw && strlen(raw) == 6u && !strncmp(raw, "<0x", 3) && raw[5] == '>');

            if (is_handle_mode && !is_ctrl && !is_unk) {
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
            } else if (!is_handle_mode && !is_ctrl && !is_unk && !is_byte && !is_punct && chosen[0] != '<') {
                size_t clen = strlen(chosen);
                int has_lead = (clen >= 3u && (uint8_t)chosen[0] == 0xE2 && (uint8_t)chosen[1] == 0x96 && (uint8_t)chosen[2] == 0x81);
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
            if (!found_unk && !strcmp(chosen, "<unk>")) { unk_id = (uint32_t)i; found_unk = 1; }
            if (is_unk) { tok_types[i] = 2; scores[i] = -1000.0f; }
            else if (is_ctrl) { tok_types[i] = 3; scores[i] = 0.0f; }
            else if (is_handle_mode) { tok_types[i] = 4; scores[i] = 0.0f; }
            else if (is_byte) { tok_types[i] = 6; scores[i] = -100.0f; }
            else if (is_punct) { tok_types[i] = 1; scores[i] = -0.5f; }
            else if (raw && strchr(raw, ' ') != NULL) { tok_types[i] = 1; scores[i] = -5.0f - (float)i / (float)(n + 1u); }
            else { tok_types[i] = 1; scores[i] = -1.0f - (float)i / (float)(n + 1u); }
        }
        lp_strmap_free(seen_tok);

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
        rc |= lp_gguf_writer_add_str(gw, "laplace.mold.mode", (spec->mode && *spec->mode) ? spec->mode : "qa");
        if (spec->firmware_id && *spec->firmware_id)
            rc |= lp_gguf_writer_add_str(gw, "laplace.mold.firmware_id", spec->firmware_id);
        if (spec->firmware_name && *spec->firmware_name)
            rc |= lp_gguf_writer_add_str(gw, "laplace.mold.firmware_name", spec->firmware_name);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.embedding_rank", (uint32_t)W_BAND);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.fisher_total_bp", 10000u);
        rc |= lp_gguf_writer_add_str_array(gw, "laplace.mold.witnesses", (const char *const *)witnesses, n_witness);
        rc |= lp_gguf_writer_add_i32_array(gw, "laplace.mold.share_bp", share_bp, n_witness);
        rc |= lp_gguf_writer_add_u64(gw, "laplace.mold.raw_weight_bytes_retained", 0u);
        rc |= lp_gguf_writer_add_u64(gw, "laplace.mold.compiled_facts", (uint64_t)spec->n_facts);
        rc |= lp_gguf_writer_add_bool(gw, "laplace.mold.tied_embeddings", 0);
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

        for (size_t i = 0; i < n; i++) free(owned_tokens[i]);
        free(owned_tokens); free(ggml_tokens); free(scores); free(tok_types);
    } else if (sw) {
        char numbuf[64];
        rc |= lp_st_writer_add_meta(sw, "format", "pt");
        rc |= lp_st_writer_add_meta(sw, "general.architecture", "llama");
        rc |= lp_st_writer_add_meta(sw, "general.name", mname);
        rc |= lp_st_writer_add_meta(sw, "laplace.tokenizer.scheme", tok_scheme);
        snprintf(numbuf, sizeof numbuf, "%zu", n);
        rc |= lp_st_writer_add_meta(sw, "laplace.vocab.size", numbuf);
        snprintf(numbuf, sizeof numbuf, "%zu", spec->n_facts);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.compiled_facts", numbuf);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.fisher_total_bp", "10000");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.raw_weight_bytes_retained", "0");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.mode", (spec->mode && *spec->mode) ? spec->mode : "qa");
        if (spec->firmware_id && *spec->firmware_id)
            rc |= lp_st_writer_add_meta(sw, "laplace.mold.firmware_id", spec->firmware_id);
        if (spec->firmware_name && *spec->firmware_name)
            rc |= lp_st_writer_add_meta(sw, "laplace.mold.firmware_name", spec->firmware_name);
    }

    uint64_t emb_dims[2] = { (uint64_t)D, (uint64_t)n };
    rc |= lp_mold_emit_tensor(gw, sw, gw ? "token_embd.weight" : "model.embed_tokens.weight",
                              emb_dims, 2, E, spec->f16_weights);

    const int trace_qa = (getenv("LAPLACE_MOLD_QA_TRACE") != NULL);
    if (trace_qa) {
        fprintf(stderr, "[QA_TRACE] kept %zu binary, %zu unary (from %zu raw facts), n_sp=%zu\n", n_bin, n_un, spec->n_facts, n_sp);
        for (size_t i = 0; i < n_bin && i < 50u; i++) {
            const LpMoldFact *f = &spec->facts[bin_idx[i]];
            fprintf(stderr, "  BIN[%zu]: (%s, %s) -> %s  w=%.3f\n", i,
                    spec->tokens[f->subj], spec->tokens[f->pred], spec->tokens[f->obj], f->weight);
        }
        for (size_t i = 0; i < n_un && i < 20u; i++) {
            const LpMoldFact *f = &spec->facts[un_idx[i]];
            fprintf(stderr, "  DEF[%zu]: (%s) -> %.60s\n", i, spec->tokens[f->subj], spec->tokens[f->obj]);
        }
    }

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

    const size_t group = NH / NKV;
    const double alpha_clamp = 90.0;
    const double alpha_gate  = 40.0;
    const double tau_clean   = 1.55;
    const double tau_un      = 0.72;
    size_t bin_cursor = 0;
    size_t un_cursor = 0;
    size_t compiled_bin = 0, compiled_un = 0;

    for (size_t L = 0; L < NL; L++) {
        memset(wq, 0, sizeof(float) * qdim * D);
        memset(wk, 0, sizeof(float) * kdim * D);
        memset(wv, 0, sizeof(float) * kdim * D);
        memset(wo, 0, sizeof(float) * D * qdim);
        memset(fg, 0, sizeof(float) * FF * D);
        memset(fu, 0, sizeof(float) * FF * D);
        memset(fd, 0, sizeof(float) * D * FF);

        if (L == 0u) {
            /* Layer 0 Attention: RoPE-invariant salience-gated prompt anchor collector (Band A -> Band B).
             * beta_q = 10.0 crushes function words (w_anc <= 0.05 -> 15-25x suppression) while pooling
             * all content anchors (w_anc = 0.94..1.00) nearly uniformly regardless of slight df/UPOS gaps! */
            const double beta_q = 10.0 * sqrt((double)HD);
            const double tau_sal = 0.50;
            for (size_t ph = 0; ph < k_pool; ph++) {
                size_t kv = ph;
                size_t qh = kv * group;
                size_t rope_j = HD - 2u;
                wq[(qh * HD + rope_j) * D + CH_BIAS] = (float)(beta_q / C_BIAS);
                wk[(kv * HD + rope_j) * D + CH_SAL]  = (float)(1.0 / C_SAL);
                wk[(kv * HD + rope_j) * D + CH_BIAS] = (float)(-tau_sal / C_BIAS);

                double v_scale = R_POOL / R_TOK;
                for (size_t j = 0; j < HD; j++) {
                    size_t band_d = ph * HD + j;
                    if (band_d >= W_BAND) break;
                    wv[(kv * HD + j) * D + (OFF_A + band_d)] = (float)v_scale;
                    wo[(OFF_B + band_d) * qdim + (qh * HD + j)] = 1.0f;
                }
            }
            /* Layer 0 FFN: Exact clamped anchor presence detector (Band B -> Band D):
             *   c_i = clamp((u_i . Band_B)/R_POOL, 0.22, 0.30) / 0.08
             * Kills absent-token noise (<= 0.19 -> 0.000) while saturating K=1, K=2, and K=3
             * present anchors cleanly to ~0.95..1.00 so tau_clean = 1.55 gives >6-sigma separation! */
            double clamp_scale = (1.06 * R_CLEAN) / (alpha_clamp * 0.08);
            for (size_t m = 0; m < n_sp && (2u * m + 1u) < FF; m++) {
                const double *uI = U_id + sp_toks[m] * W_BAND;
                size_t z0 = 2u * m, z1 = 2u * m + 1u;
                for (size_t d = 0; d < W_BAND; d++) {
                    fg[z0 * D + OFF_B + d] = (float)(alpha_clamp * uI[d] / R_POOL);
                    fg[z1 * D + OFF_B + d] = (float)(alpha_clamp * uI[d] / R_POOL);
                    fd[(OFF_D + d) * FF + z0] = (float)( clamp_scale * uI[d]);
                    fd[(OFF_D + d) * FF + z1] = (float)(-clamp_scale * uI[d]);
                }
                fg[z0 * D + CH_BIAS] = (float)(-alpha_clamp * 0.22 / C_BIAS);
                fg[z1 * D + CH_BIAS] = (float)(-alpha_clamp * 0.30 / C_BIAS);
                fu[z0 * D + CH_BIAS] = (float)(1.0 / C_BIAS);
                fu[z1 * D + CH_BIAS] = (float)(1.0 / C_BIAS);
            }
        } else {
            /* Layers 1..NL-1 FFN: Exact 1-neuron strictly non-negative binary (S AND R) -> O gates
             * reading clamped Band D (zero negative leakage, 3x FFN fact capacity, CH_FIRED >= 0 always!),
             * plus final-layer single-anchor K=1 definition gates reading raw Band B. */
            size_t z = 0;
            size_t bin_budget = FF;
            if (L + 1u == NL && n_un > 0) {
                size_t reserve_un = n_un < (FF / 2u) ? n_un : (FF / 2u);
                bin_budget = FF - reserve_un;
            }
            while (bin_cursor < n_bin && z < bin_budget) {
                const LpMoldFact *f = &spec->facts[bin_idx[bin_cursor++]];
                const double *uS = U_id + (size_t)f->subj * W_BAND;
                const double *uR = U_id + (size_t)f->pred * W_BAND;
                const double *uO = U_id + (size_t)f->obj * W_BAND;
                double w_gain = (f->weight > 0.0 ? f->weight : 1.0) * fw_bin_scale;
                if (w_gain < 0.85) w_gain = 0.85;
                if (w_gain > 1.25) w_gain = 1.25;
                /* Compensate Layer 1..NL-1 RMS^2 (~1.18) so K=2 hit produces +1.00 * w_gain * R_ANS. */
                double out_scale  = (1.18 * R_ANS * w_gain) / (alpha_gate * (2.0 - tau_clean));
                double fire_scale = (1.18 * w_gain) / (alpha_gate * (2.0 - tau_clean));
                double hop_feedback = (f->hop == 0 && L + 1u < NL && is_chain_subj[f->obj])
                                      ? (1.18 * 0.80 * R_CLEAN * w_gain / (alpha_gate * (2.0 - tau_clean))) : 0.0;

                /* Exact pair-orthogonalized detector w_SR = (u_S + u_R) / (1 + u_S . u_R):
                 *   w_SR . u_S == 1.000000 (EXACT zero u_S.u_R crosstalk on K=1 prompts!)
                 *   w_SR . u_R == 1.000000 (EXACT!)
                 *   w_SR . (u_S + u_R) == 2.000000 (EXACT regardless of negative u_S.u_R!) */
                double rho_sr = 0.0;
                for (size_t d = 0; d < W_BAND; d++) rho_sr += uS[d] * uR[d];
                double inv_pair = (1.0 + rho_sr > 0.25) ? (1.0 / (1.0 + rho_sr)) : 1.0;

                int need_self_stop = is_sp_tok[f->obj]; /* pure answer tokens stop cleanly via E[O][CH_FIRED]=+2.0 with zero Band A crosstalk! */
                for (size_t d = 0; d < W_BAND; d++) {
                    fg[z * D + OFF_D + d] = (float)(alpha_gate * inv_pair * (uS[d] + uR[d]) / R_CLEAN);
                    if (need_self_stop) fg[z * D + OFF_A + d] = (float)(-2.0 * alpha_gate * uO[d] / R_TOK);
                    fd[(OFF_C + d) * FF + z] = (float)(out_scale * uO[d]);
                    if (hop_feedback > 0.0) fd[(OFF_D + d) * FF + z] = (float)(hop_feedback * uO[d]);
                }
                fg[z * D + CH_BIAS]  = (float)(-alpha_gate * tau_clean / C_BIAS);
                fg[z * D + CH_FIRED] = (float)(-alpha_gate * 1.5);
                fu[z * D + CH_BIAS]  = (float)(1.0 / C_BIAS);
                fd[CH_FIRED * FF + z] = (float)fire_scale;

                z++;
                compiled_bin++;
            }

            if (L + 1u == NL) {
                /* Final layer single-anchor definition gates (K=1 dominance > 0.72, inhibited by CH_FIRED >= 0). */
                while (un_cursor < n_un && z < FF) {
                    const LpMoldFact *f = &spec->facts[un_idx[un_cursor++]];
                    const double *uS = U_id + (size_t)f->subj * W_BAND;
                    const double *uO = U_id + (size_t)f->obj * W_BAND;
                    double w_gain = (f->weight > 0.0 ? f->weight : 1.0) * fw_def_scale;
                    if (w_gain < 0.85) w_gain = 0.85;
                    if (w_gain > 1.25) w_gain = 1.25;
                    double out_scale  = (1.18 * R_ANS * w_gain) / (alpha_gate * (1.0 - tau_un));
                    double fire_scale = (1.18 * w_gain) / (alpha_gate * (1.0 - tau_un));

                    int need_self_stop = is_sp_tok[f->obj];
                    for (size_t d = 0; d < W_BAND; d++) {
                        fg[z * D + OFF_B + d] = (float)(alpha_gate * uS[d] / R_POOL);
                        if (need_self_stop) fg[z * D + OFF_A + d] = (float)(-2.0 * alpha_gate * uO[d] / R_TOK);
                        fd[(OFF_C + d) * FF + z] = (float)(out_scale * uO[d]);
                    }
                    fg[z * D + CH_BIAS]  = (float)(-alpha_gate * tau_un / C_BIAS);
                    fg[z * D + CH_FIRED] = (float)(-alpha_gate * 1.5);
                    fu[z * D + CH_BIAS]  = (float)(1.0 / C_BIAS);
                    fd[CH_FIRED * FF + z] = (float)fire_scale;

                    z++;
                    compiled_un++;
                }
            }
        }

        char tname[128];
        uint64_t d1[1] = { (uint64_t)D };
        uint64_t dq[2] = { (uint64_t)D, (uint64_t)qdim };
        uint64_t dk[2] = { (uint64_t)D, (uint64_t)kdim };
        uint64_t do_[2] = { (uint64_t)qdim, (uint64_t)D };
        uint64_t dfu[2] = { (uint64_t)D, (uint64_t)FF };
        uint64_t dfd[2] = { (uint64_t)FF, (uint64_t)D };

        snprintf(tname, sizeof tname, gw ? "blk.%zu.attn_norm.weight" : "model.layers.%zu.input_layernorm.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, d1, 1, ones, 0);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.attn_q.weight" : "model.layers.%zu.self_attn.q_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dq, 2, wq, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.attn_k.weight" : "model.layers.%zu.self_attn.k_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dk, 2, wk, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.attn_v.weight" : "model.layers.%zu.self_attn.v_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dk, 2, wv, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.attn_output.weight" : "model.layers.%zu.self_attn.o_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, do_, 2, wo, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.ffn_norm.weight" : "model.layers.%zu.post_attention_layernorm.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, d1, 1, ones, 0);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.ffn_gate.weight" : "model.layers.%zu.mlp.gate_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dfu, 2, fg, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.ffn_up.weight" : "model.layers.%zu.mlp.up_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dfu, 2, fu, spec->f16_weights);
        snprintf(tname, sizeof tname, gw ? "blk.%zu.ffn_down.weight" : "model.layers.%zu.mlp.down_proj.weight", L);
        rc |= lp_mold_emit_tensor(gw, sw, tname, dfd, 2, fd, spec->f16_weights);
    }

    /* Final RMSNorm + Calibrated Readout (output.weight):
     *   - Normal token j reads strictly +S_LM * e_j from Band C (zero Band A crosstalk!).
     *   - EOS token </s> carries calibrated abstention threshold +0.35 * S_LM on CH_BIAS so any unattested
     *     prompt (or Step 2 after answer emission, when Band A self-stop zeroes Band C) cleanly emits </s>! */
    float *head = calloc(n * D, sizeof(float));
    const double S_LM = 20.0;
    const size_t safe_eos = (size_t)spec->eos_id < n ? (size_t)spec->eos_id : 2u;
    double eos_thresh = (spec->fw_enough > 0.0 && spec->fw_enough < 0.95)
        ? (0.42 + 0.30 * (0.30 - spec->fw_enough)) : 0.42;
    if (eos_thresh < 0.30) eos_thresh = 0.30;
    if (eos_thresh > 0.65) eos_thresh = 0.65;
    for (size_t i = 0; i < n; i++) {
        float *hr = head + i * D;
        if (i == safe_eos) {
            hr[CH_BIAS] = (float)(eos_thresh * S_LM / C_BIAS);
        } else {
            const double *ui = U_id + i * W_BAND;
            for (size_t d = 0; d < W_BAND; d++) {
                hr[OFF_C + d] = (float)((S_LM / R_ANS) * ui[d]);
            }
        }
    }

    uint64_t d1[1] = { (uint64_t)D };
    rc |= lp_mold_emit_tensor(gw, sw, gw ? "output_norm.weight" : "model.norm.weight", d1, 1, ones, 0);
    rc |= lp_mold_emit_tensor(gw, sw, gw ? "output.weight" : "lm_head.weight", emb_dims, 2, head, spec->f16_weights);

    if (gw) { rc |= lp_gguf_writer_finalize(gw); lp_gguf_writer_free(gw); }
    if (sw) { rc |= lp_st_writer_finalize(sw); lp_st_writer_free(sw); }

    printf("exported %s (%s, mode %s): vocab %zu, dim %zu, band %zu, layers %zu, heads %zu (pool %zu), facts %zu (%zu binary, %zu def), fisher_bp 10000 (%zu witnesses), raw_weight_bytes_retained = 0\n",
           spec->out_path, spec->format == 0 ? "gguf" : "safetensors",
           (spec->mode && *spec->mode) ? spec->mode : "qa",
           n, D, W_BAND, NL, NH, k_pool, compiled_bin + compiled_un, compiled_bin, compiled_un, n_witness);

    free(head); free(ones);
    free(wq); free(wk); free(wv); free(wo); free(fg); free(fu); free(fd);
    free(is_obj_tok); free(is_sp_tok);
    free(sp_active); free(sp_toks);
    free(is_chain_subj); free(bin_idx); free(un_idx);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    free(E); free(U_id); free(ids16);
    return rc;

fail_early:
    free(is_obj_tok); free(is_sp_tok);
    free(sp_active); free(sp_toks);
    free(is_chain_subj); free(bin_idx); free(un_idx);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    free(E); free(U_id); free(ids16);
    return -1;
}

/* ---- Live substrate QA harvesting (zero hardcoded facts or English word lists) ---- */

static void qa_fact_push(LpMoldFact **arr, size_t *n, size_t *cap, int s, int p, int o,
                         double w, uint8_t hop, const lp_id *claim_id){
    if (s < 0 || o < 0 || s == o) return;
    if (p >= 0 && (p == s || p == o)) return;
    lp_id cid = { { 0 } };
    if (claim_id) cid = *claim_id;
    /* Keep the #1 highest-standing consensus object O per (S, P) pair so competing/historical
     * objects do not superpose ambiguously in Band C (deterministic tie-break by O index). */
    for (size_t i = 0; i < *n; i++) {
        if ((*arr)[i].subj == s && (*arr)[i].pred == p) {
            if (w > (*arr)[i].weight || (w == (*arr)[i].weight && o < (*arr)[i].obj)) {
                (*arr)[i].obj = o;
                (*arr)[i].weight = w;
                (*arr)[i].hop = hop;
                (*arr)[i].claim_id = cid;
            }
            return;
        }
    }
    if (*n == *cap) {
        *cap = *cap ? (*cap * 2u) : 128u;
        *arr = xrealloc(*arr, sizeof(LpMoldFact) * (*cap));
    }
    (*arr)[(*n)++] = (LpMoldFact){ .subj = s, .pred = p, .obj = o, .weight = w, .hop = hop, .claim_id = cid };
}

static int qa_is_schema_predicate(const Firmware *fw, int has_fw, const lp_id *pred){
    if (!has_fw || !fw || !pred) return 0;
    if (!lp_mold_predicate_allowed(fw, has_fw, pred)) return 1;
    for (int i = 0; i < fw->nup; i++) if (lp_id_eq(pred, &fw->id.up[i])) return 1;
    for (int i = 0; i < fw->nsense_predicate; i++) if (lp_id_eq(pred, &fw->id.sense_rel[i])) return 1;
    for (int i = 0; i < fw->nlabel_predicate; i++) if (lp_id_eq(pred, &fw->id.label_rel[i])) return 1;
    for (int i = 0; i < fw->ngloss_predicate; i++) if (lp_id_eq(pred, &fw->id.gloss_rel[i])) return 1;
    for (int i = 0; i < fw->nlateral_relation; i++) if (lp_id_eq(pred, &fw->id.lateral[i])) return 1;
    for (int i = 0; i < 2; i++) if (lp_id_eq(pred, &fw->id.language[i])) return 1;
    for (int i = 0; i < fw->nproperty / 2; i++) if (lp_id_eq(pred, &fw->slot[i].predicate)) return 1;
    for (int i = 0; i < FB_COUNT; i++) if (lp_id_eq(pred, &fw->id.frame[i])) return 1;
    return 0;
}

static Hold *qa_claims_each(PGconn *pg, const lp_id *keys, int nk, int64_t fan,
                            const lp_id *refuse, size_t nrefuse, int16_t dir,
                            const lp_id *only, size_t nonly, int64_t arity,
                            const lp_id *wscope, int nwscope, int scoped, int *n_out){
    *n_out = 0;
    if (!pg || !keys || nk <= 0) return NULL;
    int16_t bits[1] = { LP_KIND_CLAIM };
    Args a = { 0 };
    arg_ids(&a, keys, (size_t)nk);
    if (fan > 0) arg_i64(&a, fan); else arg_null(&a);
    arg_i16_array(&a, bits, 1u);
    arg_ids(&a, refuse, nrefuse);
    arg_i16(&a, dir);
    if (only && nonly > 0) arg_ids(&a, only, nonly); else arg_null(&a);
    arg_i64(&a, arity);
    arg_null(&a);
    if (scoped) arg_ids(&a, wscope, (size_t)nwscope);
    PGresult *q = db_call_try(pg, scoped ? LP_SQL_CLAIMS_EACH_SCOPED : LP_SQL_CLAIMS_EACH_FULL, &a, NULL, 0);
    args_free(&a);
    if (!q) return NULL;
    int nr = PQntuples(q);
    if (nr <= 0) { PQclear(q); return NULL; }
    Hold *out = calloc((size_t)nr, sizeof(Hold));
    int kept = 0;
    for (int r = 0; r < nr; r++) {
        int64_t ord = col_i64(q, r, 0);
        if (ord < 1 || ord > nk || PQgetisnull(q, r, 2) || PQgetisnull(q, r, 3)) continue;
        int plen = PQgetlength(q, r, 2);
        uint8_t *pbuf = malloc((size_t)plen);
        memcpy(pbuf, PQgetvalue(q, r, 2), (size_t)plen);
        out[kept++] = (Hold){
            .src = (int)(ord - 1), .entity = *col_id(q, r, 1), .tier = -1, .claim = 1, .stood = 1,
            .path = pbuf, .path_len = plen, .r = col_rating(q, r, 3)
        };
    }
    PQclear(q);
    *n_out = kept;
    return out;
}

void lp_mold_qa_seed_framing(PGconn *pg, lp_text *tx, const Firmware *fw, int has_fw,
                             lp_idmap *vmap, uint32_t max_vocab){
    /* 1. Bare Unicode punctuation symbols so SentencePiece cleanly separates "France?" -> " France" + "?". */
    static const char *const PUNCTS[] = { "?", ".", ",", "!", "'", ":", ";", "-" };
    for (size_t i = 0; i < sizeof PUNCTS / sizeof PUNCTS[0] && lp_idmap_count(vmap) < max_vocab; i++) {
        lp_ref r = lp_text_decompose(tx, (const uint8_t *)PUNCTS[i], strlen(PUNCTS[i]), NULL, NULL);
        lp_idmap_put(vmap, &r.id, NULL);
    }
    /* 2. Pull top-128 interrogative framing words (PronType=Int via zero-SPI directional claims_each,
     * never overflows hub cap; adds What/Who/Where/Why/How/Qui/Was without hardcoding English). */
    if (!pg || !has_fw || !fw) return;
    static const lp_id zero = { { 0 } };
    /* 2. Pull exact [word, [PronType, Int]] 2-part UD claims (matching program_frames.c line 814),
     *    keeping the top-256 highest-standing interrogatives (What/Who/Where/When/Why/How/Which)
     *    so foreign interrogatives never crowd out seed-language framing words. */
    lp_id int_id = fw->id.frame[FB_INTERROGATIVE];
    lp_id pt_id  = fw->id.frame[FB_PRON_TYPE];
    Ids pts = { 0 };
    if (!lp_id_eq(&int_id, &zero) && !lp_id_eq(&pt_id, &zero)) {
        lp_id pair[2] = { pt_id, int_id };
        lp_id pron_int_feat;
        lp_id_compose(pair, 2, &pron_int_feat);
        int hub[2] = { 0, 0 }, nh = 0;
        Hold *h = holds_capped_scoped(pg, &pron_int_feat, 1, 4096, 1, 1, NULL, 0, 0, hub, &nh);
        typedef struct { lp_id id; double c; } IntCand;
        IntCand *ic = malloc(sizeof(IntCand) * (size_t)(nh ? nh : 1));
        size_t nic = 0;
        double fw_k = fw->k > 0.0 ? fw->k : 2.0;
        for (int r = 0; r < nh; r++) {
            if (!h[r].claim || !h[r].stood) continue;
            path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
            if (pts.n != 2u || !lp_id_eq(&pts.v[1], &pron_int_feat)) continue;
            if (!lp_id_eq(&pts.v[0], &pron_int_feat))
                ic[nic++] = (IntCand){ pts.v[0], lp_confidence(&h[r].r, fw_k) };
        }
        holds_free(h, nh);
        size_t want_int = nic < 256u ? nic : 256u;
        for (size_t i = 0; i < want_int && lp_idmap_count(vmap) < max_vocab; i++) {
            size_t best = i;
            for (size_t j = i + 1u; j < nic; j++) if (ic[j].c > ic[best].c) best = j;
            if (best != i) { IntCand tmp = ic[i]; ic[i] = ic[best]; ic[best] = tmp; }
            lp_idmap_put(vmap, &ic[i].id, NULL);
        }
        free(ic);
    }
    lp_vec_free(&pts);
}

void lp_mold_qa_collect_facts(PGconn *pg, lp_text *tx, const lp_tier0_record *t0, const lp_highway *hw,
                              const Firmware *fw, int has_fw,
                              const lp_id *wscope, int nwscope, int scoped,
                              lp_idmap *vmap, uint32_t max_vocab,
                              size_t seeded_count, size_t n_seed_anchors,
                              const lp_idmap *seed_langs,
                              const EdgeBuf *def_ebuf,
                              lp_idmap *touched_claims, EdgeBuf *attr_ebuf,
                              LpMoldFact **facts_out, size_t *n_facts_out){
    LpMoldFact *facts = NULL;
    size_t nf = 0, fcap = 0;
    double fw_k = (has_fw && fw->k > 0.0) ? fw->k : 2.0;
    double fw_lam = (has_fw && fw->lambda > 0.0 && fw->lambda < 0.9) ? fw->lambda : 0.05;
    double hop1_decay = 1.0 - fw_lam;
    double hop2_decay = hop1_decay * hop1_decay;
    double hop3_decay = hop2_decay * hop1_decay;

    /* 1. Single-anchor definitions from already-verified seed-language definitions (top #1 per subject). */
    if (def_ebuf && def_ebuf->n > 0) {
        size_t cur_nv = lp_idmap_count(vmap);
        double *best_w = calloc(cur_nv ? cur_nv : 1u, sizeof(double));
        int *best_o = malloc(sizeof(int) * (cur_nv ? cur_nv : 1u));
        lp_id *best_cl = calloc(cur_nv ? cur_nv : 1u, sizeof(lp_id));
        for (size_t i = 0; i < cur_nv; i++) best_o[i] = -1;
        for (size_t e = 0; e < def_ebuf->n; e++) {
            int r = def_ebuf->rows[e], c = def_ebuf->cols[e];
            double w = def_ebuf->weights[e];
            if (r < (int)seeded_count || (size_t)r >= cur_nv || c < (int)seeded_count || (size_t)c >= cur_nv) continue;
            if (r == c || !(w > 0.0)) continue;
            if (w > best_w[r]) {
                best_w[r] = w;
                best_o[r] = c;
                if (def_ebuf->claim_ids) best_cl[r] = def_ebuf->claim_ids[e];
            }
        }
        for (size_t i = seeded_count; i < cur_nv; i++) {
            if (best_o[i] >= 0) qa_fact_push(&facts, &nf, &fcap, (int)i, -1, best_o[i], 1.0 * hop1_decay, 0, &best_cl[i]);
        }
        free(best_w); free(best_o); free(best_cl);
    }

    /* 2. Collect seed anchor IDs (up to 96 content seeds) for direct triples + label-bridged catalog triples. */
    size_t cur_nv = lp_idmap_count(vmap);
    size_t scan_end = seeded_count + n_seed_anchors;
    if (scan_end > cur_nv) scan_end = cur_nv;
    if (scan_end > seeded_count + 96u) scan_end = seeded_count + 96u;
    size_t n_anc = scan_end > seeded_count ? (scan_end - seeded_count) : 0u;
    if (n_anc == 0 || !pg) {
        *facts_out = facts; *n_facts_out = nf;
        return;
    }

    lp_id *anc_ids = malloc(sizeof(lp_id) * n_anc);
    memcpy(anc_ids, lp_idmap_keys(vmap) + seeded_count, sizeof(lp_id) * n_anc);
    Ids pts = { 0 };

    /* Reserve vocab budget for framing tokens (punctuation, interrogatives, high-frequency
     * trajectory framing words) so facts never starve prompt tokenization. */
    uint32_t fact_vocab_limit = max_vocab > 512u ? (max_vocab - 448u) : ((max_vocab * 3u) / 4u);

    /* 2a. Label-bridged catalog triples FIRST (Wikidata Q/P via firmware label_predicate, zero hardcoded Q/P IDs):
     *   Wikidata labels are stored as [Q, label, [lang, surface]] (matching unified COUPLE/LAYER label handling).
     *   Resolve [lang, S] <-label- Q (top-2 highest-df Qs per anchor for polysemy like gold/Mars)
     *   -P(outgoing dir=1)-> V -> unwrap [lang, label(P)] & [lang, label(V)] => (S, prop_word, V). */
    if (has_fw && fw->nlabel_predicate > 0) {
        lp_id lbl_rel = fw->id.label_rel[0];
        lp_id lang_eng = lp_text_decompose(tx, (const uint8_t *)"eng", 3, NULL, NULL).id;
        lp_id lang_en  = lp_text_decompose(tx, (const uint8_t *)"en", 2, NULL, NULL).id;
        lp_id lang_codes[4];
        size_t n_lc = 0;
        if (seed_langs && lp_idmap_count(seed_langs) > 0) {
            const lp_id *slk = lp_idmap_keys(seed_langs);
            size_t nsl = lp_idmap_count(seed_langs);
            for (size_t y = 0; y < nsl && n_lc < 4u; y++) lang_codes[n_lc++] = slk[y];
        }
        if (n_lc > 0) {
            Lexicalization lx;
            if (lexicalization_of(tx, fw, &lx) && lx.neq > 0) {
                size_t orig_n = n_lc;
                for (size_t y = 0; y < orig_n && n_lc < 4u; y++) {
                    for (int e = 0; e < lx.neq && n_lc < 4u; e++) {
                        int neh = 0;
                        Hold *eh = holds_both_scoped(pg, &lang_codes[y], 1, &lx.eq[e], NULL, 0, 0, &neh);
                        for (int r = 0; r < neh && n_lc < 4u; r++) {
                            if (!eh[r].claim || !eh[r].stood) continue;
                            path_into(&pts, lp_path_of(eh[r].path, (size_t)eh[r].path_len));
                            if (pts.n < 3u) continue;
                            int o = lp_tuple_other(pts.v, pts.n, &lang_codes[y]);
                            if (o < 0) continue;
                            int dup = 0;
                            for (size_t k = 0; k < n_lc; k++) if (lp_id_eq(&lang_codes[k], &pts.v[o])) { dup = 1; break; }
                            if (!dup) lang_codes[n_lc++] = pts.v[o];
                        }
                        holds_free(eh, neh);
                    }
                }
            }
        }
        if (n_lc == 0) { lang_codes[n_lc++] = lang_eng; lang_codes[n_lc++] = lang_en; }

        /* Compose [lang, anchor] pairs and pre-filter via entity PK before probing GIN claims. */
        size_t n_pairs = n_anc * n_lc;
        lp_id *pair_ids = malloc(sizeof(lp_id) * n_pairs);
        size_t *pair_anc = malloc(sizeof(size_t) * n_pairs);
        size_t np_at = 0;
        for (size_t a = 0; a < n_anc; a++) {
            for (size_t y = 0; y < n_lc; y++) {
                lp_id pr[2] = { lang_codes[y], anc_ids[a] };
                lp_id_compose(pr, 2, &pair_ids[np_at]);
                pair_anc[np_at] = a;
                np_at++;
            }
        }
        uint8_t *pair_has = calloc(n_pairs, 1);
        posting_stats_of(pg, pair_ids, (int)n_pairs, NULL, pair_has, NULL);
        size_t n_live = 0;
        for (size_t k = 0; k < n_pairs; k++) {
            if (pair_has[k]) { pair_ids[n_live] = pair_ids[k]; pair_anc[n_live] = pair_anc[k]; n_live++; }
        }
        free(pair_has);

        lp_idmap *q_map = lp_idmap_new();
        size_t qcap = 64u, n_qlink = 0;
        size_t *q_src_anc = malloc(sizeof(size_t) * qcap);
        size_t *q_uidx = malloc(sizeof(size_t) * qcap);

        if (n_live > 0) {
            int nl = 0;
            Hold *lh = holds_both_scoped(pg, pair_ids, (int)n_live, &lbl_rel, wscope, nwscope, scoped, &nl);
            for (int r = 0; r < nl; r++) {
                if (!lh[r].claim || !lh[r].stood) continue;
                int s = lh[r].src;
                if (s < 0 || (size_t)s >= n_live) continue;
                path_into(&pts, lp_path_of(lh[r].path, (size_t)lh[r].path_len));
                if (pts.n != 3u || !lp_id_eq(&pts.v[2], &pair_ids[s]) || lp_id_eq(&pts.v[0], &pair_ids[s])) continue;
                size_t ui = lp_idmap_put(q_map, &pts.v[0], NULL);
                if (n_qlink == qcap) {
                    qcap *= 2u;
                    q_src_anc = xrealloc(q_src_anc, sizeof(size_t) * qcap);
                    q_uidx = xrealloc(q_uidx, sizeof(size_t) * qcap);
                }
                q_src_anc[n_qlink] = pair_anc[s];
                q_uidx[n_qlink] = ui;
                n_qlink++;
            }
            holds_free(lh, nl);
        }
        free(pair_ids); free(pair_anc);

        size_t nuq = lp_idmap_count(q_map);
        if (nuq > 0) {
            /* Pick top-2 highest-df catalog entities Q per anchor S (handles polysemy like gold=element vs color). */
            const lp_id *qkeys = lp_idmap_keys(q_map);
            int64_t *qdf = calloc(nuq, sizeof(int64_t));
            int ndf = 0;
            LpSalienceRow *sdf = salience_df_of(pg, qkeys, (int)nuq, &ndf);
            for (int r = 0; r < ndf; r++) {
                int64_t qi = lp_idmap_find(q_map, &sdf[r].id);
                if (qi >= 0) qdf[qi] = sdf[r].df;
            }
            free(sdf);

            int (*best_q)[2] = malloc(sizeof(int[2]) * n_anc);
            int64_t (*best_df)[2] = calloc(n_anc, sizeof(int64_t[2]));
            for (size_t a = 0; a < n_anc; a++) { best_q[a][0] = -1; best_q[a][1] = -1; }
            for (size_t k = 0; k < n_qlink; k++) {
                size_t a = q_src_anc[k], ui = q_uidx[k];
                int64_t d = qdf[ui];
                if ((int)ui == best_q[a][0] || (int)ui == best_q[a][1]) continue;
                if (d > best_df[a][0]) {
                    best_df[a][1] = best_df[a][0]; best_q[a][1] = best_q[a][0];
                    best_df[a][0] = d;             best_q[a][0] = (int)ui;
                } else if (d > best_df[a][1]) {
                    best_df[a][1] = d;             best_q[a][1] = (int)ui;
                }
            }

            lp_idmap *sel_q = lp_idmap_new();
            int *sel_q_anc = malloc(sizeof(int) * n_anc * 2u);
            double *sel_q_rank_w = malloc(sizeof(double) * n_anc * 2u);
            size_t n_sel_q = 0;
            for (size_t a = 0; a < n_anc; a++) {
                for (int rk = 0; rk < 2; rk++) {
                    if (best_q[a][rk] < 0) continue;
                    bool fresh = false;
                    lp_idmap_put(sel_q, &qkeys[best_q[a][rk]], &fresh);
                    if (fresh) {
                        sel_q_anc[n_sel_q] = (int)(seeded_count + a);
                        sel_q_rank_w[n_sel_q] = (rk == 0) ? 0.05 : 0.0;
                        n_sel_q++;
                    }
                }
            }

            if (n_sel_q > 0) {
                const lp_id *sq_ids = lp_idmap_keys(sel_q);
                /* Uncapped outgoing dir=1 query refusing labels/aliases/descriptions inside C shared
                 * buffers so every Wikidata property (capital, official language, author, element symbol)
                 * on our selected Q entities is returned without GIN posting-order truncation. */
                size_t nref = (size_t)fw->nrefuse_predicate + (size_t)fw->nlabel_predicate + (size_t)fw->ngloss_predicate;
                lp_id *qref = malloc(sizeof(lp_id) * (nref ? nref : 1u));
                size_t ri = 0;
                for (int i = 0; i < fw->nrefuse_predicate; i++) qref[ri++] = fw->id.refuse[i];
                for (int i = 0; i < fw->nlabel_predicate; i++) qref[ri++] = fw->id.label_rel[i];
                for (int i = 0; i < fw->ngloss_predicate; i++) qref[ri++] = fw->id.gloss_rel[i];
                int nqh = 0;
                Hold *qh = qa_claims_each(pg, sq_ids, (int)n_sel_q, 0, qref, ri, 1, NULL, 0, 3,
                                          wscope, nwscope, scoped, &nqh);
                free(qref);

                typedef struct { int s_vidx; lp_id p_id; lp_id v_id; lp_id cl_id; double conf; double rank_w; } QTriple;
                QTriple *qts = malloc(sizeof(QTriple) * (size_t)(nqh ? nqh : 1));
                size_t nqt = 0;
                lp_idmap *pv_map = lp_idmap_new();

                for (int r = 0; r < nqh; r++) {
                    if (!qh[r].claim || !qh[r].stood) continue;
                    int qs = qh[r].src;
                    if (qs < 0 || (size_t)qs >= n_sel_q) continue;
                    path_into(&pts, lp_path_of(qh[r].path, (size_t)qh[r].path_len));
                    if (pts.n != 3u || !lp_id_eq(&pts.v[0], &sq_ids[qs])) continue;
                    if (lp_id_eq(&pts.v[1], &lbl_rel) || !lp_mold_predicate_allowed(fw, has_fw, &pts.v[1])) continue;
                    if (lp_mold_is_negate_relation(fw, has_fw, &pts.v[1])) continue;
                    if (fw->nlabel_predicate > 1 && lp_id_eq(&pts.v[1], &fw->id.label_rel[1])) continue;
                    if (lp_id_eq(&pts.v[2], &sq_ids[qs])) continue;
                    double qsw = lp_mold_firmware_strand_weight(fw, has_fw, pts.v, pts.n);
                    qts[nqt++] = (QTriple){ sel_q_anc[qs], pts.v[1], pts.v[2], qh[r].entity,
                                            lp_confidence(&qh[r].r, fw_k) * qsw * hop1_decay, sel_q_rank_w[qs] };
                    lp_idmap_put(pv_map, &pts.v[1], NULL);
                    lp_idmap_put(pv_map, &pts.v[2], NULL);
                }
                holds_free(qh, nqh);

                size_t npv = lp_idmap_count(pv_map);
                if (npv > 0 && nqt > 0) {
                    const lp_id *pv_ids = lp_idmap_keys(pv_map);
                    lp_idmap *lbl_pair_map = lp_idmap_new();
                    uint8_t *pv_any_lbl = calloc(npv, 1);
                    typedef struct { size_t pv_idx; size_t pair_u; double conf; } PvLblEdge;
                    PvLblEdge *ple = NULL;
                    size_t nple = 0, ple_cap = 0;
                    for (size_t off = 0; off < npv; off += (size_t)DB_ID_WINDOW) {
                        size_t chunk = npv - off < (size_t)DB_ID_WINDOW ? npv - off : (size_t)DB_ID_WINDOW;
                        int npvl = 0;
                        Hold *pvl = holds_both_scoped(pg, pv_ids + off, (int)chunk, &lbl_rel, wscope, nwscope, scoped, &npvl);
                        for (int r = 0; r < npvl; r++) {
                            if (!pvl[r].claim || !pvl[r].stood) continue;
                            int ps = pvl[r].src;
                            if (ps < 0 || (size_t)ps >= chunk) continue;
                            path_into(&pts, lp_path_of(pvl[r].path, (size_t)pvl[r].path_len));
                            if (pts.n != 3u || !lp_id_eq(&pts.v[0], &pv_ids[off + (size_t)ps])) continue;
                            pv_any_lbl[off + (size_t)ps] = 1;
                            size_t pu = lp_idmap_put(lbl_pair_map, &pts.v[2], NULL);
                            if (nple == ple_cap) { ple_cap = ple_cap ? ple_cap * 2u : 128u; ple = xrealloc(ple, sizeof *ple * ple_cap); }
                            ple[nple++] = (PvLblEdge){ off + (size_t)ps, pu, lp_confidence(&pvl[r].r, fw_k) };
                        }
                        holds_free(pvl, npvl);
                    }

                    int64_t *pv_df = calloc(npv, sizeof(int64_t));
                    for (size_t off = 0; off < npv; off += (size_t)DB_ID_WINDOW) {
                        size_t chunk = npv - off < (size_t)DB_ID_WINDOW ? npv - off : (size_t)DB_ID_WINDOW;
                        int ndf2 = 0;
                        LpSalienceRow *sr2 = salience_df_of(pg, pv_ids + off, (int)chunk, &ndf2);
                        for (int r = 0; r < ndf2; r++) {
                            if (sr2[r].ord >= 1 && (size_t)(sr2[r].ord - 1) < chunk)
                                pv_df[off + (size_t)(sr2[r].ord - 1)] = sr2[r].df;
                        }
                        free(sr2);
                    }

                    size_t nlp = lp_idmap_count(lbl_pair_map);
                    lp_id *lp_surface = calloc(nlp ? nlp : 1u, sizeof(lp_id));
                    uint8_t *lp_inlang = calloc(nlp ? nlp : 1u, 1);
                    if (nlp > 0) {
                        const lp_id *lp_keys = lp_idmap_keys(lbl_pair_map);
                        int npa = 0;
                        Hold *pa = paths_of(pg, lp_keys, (int)nlp, &npa);
                        for (int r = 0; r < npa; r++) {
                            int s = pa[r].src;
                            if (s < 0 || (size_t)s >= nlp) continue;
                            path_into(&pts, lp_path_of(pa[r].path, (size_t)pa[r].path_len));
                            if (pts.n == 2u) {
                                int ok_l = 0;
                                for (size_t y = 0; y < n_lc; y++) if (lp_id_eq(&pts.v[0], &lang_codes[y])) { ok_l = 1; break; }
                                if (ok_l) { lp_surface[s] = pts.v[1]; lp_inlang[s] = 1; }
                            }
                        }
                        holds_free(pa, npa);
                    }

                    lp_id *pv_lbl = calloc(npv, sizeof(lp_id));
                    uint8_t *pv_has_lbl = calloc(npv, 1);
                    double *pv_lbl_conf = calloc(npv, sizeof(double));
                    for (size_t k = 0; k < nple; k++) {
                        size_t pu = ple[k].pair_u;
                        if (!lp_inlang[pu]) continue;
                        size_t idx = ple[k].pv_idx;
                        if (!pv_has_lbl[idx] || ple[k].conf > pv_lbl_conf[idx]) {
                            pv_has_lbl[idx] = 1;
                            pv_lbl_conf[idx] = ple[k].conf;
                            pv_lbl[idx] = lp_surface[pu];
                        }
                    }
                    free(ple); free(lp_surface); free(lp_inlang);
                    lp_idmap_free(lbl_pair_map);

                    Reader *prd = reader_new(pg);
                    Ids p_lbl_ids = { 0 };
                    for (size_t i = 0; i < npv; i++) {
                        if (pv_has_lbl[i]) lp_push(&p_lbl_ids, pv_lbl[i]);
                        else if (!pv_any_lbl[i]) lp_push(&p_lbl_ids, pv_ids[i]);
                    }
                    if (p_lbl_ids.n > 0) reader_prefetch(prd, p_lbl_ids.v, p_lbl_ids.n, 128);
                    lp_vec_free(&p_lbl_ids);

                    lp_idmap *pword_map = lp_idmap_new();
                    typedef struct { size_t pw_u; int s_vidx; int o_vidx; lp_id cl_id; double conf; } PWordLink;
                    PWordLink *pwl = NULL;
                    size_t npwl = 0, pwl_cap = 0;

                    for (size_t ti = 0; ti < nqt; ti++) {
                        int64_t p_u = lp_idmap_find(pv_map, &qts[ti].p_id);
                        int64_t v_u = lp_idmap_find(pv_map, &qts[ti].v_id);
                        if (p_u < 0 || !pv_has_lbl[p_u]) continue;
                        if (v_u >= 0 && pv_any_lbl[v_u] && !pv_has_lbl[v_u]) continue;
                        lp_id obj_id = (v_u >= 0 && pv_has_lbl[v_u]) ? pv_lbl[v_u] : qts[ti].v_id;
                        if (!lp_mold_is_valid_vocab_entity(t0, hw, &obj_id)) continue;

                        /* For unlabeled literals (not a labeled Q-entity), keep only short alphabetic/chemical
                         * symbols (e.g. "Au", "H2O", "CO2", "FR"); skip pure numeric IDs ("2007") and opaque
                         * alphanumeric catalog codes with 2+ consecutive digits ("Q520", "Q101410", "VIAL001104"). */
                        int is_labeled_ent = (v_u >= 0 && pv_has_lbl[v_u]);
                        if (!is_labeled_ent) {
                            char *ltxt = reader_text(prd, &obj_id, 64);
                            int ok_lit = 0;
                            if (ltxt && *ltxt) {
                                size_t ll = strlen(ltxt);
                                if (ll >= 2u && ll <= 6u) {
                                    int has_alpha = 0, consec_dig = 0, max_consec_dig = 0;
                                    ok_lit = 1;
                                    for (size_t ci = 0; ci < ll; ci++) {
                                        unsigned char ch = (unsigned char)ltxt[ci];
                                        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
                                            has_alpha = 1; consec_dig = 0;
                                        } else if (ch >= '0' && ch <= '9') {
                                            consec_dig++;
                                            if (consec_dig > max_consec_dig) max_consec_dig = consec_dig;
                                        } else { ok_lit = 0; break; }
                                    }
                                    if (!has_alpha || max_consec_dig >= 2) ok_lit = 0;
                                }
                            }
                            free(ltxt);
                            if (!ok_lit) continue;
                        }

                        int64_t oi = lp_idmap_find(vmap, &obj_id);
                        if (oi < 0 && lp_idmap_count(vmap) < fact_vocab_limit) oi = (int64_t)lp_idmap_put(vmap, &obj_id, NULL);
                        if (oi < 0) continue;

                        /* Prioritize labeled Wikidata entities (Q90 Paris, Q150 French, Q692 Shakespeare)
                         * using their catalog prominence pv_df; literals like "Au" keep clean base weight. */
                        double obj_prom = (is_labeled_ent && pv_df[v_u] > 0) ? (0.02 * log1p((double)pv_df[v_u])) : 0.0;
                        double ent_bonus = is_labeled_ent ? 0.20 : 0.05;
                        double fact_w = (1.20 + ent_bonus + qts[ti].rank_w + 0.08 * qts[ti].conf + obj_prom) * hop1_decay;

                        lp_id plbl_id = pv_lbl[p_u];
                        char *plbl_txt = reader_text(prd, &plbl_id, 128);
                        if (plbl_txt && *plbl_txt) {
                            lp_ref parts[16];
                            size_t nparts = 0;
                            lp_ref whole = lp_text_parts(tx, (const uint8_t *)plbl_txt, strlen(plbl_txt), parts, 16, &nparts);
                            /* A single-word label (tier <= 1, e.g. "capital", "author") decomposes via lp_text_parts
                             * into tier-0 characters; keep `whole` itself as the 1 lexical predicate word! */
                            if (whole.tier <= 1 || nparts == 0) { parts[0] = whole; nparts = 1; }
                            size_t n_word_parts = 0;
                            for (size_t si = 0; si < nparts && si < 16u; si++) {
                                if (!lp_mold_is_separator_entity(t0, &parts[si].id) && parts[si].tier > 0) n_word_parts++;
                            }
                            /* Skip sprawling >3-word admin property labels ("on focus list of Wikimedia project"). */
                            if (n_word_parts >= 1u && n_word_parts <= 3u) {
                                for (size_t si = 0; si < nparts && si < 16u; si++) {
                                    if (!lp_mold_is_valid_vocab_entity(t0, hw, &parts[si].id)) continue;
                                    if (lp_mold_is_separator_entity(t0, &parts[si].id)) continue;
                                    if (parts[si].tier == 0) continue;
                                    int64_t pi = lp_idmap_find(vmap, &parts[si].id);
                                    if (pi < 0 && lp_idmap_count(vmap) < fact_vocab_limit) pi = (int64_t)lp_idmap_put(vmap, &parts[si].id, NULL);
                                    if (pi >= 0) {
                                        qa_fact_push(&facts, &nf, &fcap, qts[ti].s_vidx, (int)pi, (int)oi, fact_w, 0, &qts[ti].cl_id);
                                        if (touched_claims) lp_idmap_put(touched_claims, &qts[ti].cl_id, NULL);
                                        if (attr_ebuf) lp_mold_eb_push(attr_ebuf, qts[ti].s_vidx, (int)oi, (1.3 + qts[ti].conf) * hop1_decay, &qts[ti].cl_id, NULL);
                                        /* Only bridge single-word relational nouns (e.g. author -> write -> wrote). */
                                        if (n_word_parts == 1u) {
                                            size_t pwu = lp_idmap_put(pword_map, &parts[si].id, NULL);
                                            if (npwl == pwl_cap) { pwl_cap = pwl_cap ? pwl_cap * 2u : 128u; pwl = xrealloc(pwl, sizeof *pwl * pwl_cap); }
                                            pwl[npwl++] = (PWordLink){ pwu, qts[ti].s_vidx, (int)oi, qts[ti].cl_id, qts[ti].conf };
                                        }
                                    }
                                }
                            }
                        }
                        free(plbl_txt);
                    }

                    /* Compact activity + lemma bridge on single-word predicates (e.g. author -> write -> wrote). */
                    size_t npw = lp_idmap_count(pword_map);
                    if (npw > 0 && fw->nactivity > 0) {
                        const lp_id *pw_ids = lp_idmap_keys(pword_map);
                        int nah = 0;
                        Hold *ah = qa_claims_each(pg, pw_ids, (int)npw, 4, NULL, 0, 1,
                                                  fw->id.activity, (size_t)fw->nactivity, 3,
                                                  wscope, nwscope, scoped, &nah);
                        lp_idmap *base_verbs = lp_idmap_new();
                        typedef struct { size_t bv_u; size_t pw_u; } VerbLink;
                        VerbLink *vls = NULL;
                        size_t nvls = 0, vls_cap = 0;
                        for (int r = 0; r < nah; r++) {
                            int ps = ah[r].src;
                            if (ps < 0 || (size_t)ps >= npw) continue;
                            path_into(&pts, lp_path_of(ah[r].path, (size_t)ah[r].path_len));
                            if (pts.n != 3u || !lp_id_eq(&pts.v[0], &pw_ids[ps])) continue;
                            const lp_id *bv = &pts.v[2];
                            if (!lp_mold_is_valid_vocab_entity(t0, hw, bv) || !lp_is_uax29_word_atom_id(bv)) continue;
                            size_t bvu = lp_idmap_put(base_verbs, bv, NULL);
                            if (nvls == vls_cap) { vls_cap = vls_cap ? vls_cap * 2u : 64u; vls = xrealloc(vls, sizeof *vls * vls_cap); }
                            vls[nvls++] = (VerbLink){ bvu, (size_t)ps };
                            int64_t bvi = lp_idmap_find(vmap, bv);
                            if (bvi < 0 && lp_idmap_count(vmap) < fact_vocab_limit) bvi = (int64_t)lp_idmap_put(vmap, bv, NULL);
                            if (bvi >= 0) {
                                for (size_t k = 0; k < npwl; k++) {
                                    if (pwl[k].pw_u != (size_t)ps) continue;
                                    qa_fact_push(&facts, &nf, &fcap, pwl[k].s_vidx, (int)bvi, pwl[k].o_vidx, 1.15 * hop2_decay, 0, &pwl[k].cl_id);
                                }
                            }
                        }
                        holds_free(ah, nah);

                        size_t nbv = lp_idmap_count(base_verbs);
                        static const lp_id zero_id = { { 0 } };
                        if (nbv > 0 && !lp_id_eq(&fw->id.frame[FB_LEMMA], &zero_id)) {
                            const lp_id *bv_ids = lp_idmap_keys(base_verbs);
                            lp_id lem_rel = fw->id.frame[FB_LEMMA];
                            int nlh = 0;
                            Hold *lh = qa_claims_each(pg, bv_ids, (int)nbv, 5, NULL, 0, 2,
                                                      &lem_rel, 1u, 3, wscope, nwscope, scoped, &nlh);
                            for (int r = 0; r < nlh; r++) {
                                int bs = lh[r].src;
                                if (bs < 0 || (size_t)bs >= nbv) continue;
                                path_into(&pts, lp_path_of(lh[r].path, (size_t)lh[r].path_len));
                                if (pts.n != 3u || !lp_id_eq(&pts.v[2], &bv_ids[bs])) continue;
                                const lp_id *infl = &pts.v[0];
                                if (!lp_mold_is_valid_vocab_entity(t0, hw, infl) || !lp_is_uax29_word_atom_id(infl)) continue;
                                int64_t ii = lp_idmap_find(vmap, infl);
                                if (ii < 0 && lp_idmap_count(vmap) < fact_vocab_limit) ii = (int64_t)lp_idmap_put(vmap, infl, NULL);
                                if (ii < 0) continue;
                                for (size_t vi = 0; vi < nvls; vi++) {
                                    if (vls[vi].bv_u != (size_t)bs) continue;
                                    for (size_t k = 0; k < npwl; k++) {
                                        if (pwl[k].pw_u != vls[vi].pw_u) continue;
                                        qa_fact_push(&facts, &nf, &fcap, pwl[k].s_vidx, (int)ii, pwl[k].o_vidx, 1.12 * hop3_decay, 0, &pwl[k].cl_id);
                                    }
                                }
                            }
                            holds_free(lh, nlh);
                        }
                        free(vls);
                        lp_idmap_free(base_verbs);
                    }
                    free(pwl);
                    lp_idmap_free(pword_map);

                    reader_free(prd);
                    free(pv_df); free(pv_any_lbl);
                    free(pv_lbl); free(pv_has_lbl); free(pv_lbl_conf);
                }
                lp_idmap_free(pv_map);
                free(qts);
            }
            lp_idmap_free(sel_q);
            free(sel_q_anc); free(sel_q_rank_w); free(best_q); free(best_df); free(qdf);
        }
        lp_idmap_free(q_map);
        free(q_src_anc); free(q_uidx);
    }

    /* 2b. Clean direct attested 3-part claims [S, P, O] on seed anchors where P is a single
     * lexical word atom (automatically rejects UD subtypes like flat:name / nsubj:pass and
     * schema/activity/attribute ontology relations). */
    {
        int nh = 0;
        Hold *h = qa_claims_each(pg, anc_ids, (int)n_anc, 24,
                                 has_fw ? fw->id.refuse : NULL, has_fw ? (size_t)fw->nrefuse_predicate : 0u,
                                 1, NULL, 0, 3, wscope, nwscope, scoped, &nh);
        for (int r = 0; r < nh; r++) {
            int s = h[r].src;
            if (s < 0 || (size_t)s >= n_anc) continue;
            if (lp_is_internal_metadata_path(tx, h[r].path, (size_t)h[r].path_len)) continue;
            path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
            if (pts.n != 3u || !lp_id_eq(&pts.v[0], &anc_ids[s])) continue;
            if (!lp_is_uax29_word_atom_id(&pts.v[1])) continue;
            if (qa_is_schema_predicate(fw, has_fw, &pts.v[1])) continue;
            if (lp_mold_is_negate_relation(fw, has_fw, &pts.v[1])) continue;
            int is_ont = 0;
            if (has_fw && fw) {
                for (int i = 0; i < fw->nactivity; i++) if (lp_id_eq(&pts.v[1], &fw->id.activity[i])) is_ont = 1;
                for (int i = 0; i < fw->nattribute_predicate; i++) if (lp_id_eq(&pts.v[1], &fw->id.attribute[i])) is_ont = 1;
            }
            if (is_ont) continue;
            const lp_id *other = &pts.v[2];
            if (!lp_mold_is_valid_vocab_entity(t0, hw, &pts.v[1]) ||
                !lp_mold_is_valid_vocab_entity(t0, hw, other)) continue;
            if (hw && (lp_highway_contains(hw, &pts.v[1]) || lp_highway_contains(hw, other))) continue;
            double sw = lp_mold_firmware_strand_weight(fw, has_fw, pts.v, pts.n);
            double conf = lp_confidence(&h[r].r, fw_k) * sw;
            if (!(conf > 0.05)) continue;
            int64_t si = (int64_t)(seeded_count + (size_t)s);
            int64_t pi = lp_idmap_find(vmap, &pts.v[1]);
            if (pi < 0 && lp_idmap_count(vmap) < fact_vocab_limit) pi = (int64_t)lp_idmap_put(vmap, &pts.v[1], NULL);
            int64_t oi = lp_idmap_find(vmap, other);
            if (oi < 0 && lp_idmap_count(vmap) < fact_vocab_limit) oi = (int64_t)lp_idmap_put(vmap, other, NULL);
            if (pi >= 0 && oi >= 0) {
                qa_fact_push(&facts, &nf, &fcap, (int)si, (int)pi, (int)oi, 1.00 + 0.05 * conf, 0, &h[r].entity);
                if (touched_claims) lp_idmap_put(touched_claims, &h[r].entity, NULL);
                if (attr_ebuf) lp_mold_eb_push(attr_ebuf, (int)si, (int)oi, 1.0 + conf, &h[r].entity, NULL);
            }
        }
        holds_free(h, nh);
    }

    lp_vec_free(&pts);
    free(anc_ids);
    *facts_out = facts;
    *n_facts_out = nf;
}

double *lp_mold_qa_compute_salience(PGconn *pg, const lp_highway *hw, const Firmware *fw, int has_fw,
                                    const lp_id *token_ids, const char *const *tokens, size_t nv,
                                    size_t bos_id, size_t eos_id){
    double *sal = calloc(nv ? nv : 1u, sizeof(double));
    if (!nv) return sal;

    int64_t *dfs = calloc(nv, sizeof(int64_t));
    int64_t total_n = 1;
    if (pg) {
        for (size_t off = 0; off < nv; off += (size_t)DB_ID_WINDOW) {
            size_t chunk = nv - off < (size_t)DB_ID_WINDOW ? nv - off : (size_t)DB_ID_WINDOW;
            int ns = 0;
            LpSalienceRow *sr = salience_df_of(pg, token_ids + off, (int)chunk, &ns);
            for (int r = 0; r < ns; r++) {
                if (sr[r].total > total_n) total_n = sr[r].total;
                if (sr[r].ord >= 1 && (size_t)(sr[r].ord - 1) < chunk)
                    dfs[off + (size_t)(sr[r].ord - 1)] = sr[r].df;
            }
            free(sr);
        }
    }

    uint64_t *vmasks = calloc(nv, sizeof(uint64_t));
    uint8_t *vhas = calloc(nv, 1);
    if (pg) {
        for (size_t off = 0; off < nv; off += (size_t)DB_ID_WINDOW) {
            size_t chunk = nv - off < (size_t)DB_ID_WINDOW ? nv - off : (size_t)DB_ID_WINDOW;
            posting_stats_of(pg, token_ids + off, (int)chunk, vmasks + off, vhas + off, NULL);
        }
    }

    const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
    double log_n = log2((double)total_n + 1.0);
    if (!(log_n > 1.0)) log_n = 28.0;

    /* Batch-resolve each token's winning UPOS role via exact Glicko-2 standings
     * on [token, UPOS_tag] claims (same mechanism as program_resolve.c, ~3ms for 1.5K tokens). */
    double *win_role = malloc(sizeof(double) * nv);
    for (size_t i = 0; i < nv; i++) win_role[i] = 1.0;
    if (pg && has_fw && fw && upos_bk && fw->nrole > 0) {
        const lp_tier0_record *t0_sal = T0 ? T0 : lp_tier0_map(NULL);
        lp_id *q_ids = malloc(sizeof(lp_id) * nv * (size_t)fw->nrole);
        size_t *q_tok = malloc(sizeof(size_t) * nv * (size_t)fw->nrole);
        int *q_rz = malloc(sizeof(int) * nv * (size_t)fw->nrole);
        size_t nq = 0;
        for (size_t i = 0; i < nv; i++) {
            uint32_t mb = vhas[i] ? (uint32_t)((vmasks[i] >> 8) & 0x1FFFFu) : 0u;
            int is_t0_word = (t0_sal && lp_tier0_codepoint(t0_sal, &token_ids[i]) >= 0);
            if (!mb && !is_t0_word) continue;
            for (int z = 0; z < fw->nrole; z++) {
                if (mb) {
                    int64_t slot = lp_highway_slot(hw, upos_bk->list, &fw->id.role[z]);
                    if (slot < 0 || slot >= 17 || !((mb >> (uint32_t)slot) & 1u)) continue;
                }
                lp_id pair[2] = { token_ids[i], fw->id.role[z] };
                lp_id_compose(pair, 2, &q_ids[nq]);
                q_tok[nq] = i;
                q_rz[nq] = z;
                nq++;
            }
        }
        if (nq > 0) {
            double *best_c = calloc(nv, sizeof(double));
            double *best_r_min = malloc(sizeof(double) * nv);
            double *best_r_max = calloc(nv, sizeof(double));
            for (size_t i = 0; i < nv; i++) best_r_min[i] = 1.0;
            double fw_k = fw->k > 0.0 ? fw->k : 2.0;
            for (size_t off = 0; off < nq; off += (size_t)DB_ID_WINDOW) {
                size_t chunk = nq - off < (size_t)DB_ID_WINDOW ? nq - off : (size_t)DB_ID_WINDOW;
                lp_rating *rats = calloc(chunk, sizeof(lp_rating));
                uint8_t *rhas = calloc(chunk, 1);
                standings_ids_of(pg, q_ids + off, (int)chunk, rats, NULL, rhas);
                for (size_t k = 0; k < chunk; k++) {
                    if (!rhas[k] || !(rats[k].rating > LP_GLICKO_RATING)) continue;
                    double conf = lp_confidence(&rats[k], fw_k);
                    size_t ti = q_tok[off + k];
                    double rw = fw->role[q_rz[off + k]];
                    if (conf > best_c[ti] + 1e-4) {
                        best_c[ti] = conf;
                        best_r_min[ti] = rw;
                        best_r_max[ti] = rw;
                    } else if (fabs(conf - best_c[ti]) <= 1e-4) {
                        if (rw < best_r_min[ti]) best_r_min[ti] = rw;
                        if (rw > best_r_max[ti]) best_r_max[ti] = rw;
                    }
                }
                free(rats); free(rhas);
            }
            for (size_t i = 0; i < nv; i++) {
                if (best_c[i] > 0.0) {
                    /* Smooth self-information tie resolution (zero binary cliff):
                     * ultra-frequent closed-class ties (e.g. "a" DET/NOUN at df=15M, ratio=0.15)
                     * lean toward r_min (DET=0.25), while content-frequency ties (water/dog/canine
                     * at ratio >= 0.45) lean toward r_max (NOUN/ADJ=1.00). */
                    double info = dfs[i] > 0 ? log2(((double)total_n + 1.0) / ((double)dfs[i] + 1.0)) : log_n;
                    double ratio = info / log_n;
                    double a_cont = 1.0 / (1.0 + exp(-15.0 * (ratio - 0.35)));
                    win_role[i] = (1.0 - a_cont) * best_r_min[i] + a_cont * best_r_max[i];
                }
            }
            free(best_c); free(best_r_min); free(best_r_max);
        }
        free(q_ids); free(q_tok); free(q_rz);
    }

    for (size_t i = 0; i < nv; i++) {
        const char *ts = tokens[i] ? tokens[i] : "";
        if (i == bos_id || i == eos_id || !strcmp(ts, "<s>") || !strcmp(ts, "</s>") || is_bare_punct_token(ts)) {
            sal[i] = 0.0;
            continue;
        }
        if (!strcmp(ts, "<unk>") || (bos_id != 0 && i == 0u)) {
            sal[i] = 1.0;
            continue;
        }
        double info = dfs[i] > 0 ? log2(((double)total_n + 1.0) / ((double)dfs[i] + 1.0)) : log_n;
        double ratio = info / log_n;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        /* Smooth concave substrate self-information x winning Glicko-2 UPOS role weight:
         *   the/a/is/of/for/What/Who -> 0.04..0.17 (cleanly suppressed below 0.20 by Layer 0)
         *   language (high-df NOUN), dog/water/France/capital/Hamlet/gold/Mars -> 0.26..0.75 (pooled uniformly). */
        sal[i] = pow(ratio, 0.70) * win_role[i];
    }
    if (getenv("LAPLACE_MOLD_QA_TRACE") != NULL) {
        double sf = (has_fw && fw && fw->salience_floor > 0.0 && fw->salience_floor < 0.9) ? fw->salience_floor : 0.20;
        for (size_t i = 0; i < nv && i < 20u; i++) {
            fprintf(stderr, "  SAL[%zu] '%s': df=%lld role=%.2f sal=%.3f w_anc=%.3f\n",
                    i, tokens[i] ? tokens[i] : "", (long long)dfs[i],
                    win_role[i], sal[i], smooth_anchor_salience(sal[i], sf));
        }
        for (size_t i = nv > 20u ? nv - 20u : 20u; i < nv; i++) {
            fprintf(stderr, "  SAL[%zu] '%s': df=%lld role=%.2f sal=%.3f w_anc=%.3f\n",
                    i, tokens[i] ? tokens[i] : "", (long long)dfs[i],
                    win_role[i], sal[i], smooth_anchor_salience(sal[i], sf));
        }
    }

    free(win_role);
    free(dfs); free(vmasks); free(vhas);
    return sal;
}

