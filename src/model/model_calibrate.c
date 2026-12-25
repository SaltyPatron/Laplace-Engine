/* Substrate-calibrated vocabulary pre-filtering, head-to-relation alignment, S3 form-duplication
 * detection, and dead/sink head pruning for `laplace model`. Zero hardcoded relation names or words. */
#include "model_internal.h"
#include "forward/program_internal.h"
#include "laplace/highway.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmp_pair_edge(const void *a, const void *b){
    const ModelPairEdge *x = a, *y = b;
    if (x->r != y->r) return x->r < y->r ? -1 : 1;
    if (x->c != y->c) return x->c < y->c ? -1 : 1;
    if (x->pred_idx != y->pred_idx) return x->pred_idx < y->pred_idx ? -1 : 1;
    return 0;
}

const char *lp_model_head_status_name(ModelHeadStatus st){
    switch (st) {
    case LP_HEAD_ALIGNED:      return "ALIGNED";
    case LP_HEAD_STRUCTURAL:   return "STRUCTURAL";
    case LP_HEAD_PRUNED_FORM:  return "PRUNED-S3-FORM";
    case LP_HEAD_PRUNED_SINK:  return "PRUNED-SINK";
    case LP_HEAD_PRUNED_NOISE: return "PRUNED-NOISE";
    default:                   return "UNBOUND";
    }
}

