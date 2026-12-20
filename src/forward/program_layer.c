/* Forward multi-round LAYER propagation, deterministic random WALK, CHAIN forks, and Laplacian Eigenmaps SPECTRAL field. */
#include "program_internal.h"

/* Join the prompt's witnessed sense to an independently attested
 * definition or lexicalization. Keep the actual terminal and the
 * incoming sense edge even if navigation later prefers another path. */
static void project_evidence(const State *st, Cell *value, const Cell *origin, lp_id claim,
                             lp_id target_sense, double standing){
    if (!origin || origin == value || !(origin->lexical_conf > 0.0)) return;
    double conf = lp_cond_series(origin->lexical_conf, standing);
    int covered = bit_count_and(&origin->lexical_support, &st->open);
    int prior = bit_count_and(&value->evidence_support, &st->open);
    if (!covered || !(conf > 0.0) || covered < prior) return;
    if (covered == prior && (value->evidence_predicate || conf < value->evidence_conf ||
        (conf == value->evidence_conf && memcmp(claim.b, value->evidence.b, sizeof(lp_id)) >= 0))) return;
    /* An activity identifies a class. Its description isn't an answer
     * to the question, only a witnessed name can be projected. */
    if (origin->activity_origin && lp_id_eq(&target_sense, &(lp_id){{0}})) return;
    value->activity_evidence = origin->activity_origin;
    value->lexical_source = origin->origin_claim;
    value->lexical_from = origin->origin_sense;
    value->lexical_to = target_sense;
    value->lexical_concept = origin->id;
    value->evidence = claim;
    value->evidence_support = origin->lexical_support;
    value->evidence_conf = conf;
    value->evidence_predicate = 0;
    value->lateral_hop = 0;
    for (int w = 0; w < MAXOCC / 64; w++) {
        value->direct_support.w[w] |= origin->lexical_support.w[w];
        value->support.w[w] |= origin->lexical_support.w[w];
    }
}

static _Thread_local Bits LAYER_ANCHORS;
static _Thread_local const State *LAYER_ST;

static double anchor_weight(const Bits *b){
    if (!LAYER_ST) return 0.0;
    double w = 0.0;
    for (int i = 0; i < LAYER_ST->nocc; i++) {
        if (((b->w[i >> 6] & LAYER_ANCHORS.w[i >> 6]) >> (i & 63)) & 1) {
            double sn = (LAYER_ST->max_salience > 0.0) ? lp_clamp01(LAYER_ST->salience[i] / LAYER_ST->max_salience) : 1.0;
            double ir = (LAYER_ST->max_info_bits > 0.0 && LAYER_ST->info_bits[i] > 0.0)
                ? lp_clamp01(LAYER_ST->info_bits[i] / LAYER_ST->max_info_bits) : sn;
            w = lp_cond_parallel(w, lp_cond_series(LAYER_ST->role[i], lp_cond_parallel(sn, ir)));
        }
    }
    return w;
}

static int is_highway_concept_id(const lp_highway *hw, const State *st, const lp_id *id){
    if (!hw || !id || lp_highway_bank_of(hw, id, NULL) != NULL) return 0;
    for (int y = 0; st && y < st->nlang; y++) if (lp_id_eq(id, &st->lang[y])) return 0;
    for (size_t li = 0; li < hw->nlists; li++) {
        if (!strcmp(hw->list[li].name, "language")) continue;
        int is_bk = 0;
        for (size_t bk = 0; bk < hw->nbanks; bk++) is_bk |= hw->bank[bk].list == &hw->list[li];
        if (!is_bk && lp_highway_slot(hw, &hw->list[li], id) >= 0) return 1;
    }
    return 0;
}

static int by_force_layer(const void *a, const void *b){
    const Cell *x = *(const Cell *const *)a, *y = *(const Cell *const *)b;
    int dax = x->lateral_hop ? 0 : bit_count_and(&x->direct_support, &LAYER_ANCHORS);
    int day = y->lateral_hop ? 0 : bit_count_and(&y->direct_support, &LAYER_ANCHORS);
    if (dax != day) return dax > day ? -1 : 1;
    int ax = bit_count_and(&x->support, &LAYER_ANCHORS) + bit_count_and(&x->neg_support, &LAYER_ANCHORS);
    int ay = bit_count_and(&y->support, &LAYER_ANCHORS) + bit_count_and(&y->neg_support, &LAYER_ANCHORS);
    if (ax != ay) return ax > ay ? -1 : 1;
    if (x->lateral_hop != y->lateral_hop) return x->lateral_hop < y->lateral_hop ? -1 : 1;
    int attx = (x->has_r || x->routes[R_CLAIM] > 0) ? 1 : 0;
    int atty = (y->has_r || y->routes[R_CLAIM] > 0) ? 1 : 0;
    if (attx != atty) return attx > atty ? -1 : 1;
    double wx = anchor_weight(&x->support) + anchor_weight(&x->neg_support);
    double wy = anchor_weight(&y->support) + anchor_weight(&y->neg_support);
    if (wx != wy) return wx > wy ? -1 : 1;
    if (x->force != y->force) return x->force > y->force ? -1 : 1;
    return memcmp(&x->id, &y->id, 16);
}