int lp_model_cal_init(ModelCal *mc, const char *conninfo, const Tok *V, size_t NV,
                      lp_text *tx, int require_db){
    memset(mc, 0, sizeof *mc);
    mc->n_vocab_raw = NV;

    double t0 = now();
    PGconn *pg = require_db ? db_read(conninfo) : db_try(conninfo);
    if (!pg) return -1;

    /* Step 1: Collect unique kind==0 text token IDs and preserve first raw vocab index. */
    lp_idmap *uniq_text = lp_idmap_sized(sizeof(uint32_t));
    for (size_t i = 0; i < NV; i++) {
        if (!V[i].text || V[i].kind != 0) continue;
        mc->n_text_raw++;
        bool fresh = false;
        size_t at = lp_idmap_put(uniq_text, &V[i].id, &fresh);
        if (fresh) *(uint32_t *)lp_idmap_at(uniq_text, at) = (uint32_t)i;
    }
    size_t nu = lp_idmap_count(uniq_text);
    if (nu == 0) {
        lp_idmap_free(uniq_text);
        PQfinish(pg);
        return -1;
    }

    /* Step 2: Batched B-tree PK probe on entity (posting_stats_of with counts=NULL) to filter
     * attested substrate entities vs unattested BPE shards in ~100-250 ms. */
    const lp_id *ukeys = lp_idmap_keys(uniq_text);
    uint64_t *umasks = calloc(nu, sizeof(uint64_t));
    uint8_t *uhas = calloc(nu, 1);
    for (size_t off = 0; off < nu; off += (size_t)DB_ID_WINDOW) {
        size_t chunk = nu - off < (size_t)DB_ID_WINDOW ? nu - off : (size_t)DB_ID_WINDOW;
        posting_stats_of(pg, ukeys + off, (int)chunk, umasks + off, uhas + off, NULL);
    }

    size_t na_all = 0, na_lex = 0;
    for (size_t u = 0; u < nu; u++) {
        if (!uhas[u]) continue;
        na_all++;
        if ((umasks[u] >> 8) & 0x1FFFFULL) na_lex++;
    }
    int use_lex_mask = (na_lex >= 256u);
    size_t na = use_lex_mask ? na_lex : na_all;
    if (na < 16u) {
        free(umasks); free(uhas);
        lp_idmap_free(uniq_text);
        PQfinish(pg);
        return -1;
    }

    mc->enabled = 1;
    mc->n_active = na;
    mc->active_to_raw = malloc(sizeof(uint32_t) * na);
    mc->active_mask = malloc(sizeof(uint64_t) * na);
    mc->active_coords4 = malloc(sizeof(double) * 4u * na);
    mc->in_probe = calloc(na, 1);

    lp_idmap *active_map = lp_idmap_sized(sizeof(uint32_t));
    size_t w = 0;
    for (size_t u = 0; u < nu; u++) {
        if (!uhas[u]) continue;
        if (use_lex_mask && !((umasks[u] >> 8) & 0x1FFFFULL)) continue;
        uint32_t raw_i = *(uint32_t *)lp_idmap_at(uniq_text, u);
        mc->active_to_raw[w] = raw_i;
        mc->active_mask[w] = umasks[u];
        lp_coord_xyzm(&V[raw_i].ref.c, mc->active_coords4 + w * 4u);
        size_t at = lp_idmap_put(active_map, &V[raw_i].id, NULL);
        *(uint32_t *)lp_idmap_at(active_map, at) = (uint32_t)w;
        w++;
    }
    free(umasks); free(uhas);
    lp_idmap_free(uniq_text);

    /* Step 3: Select deterministic calibration probe set P (<= 512 attested content entities,
     * preferring non-zero UPOS mask entities so relation statistics are dense and language-agnostic). */
    enum { MAX_PROBE = 512 };
    uint32_t *upos_pool = malloc(sizeof(uint32_t) * na);
    size_t n_upos = 0;
    for (size_t a = 0; a < na; a++) {
        if ((mc->active_mask[a] >> 8) & 0x1FFFFULL) upos_pool[n_upos++] = (uint32_t)a;
    }

    lp_id probe_ids[MAX_PROBE];
    size_t np = 0;
    if (n_upos >= 64u) {
        size_t take = n_upos < MAX_PROBE ? n_upos : MAX_PROBE;
        for (size_t i = 0; i < take; i++) {
            uint32_t a = upos_pool[(i * n_upos) / take];
            if (!mc->in_probe[a]) {
                mc->in_probe[a] = 1;
                probe_ids[np++] = V[mc->active_to_raw[a]].id;
            }
        }
    } else {
        size_t take = na < MAX_PROBE ? na : MAX_PROBE;
        for (size_t i = 0; i < take; i++) {
            uint32_t a = (uint32_t)((i * na) / take);
            if (!mc->in_probe[a]) {
                mc->in_probe[a] = 1;
                probe_ids[np++] = V[mc->active_to_raw[a]].id;
            }
        }
    }
    free(upos_pool);
    mc->n_probe = np;

    /* Step 4: Single batched indexed claim probe over P to discover the live substrate's own
     * predicates and ground-truth pairs connecting active vocabulary entities. */
    Firmware *fw = calloc(1, sizeof *fw);
    char fw_err[256] = "";
    int has_fw = (fw && firmware_load_checked(NULL, FW_PULL, fw, fw_err, sizeof fw_err) == 0 &&
                  firmware_ids_checked(fw, fw_err, sizeof fw_err) == 0);
    if (has_fw) refuse_named(fw);
    const lp_highway *hw = lp_highway_map(NULL);

    int *hub = calloc(np * 2u, sizeof(int));
    int nh = 0;
    Hold *h = holds_capped_scoped(pg, probe_ids, (int)np, 48, 1, 1, NULL, 0, 0, hub, &nh);
    free(hub);

    lp_idmap *pred_map = lp_idmap_sized(sizeof(uint32_t));
    size_t ecap = 0;
    Ids pts = { 0 };
    for (int r = 0; r < nh; r++) {
        if (!h[r].claim || !h[r].stood) continue;
        if (lp_is_internal_metadata_path(tx, h[r].path, (size_t)h[r].path_len)) continue;
        path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
        if (pts.n != 3u) continue;
        if (has_fw) {
            int refused = 0;
            for (int ri = 0; ri < fw->nrefuse_predicate; ri++) {
                if (lp_id_eq(&pts.v[1], &fw->id.refuse[ri])) { refused = 1; break; }
            }
            if (refused) continue;
        }
        int64_t ai = lp_idmap_find(active_map, &pts.v[0]);
        int64_t bi = lp_idmap_find(active_map, &pts.v[2]);
        if (ai < 0 || bi < 0 || ai == bi) continue;
        uint32_t u0 = *(uint32_t *)lp_idmap_at(active_map, (size_t)ai);
        uint32_t u1 = *(uint32_t *)lp_idmap_at(active_map, (size_t)bi);

        bool pfresh = false;
        size_t pat = lp_idmap_put(pred_map, &pts.v[1], &pfresh);
        uint32_t pidx = (uint32_t)pat;
        if (pfresh) *(uint32_t *)lp_idmap_at(pred_map, pat) = pidx;

        if (mc->in_probe[u0]) {
            if (mc->n_edges == ecap) {
                ecap = ecap ? ecap * 2u : 1024u;
                mc->edges = xrealloc(mc->edges, sizeof(ModelPairEdge) * ecap);
            }
            mc->edges[mc->n_edges++] = (ModelPairEdge){ u0, u1, pidx };
        }
        if (mc->in_probe[u1]) {
            if (mc->n_edges == ecap) {
                ecap = ecap ? ecap * 2u : 1024u;
                mc->edges = xrealloc(mc->edges, sizeof(ModelPairEdge) * ecap);
            }
            mc->edges[mc->n_edges++] = (ModelPairEdge){ u1, u0, pidx };
        }
    }
    lp_vec_free(&pts);
    holds_free(h, nh);
    free(fw);
    lp_idmap_free(active_map);

    /* Deduplicate edges and resolve realized text labels for discovered predicates. */
    if (mc->n_edges > 1u) lp_sort(mc->edges, mc->n_edges, sizeof(ModelPairEdge), cmp_pair_edge);
    size_t out_e = 0, uniq_rc = 0;
    for (size_t i = 0; i < mc->n_edges; i++) {
        if (out_e > 0 &&
            mc->edges[out_e - 1u].r == mc->edges[i].r &&
            mc->edges[out_e - 1u].c == mc->edges[i].c &&
            mc->edges[out_e - 1u].pred_idx == mc->edges[i].pred_idx) continue;
        if (out_e == 0 ||
            mc->edges[out_e - 1u].r != mc->edges[i].r ||
            mc->edges[out_e - 1u].c != mc->edges[i].c) uniq_rc++;
        mc->edges[out_e++] = mc->edges[i];
    }
    mc->n_edges = out_e;
    mc->n_unique_pairs = uniq_rc;

    mc->n_preds = lp_idmap_count(pred_map);
    if (mc->n_preds > 0) {
        mc->preds = calloc(mc->n_preds, sizeof(ModelPredInfo));
        const lp_id *pkeys = lp_idmap_keys(pred_map);
        for (size_t p = 0; p < mc->n_preds; p++) mc->preds[p].pred_id = pkeys[p];
        for (size_t i = 0; i < mc->n_edges; i++) mc->preds[mc->edges[i].pred_idx].total_pairs++;

        Reader *rd = reader_new(pg);
        if (rd) {
            reader_prefetch(rd, pkeys, mc->n_preds, 256);
            for (size_t p = 0; p < mc->n_preds; p++) {
                size_t flen = 0;
                char *ft = reader_full_text(rd, &pkeys[p], &flen);
                if (ft && flen > 0) {
                    mc->preds[p].full_text = ft;
                    mc->preds[p].full_len = flen;
                    lp_ref chk = lp_text_decompose(tx, (const uint8_t *)ft, flen, NULL, NULL);
                    mc->preds[p].text_exact = lp_id_eq(&chk.id, &pkeys[p]) ? 1 : 0;
                    snprintf(mc->preds[p].label, sizeof mc->preds[p].label, "%.*s",
                             (int)(flen < 63u ? flen : 63u), ft);
                } else {
                    free(ft);
                    lp_id_hex(&pkeys[p], mc->preds[p].label);
                }
                if (hw && lp_highway_contains(hw, &pkeys[p]) && !mc->preds[p].label[0])
                    lp_id_hex(&pkeys[p], mc->preds[p].label);
            }
            reader_free(rd);
        } else {
            for (size_t p = 0; p < mc->n_preds; p++) lp_id_hex(&pkeys[p], mc->preds[p].label);
        }
    }
    lp_idmap_free(pred_map);
    PQfinish(pg);

    double speedup = (mc->n_vocab_raw > 0 && mc->n_active > 0)
        ? ((double)mc->n_vocab_raw * (double)mc->n_vocab_raw) / ((double)mc->n_active * (double)mc->n_active)
        : 1.0;
    printf("substrate calibration: %'zu / %'zu attested active entities (%.1f%% of %'zu text; %.1fx FLOP compaction) | %zu probe seeds, %'zu curated pairs across %zu discovered predicates (%.2f s)\n",
           mc->n_active, mc->n_vocab_raw,
           mc->n_text_raw ? (100.0 * (double)mc->n_active / (double)mc->n_text_raw) : 0.0,
           mc->n_text_raw, speedup, mc->n_probe, mc->n_unique_pairs, mc->n_preds, now() - t0);
    return 0;
}