int layer_round(State *st, Field *fd, int round, lp_idmap *heads_out){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    memset(&LAYER_ANCHORS, 0, sizeof LAYER_ANCHORS);
    double mean_r = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || !((st->open.w[i >> 6] >> (i & 63)) & 1)) continue;
        if (lp_is_anchor_occ(st, i, mean_r))
            bit_set(&LAYER_ANCHORS, i);
    }
    if (!bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS)) {
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && ((st->open.w[i >> 6] >> (i & 63)) & 1))
                bit_set(&LAYER_ANCHORS, i);
        }
    }
    Cell **c = malloc(sizeof(Cell *) * (size_t)(fd->n ? fd->n : 1));
    int m = 0;
    for (int z = 0; z < fd->n; z++) {
        Cell *x = &fd->c[z];
        if (x->layer != round - 1 || x->hub || x->lateral_hop || !(x->force > 0) ||
            (!x->segment && x->traj_votes > 0 && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER]) ||
            (x->segment && !x->bridge && !x->routes[R_CLAIM] && !x->routes[R_LAYER] &&
             (bit_count_and(&x->support, &LAYER_ANCHORS) + bit_count_and(&x->neg_support, &LAYER_ANCHORS)) < 2)) continue;
        int own = 0; for (int i = 0; i < st->nocc && !own; i++) own = lp_id_eq(&st->occ[i], &x->id);
        if (own || !lp_is_uax29_word_atom_id(&x->id) || (hw && lp_highway_bank_of(hw, &x->id, NULL)) ||
            (lang_list && lp_highway_slot(hw, lang_list, &x->id) >= 0)) continue;
        c[m++] = x;
    }
    if (!m) { free(c); return 0; }
    LAYER_ST = st;
    lp_sort(c, (size_t)m, sizeof(Cell *), by_force_layer);
    int want_times = lp_program_cli_times || os_config()->times;
    double t_lr0 = now();
    int cap_b = fw->breadth;
    if (st->envelope && st->envelope->preset <= LP_ENVELOPE_STANDARD) {
        if (cap_b > 48) cap_b = 48;
    }
    if (round >= 1 && m > 0 && st->pg && can_spend_probes(st, 2) &&
        (!st->envelope || st->envelope->preset > LP_ENVELOPE_FAST)) {
        int nprobe = m < 192 ? m : 192;
        lp_id *pkeys = malloc(sizeof(lp_id) * (size_t)nprobe);
        int64_t *ccnts = calloc((size_t)nprobe, sizeof(int64_t));
        for (int i = 0; i < nprobe; i++) pkeys[i] = c[i]->id;
        int nlsal = 0;
        LpSalienceRow *lsal = salience_df_of(st->pg, pkeys, nprobe, &nlsal);
        st->trips++; st->work.db_probes++;
        for (int r = 0; r < nlsal; r++) {
            int idx = lsal[r].ord - 1;
            if (idx >= 0 && idx < nprobe) ccnts[idx] = lsal[r].df;
        }
        free(lsal);
        int kept = 0;
        for (int i = 0; i < nprobe && kept < cap_b; i++) {
            if (ccnts[i] > (int64_t)fw->fan) {
                c[i]->hub = 1;
                continue;
            }
            if (ccnts[i] <= 0) continue;
            c[kept++] = c[i];
        }
        free(pkeys); free(ccnts);
        m = kept;
        if (!m) { free(c); return 0; }
    } else if (m > cap_b) {
        m = cap_b;
    }
    lp_id *keys = malloc(sizeof(lp_id) * (size_t)m);
    lp_id *vias = malloc(sizeof(lp_id) * (size_t)m);
    lp_id *crels = malloc(sizeof(lp_id) * (size_t)m);
    Bits *sup = malloc(sizeof(Bits) * (size_t)m), *nsup = malloc(sizeof(Bits) * (size_t)m), *dsup = malloc(sizeof(Bits) * (size_t)m);
    double *fo = malloc(sizeof(double) * (size_t)m);
    double *cconf = malloc(sizeof(double) * (size_t)m);
    uint8_t *lat = malloc((size_t)m);
    uint8_t *cbridge = malloc((size_t)m);
    uint8_t *cseg = malloc((size_t)m);
    lp_rating *cr = malloc(sizeof(lp_rating) * (size_t)m);
    lp_id *ccid_snap = malloc(sizeof(lp_id) * (size_t)m);
    uint8_t *chas_r = malloc((size_t)m);
    for (int i = 0; i < m; i++) {
        keys[i] = c[i]->id; vias[i] = c[i]->via; crels[i] = c[i]->rel;
        sup[i] = c[i]->support; nsup[i] = c[i]->neg_support; dsup[i] = c[i]->direct_support;
        fo[i] = c[i]->force; cconf[i] = c[i]->chain_conf; lat[i] = c[i]->lateral_hop ? 1 : 0;
        cbridge[i] = c[i]->bridge ? 1 : 0;
        cseg[i] = (c[i]->segment && !c[i]->has_r && !c[i]->routes[R_CLAIM] && !c[i]->routes[R_LAYER] && !c[i]->routes[R_SCAN]) ? 1 : 0;
        cr[i] = c[i]->r; ccid_snap[i] = c[i]->claim_id; chas_r[i] = c[i]->has_r ? 1 : 0;
    }
    free(c);
    int *hub = malloc(sizeof(int) * 2 * (size_t)m), nh = 0;
    int layer_fan = fw->fan;
    if (st->envelope && st->envelope->preset == LP_ENVELOPE_FAST) {
        if (layer_fan > 512) layer_fan = 512;
    } else if (st->envelope && st->envelope->preset <= LP_ENVELOPE_STANDARD) {
        if (layer_fan > 1024) layer_fan = 1024;
    }
    Hold *h = holds_capped_scoped(st->pg, keys, m, layer_fan, 1, 1,
        st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
    double t_lr1 = now();
    if (want_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] layer[%d] holds(%d,fan=%d)=%.1fms nh=%d\n", round, m, layer_fan, (t_lr1 - t_lr0) * 1000.0, nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;

    lp_index_internal_heads(st, h, nh);
    lp_strmap *rel_deg = lp_strmap_sized(sizeof(int));
    double *role_mul = malloc(sizeof(double) * (size_t)m);
    for (int i = 0; i < m; i++) role_mul[i] = 0.0;
    Ids rn = { 0 };
    for (int r = 0; r < nh; r++) {
        int s = h[r].src;
        if (s < 0 || s >= m || hub[2 * s] || !h[r].claim || !h[r].stood) continue;
        if (lp_is_internal_metadata_path(st->c, h[r].path, (size_t)h[r].path_len)) continue;
        path_into(&rn, lp_path_of(h[r].path, (size_t)h[r].path_len));
        if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
        if (rn.n == 2) {
            int other_r = lp_tuple_other(rn.v, rn.n, &keys[s]);
            if (other_r >= 0) {
                for (int ri = 0; ri < fw->nrole; ri++) {
                    if (lp_id_eq(&fw->id.role[ri], &rn.v[other_r]) && fw->role[ri] > role_mul[s])
                        role_mul[s] = fw->role[ri];
                }
            }
            continue;
        }
        lp_id rel_k = rn.n >= 3 ? rn.v[1] : keys[s];
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel_k.b, 16);
        (*(int *)lp_strmap_get(rel_deg, sr_key, 20, NULL))++;
    }
    for (int i = 0; i < m; i++) if (role_mul[i] > 0.0) fo[i] *= role_mul[i];
    free(role_mul);
    typedef struct { lp_id claim, subj, target; } GlossOrd;
    lp_vec(Description) descriptions = {0};
    GlossOrd gloss_ord[128];
    int ngloss_ord = 0;
    int fresh_n = 0;
    for (int r = 0; r < nh; r++) {
        int s = h[r].src;
        if (s < 0 || s >= m || hub[2 * s] || !h[r].claim || !h[r].stood) continue;
        if (lp_is_internal_metadata_path(st->c, h[r].path, (size_t)h[r].path_len)) continue;
        path_into(&rn, lp_path_of(h[r].path, (size_t)h[r].path_len));
        if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
        if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->handle) ||
                          lp_id_eq(&rn.v[0], &st->prompt) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
        int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
        if (other < 0 || lp_id_eq(&rn.v[other], &keys[s]) || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle) || lp_id_eq(&rn.v[other], &vias[s]) || (hw && lp_highway_bank_of(hw, &rn.v[other], NULL)) || (lang_list && lp_highway_slot(hw, lang_list, &rn.v[other]) >= 0)) continue;

        int claim_inlang = 0, claim_foreign = 0;
        if (st->nlang > 0 && lang_list) {
            for (size_t lp = 0; lp < rn.n; lp++) {
                if (lp_highway_slot(hw, lang_list, &rn.v[lp]) < 0) continue;
                int matched_l = 0;
                for (int y = 0; y < st->nlang && !matched_l; y++)
                    matched_l = lp_id_eq(&rn.v[lp], &st->lang[y]);
                if (matched_l) claim_inlang = 1;
                else claim_foreign = 1;
            }
            if (claim_foreign && !claim_inlang) continue;
        }
        lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        const int *pdeg = lp_strmap_lookup(rel_deg, sr_key, 20);
        int rdeg = (pdeg && *pdeg > 0) ? *pdeg : 1;
        int flip = 0;
        for (size_t p = 1; p + 1 < rn.n && !flip; p++) flip = is_neg_rel(st, &rn.v[p]);
        double lat_mul = is_lateral_hop_rel(st, &rel) ? fw->lambda : 1.0;
        double edge_c = lp_confidence(&h[r].r, fw->k);
        double step_c = (cconf[s] > 0.0) ? lp_cond_series(cconf[s], edge_c) : edge_c;
        double src_fo = fo[s];
        Bits pred_sup = { 0 }, pred_nsup = { 0 };
        int has_pred_occ = lp_match_prompt_predicate_occ(st, rn.v, rn.n, &pred_sup, &pred_nsup, &src_fo);
        double sw = strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n);
        double conf = lp_cond_series(lp_cond_series(edge_c, sw), lp_cond_series(lat_mul, src_fo)) / (double)rdeg;
        int before = fd->n; Cell *x = cell(fd, &rn.v[other]);
        int is_new = (fd->n > before);
        int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
        int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
        int is_gloss_subj = (rn.n >= 3 && other == 0 && is_gloss_rel(st, &rel));
        if ((is_sense_edge && (size_t)other == rn.n - 1) || is_gloss_subj) x->bridge = 1;
        else if (is_sense_edge && other == 0) x->bridge = 0;

        /* Prevent unattested bag-of-words prose containers (cseg[s]) from leaking multi-anchor direct_support
         * across unrelated post metadata ([post, source, "Stormfront"]); allow only definitional subjects (is_gloss_subj)
         * or explicitly requested prompt predicates (has_pred_occ). */
        int unattested_seg_hop = (cseg[s] && !is_gloss_subj && !has_pred_occ);

        if (fw->nactivity && is_gloss_subj && rn.n == 3 && !flip && !lat[s] &&
            h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING && sw > 0 &&
            bit_count_and(&dsup[s], &LAYER_ANCHORS) >= 2 && is_highway_concept_id(hw, st, &x->id)) {
            Description d = {x->id,h[r].entity,keys[s],lp_cond_series(edge_c,sw)};
            lp_push(&descriptions,d);
        }
        int prev_anc = is_new ? 0 : bit_count_and(&x->support, &LAYER_ANCHORS);
        int prev_danc = is_new ? 0 : bit_count_and(&x->direct_support, &LAYER_ANCHORS);
        int prev_lat = (is_new || first_claim) ? 1 : x->lateral_hop;
        if (is_new) { x->layer = round; fresh_n++; }
        else if (first_claim) x->layer = round;
        x->force = lp_cond_parallel(x->force, conf); x->routes[R_LAYER]++;
        Bits prop_sup = sup[s], prop_nsup = nsup[s], prop_dsup = dsup[s];
        if (unattested_seg_hop) memset(&prop_dsup, 0, sizeof prop_dsup);
        if (has_pred_occ) {
            for (int w = 0; w < MAXOCC / 64; w++) {
                prop_sup.w[w] |= pred_sup.w[w];
                prop_nsup.w[w] |= pred_nsup.w[w];
                prop_dsup.w[w] |= pred_sup.w[w];
            }
        }
        if (bit_count_and(&prop_sup, &LAYER_ANCHORS) > 0) {
            for (int w = 0; w < MAXOCC / 64; w++) prop_sup.w[w] &= LAYER_ANCHORS.w[w];
        }
        if (bit_count_and(&prop_nsup, &LAYER_ANCHORS) > 0) {
            for (int w = 0; w < MAXOCC / 64; w++) prop_nsup.w[w] &= LAYER_ANCHORS.w[w];
        }
        if (bit_count_and(&prop_dsup, &LAYER_ANCHORS) > 0) {
            for (int w = 0; w < MAXOCC / 64; w++) prop_dsup.w[w] &= LAYER_ANCHORS.w[w];
        }
        int active_flip = flip && bit_count_and(&prop_nsup, &LAYER_ANCHORS) > 0;
        int fan_sqrt = fw->breadth > 0 ? fw->breadth : 16;
        int broad_hub_fanout = (rdeg > fan_sqrt && !is_gloss_rel(st, &rel) && !active_flip && !has_pred_occ);
        int nary_sibling_spray = (rn.n >= 4 && lp_id_eq(&rn.v[0], &keys[s]) && !lp_id_eq(&rn.v[1], &vias[s]));
        int forward_bridge_member = (rn.n == 2 && cbridge[s] && other == 1);
        int sibling_gloss_bounce = is_gloss_rel(st, &crels[s]) && is_gloss_rel(st, &rel);
        int edge_lat = lat[s] || unattested_seg_hop || sibling_gloss_bounce || (rn.n == 2 && !forward_bridge_member) || broad_hub_fanout || nary_sibling_spray || (!active_flip && is_lateral_hop_rel(st, &rel)) || (is_sense_edge && other == 0);
        note_tuple_evidence(st, x, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, rn.v, rn.n);
        if (!edge_lat && !flip && rn.n == 3 && other == 2 && lp_id_eq(&keys[s], &rn.v[0]) &&
            is_gloss_rel(st, &rel) && !internal_head(st, &rel))
            project_evidence(st, x, cell_find(fd, &keys[s]), h[r].entity, (lp_id){{0}}, edge_c);
        if (is_new || first_claim) x->lateral_hop = edge_lat;
        else if (!edge_lat) x->lateral_hop = 0;
        for (int w = 0; w < MAXOCC / 64; w++) {
            if (flip) {
                x->support.w[w] |= prop_nsup.w[w];
                x->neg_support.w[w] |= prop_sup.w[w];
            } else {
                if (is_new || first_claim || !edge_lat || x->lateral_hop) x->support.w[w] |= prop_sup.w[w];
                x->neg_support.w[w] |= prop_nsup.w[w];
            }
        }
        if (!edge_lat) {
            Bits cand_ds = flip ? prop_nsup : prop_dsup;
            int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
            int cur_da = bit_count_and(&x->direct_support, &LAYER_ANCHORS);
            if (has_pred_occ) {
                for (int w = 0; w < MAXOCC / 64; w++) x->direct_support.w[w] |= cand_ds.w[w];
            } else if (new_da > cur_da || (new_da == cur_da && new_da > 0 && step_c > x->chain_conf) || cur_da == 0) {
                x->direct_support = cand_ds;
            }
        }
        if (!is_new && x->layer < round &&
            (bit_count_and(&x->support, &LAYER_ANCHORS) > prev_anc ||
             bit_count_and(&x->direct_support, &LAYER_ANCHORS) > prev_danc ||
             (prev_lat && !x->lateral_hop))) {
            x->layer = round;
            fresh_n++;
        }
        if (!edge_lat) {
            int have = 0; for (int k = 0; k < x->nheads && k < CELL_HEADS; k++) have |= lp_id_eq(&x->heads[k], &rel);
            if (!have) { if (x->nheads < CELL_HEADS) x->heads[x->nheads] = rel; x->nheads++; }
        }
        if (heads_out) {
            bool f; HeadStat *hs = lp_idmap_at(heads_out, lp_idmap_put(heads_out, &rel, &f));
            if (f) memset(hs, 0, sizeof *hs);
            hs->strands++; hs->force = lp_cond_parallel(hs->force, conf);
            for (int w = 0; w < MAXOCC / 64; w++) hs->support.w[w] |= prop_sup.w[w] | prop_nsup.w[w];
        }
        if (!x->has_r || bit_count_and(&prop_sup, &LAYER_ANCHORS) > prev_anc || step_c > x->chain_conf) {
            x->r = h[r].r; x->has_r = 1; x->via = keys[s]; x->rel = rel; x->claim_id = h[r].entity;
        }
        if (step_c > x->chain_conf) x->chain_conf = step_c;
        if (fw->order_witness && is_gloss_rel(st, &rel) && rdeg >= 2 && ngloss_ord < 128) {
            gloss_ord[ngloss_ord++] = (GlossOrd){ h[r].entity, keys[s], rn.v[other] };
        }
        if (claim_inlang) x->inlang = 1;
        double arg_share = rn.n > 2 ? (conf / (double)(rn.n - 2)) : conf;
        for (size_t p = 0; p < rn.n; p++) {
            if ((int)p == other || p == 1 || lp_id_eq(&rn.v[p], &keys[s]) || lp_id_eq(&rn.v[p], &st->prompt)) continue;
            if ((hw && lp_highway_bank_of(hw, &rn.v[p], NULL)) ||
                (lang_list && lp_highway_slot(hw, lang_list, &rn.v[p]) >= 0)) continue;
            int before2 = fd->n; Cell *xa = cell(fd, &rn.v[p]);
            int is_new_xa = (fd->n > before2);
            int first_claim_xa = (!xa->has_r && !xa->routes[R_CLAIM] && !xa->routes[R_LAYER] && !xa->routes[R_SCAN] && !xa->routes[R_DISCOURSE]);
            if (is_new_xa) { xa->layer = round; xa->lateral_hop = edge_lat; fresh_n++; }
            else if (first_claim_xa) { xa->layer = round; xa->lateral_hop = edge_lat; }
            else if (!edge_lat) xa->lateral_hop = 0;
            xa->force = lp_cond_parallel(xa->force, arg_share); xa->routes[R_LAYER]++;
            for (int w = 0; w < MAXOCC / 64; w++) {
                if (flip) {
                    xa->support.w[w] |= prop_nsup.w[w];
                    xa->neg_support.w[w] |= prop_sup.w[w];
                } else {
                    if (is_new_xa || first_claim_xa || !edge_lat || xa->lateral_hop) xa->support.w[w] |= prop_sup.w[w];
                    xa->neg_support.w[w] |= prop_nsup.w[w];
                }
            }
            if (!edge_lat) {
                Bits cand_ds = flip ? prop_nsup : prop_dsup;
                int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
                int cur_da = bit_count_and(&xa->direct_support, &LAYER_ANCHORS);
                if (has_pred_occ) {
                    for (int w = 0; w < MAXOCC / 64; w++) xa->direct_support.w[w] |= cand_ds.w[w];
                } else if (new_da > cur_da || (new_da == cur_da && new_da > 0 && step_c > xa->chain_conf) || cur_da == 0) {
                    xa->direct_support = cand_ds;
                }
            }
            note_tuple_evidence(st, xa, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, rn.v, rn.n);
            if (!xa->has_r) { xa->r = h[r].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[r].entity; }
            if (step_c > xa->chain_conf) xa->chain_conf = step_c;
        }
    }

    if (descriptions.n) lp_program_activities(st, fd, hw, LAYER_ANCHORS, descriptions.v, descriptions.n);
    lp_vec_free(&descriptions);

    if (fw->order_witness && ngloss_ord >= 2 && st->pg && can_spend_probes(st, 1)) {
        lp_id gclaims[128];
        for (int k = 0; k < ngloss_ord; k++) gclaims[k] = gloss_ord[k].claim;
        int ngh = 0;
        Hold *gh = holds_above(st->pg, gclaims, ngloss_ord, -1, 1, 0, &ngh);
        st->trips++; st->work.db_probes++;
        int gplace[128];
        for (int k = 0; k < ngloss_ord; k++) gplace[k] = 0;
        for (int j = 0; j < ngh; j++) {
            int k = gh[j].src;
            if (k < 0 || k >= ngloss_ord || gh[j].claim) continue;
            size_t nv = lp_path_vertices(gh[j].path, (size_t)gh[j].path_len, NULL, 0);
            if (!nv || nv > 512) continue;
            lp_vertex vt[512];
            lp_path_vertices(gh[j].path, (size_t)gh[j].path_len, vt, nv);
            int has_subj = 0;
            for (size_t z = 0; z < nv && !has_subj; z++) has_subj = lp_id_eq(&vt[z].id, &gloss_ord[k].subj);
            if (!has_subj) continue;
            int at = 0, place = 0;
            for (size_t z = 0; z < nv && !place; z++) {
                if (lp_id_eq(&vt[z].id, &gloss_ord[k].claim)) place = at + 1;
                at += (int)vt[z].run;
            }
            if (place > 0 && (!gplace[k] || place < gplace[k])) gplace[k] = place;
        }
        holds_free(gh, ngh);
        for (int k = 0; k < ngloss_ord; k++) {
            if (!gplace[k]) continue;
            int min_p = gplace[k];
            for (int j = 0; j < ngloss_ord; j++) {
                if (gplace[j] > 0 && lp_id_eq(&gloss_ord[j].subj, &gloss_ord[k].subj) && gplace[j] < min_p)
                    min_p = gplace[j];
            }
            Cell *gx = cell_find(fd, &gloss_ord[k].target);
            if (gx) {
                int rel_rank = 1 + (gplace[k] - min_p);
                if (!gx->best_pos || rel_rank < gx->best_pos) gx->best_pos = rel_rank;
                if (rel_rank > 1) {
                    double decay = 1.0 / (double)rel_rank;
                    gx->force = lp_cond_series(gx->force, decay);
                    gx->chain_conf = lp_cond_series(gx->chain_conf, decay);
                }
            }
        }
    }

    if (hw && st->nlang > 0 && st->lexical.np >= 3 &&
        st->lexical.concept >= 0 && st->lexical.concept < st->lexical.np &&
        st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np && can_spend_probes(st, 1)) {
        size_t ccap = (size_t)m + (size_t)fd->n;
        lp_id *ckeys = malloc(sizeof(lp_id) * ccap);
        Bits *csup = malloc(sizeof(Bits) * ccap), *cdsup = malloc(sizeof(Bits) * ccap);
        double *cfo = malloc(sizeof(double) * ccap), *cccf = malloc(sizeof(double) * ccap);
        lp_rating *ccr = malloc(sizeof(lp_rating) * ccap);
        lp_id *ccid = malloc(sizeof(lp_id) * ccap);
        uint8_t *cchr = malloc(ccap);
        int nc = 0;
        for (int i = 0; i < m; i++) {
            if (lat[i] || !is_highway_concept_id(hw, st, &keys[i])) continue;
            ckeys[nc] = keys[i]; csup[nc] = sup[i]; cdsup[nc] = dsup[i];
            cfo[nc] = fo[i]; cccf[nc] = cconf[i]; ccr[nc] = cr[i]; ccid[nc] = ccid_snap[i]; cchr[nc] = chas_r[i];
            nc++;
        }
        /* An exact multi-anchor sense is eligible even when the
         * concept is outside the single-token breadth ranking. */
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (!(cx->lexical_conf > 0.0) || bit_count_and(&cx->lexical_support, &st->open) < 2) continue;
            int dup = 0;
            for (int k = 0; k < nc && !dup; k++) dup = lp_id_eq(&ckeys[k], &cx->id);
            if (dup) continue;
            ckeys[nc] = cx->id; csup[nc] = cdsup[nc] = cx->lexical_support;
            cfo[nc] = cx->force; cccf[nc] = cx->lexical_conf; ccr[nc] = cx->r;
            ccid[nc] = cx->origin_claim; cchr[nc] = cx->has_r ? 1 : 0;
            nc++;
        }
        if (round + 1 >= fw->rounds && !lp_program_anchors_coordinated(st, hw)) {
            for (int z = 0; z < fd->n && (size_t)nc < ccap; z++) {
                const Cell *cx = &fd->c[z];
                if (cx->layer < 1 || cx->lateral_hop || cx->hub || !(cx->force > 0.0)) continue;
                if (bit_count_and(&cx->direct_support, &LAYER_ANCHORS) < 2) continue;
                if (!is_highway_concept_id(hw, st, &cx->id)) continue;
                int dup = 0;
                for (int k = 0; k < nc && !dup; k++) dup = lp_id_eq(&ckeys[k], &cx->id);
                if (dup) continue;
                ckeys[nc] = cx->id; csup[nc] = cx->support; cdsup[nc] = cx->direct_support;
                cfo[nc] = cx->force; cccf[nc] = cx->chain_conf; ccr[nc] = cx->r; ccid[nc] = cx->claim_id; cchr[nc] = cx->has_r ? 1 : 0;
                nc++;
            }
        }
        if (nc > 0) {
            int lx_cap = (fw->fan > 0 && fw->fan < 256) ? fw->fan : 256;
            const lp_id *synset_words_rel = (fw->nsense_predicate > 1) ? &fw->id.sense_rel[1] : NULL;
            const lp_id *synonym_rel = (fw->nsense_predicate > 3) ? &fw->id.sense_rel[3] : NULL;
            int any_lx_hit = 0;
            for (int y = 0; y < st->nlang && can_spend_probes(st, 1); y++) {
                if (y >= 1 && any_lx_hit && st->envelope && st->envelope->preset <= LP_ENVELOPE_STANDARD && !can_spend_probes(st, 12))
                    break;
                double t_lx0 = now();
                int nh_lx = 0;
                Hold *hlx = holds_both_capped_scoped(st->pg, ckeys, nc, &st->lang[y], lx_cap,
                    st->witness_scope, st->nwitness_scope, st->witness_scoped, &nh_lx);
                if (want_times && st->trace_out)
                    fprintf(st->trace_out, "[TIME] layer[%d] lx_proj(nc=%d)=%.1fms nh=%d\n", round, nc, (now() - t_lx0) * 1000.0, nh_lx);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh_lx;
                if (nh_lx > 0) {
                    any_lx_hit = 1;
                    size_t n_cand_st = (size_t)nh_lx * 3u;
                    lp_id *st_ids = calloc(n_cand_st, sizeof(lp_id));
                    lp_rating *st_rat = calloc(n_cand_st, sizeof(lp_rating));
                    int64_t *st_mat = calloc(n_cand_st, sizeof(int64_t));
                    uint8_t *st_has = calloc(n_cand_st, 1);
                    long long *lx_uses = calloc((size_t)nh_lx, sizeof(long long));
                    double *ci_tot_uses = calloc((size_t)nc, sizeof(double));
                    int *ci_cnt = calloc((size_t)nc, sizeof(int));
                    for (int r = 0; r < nh_lx; r++) {
                        st_ids[(size_t)r * 3u + 0u] = hlx[r].entity;
                        path_into(&rn, lp_path_of(hlx[r].path, (size_t)hlx[r].path_len));
                        if ((int)rn.n == st->lexical.np) {
                            lp_id w1[3] = { rn.v[0], st->lexical.sense, hlx[r].entity };
                            lp_id_compose(w1, 3, &st_ids[(size_t)r * 3u + 1u]);
                            if (synset_words_rel) {
                                lp_id w2[3] = { rn.v[st->lexical.concept], *synset_words_rel, hlx[r].entity };
                                lp_id_compose(w2, 3, &st_ids[(size_t)r * 3u + 2u]);
                            } else {
                                st_ids[(size_t)r * 3u + 2u] = hlx[r].entity;
                            }
                        } else {
                            st_ids[(size_t)r * 3u + 1u] = hlx[r].entity;
                            st_ids[(size_t)r * 3u + 2u] = hlx[r].entity;
                        }
                    }
                    if (can_spend_probes(st, 1)) {
                        standings_of_ids(st->pg, st_ids, (int)n_cand_st,
                            st->witness_scope, st->nwitness_scope, st->witness_scoped, st_rat, st_mat, st_has);
                        st->trips++; st->work.db_probes++;
                    }
                    if (st->lexical.has_usage)
                        for (int r = 0; r < nh_lx; r++) lx_uses[r] = st_mat[(size_t)r * 3u];
                    for (int r = 0; r < nh_lx; r++) {
                        int ci = hlx[r].src;
                        if (ci < 0 || ci >= nc) continue;
                        path_into(&rn, lp_path_of(hlx[r].path, (size_t)hlx[r].path_len));
                        if ((int)rn.n != st->lexical.np) continue;
                        if (!lp_id_eq(&rn.v[st->lexical.concept], &ckeys[ci]) || !lp_id_eq(&rn.v[st->lexical.lang], &st->lang[y])) continue;
                        ci_cnt[ci]++;
                        if (lx_uses[r] > 0) ci_tot_uses[ci] += (double)lx_uses[r];
                    }
                    for (int r = 0; r < nh_lx; r++) {
                        int ci = hlx[r].src;
                        if (ci < 0 || ci >= nc) continue;
                        path_into(&rn, lp_path_of(hlx[r].path, (size_t)hlx[r].path_len));
                        if ((int)rn.n != st->lexical.np) continue;
                        if (!lp_id_eq(&rn.v[st->lexical.concept], &ckeys[ci]) || !lp_id_eq(&rn.v[st->lexical.lang], &st->lang[y])) continue;
                        if (lp_id_eq(&rn.v[0], &st->prompt) || lp_id_eq(&rn.v[0], &st->handle)) continue;
                        int own = 0;
                        for (int oi = 0; oi < st->nocc && !own; oi++) {
                            own = lp_id_eq(&st->occ[oi], &rn.v[0]) ||
                                  (st->has_occ_lower[oi] && lp_id_eq(&st->occ_lower[oi], &rn.v[0]));
                        }
                        if (own) continue;
                        int before_lx = fd->n;
                        Cell *lx_c = cell(fd, &rn.v[0]);
                        int first_claim_lx = (!lx_c->has_r && !lx_c->routes[R_CLAIM] && !lx_c->routes[R_LAYER] && !lx_c->routes[R_SCAN] && !lx_c->routes[R_DISCOURSE]);
                        int is_new_lx = (fd->n > before_lx);
                        int single_anc_synonym = (round >= 1 && bit_count_and(&csup[ci], &LAYER_ANCHORS) < 2 &&
                                                  (!synonym_rel || is_lateral_hop_rel(st, synonym_rel)));
                        if (single_anc_synonym) {
                            if (is_new_lx) fresh_n++;
                            if (is_new_lx || first_claim_lx) lx_c->layer = round;
                            if (!lx_c->has_r || !is_gloss_rel(st, &lx_c->rel)) lx_c->lateral_hop = 1;
                        } else {
                            if (is_new_lx) fresh_n++;
                            if (is_new_lx || first_claim_lx) lx_c->layer = round;
                            lx_c->lateral_hop = 0;
                            int have_lh = 0;
                            for (int hk = 0; hk < lx_c->nheads && hk < CELL_HEADS; hk++)
                                have_lh |= lp_id_eq(&lx_c->heads[hk], &st->lexical.sense);
                            if (!have_lh) {
                                if (lx_c->nheads < CELL_HEADS) lx_c->heads[lx_c->nheads] = st->lexical.sense;
                                lx_c->nheads++;
                            }
                        }
                        lx_c->inlang = 1;
                        double share = ci_tot_uses[ci] > 0.0
                            ? (((double)lx_uses[r] + 1.0) / (ci_tot_uses[ci] + (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1)))
                            : (1.0 / (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1));
                        double step_fo = lp_cond_series(single_anc_synonym ? fw->lambda : 1.0, lp_cond_series(cfo[ci], share));
                        lx_c->force = lp_cond_parallel(lx_c->force, step_fo);
                        if (lx_uses[r] > lx_c->best_uses) lx_c->best_uses = (int64_t)lx_uses[r];
                        lx_c->routes[R_LAYER]++;
                        for (int w = 0; w < MAXOCC / 64; w++) {
                            if (is_new_lx || first_claim_lx || !single_anc_synonym || lx_c->lateral_hop)
                                lx_c->support.w[w] |= csup[ci].w[w] & LAYER_ANCHORS.w[w];
                        }
                        if (!single_anc_synonym) {
                            Bits cand_ds = { 0 };
                            for (int w = 0; w < MAXOCC / 64; w++) cand_ds.w[w] = cdsup[ci].w[w] & LAYER_ANCHORS.w[w];
                            int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
                            int cur_da = bit_count_and(&lx_c->direct_support, &LAYER_ANCHORS);
                            if (new_da > cur_da || cur_da == 0) lx_c->direct_support = cand_ds;
                        }
                        int has_best = cchr[ci];
                        lp_rating best_r = ccr[ci];
                        lp_id best_cid = (cchr[ci] && !lp_id_eq(&ccid[ci], &(lp_id){{0}}))
                            ? ccid[ci]
                            : ((hlx[r].claim && hlx[r].stood) ? hlx[r].entity : (lp_id){{0}});
                        double lx_step_c = cccf[ci];
                        double row_hc = 0.0;
                        int row_has = 0;
                        for (size_t v = 0; v < 3u; v++) {
                            size_t si = (size_t)r * 3u + v;
                            if (!st_has[si]) continue;
                            if (v > 0 && lp_id_eq(&st_ids[si], &st_ids[(size_t)r * 3u])) continue;
                            double vc = lp_confidence(&st_rat[si], fw->k);
                            row_hc = row_has ? lp_cond_parallel(row_hc, vc) : vc;
                            row_has = 1;
                            if (!has_best || vc > lp_confidence(&best_r, fw->k) || lp_id_eq(&best_cid, &(lp_id){{0}})) {
                                if (!has_best || vc > lp_confidence(&best_r, fw->k)) best_r = st_rat[si];
                                best_cid = st_ids[si];
                                has_best = 1;
                            }
                        }
                        if (row_has) {
                            lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], row_hc) : row_hc;
                        } else if (hlx[r].claim && hlx[r].stood) {
                            double hc = lp_confidence(&hlx[r].r, fw->k);
                            lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], hc) : hc;
                            if (!has_best || hc > lp_confidence(&best_r, fw->k) || lp_id_eq(&best_cid, &(lp_id){{0}})) {
                                if (!has_best || hc > lp_confidence(&best_r, fw->k)) best_r = hlx[r].r;
                                best_cid = hlx[r].entity;
                                has_best = 1;
                            }
                        }
                        /* Only the target's own attested sense licenses the
                         * surface. Concept membership or a route rating alone
                         * cannot supply an answer claim. */
                        const Cell *origin = cell_find(fd, &ckeys[ci]);
                        size_t target = (size_t)r * 3u + 1u;
                        lp_id terminal[3] = {rn.v[0], st->lexical.sense, hlx[r].entity};
                        if (origin && bit_count_and(&origin->lexical_support, &st->open) >= 2 && st_has[target] &&
                            st_mat[target] > 0 && st_rat[target].rating > LP_GLICKO_RATING &&
                            !lp_id_eq(&origin->origin_sense, &hlx[r].entity) &&
                            head_read(fw, terminal, 3) && !internal_head(st, &terminal[1]))
                            project_evidence(st, lx_c, origin, st_ids[target], hlx[r].entity,
                                             lp_confidence(&st_rat[target], fw->k));
                        if (has_best && (!lx_c->has_r || lx_step_c > lx_c->chain_conf)) {
                            lx_c->r = best_r; lx_c->has_r = 1; lx_c->via = ckeys[ci]; lx_c->rel = st->lexical.sense; lx_c->claim_id = best_cid;
                        }
                        if (lx_step_c > lx_c->chain_conf) lx_c->chain_conf = lx_step_c;
                    }
                    free(st_ids); free(st_rat); free(st_mat); free(st_has); free(lx_uses); free(ci_tot_uses); free(ci_cnt);
                }
                holds_free(hlx, nh_lx);
            }
        }
        free(ckeys); free(csup); free(cdsup); free(cfo); free(cccf); free(ccr); free(ccid); free(cchr);
    }
    walk_seed_holds(st, keys, m, h, nh, hub);
    lp_strmap_free(rel_deg);
    holds_free(h, nh); free(hub); free(keys); free(vias); free(crels); free(sup); free(nsup); free(dsup); free(fo); free(cconf); free(lat); free(cbridge); free(cseg); free(cr); free(ccid_snap); free(chas_r); lp_vec_free(&rn);
    return fresh_n;
}