void lp_model_cal_free(ModelCal *mc){
    if (!mc) return;
    for (size_t p = 0; p < mc->n_preds; p++) free(mc->preds[p].full_text);
    free(mc->preds);
    free(mc->edges);
    free(mc->active_to_raw);
    free(mc->active_mask);
    free(mc->active_coords4);
    free(mc->in_probe);
    free(mc->reports);
    memset(mc, 0, sizeof *mc);
}

static size_t lower_bound_rc(const ModelPairEdge *edges, size_t n, uint32_t r, uint32_t c){
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (edges[mid].r < r || (edges[mid].r == r && edges[mid].c < c)) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

ModelHeadReport *lp_model_cal_evaluate(ModelCal *mc, const char *plane, int layer, int head,
                                       const lp_rowsig_hit *pos, size_t npos,
                                       const lp_rowsig_hit *neg, size_t nneg,
                                       const TwoSidedCal *cal){
    if (mc->n_reports == mc->cap_reports) {
        mc->cap_reports = mc->cap_reports ? mc->cap_reports * 2u : 64u;
        mc->reports = xrealloc(mc->reports, sizeof(ModelHeadReport) * mc->cap_reports);
    }
    ModelHeadReport *rep = &mc->reports[mc->n_reports++];
    memset(rep, 0, sizeof *rep);
    rep->layer = layer;
    rep->head = head;
    snprintf(rep->plane, sizeof rep->plane, "%s", plane ? plane : "?");
    rep->r_eff = cal ? cal->r_eff : 0.0;
    rep->z_pos = cal ? cal->z_pos : 0.0f;
    rep->raw_pos = npos;
    rep->raw_neg = nneg;
    rep->best_pred_idx = -1;
    rep->status = LP_HEAD_UNBOUND;
    if (!mc->enabled) return rep;

    /* Measure S3/B4 form-geometry overlap and attention-sink column concentration. */
    size_t form_checked = 0, form_near = 0;
    size_t f_stride = npos > 4096u ? (npos / 4096u) : 1u;
    for (size_t i = 0; i < npos; i += f_stride) {
        uint32_t r = pos[i].row, c = pos[i].col;
        if (r >= mc->n_active || c >= mc->n_active || r == c) continue;
        double ang = lp_angle4(mc->active_coords4 + (size_t)r * 4u, mc->active_coords4 + (size_t)c * 4u);
        form_checked++;
        if (isfinite(ang) && ang < 0.14) form_near++;
    }
    rep->form_frac = form_checked ? ((double)form_near / (double)form_checked) : 0.0;

    uint32_t *col_cnt = mc->n_active ? calloc(mc->n_active, sizeof(uint32_t)) : NULL;
    uint32_t max_col = 0;
    if (col_cnt) {
        for (size_t i = 0; i < npos; i++) {
            uint32_t r = pos[i].row, c = pos[i].col;
            if (r >= mc->n_active || c >= mc->n_active || r == c) continue;
            uint32_t v = ++col_cnt[c];
            if (v > max_col) max_col = v;
        }
        free(col_cnt);
    }
    rep->sink_share = mc->n_active ? ((double)max_col / (double)mc->n_active) : 0.0;

    /* Measure curated substrate relation alignment & empirical lift over probe entities. */
    size_t *pred_hits = mc->n_preds ? calloc(mc->n_preds, sizeof(size_t)) : NULL;
    size_t n_probed_hits = 0, matched_any = 0;
    for (size_t i = 0; i < npos; i++) {
        uint32_t r = pos[i].row, c = pos[i].col;
        if (r >= mc->n_active || c >= mc->n_active || r == c) continue;
        if (!mc->in_probe[r]) continue;
        n_probed_hits++;
        size_t at = lower_bound_rc(mc->edges, mc->n_edges, r, c);
        if (at < mc->n_edges && mc->edges[at].r == r && mc->edges[at].c == c) {
            matched_any++;
            while (at < mc->n_edges && mc->edges[at].r == r && mc->edges[at].c == c) {
                if (pred_hits) pred_hits[mc->edges[at].pred_idx]++;
                at++;
            }
        }
    }

    double denom_space = (double)mc->n_probe * (double)(mc->n_active > 1u ? mc->n_active - 1u : 1u);
    double p_any = denom_space > 0.0 ? ((double)mc->n_unique_pairs / denom_space) : 0.0;
    if (n_probed_hits > 0 && p_any > 0.0)
        rep->overall_lift = ((double)matched_any / (double)n_probed_hits) / p_any;

    int best_p = -1;
    double best_lift = 0.0;
    size_t best_hits = 0;
    if (pred_hits && n_probed_hits > 0 && denom_space > 0.0) {
        for (size_t p = 0; p < mc->n_preds; p++) {
            if (pred_hits[p] < 3u || !mc->preds[p].text_exact || mc->preds[p].total_pairs == 0) continue;
            double p_base = (double)mc->preds[p].total_pairs / denom_space;
            double lift = ((double)pred_hits[p] / (double)n_probed_hits) / p_base;
            if (lift > best_lift || (lift == best_lift && pred_hits[p] > best_hits)) {
                best_lift = lift;
                best_hits = pred_hits[p];
                best_p = (int)p;
            }
        }
    }
    free(pred_hits);

    rep->best_pred_idx = best_p;
    rep->best_lift = best_lift;
    rep->best_hits = best_hits;
    if (best_p >= 0) snprintf(rep->best_rel, sizeof rep->best_rel, "%s", mc->preds[best_p].label);
    else snprintf(rep->best_rel, sizeof rep->best_rel, "-");

    /* Continuous calibrated pruning & specialization classification.
     * Any head where >= 25% of all rows collapse onto the same few sink columns
     * is an unconditional attention sink (even if that sink token matches a
     * high-frequency function-word predicate like det/cc). */
    if ((rep->r_eff < 2.0 && matched_any == 0) ||
        rep->sink_share >= 0.25 ||
        (rep->sink_share >= 0.12 && rep->best_lift < 5.0)) {
        rep->status = LP_HEAD_PRUNED_SINK;
    } else if (rep->form_frac >= 0.55 && rep->best_lift < 3.0) {
        rep->status = LP_HEAD_PRUNED_FORM;
    } else if (mc->n_unique_pairs >= 64u && n_probed_hits >= 16u && rep->overall_lift <= 1.0 && rep->best_lift < 2.5) {
        rep->status = LP_HEAD_PRUNED_NOISE;
    } else if (best_p >= 0 && best_lift >= 2.5) {
        rep->status = LP_HEAD_ALIGNED;
    } else {
        rep->status = LP_HEAD_STRUCTURAL;
    }
    return rep;
}

void lp_model_cal_print_matrix(const ModelCal *mc, size_t layer_flow_trajs){
    if (!mc || !mc->enabled || !mc->n_reports) return;
    size_t n_aligned = 0, n_struct = 0, n_pform = 0, n_psink = 0, n_pnoise = 0;
    size_t raw_tot = 0, emit_tot = 0, traj_tot = 0;

    printf("\n== layer x head substrate alignment matrix\n");
    printf("  %-11s %6s %5s %8s %6s %6s %7s %-18s %7s %-15s %8s %5s\n",
           "circuit", "r_eff", "z+", "raw_hits", "S3%", "sink%", "ov_lift", "substrate_rel", "r_lift", "status", "emitted", "trajs");
    for (size_t i = 0; i < mc->n_reports; i++) {
        const ModelHeadReport *r = &mc->reports[i];
        char tag[24];
        if (r->layer < 0) snprintf(tag, sizeof tag, "%s", r->plane);
        else if (r->head < 0) snprintf(tag, sizeof tag, "L%d.%s", r->layer, r->plane);
        else snprintf(tag, sizeof tag, "L%d.H%d.%s", r->layer, r->head, r->plane);

        raw_tot += r->raw_pos + r->raw_neg;
        emit_tot += r->emitted_claims;
        traj_tot += r->emitted_trajs;
        if (r->status == LP_HEAD_ALIGNED) n_aligned++;
        else if (r->status == LP_HEAD_STRUCTURAL) n_struct++;
        else if (r->status == LP_HEAD_PRUNED_FORM) n_pform++;
        else if (r->status == LP_HEAD_PRUNED_SINK) n_psink++;
        else if (r->status == LP_HEAD_PRUNED_NOISE) n_pnoise++;

        printf("  %-11s %6.1f %5.2f %'8zu %5.1f%% %5.1f%% %7.1fx %-18.18s %6.1fx %-15s %'8zu %5zu\n",
               tag, r->r_eff, r->z_pos, r->raw_pos + r->raw_neg, r->form_frac * 100.0,
               r->sink_share * 100.0, r->overall_lift, r->best_rel, r->best_lift,
               lp_model_head_status_name(r->status), r->emitted_claims, r->emitted_trajs);
    }
    size_t pruned = n_pform + n_psink + n_pnoise;
    printf("== calibration summary: %zu circuits (%zu aligned, %zu structural, %zu pruned: %zu S3-form, %zu sink, %zu noise)\n",
           mc->n_reports, n_aligned, n_struct, pruned, n_pform, n_psink, n_pnoise);
    printf("== persistence profile: %'zu / %'zu candidate pairs emitted (%.1f%% pruned) | %zu factor trajectories + %'zu residual layer-flow trajectories\n",
           emit_tot, raw_tot, raw_tot ? (100.0 * (double)(raw_tot - emit_tot) / (double)raw_tot) : 0.0,
           traj_tot, layer_flow_trajs);
}