void heads_say(State *st, lp_idmap *hm, const char *label){
    size_t nhd = lp_idmap_count(hm);
    int *ord = malloc(sizeof(int) * (nhd ? nhd : 1));
    for (size_t i = 0; i < nhd; i++) ord[i] = (int)i;
    for (size_t i = 1; i < nhd; i++) {
        int v = ord[i]; size_t j = i; const HeadStat *a = lp_idmap_at(hm, (size_t)v);
        while (j > 0) {
            const HeadStat *b = lp_idmap_at(hm, (size_t)ord[j - 1]);
            if (b->force > a->force || (b->force == a->force && memcmp(lp_idmap_key(hm, (size_t)ord[j - 1]), lp_idmap_key(hm, (size_t)v), 16) < 0)) break;
            ord[j] = ord[j - 1]; j--;
        }
        ord[j] = v;
    }
    printf("           %s: %zu relations respond; the strongest:", label, nhd);
    lp_id pkeys[8]; size_t npkeys = nhd < 8 ? nhd : 8;
    for (size_t i = 0; i < npkeys; i++) pkeys[i] = *lp_idmap_key(hm, (size_t)ord[i]);
    if (npkeys) { uint64_t b = reader_trips(st->rd); reader_prefetch(st->rd, pkeys, npkeys, 24); st->trips += reader_trips(st->rd) - b; }
    for (size_t i = 0; i < npkeys; i++) {
        const HeadStat *a = lp_idmap_at(hm, (size_t)ord[i]);
        char *tn = reader_text(st->rd, &pkeys[i], 24);
        printf(" %s(%ld strands, %d words, %.2f)", tn, a->strands, bit_count_and(&a->support, &a->support), a->force);
        free(tn);
    }
    printf("\n"); free(ord);
}

static int hop_cmp(const void *a, const void *b){
    const Hop_ *x = a, *y = b; int c = memcmp(&x->to, &y->to, 16);
    return c ? c : (x->w < y->w ? -1 : x->w > y->w);
}

void walk_seed_holds(State *st, const lp_id *keys, int nk, const Hold *hh, int nh, const int *hub){
    const Firmware *fw = st->fw;
    if (fw->walks <= 0 || fw->steps <= 0 || !keys || nk <= 0) return;
    if (!st->walk_am) st->walk_am = lp_idmap_new();
    if (!st->walk_at) st->walk_at = lp_idmap_new();

    int *idx_of = malloc(sizeof(int) * (size_t)nk);
    int *counts = calloc((size_t)nk, sizeof(int));
    for (int e = 0; e < nk; e++) {
        bool fresh; size_t slot = lp_idmap_put(st->walk_am, &keys[e], &fresh);
        if (fresh) {
            lp_reserve((void **)&st->walk_adj, &st->walk_acap, (size_t)st->walk_nadj + 1, sizeof(Adj));
            memset(&st->walk_adj[st->walk_nadj], 0, sizeof(Adj));
            idx_of[e] = st->walk_nadj++;
        } else {
            idx_of[e] = (int)slot;
        }
    }
    Ids rn = { 0 };
    for (int r = 0; r < nh; r++) {
        int e = hh[r].src; if (e < 0 || e >= nk || hub[2 * e] || !hh[r].claim || !hh[r].stood) continue;
        if (lp_is_internal_metadata_path(st->c, hh[r].path, (size_t)hh[r].path_len)) continue;
        counts[e]++;
        if (counts[e] > fw->walk_fan) continue;
        path_into(&rn, lp_path_of(hh[r].path, (size_t)hh[r].path_len));
        if (!head_read(fw, rn.v, rn.n)) continue;
        int other = lp_tuple_other(rn.v, rn.n, &keys[e]);
        if (other < 0 || lp_id_eq(&rn.v[other], &keys[e])) continue;
        lp_rating rt = hh[r].r;
        double w = lp_cond_series(lp_confidence(&rt, fw->k), strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
        if (rn.n >= 3 && is_lateral_hop_rel(st, &rn.v[1])) w = lp_cond_series(w, fw->lambda);
        if (!(w > 0.0)) continue;
        Adj *x = &st->walk_adj[idx_of[e]];
        lp_reserve((void **)&x->h, &x->cap, (size_t)x->n + 1, sizeof(Hop_));
        x->h[x->n++] = (Hop_){ rn.v[other], w };
    }
    for (int e = 0; e < nk; e++) {
        Adj *x = &st->walk_adj[idx_of[e]];
        x->hub = (hub[2 * e] || counts[e] > fw->walk_fan);
        if (x->n > 1) lp_sort(x->h, (size_t)x->n, sizeof(Hop_), hop_cmp);
    }
    st->walk_read += nk;
    lp_vec_free(&rn); free(counts); free(idx_of);
}

void lp_program_walk(State *st, int from, int to){
    const Firmware *fw = st->fw; if (fw->walks <= 0 || fw->steps <= 0) return;
    int org[MAXOCC], no = 0;
    double mean_r = lp_mean_composed_role(st);
    for (int i = from; i < to; i++) {
        if (st->composed[i] && !st->ctx_hub[i] &&
            (lp_is_anchor_occ(st, i, mean_r) || (fw->salience_floor > 0.0 && st->role[i] >= fw->salience_floor)))
            org[no++] = i;
    }
    if (!no) for (int i = from; i < to; i++) if (st->composed[i] && !st->ctx_hub[i] && st->role[i] > 0.0) org[no++] = i;
    if (!no) return;
    int W = fw->walks, nw = no * W;
    lp_id *pos = malloc(sizeof(lp_id) * (size_t)nw), *need = malloc(sizeof(lp_id) * (size_t)nw);
    for (int o = 0; o < no; o++) for (int w = 0; w < W; w++) pos[o * W + w] = st->occ[org[o]];
    if (!st->walk_am) st->walk_am = lp_idmap_new();
    if (!st->walk_at) st->walk_at = lp_idmap_new();
    lp_idmap *am = st->walk_am; Adj *adj = st->walk_adj; size_t acap = st->walk_acap; int nadj = st->walk_nadj;
    Ids rn = { 0 }; Args a = { 0 };
    for (int s = 0; s < fw->steps; s++) {
        int nn = 0;
        for (int i = 0; i < nw && nn < 32; i++) {
            bool fresh; lp_idmap_put(am, &pos[i], &fresh);
            if (fresh) { lp_reserve((void **)&adj, &acap, (size_t)nadj + 1, sizeof(Adj)); memset(&adj[nadj++], 0, sizeof(Adj)); need[nn++] = pos[i]; }
        }
        if (nn && can_spend_probes(st, (!st->envelope || st->envelope->preset > LP_ENVELOPE_STANDARD) ? 3 : 10)) {
            int *hub = malloc(sizeof(int) * 2 * (size_t)nn), nh = 0;
            Hold *hh = holds_capped_scoped(st->pg, need, nn, fw->walk_fan, 1, 1,
                st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
            int *held = calloc((size_t)nn, sizeof(int));
            for (int e = 0; e < nn; e++) held[e] = hub[2 * e] ? fw->walk_fan + 1 : 0;
            for (int r = 0; r < nh; r++) {
                int e = hh[r].src; if (e < 0 || e >= nn || held[e] > fw->walk_fan || !hh[r].claim || !hh[r].stood) continue;
                if (lp_is_internal_metadata_path(st->c, hh[r].path, (size_t)hh[r].path_len)) continue;
                path_into(&rn, lp_path_of(hh[r].path, (size_t)hh[r].path_len));
                if (!head_read(fw, rn.v, rn.n)) continue;
                int other = lp_tuple_other(rn.v, rn.n, &need[e]);
                if (other < 0 || lp_id_eq(&rn.v[other], &need[e])) continue;
                lp_rating rt = hh[r].r;
                double w = lp_cond_series(lp_confidence(&rt, fw->k), strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
                if (rn.n >= 3 && is_lateral_hop_rel(st, &rn.v[1])) w = lp_cond_series(w, fw->lambda);
                if (!(w > 0.0)) continue;
                Adj *x = &adj[lp_idmap_find(am, &need[e])];
                lp_reserve((void **)&x->h, &x->cap, (size_t)x->n + 1, sizeof(Hop_));
                x->h[x->n++] = (Hop_){ rn.v[other], w };
            }
            for (int e = 0; e < nn; e++) { Adj *x = &adj[lp_idmap_find(am, &need[e])]; x->hub = held[e] > fw->walk_fan; }
            if (fw->nup) {
                lp_id *hk = malloc(sizeof(lp_id) * (size_t)nn); int nhk = 0;
                for (int e = 0; e < nn; e++) if (held[e] > fw->walk_fan) hk[nhk++] = need[e];
                for (int u = 0; u < fw->nup && nhk; u++) {
                    int n2 = 0;
                    Hold *h2 = holds_both_scoped(st->pg, hk, nhk, &fw->id.up[u],
                        st->witness_scope, st->nwitness_scope, st->witness_scoped, &n2);
                    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n2;
                    for (int r2 = 0; r2 < n2; r2++) {
                        int s_ = h2[r2].src; if (s_ < 0 || s_ >= nhk || !h2[r2].claim || !h2[r2].stood) continue;
                        path_into(&rn, lp_path_of(h2[r2].path, (size_t)h2[r2].path_len));
                        if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
                        int other = lp_tuple_other(rn.v, rn.n, &hk[s_]);
                        if (other < 0 || lp_id_eq(&rn.v[other], &hk[s_])) continue;
                        double w = lp_confidence(&h2[r2].r, fw->k); if (!(w > 0.0)) continue;
                        Adj *x = &adj[lp_idmap_find(am, &hk[s_])];
                        lp_reserve((void **)&x->h, &x->cap, (size_t)x->n + 1, sizeof(Hop_));
                        x->h[x->n++] = (Hop_){ rn.v[other], w }; x->hub = 0;
                    }
                    holds_free(h2, n2);
                }
                free(hk);
            }
            for (int e = 0; e < nn; e++) { Adj *x = &adj[lp_idmap_find(am, &need[e])]; if (x->n > 1) lp_sort(x->h, (size_t)x->n, sizeof(Hop_), hop_cmp); }
            st->walk_read += nn; free(held); free(hub); holds_free(hh, nh);
        }
        for (int o = 0; o < no; o++) for (int w = 0; w < W; w++) {
            int i = o * W + w; const Adj *x = &adj[lp_idmap_find(am, &pos[i])];
            if (draw(st, (uint32_t)org[o], (uint32_t)w, (uint32_t)(2 * s)) < fw->restart || x->hub || !x->n) {
                pos[i] = st->occ[org[o]]; st->walk_homes++; continue;
            }
            double tot = 0; for (int k = 0; k < x->n; k++) tot += x->h[k].w;
            double u = draw(st, (uint32_t)org[o], (uint32_t)w, (uint32_t)(2 * s + 1)) * tot;
            int k = 0; while (k + 1 < x->n && u >= x->h[k].w) { u -= x->h[k].w; k++; }
            pos[i] = x->h[k].to; st->walk_steps++;
            bool fresh; size_t vi = lp_idmap_put(st->walk_at, &pos[i], &fresh);
            if (fresh) {
                size_t need_ = (vi + 1) * MAXOCC, old = st->walk_cap;
                lp_reserve((void **)&st->walk_visits, &st->walk_cap, need_, sizeof(int));
                memset(st->walk_visits + old, 0, (st->walk_cap - old) * sizeof(int));
            }
            st->walk_visits[vi * MAXOCC + (size_t)org[o]]++;
        }
        st->walk_adj = adj; st->walk_acap = acap; st->walk_nadj = nadj;
    }
    free(pos); free(need); lp_vec_free(&rn); args_free(&a);
}

typedef struct { State *st; const lp_id *word; int last_hold, last_n; } ForkCtx;
/* Structural arity is independent of the number of candidate branches. */
static size_t fork_parts(Reader *reader,const lp_id *id,Ids *scratch){
    size_t n=reader_parts(reader,id,NULL,0);
    if (!n) return 0;
    lp_vec_reserve(scratch,n);
    return reader_parts(reader,id,scratch->v,n);
}
static int fork_choice(void *vc, const Claim *cl, int n){
    ForkCtx *fc = vc; State *st = fc->st; const Firmware *fw = st->fw;
    lp_id *ends = malloc(sizeof(lp_id) * (size_t)n);
    for (int k = 0; k < n; k++) ends[k] = cl[k].part[cl[k].np - 1];
    lp_idmap **rec = calloc((size_t)n, sizeof *rec);
    for (int k = 0; k < n; k++) { bool f; rec[k] = lp_idmap_new(); lp_idmap_put(rec[k], &ends[k], &f); }
    Ids keys={0}, scratch={0}; lp_vec(int) branch={0};
    reader_prefetch_direct(st->rd,ends,(size_t)n);
    for (int k=0;k<n;k++) { lp_push(&keys,ends[k]); lp_push(&branch,k); }
    for (int k=0;k<n;k++) {
        size_t np=fork_parts(st->rd,&ends[k],&scratch);
        for (size_t v=0;v<np;v++) {
            lp_id child=scratch.v[v];
            if (lp_tier0_codepoint(T0,&child)>=0 || lp_id_eq(&child,fc->word) || table_find(&child)) continue;
            bool fresh; lp_idmap_put(rec[k],&child,&fresh);
            if (fresh) { lp_push(&keys,child); lp_push(&branch,k); }
        }
    }
    Ids rv = { 0 };
    for (size_t at=0;at<keys.n;) {
        size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        int m1=0, *hb=lp_alloc(sizeof(int)*2*len);
        Hold *c1=holds_capped_scoped(st->pg,keys.v+at,(int)len,fw->fan,0,1,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hb,&m1);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)m1;
        for (int r=0;r<m1;r++) {
            int src=c1[r].src;
            if (src<0 || (size_t)src>=len || !c1[r].claim) continue;
            size_t pos=at+(size_t)src;
            path_into(&rv,lp_path_of(c1[r].path,(size_t)c1[r].path_len));
            int other=lp_tuple_other(rv.v,rv.n,&keys.v[pos]);
            if (other>=0) lp_idmap_put(rec[branch.v[pos]],&rv.v[other],NULL);
        }
        holds_free(c1,m1); lp_free(hb); at+=len;
    }
    lp_vec_free(&rv);
    /* Each identity is expanded at most once per branch. Prefetch the
     * whole next level, including branches with repeated descendants. */
    size_t *done=calloc((size_t)n,sizeof *done);
    for (;;) {
        keys.n=0;
        for (int k=0;k<n;k++) for (size_t i=done[k];i<lp_idmap_count(rec[k]);i++)
            lp_push(&keys,*lp_idmap_key(rec[k],i));
        if (!keys.n) break;
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        for (int k=0;k<n;k++) {
            size_t end=lp_idmap_count(rec[k]);
            for (size_t i=done[k];i<end;i++) {
                lp_id id=*lp_idmap_key(rec[k],i);
                size_t np=fork_parts(st->rd,&id,&scratch);
                for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0)
                    lp_idmap_put(rec[k],&scratch.v[v],NULL);
            }
            done[k]=end;
        }
    }
    free(done);

    if (!st->df_ready) {
        st->df_max = 0;
        for (int j = 0; j < st->npos; j++) {
            st->df[j] = !st->composed[j] ? 0 : st->ctx_hub[j] ? st->fw->fan + 1 : st->ctx_n[j];
            if (st->df[j] > st->df_max) st->df_max = st->df[j];
        }
        st->df_ready = st->npos;
    }
    double *hold = calloc((size_t)n, sizeof(double)), *walks = calloc((size_t)n, sizeof(double)), *score = calloc((size_t)n, sizeof(double));
    for (int k = 0; k < n; k++) {
        size_t cnt = lp_idmap_count(rec[k]); double norm = sqrt((double)(cnt ? cnt : 1));
        for (int j = 0; j < st->npos; j++) {
            if (!st->composed[j] || st->ctx_hub[j] || st->role[j] <= 0.0 || lp_id_eq(&st->occ[j], fc->word)) continue;
            int seen = 0; for (int i = 0; i < j && !seen; i++) seen = lp_id_eq(&st->occ[i], &st->occ[j]); if (seen) continue;
            double info = log((1.0 + st->df_max) / (1.0 + st->df[j]));
            if (info > 0.0 && lp_idmap_find(rec[k], &st->occ[j]) >= 0) hold[k] += st->role[j] * info;
            for (size_t i = 0; i < cnt; i++) walks[k] += st->role[j] * visits(st, lp_idmap_key(rec[k], i), j);
        }
        hold[k] /= norm; walks[k] /= norm;
        int rank = cl[k].position > 0 ? cl[k].position : k + 1;
        score[k] = -log((double)rank) + hold[k];
    }

    double *prev = calloc((size_t)n, sizeof(double)); double ptotal = 0.0;
    if (st->lexical.has_usage) {
        int64_t *uses = calloc((size_t)n, sizeof(int64_t));
        if (n && can_spend_probes(st, 1)) {
            standings_of_ids(st->pg, ends, n, st->witness_scope, st->nwitness_scope, st->witness_scoped, NULL, uses, NULL);
            st->trips++;
            st->work.db_probes++;
        }
        for (int branch = 0; branch < n; branch++) { prev[branch] = (double)uses[branch]; ptotal += prev[branch]; }
        free(uses);
    } else if (fw->prevalence[0]) {
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) {
                lp_id child=scratch.v[v];
                if (lp_id_eq(&child,fc->word) || lp_tier0_codepoint(T0,&child)>=0) continue;
                lp_push(&keys,child); lp_push(&branch,k);
            }
        }
        Ids pv={0};
        for (size_t at=0;at<keys.n;) {
            size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            int n2=0;
            Hold *h2=holds_both_scoped(st->pg,keys.v+at,(int)len,fc->word,
                st->witness_scope,st->nwitness_scope,st->witness_scoped,&n2);
            st->trips++;
            for (int r=0;r<n2;r++) {
                int src=h2[r].src;
                if (src<0 || (size_t)src>=len || !h2[r].claim || !h2[r].stood) continue;
                size_t pos=at+(size_t)src;
                path_into(&pv,lp_path_of(h2[r].path,(size_t)h2[r].path_len));
                if (pv.n!=(fw->prevalence_pair?2:3) || !lp_id_eq(&pv.v[0],fc->word) ||
                    (!fw->prevalence_pair && !lp_id_eq(&pv.v[1],&fw->id.prevalence)) ||
                    !lp_id_eq(&pv.v[pv.n-1],&keys.v[pos])) continue;
                prev[branch.v[pos]]+=(double)h2[r].matches; ptotal+=(double)h2[r].matches;
            }
            holds_free(h2,n2); at+=len;
        }
        lp_vec_free(&pv);
    }
    if (ptotal > 0.0) for (int k = 0; k < n; k++) score[k] = log((1.0 + prev[k]) / (1.0 + ptotal)) + hold[k];

    double *inlang = calloc((size_t)n, sizeof(double));
    if (st->nlang) {
        Ids sub={0};
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0) {
                lp_push(&keys,scratch.v[v]); lp_push(&branch,k);
            }
        }
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        size_t words=0;
        for (size_t i=0;i<keys.n;i++) {
            size_t ns=fork_parts(st->rd,&keys.v[i],&sub), atoms=0;
            while (atoms<ns && lp_tier0_codepoint(T0,&sub.v[atoms])>=0) atoms++;
            if (!ns || atoms!=ns) continue;
            keys.v[words]=keys.v[i]; branch.v[words++]=branch.v[i];
        }
        lp_vec_free(&sub);
        size_t *known=calloc((size_t)n,sizeof *known);
        for (size_t at=0;at<words;) {
            size_t len=words-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            WordLanguage *flags=calloc(len,sizeof *flags);
            word_languages(st,keys.v+at,(int)len,flags);
            for (size_t i=0;i<len;i++) if (flags[i].known) {
                int k=branch.v[at+i];
                known[k]++; inlang[k]+=flags[i].matches;
            }
            free(flags); at+=len;
        }
        for (int k=0;k<n;k++) if (known[k]) inlang[k]/=(double)known[k];
        free(known);
    }
    lp_vec_free(&keys); lp_vec_free(&branch); lp_vec_free(&scratch);

    int best = 0;
    for (int k = 1; k < n; k++) {
        double tol = fw->sure * sqrt((walks[k] + walks[best]) / 4.0);
        if (inlang[k] > inlang[best] || (inlang[k] == inlang[best] && (score[k] > score[best] || (score[k] == score[best] && walks[k] > walks[best] + tol))))
            best = k;
    }
    int told = 0;
    for (int k = 0; k < n; k++) {
        if (k != best && (inlang[best] > inlang[k] || (inlang[best] == inlang[k] && (score[best] > score[k] || walks[best] > walks[k] + fw->sure * sqrt((walks[k] + walks[best]) / 4.0)))))
            told++;
    }
    int pick = told == n - 1 ? best : -1;
    fc->last_hold = (int)(hold[best] * 1000 + 0.5); fc->last_n = n;
    for (int k = 0; k < n; k++) lp_idmap_free(rec[k]);
    free(rec); free(ends); free(hold); free(walks); free(score); free(inlang); free(prev);
    return pick;
}

int chain_from(State *st, const lp_id *word, const lp_id *reading, lp_id *answer, ClaimStanding *last){
    int alt; ForkCtx fc = { st, word, 0, 0 };
    int steps = chain_follow(st->pg, st->rd, (Firmware *)st->fw, word, reading, NULL, fork_choice, &fc, answer, last, &alt);
    return alt >= 0 && steps > 0;
}

void lp_spectral_field_free(SpectralField *sf){
    if (!sf) return;
    lp_idmap_free(sf->idx_of);
    free(sf->Y);
    memset(sf, 0, sizeof *sf);
}

void lp_spectral_field_build(State *st, const Field *fd){
    if (!st) return;
    lp_spectral_field_free(&st->spectral);
    if (!fd || fd->n <= 0) return;

    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    lp_id raw_nodes[LP_SPEC_MAX_NODES];
    double raw_anc_w[LP_SPEC_MAX_NODES];
    memset(raw_anc_w, 0, sizeof raw_anc_w);
    lp_idmap *raw_map = lp_idmap_new();
    int nr = 0;

    for (int j = 0; j < st->nocc && nr < LP_SPEC_MAX_NODES; j++) {
        if (!st->composed[j] || !(st->role[j] > 0.0)) continue;
        if (!((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
        bool fresh = false;
        size_t sl = lp_idmap_put(raw_map, &st->occ[j], &fresh);
        if (fresh) {
            raw_nodes[nr] = st->occ[j];
            raw_anc_w[nr] = st->role[j];
            nr++;
        } else if (sl < (size_t)nr) {
            raw_anc_w[sl] = lp_cond_parallel(raw_anc_w[sl], st->role[j]);
        }
    }

    if (fd->n > 0 && nr < LP_SPEC_MAX_NODES) {
        memset(&LAYER_ANCHORS, 0, sizeof LAYER_ANCHORS);
        double mean_r = lp_mean_composed_role(st);
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !((st->open.w[i >> 6] >> (i & 63)) & 1)) continue;
            if (lp_is_anchor_occ(st, i, mean_r)) bit_set(&LAYER_ANCHORS, i);
        }
        if (!bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS)) {
            for (int i = 0; i < st->nocc; i++) {
                if (st->composed[i] && ((st->open.w[i >> 6] >> (i & 63)) & 1))
                    bit_set(&LAYER_ANCHORS, i);
            }
        }
        LAYER_ST = st;
        const Cell **sorted = malloc(sizeof(const Cell *) * (size_t)fd->n);
        for (int i = 0; i < fd->n; i++) sorted[i] = &fd->c[i];
        lp_sort(sorted, (size_t)fd->n, sizeof(const Cell *), by_force_layer);
        for (int i = 0; i < fd->n && nr < LP_SPEC_MAX_NODES; i++) {
            const Cell *x = sorted[i];
            if (x->hub || !(x->force > 0.0)) continue;
            if (lp_id_eq(&x->id, &st->prompt) || lp_id_eq(&x->id, &st->handle)) continue;
            if (st->nocc > 1 && lp_tier0_codepoint(T0, &x->id) >= 0) continue;
            bool fresh = false;
            lp_idmap_put(raw_map, &x->id, &fresh);
            if (fresh) raw_nodes[nr++] = x->id;
        }
        free(sorted);
    }

    if (nr < 4) { lp_idmap_free(raw_map); return; }

    double *Wraw = calloc((size_t)nr * (size_t)nr, sizeof(double));
    double hop_keep = fw ? lp_clamp01(1.0 - fw->lambda) : 0.95;
    double lam = fw ? lp_clamp01(fw->lambda) : 0.05;

    for (int r = 0; r < nr; r++) {
        const Cell *x = cell_find(fd, &raw_nodes[r]);
        if (x) {
            int64_t iv = lp_idmap_find(raw_map, &x->via);
            if (iv >= 0 && iv < nr && (int)iv != r) {
                double edge_g = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r && fw ? lp_confidence(&x->r, fw->k) : x->force);
                if (x->lateral_hop) edge_g = lp_cond_series(edge_g, lam);
                double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)iv], edge_g);
                Wraw[(size_t)r * (size_t)nr + (size_t)iv] = p;
                Wraw[(size_t)iv * (size_t)nr + (size_t)r] = p;
            } else if (!lp_id_eq(&x->via, &(lp_id){{0}})) {
                const Cell *vx = cell_find(fd, &x->via);
                if (vx) {
                    int64_t iv2 = lp_idmap_find(raw_map, &vx->via);
                    if (iv2 >= 0 && iv2 < nr && (int)iv2 != r) {
                        double g1 = vx->chain_conf > 0.0 ? vx->chain_conf : vx->force;
                        double g2 = x->chain_conf > 0.0 ? x->chain_conf : x->force;
                        double g = lp_cond_series(g1, g2);
                        if (x->lateral_hop || vx->lateral_hop) g = lp_cond_series(g, lam);
                        double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)iv2], g);
                        Wraw[(size_t)r * (size_t)nr + (size_t)iv2] = p;
                        Wraw[(size_t)iv2 * (size_t)nr + (size_t)r] = p;
                    }
                }
            }
            for (int j = 0; j < st->nocc; j++) {
                if (!st->composed[j] || !((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
                int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
                if (ij < 0 || ij >= nr || (int)ij == r) continue;
                int has_dir = ((x->direct_support.w[j >> 6] >> (j & 63)) & 1) != 0;
                int has_sup = ((x->support.w[j >> 6] >> (j & 63)) & 1) != 0;
                if (has_dir || has_sup) {
                    double g = lp_cond_series(st->role[j], x->force);
                    if (!has_dir || x->lateral_hop) g = lp_cond_series(g, lam);
                    double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)ij], g);
                    Wraw[(size_t)r * (size_t)nr + (size_t)ij] = p;
                    Wraw[(size_t)ij * (size_t)nr + (size_t)r] = p;
                }
            }
        }
        for (int j = 0; j < st->nocc; j++) {
            if (!st->composed[j] || !((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
            int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
            if (ij < 0 || ij >= nr || (int)ij == r) continue;
            if (fw && fw->walks > 0 && fw->steps > 0) {
                int v = visits(st, &raw_nodes[r], j);
                if (v > 0) {
                    double gw = lp_cond_series(st->role[j], (double)v / (double)(fw->walks * fw->steps));
                    double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)ij], gw);
                    Wraw[(size_t)r * (size_t)nr + (size_t)ij] = p;
                    Wraw[(size_t)ij * (size_t)nr + (size_t)r] = p;
                }
            }
            if (st->ctx_n[j] > 0) {
                int b = beside(st, j, &raw_nodes[r]);
                if (b >= 2) {
                    double gb = lp_cond_series(st->role[j], (double)b / (double)st->ctx_n[j]);
                    double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)ij], gb);
                    Wraw[(size_t)r * (size_t)nr + (size_t)ij] = p;
                    Wraw[(size_t)ij * (size_t)nr + (size_t)r] = p;
                }
            }
        }
        if (hw) {
            for (size_t l = 0; l < hw->nlists; l++) {
                int is_bank = 0;
                for (size_t bk = 0; bk < hw->nbanks; bk++) is_bank |= (hw->bank[bk].list == &hw->list[l]);
                if (is_bank) continue;
                int64_t sl = lp_highway_slot(hw, &hw->list[l], &raw_nodes[r]);
                if (sl < 0) continue;
                for (size_t b = 0; b < hw->nlists; b++) {
                    if (b == l) continue;
                    int b_bank = 0;
                    for (size_t bk = 0; bk < hw->nbanks; bk++) b_bank |= (hw->bank[bk].list == &hw->list[b]);
                    if (b_bank) continue;
                    const lp_edge *edges = NULL;
                    size_t ne = lp_highway_edges(hw, hw->list[l].name, (uint32_t)sl, hw->list[b].name, &edges);
                    for (size_t e = 0; e < ne; e++) {
                        const lp_tier0_record *rec = lp_highway_at(hw, &hw->list[b], edges[e].to);
                        if (!rec) continue;
                        int64_t it = lp_idmap_find(raw_map, &rec->id);
                        if (it < 0 || it >= nr || (int)it == r) continue;
                        double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)it], hop_keep);
                        Wraw[(size_t)r * (size_t)nr + (size_t)it] = p;
                        Wraw[(size_t)it * (size_t)nr + (size_t)r] = p;
                    }
                }
                break;
            }
        }
    }

    int keep_idx[LP_SPEC_MAX_NODES], n = 0;
    for (int i = 0; i < nr; i++) {
        double deg = 0.0;
        for (int j = 0; j < nr; j++) if (j != i) deg += Wraw[(size_t)i * (size_t)nr + (size_t)j];
        if (deg > 1e-12) keep_idx[n++] = i;
    }
    lp_idmap_free(raw_map);
    if (n < 4) { free(Wraw); return; }

    int k = (n - 2) < LP_SPEC_MAX_DIMS ? (n - 2) : LP_SPEC_MAX_DIMS;
    double *W = calloc((size_t)n * (size_t)n, sizeof(double));
    for (int i = 0; i < n; i++) {
        int ri = keep_idx[i];
        for (int j = 0; j < n; j++) W[(size_t)i * (size_t)n + (size_t)j] = Wraw[(size_t)ri * (size_t)nr + (size_t)keep_idx[j]];
    }
    free(Wraw);

    double *Y = calloc((size_t)n * (size_t)k, sizeof(double));
    double lambda[LP_SPEC_MAX_DIMS] = { 0 };
    int rc = lp_eigenmap(W, (size_t)n, (size_t)k, Y, lambda);
    free(W);
    if (rc != 0) { free(Y); return; }

    SpectralField *sf = &st->spectral;
    sf->idx_of = lp_idmap_new();
    for (int i = 0; i < n; i++) { bool fresh = false; lp_idmap_put(sf->idx_of, &raw_nodes[keep_idx[i]], &fresh); }
    sf->Y = Y; sf->n = n; sf->k = k;
    for (int m = 0; m < k; m++) sf->lambda[m] = lambda[m];
    int f_mode = -1;
    for (int m = 0; m < k; m++) if (lambda[m] > 1e-6) { f_mode = m; break; }
    sf->fiedler_mode = f_mode;
    sf->fiedler_gap = (f_mode >= 0 && lambda[f_mode] > 0.0) ? lambda[f_mode] : 0.0;

    double bpos = 0.0, bneg = 0.0;
    if (f_mode >= 0) {
        for (int i = 0; i < n; i++) {
            double aw = raw_anc_w[keep_idx[i]];
            if (!(aw > 0.0)) continue;
            double u0 = Y[(size_t)i * (size_t)k + (size_t)f_mode];
            if (u0 > 1e-9) bpos += aw;
            else if (u0 < -1e-9) bneg += aw;
        }
    }
    sf->basin_pos = bpos; sf->basin_neg = bneg;
    sf->dom_basin = (bpos >= bneg) ? 1.0 : -1.0;
    sf->ready = 1;
}

double lp_spectral_commute_cond(const SpectralField *sf, const lp_id *a, const lp_id *b){
    if (!sf || !sf->ready || !a || !b) return 0.0;
    if (lp_id_eq(a, b)) return 1.0;
    int64_t ia = lp_idmap_find(sf->idx_of, a), ib = lp_idmap_find(sf->idx_of, b);
    if (ia < 0 || ib < 0 || ia >= sf->n || ib >= sf->n) return 0.0;
    double r_eff = 0.0; int used = 0;
    for (int m = 0; m < sf->k; m++) {
        double d = sf->Y[(size_t)ia * (size_t)sf->k + (size_t)m] - sf->Y[(size_t)ib * (size_t)sf->k + (size_t)m];
        double d2 = d * d;
        if (sf->lambda[m] <= 1e-6) { if (d2 > 1e-9) return 0.0; continue; }
        r_eff += d2 / sf->lambda[m];
        used++;
    }
    if (!used || !isfinite(r_eff)) return 0.0;
    return 1.0 / (1.0 + r_eff);
}

double lp_spectral_basin_align(const SpectralField *sf, const lp_id *id){
    if (!sf || !sf->ready || !id || sf->k < 1 || sf->fiedler_mode < 0 || sf->fiedler_mode >= sf->k) return 1.0;
    if (sf->basin_pos > 0.0 && sf->basin_neg > 0.0) return 1.0;
    if (!(sf->basin_pos > 0.0) && !(sf->basin_neg > 0.0)) return 1.0;
    int64_t ix = lp_idmap_find(sf->idx_of, id);
    if (ix < 0 || ix >= sf->n) return 1.0;
    double u0 = sf->Y[(size_t)ix * (size_t)sf->k + (size_t)sf->fiedler_mode];
    if (u0 * sf->dom_basin >= -1e-9) return 1.0;
    return lp_clamp01(sf->fiedler_gap);
}
