/* Forward program: SALIENCE, COUPLE, LAYER, FOLLOWS, SHAPE, WALK, CONTEXT, and CHAIN planes. */
#include "program_internal.h"
#include "laplace/highway.h"
#include <unicode/uchar.h>

/* Rows in content order: a result comes in the order the server's scans met its rows, which another install of the
 * same content meets differently; what is folded from it (a sum, the first of a level set) is folded in this order. */
static const PGresult *ORD_Q; static const int *ORD_C; static int ORD_N;
static int row_cmp(const void *a, const void *b){
    int x = *(const int *)a, y = *(const int *)b;
    for (int k = 0; k < ORD_N; k++) {
        int c = ORD_C[k], lx = PQgetlength(ORD_Q, x, c), ly = PQgetlength(ORD_Q, y, c);
        int d = memcmp(PQgetvalue(ORD_Q, x, c), PQgetvalue(ORD_Q, y, c), (size_t)(lx < ly ? lx : ly));
        if (d) return d;
        if (lx != ly) return lx < ly ? -1 : 1;
    }
    return x < y ? -1 : x > y;
}
static int *rows_in_order(const PGresult *q, const int *cols, int ncols){
    int n = PQntuples(q), *o = malloc(sizeof(int) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) o[i] = i;
    ORD_Q = q; ORD_C = cols; ORD_N = ncols;
    qsort(o, (size_t)n, sizeof(int), row_cmp);
    return o;
}

static void init_composed_words(State *st){
    for (int i = 0; i < st->nocc; i++) {
        st->composed[i] = table_find(&st->occ[i]) != NULL || lp_is_uax29_word_atom_id(&st->occ[i]);
    }
}

typedef struct { State *st; int next_occ; } AllSegFind;
static void all_seg_cb(void *sink, size_t offset, size_t length, const lp_ref *value){
    AllSegFind *f = sink;
    State *st = f->st;
    for (int i = f->next_occ; i < st->nocc; i++) {
        if (lp_id_eq(&value->id, &st->occ[i])) {
            st->occ_off[i] = offset;
            st->occ_len[i] = length;
            f->next_occ = i + 1;
            return;
        }
    }
}

void resolve_salience(State *st){
    free(st->salience_rows); st->salience_rows = NULL; st->nsalience = 0;
    st->max_salience = 0.0; st->max_info_bits = 0.0; st->substrate_total = 0; st->nspans = 0;
    st->df_ready = 0; st->df_max = 0;
    memset(st->salience, 0, sizeof st->salience);
    memset(st->info_bits, 0, sizeof st->info_bits);
    memset(st->df, 0, sizeof st->df);
    memset(st->df_exact, 0, sizeof st->df_exact);
    memset(st->occ_off, 0, sizeof st->occ_off);
    memset(st->occ_len, 0, sizeof st->occ_len);
    memset(st->has_occ_lower, 0, sizeof st->has_occ_lower);
    memset(st->occ_mask, 0, sizeof st->occ_mask);
    memset(st->has_occ_mask, 0, sizeof st->has_occ_mask);
    memset(st->oov_occ, 0, sizeof st->oov_occ);
    if (!st->pg || st->nocc <= 0) return;

    init_composed_words(st);

    if (st->prompt_text && st->prompt_len > 0) {
        AllSegFind af = { .st = st, .next_occ = 0 };
        lp_text_segments(st->c, st->prompt_text, st->prompt_len, all_seg_cb, &af);
    }

    lp_id q_occ[MAXOCC * 2]; int nq = 0;
    lp_id cand_lower[MAXOCC]; int has_cand_lower[MAXOCC];
    memset(has_cand_lower, 0, sizeof has_cand_lower);

    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        int dup = 0;
        for (int k = 0; k < nq && !dup; k++) dup = lp_id_eq(&q_occ[k], &st->occ[i]);
        if (!dup && nq < MAXOCC * 2) q_occ[nq++] = st->occ[i];

        /* Unicode case-variant probe (preserves exact content-addressed occ[i]; "King" != "king"). */
        if (st->prompt_text && st->occ_len[i] > 0 && st->occ_off[i] + st->occ_len[i] <= st->prompt_len) {
            const uint8_t *seg = st->prompt_text + st->occ_off[i];
            size_t slen = st->occ_len[i];
            int has_upper = 0;
            for (size_t p = 0; p < slen; ) {
                uint32_t cp = 0;
                if (!lp_utf8_next(seg, slen, &p, &cp)) break;
                if (u_isupper((UChar32)cp) || u_istitle((UChar32)cp)) { has_upper = 1; break; }
            }
            if (has_upper) {
                uint8_t *lbuf = malloc(slen * 4 + 4);
                if (lbuf) {
                    size_t ln = 0;
                    for (size_t p = 0; p < slen; ) {
                        uint32_t cp = 0;
                        if (!lp_utf8_next(seg, slen, &p, &cp)) break;
                        ln += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), lbuf + ln);
                    }
                    lp_id lid = lp_text_decompose(st->c, lbuf, ln, NULL, NULL).id;
                    free(lbuf);
                    if (!lp_id_eq(&lid, &st->occ[i])) {
                        cand_lower[i] = lid;
                        has_cand_lower[i] = 1;
                        int ldup = 0;
                        for (int k = 0; k < nq && !ldup; k++) ldup = lp_id_eq(&q_occ[k], &lid);
                        if (!ldup && nq < MAXOCC * 2) q_occ[nq++] = lid;
                    }
                }
            }
        }
    }
    if (nq == 0) return;

    int nsal = 0;
    st->work.db_probes++;
    LpSalienceRow *rows = salience_of(st->pg, q_occ, nq,
        st->witness_scoped ? st->witness_scope : NULL,
        st->witness_scoped ? st->nwitness_scope : 0, &nsal);
    st->trips++;
    st->work.rows_scanned += (uint64_t)nsal;
    st->salience_rows = rows;
    st->nsalience = nsal;

    /* Microsecond entity.mask fetch (17-bit UPOS flag bank + kind/lexfile) for prompt occurrences. */
    uint64_t q_masks[MAXOCC * 2]; uint8_t q_has_mask[MAXOCC * 2];
    entity_masks_of(st->pg, q_occ, nq, q_masks, q_has_mask);
    st->trips++; st->work.db_probes++;
    for (int k = 0; k < nq; k++) {
        if (!q_has_mask[k]) continue;
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i]) continue;
            if (lp_id_eq(&q_occ[k], &st->occ[i])) {
                st->occ_mask[i] = q_masks[k];
                st->has_occ_mask[i] = 1;
            } else if (has_cand_lower[i] && lp_id_eq(&q_occ[k], &cand_lower[i]) && (!st->has_occ_mask[i] || st->occ_mask[i] == 0)) {
                st->occ_mask[i] = q_masks[k];
                st->has_occ_mask[i] = 1;
            }
        }
    }

    long lower_df[MAXOCC]; double lower_sal[MAXOCC]; double lower_ib[MAXOCC]; int found_lower[MAXOCC];
    memset(lower_df, 0, sizeof lower_df);
    memset(lower_sal, 0, sizeof lower_sal);
    memset(lower_ib, 0, sizeof lower_ib);
    memset(found_lower, 0, sizeof found_lower);

    for (int r = 0; r < nsal; r++) {
        if (rows[r].total > st->substrate_total) st->substrate_total = rows[r].total;
        long row_df = rows[r].df > LONG_MAX ? LONG_MAX : (rows[r].df < 0 ? 0L : (long)rows[r].df);
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i]) continue;
            if (lp_id_eq(&rows[r].id, &st->occ[i])) {
                st->salience[i] = row_df > 0 ? rows[r].salience : 0.0;
                st->info_bits[i] = row_df > 0 ? rows[r].info_bits : 0.0;
                st->df[i] = row_df;
                st->df_exact[i] = row_df;
                st->df_ready = 1;
            }
            if (has_cand_lower[i] && lp_id_eq(&rows[r].id, &cand_lower[i])) {
                found_lower[i] = 1;
                lower_df[i] = row_df;
                lower_sal[i] = row_df > 0 ? rows[r].salience : 0.0;
                lower_ib[i] = row_df > 0 ? rows[r].info_bits : 0.0;
            }
        }
        if (st->fw->multi_tier && rows[r].tier >= 2 && rows[r].span_lift > 0.0 &&
            !lp_id_eq(&rows[r].id, &st->prompt) && st->nspans < MAXOCC) {
            int dup = 0;
            for (int i = 0; i < st->nocc && !dup; i++) dup = lp_id_eq(&st->occ[i], &rows[r].id);
            for (int i = 0; i < st->nspans && !dup; i++) dup = lp_id_eq(&st->spans[i], &rows[r].id);
            if (!dup) {
                memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                for (int i = 0; i < st->nocc; i++) if (st->composed[i]) bit_set(&st->span_bits[st->nspans], i);
                st->spans[st->nspans++] = rows[r].id;
            }
        }
    }
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || !has_cand_lower[i] || !found_lower[i] || lower_df[i] <= 0) continue;
        if (st->df_exact[i] == 0 || (i == 0 && lower_df[i] > st->df_exact[i])) {
            st->occ_lower[i] = cand_lower[i];
            st->has_occ_lower[i] = 1;
            if (st->df_exact[i] == 0 || (i == 0 && lower_ib[i] <= st->info_bits[i])) {
                st->df[i] = lower_df[i];
                if (st->df_exact[i] == 0 || lower_sal[i] < st->salience[i])
                    st->salience[i] = lower_sal[i];
                st->info_bits[i] = lower_ib[i];
            }
        }
    }
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (st->df[i] <= 0) {
            if (!st->witness_scoped || !st->has_occ_mask[i]) {
                st->oov_occ[i] = 1;
                double oov_ib = st->substrate_total > 0 ? log2((double)st->substrate_total + 1.0) : 1.0;
                st->salience[i] = 1.0;
                st->info_bits[i] = oov_ib;
                if (st->salience[i] > st->max_salience) st->max_salience = st->salience[i];
                if (st->info_bits[i] > st->max_info_bits) st->max_info_bits = st->info_bits[i];
            } else {
                st->salience[i] = 0.0;
                st->info_bits[i] = 0.0;
            }
            continue;
        }
        if (st->df[i] > st->df_max) st->df_max = st->df[i];
        if (st->salience[i] > st->max_salience) st->max_salience = st->salience[i];
        if (st->info_bits[i] > st->max_info_bits) st->max_info_bits = st->info_bits[i];
    }
    /* Synthesize high-salience composed multi-word spans locally when multi_tier is enabled
     * (handles both direct adjacency [a, b] for space-free CJK/code and separator adjacency [a, sep, b]). */
    if (st->fw->multi_tier && st->max_salience > 0.0) {
        double sal_sum = 0.0; int sal_cnt = 0;
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && st->salience[i] > 0.0) { sal_sum += st->salience[i]; sal_cnt++; }
        }
        double mean_sal = sal_cnt > 0 ? (sal_sum / (double)sal_cnt) : st->max_salience;
        double floor_sal = st->fw->salience_floor * st->max_salience;
        double thresh = floor_sal > 0.0 ? floor_sal : mean_sal;
        for (int i = 0; i + 1 < st->nocc && st->nspans < MAXOCC; i++) {
            if (st->composed[i] && st->composed[i + 1] &&
                st->salience[i] >= thresh && st->salience[i + 1] >= thresh) {
                lp_id seg[2] = { st->occ[i], st->occ[i + 1] };
                lp_id span_id;
                lp_id_compose(seg, 2, &span_id);
                if (!lp_id_eq(&span_id, &st->prompt)) {
                    int dup = 0;
                    for (int k = 0; k < st->nspans && !dup; k++) dup = lp_id_eq(&st->spans[k], &span_id);
                    if (!dup) {
                        memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                        bit_set(&st->span_bits[st->nspans], i);
                        bit_set(&st->span_bits[st->nspans], i + 1);
                        st->spans[st->nspans++] = span_id;
                    }
                }
            }
        }
        for (int i = 0; i + 2 < st->nocc && st->nspans < MAXOCC; i++) {
            if (st->composed[i] && !st->composed[i + 1] && st->composed[i + 2] &&
                st->salience[i] >= thresh && st->salience[i + 2] >= thresh) {
                lp_id seg[3] = { st->occ[i], st->occ[i + 1], st->occ[i + 2] };
                lp_id span_id;
                lp_id_compose(seg, 3, &span_id);
                if (!lp_id_eq(&span_id, &st->prompt)) {
                    int dup = 0;
                    for (int k = 0; k < st->nspans && !dup; k++) dup = lp_id_eq(&st->spans[k], &span_id);
                    if (!dup) {
                        memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                        bit_set(&st->span_bits[st->nspans], i);
                        bit_set(&st->span_bits[st->nspans], i + 2);
                        st->spans[st->nspans++] = span_id;
                    }
                }
            }
        }
        for (int i = 0; i + 4 < st->nocc && st->nspans < MAXOCC; i++) {
            if (st->composed[i] && !st->composed[i + 1] && st->composed[i + 2] &&
                !st->composed[i + 3] && st->composed[i + 4] &&
                st->salience[i] >= thresh && st->salience[i + 4] >= thresh) {
                lp_id seg[5] = { st->occ[i], st->occ[i + 1], st->occ[i + 2], st->occ[i + 3], st->occ[i + 4] };
                lp_id span_id;
                lp_id_compose(seg, 5, &span_id);
                if (!lp_id_eq(&span_id, &st->prompt)) {
                    int dup = 0;
                    for (int k = 0; k < st->nspans && !dup; k++) dup = lp_id_eq(&st->spans[k], &span_id);
                    if (!dup) {
                        memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                        bit_set(&st->span_bits[st->nspans], i);
                        bit_set(&st->span_bits[st->nspans], i + 2);
                        bit_set(&st->span_bits[st->nspans], i + 4);
                        st->spans[st->nspans++] = span_id;
                    }
                }
            }
        }
    }
}

/* Apply parameter-free series-parallel conductance over firmware UPOS role and continuous substrate salience. */
static void apply_salience_roles(State *st, const double *best_upos_score){
    if (st->nsalience <= 0 || st->max_salience <= 0.0) return;
    double max_s = st->max_salience;
    int content_fan = (st->fw->fan > 0 && st->fw->fan <= INT_MAX / 2) ? (st->fw->fan * 2) : st->fw->fan;
    double ih = lp_fan_info_horizon(st->substrate_total, content_fan);
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (st->oov_occ[i]) {
            st->role[i] = 1.0;
            bit_set(&st->open, i);
            continue;
        }
        if (st->df_ready && st->df[i] <= 0) {
            st->role[i] = 0.0;
            continue;
        }
        double sn = lp_clamp01(st->salience[i] / max_s);
        double non_hub_info = 0.0;
        if (st->max_info_bits > ih && st->info_bits[i] > ih)
            non_hub_info = lp_clamp01((st->info_bits[i] - ih) / (st->max_info_bits - ih));
        int has_upos = (best_upos_score && best_upos_score[i] > 0.0);
        double hub_untagged_floor = st->fw->salience_floor > 0.0 ? st->fw->salience_floor : st->fw->lambda;
        double base_r = has_upos ? lp_clamp01(st->role[i])
                      : ((st->df_ready && st->df[i] > st->fw->fan) ? hub_untagged_floor : 1.0);
        double spec = lp_cond_parallel(sn, lp_cond_series(base_r, non_hub_info));
        st->role[i] = lp_cond_series(base_r, spec);
        if (st->role[i] > 0.0) bit_set(&st->open, i);
    }
}

static int is_active_negate_operator(const State *st, int i){
    const Firmware *fw = st->fw;
    int is_neg = 0;
    for (int z = 0; z < fw->nnegate && !is_neg; z++) is_neg = lp_id_eq(&st->occ[i], &fw->id.negate[z]);
    if (!is_neg || !st->composed[i]) return 0;
    for (int k = i + 1; k < st->nocc; k++) {
        for (int s = 0; s < fw->nscope_stop; s++) if (lp_id_eq(&st->occ[k], &fw->id.scope_stop[s])) return 0;
        if (st->composed[k]) return 1;
    }
    return 0;
}

static double firmware_mean_role(const Firmware *fw){
    if (!fw || fw->nrole <= 0) return 1.0;
    double sum = 0.0;
    for (int z = 0; z < fw->nrole; z++) sum += fw->role[z];
    return lp_clamp01(sum / (double)fw->nrole);
}

/* Fallback POS weighting directly from claims already fetched in COUPLE (no extra DB trip). */
static void roles_fallback_from_holds(State *st, const Hold *h, int nh, const lp_id *keys, const int *key_to_occ, int nk){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = NULL;
    double neutral_r = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
    if (hw && fw->role_by[0]) {
        char bn[96]; size_t bi = 0;
        for (; fw->role_by[bi] && bi + 1 < sizeof bn; bi++) {
            unsigned char ch = (unsigned char)fw->role_by[bi];
            bn[bi] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 'a' - 'A') : (char)ch;
        }
        bn[bi] = 0;
        upos_bank = lp_highway_bank(hw, bn);
    }
    const lp_list *pb_list = hw ? lp_highway_list(hw, "pbroleset") : NULL;
    const lp_list *vn_list = hw ? lp_highway_list(hw, "vnclass") : NULL;
    const lp_list *va_list = hw ? lp_highway_list(hw, "vaframe") : NULL;
    static _Thread_local int v_init = 0;
    static _Thread_local lp_id verb_tag_id;
    if (!v_init && st->c) {
        verb_tag_id = lp_text_decompose(st->c, (const uint8_t *)"VERB", 4, NULL, NULL).id;
        v_init = 1;
    }
    double best_score[MAXOCC];
    double best_role_w[MAXOCC];
    double verb_frame_sc[MAXOCC];
    lp_id best_tag[MAXOCC];
    int claim_cnt[MAXOCC];
    int any_claimed = 0, n_composed = 0;
    for (int i = 0; i < st->nocc; i++) {
        best_score[i] = -1.0; best_role_w[i] = -1.0; verb_frame_sc[i] = 0.0; claim_cnt[i] = 0;
        if (st->composed[i]) n_composed++;
    }

    Ids rn = { 0 };
    if (h && nh > 0) {
        for (int r = 0; r < nh; r++) {
            int s = h[r].src;
            if (!h[r].claim || !h[r].stood || s < 0 || s >= nk) continue;
            int occ = key_to_occ[s];
            if (occ < 0 || occ >= st->nocc || !st->composed[occ]) continue;
            claim_cnt[occ]++;
            any_claimed = 1;
            if (!upos_bank || st->role_votes[occ] > 0) continue;
            path_into(&rn, lp_path_of(h[r].path, (size_t)h[r].path_len));
            if (rn.n < 2) continue;
            double sc = lp_confidence(&h[r].r, fw->k) + (double)h[r].matches;
            for (size_t p = 0; p < rn.n; p++) {
                if (lp_id_eq(&rn.v[p], &keys[s])) continue;
                if ((pb_list && lp_highway_slot(hw, pb_list, &rn.v[p]) >= 0) ||
                    (vn_list && lp_highway_slot(hw, vn_list, &rn.v[p]) >= 0) ||
                    (va_list && lp_highway_slot(hw, va_list, &rn.v[p]) >= 0)) {
                    verb_frame_sc[occ] += sc;
                    break;
                }
            }
            int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
            if (other < 0 || lp_highway_slot(hw, upos_bank->list, &rn.v[other]) < 0) continue;
            double tag_w = neutral_r;
            for (int z = 0; z < fw->nrole; z++) if (lp_id_eq(&rn.v[other], &fw->id.role[z])) { tag_w = fw->role[z]; break; }
            int tie_pref = (n_composed > 1 && (tag_w < neutral_r || (best_role_w[occ] > 0.0 && best_role_w[occ] < neutral_r)))
                         ? (tag_w < best_role_w[occ])
                         : (tag_w > best_role_w[occ]);
            if (sc > best_score[occ] + 1e-9 || (fabs(sc - best_score[occ]) < 1e-9 && tie_pref)) {
                best_score[occ] = sc; best_role_w[occ] = tag_w; best_tag[occ] = rn.v[other];
            }
        }
    }
    lp_vec_free(&rn);

    if (v_init && upos_bank && st->nocc >= 3 && st->composed[0] && verb_frame_sc[0] > best_score[0]) {
        double vw = neutral_r;
        int vmatched = 0;
        for (int z = 0; z < fw->nrole; z++) {
            if (lp_id_eq(&verb_tag_id, &fw->id.role[z])) { vw = fw->role[z]; vmatched = 1; break; }
        }
        if (vmatched) {
            best_score[0] = verb_frame_sc[0];
            best_role_w[0] = vw;
            best_tag[0] = verb_tag_id;
        }
    }

    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (best_score[i] > 0.0) {
            st->role_read[i] = best_tag[i];
            int matched = 0;
            for (int z = 0; z < fw->nrole; z++) {
                if (lp_id_eq(&best_tag[i], &fw->id.role[z])) { st->role[i] = fw->role[z]; matched = 1; break; }
            }
            if (!matched) { st->role[i] = neutral_r; best_score[i] = -1.0; }
        } else if (!lp_id_eq(&st->role_read[i], &(lp_id){{0}})) {
            int matched = 0;
            for (int z = 0; z < fw->nrole; z++) {
                if (lp_id_eq(&st->role_read[i], &fw->id.role[z])) {
                    st->role[i] = fw->role[z];
                    best_score[i] = 1.0;
                    matched = 1;
                    break;
                }
            }
            if (!matched) st->role[i] = neutral_r;
        } else if (st->role_votes[i] == 0) {
            st->role[i] = neutral_r;
        }
    }
    apply_salience_roles(st, best_score);
    /* Structural grounding damping: when other prompt tokens carry attested claims in COUPLE,
     * an untagged non-hub token with 0 attested claims attenuates in series by fw->lambda. */
    if (any_claimed) {
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || st->oov_occ[i] || claim_cnt[i] > 0 || best_score[i] > 0.0) continue;
            if (st->df_ready && st->df[i] > fw->fan) continue;
            if (!st->witness_scoped && !st->has_occ_mask[i] && st->df_ready) {
                st->oov_occ[i] = 1;
                st->role[i] = 1.0;
                bit_set(&st->open, i);
                continue;
            }
            st->role[i] = lp_cond_series(st->role[i], fw->lambda);
        }
    }
    double op_tax = fw->lambda > 0.0 ? fw->lambda : fw->salience_floor;
    double mean_r = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (is_active_negate_operator(st, i)) {
            if (st->role[i] > op_tax) st->role[i] = op_tax;
        } else if (st->polarity[i] < 0 && st->composed[i] &&
                   !(best_score[i] > 0.0 && st->role[i] < mean_r) &&
                   (best_score[i] > 0.0 || st->salience[i] > 0.0)) {
            st->role[i] = lp_cond_parallel(st->role[i], 1.0 - op_tax);
            bit_set(&st->open, i);
        }
    }
    memset(&st->open, 0, sizeof st->open);
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && st->role[i] > 0.0) bit_set(&st->open, i);
    }
}

void resolve_roles(State *st){
    Firmware *fw = (Firmware *)st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = NULL;
    double neutral_r = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
    if (hw && fw->role_by[0]) {
        char bn[96]; size_t bi = 0;
        for (; fw->role_by[bi] && bi + 1 < sizeof bn; bi++) {
            unsigned char ch = (unsigned char)fw->role_by[bi];
            bn[bi] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 'a' - 'A') : (char)ch;
        }
        bn[bi] = 0;
        upos_bank = lp_highway_bank(hw, bn);
    }
    init_composed_words(st);
    double mask_score[MAXOCC];
    typedef struct { int occ, role_idx; lp_id cid; } RoleCand;
    size_t rcap = (size_t)(st->nocc > 0 ? st->nocc : 1) * (size_t)(fw->nrole > 0 ? fw->nrole * 2 : 2);
    RoleCand *rcands = malloc(sizeof(RoleCand) * rcap);
    int nrcands = 0, n_composed = 0;
    for (int i = 0; i < st->nocc; i++) if (st->composed[i]) n_composed++;
    for (int i = 0; i < st->nocc; i++) {
        mask_score[i] = -1.0;
        st->role[i] = neutral_r;
        if (!st->composed[i]) { st->role[i] = 0.0; continue; }
        if (upos_bank && st->has_occ_mask[i] && (st->occ_mask[i] & lp_mask_field(upos_bank))) {
            int single_z = -1, hits = 0;
            double max_w = -1.0, min_w = 2.0;
            lp_id max_id = { { 0 } }, min_id = { { 0 } };
            for (int z = 0; z < fw->nrole; z++) {
                int64_t slot = lp_highway_slot(hw, upos_bank->list, &fw->id.role[z]);
                if (slot < 0) continue;
                if (lp_mask_has(st->occ_mask[i], upos_bank, (uint32_t)slot)) {
                    hits++;
                    single_z = z;
                    if (fw->role[z] > max_w) { max_w = fw->role[z]; max_id = fw->id.role[z]; }
                    if (fw->role[z] < min_w) { min_w = fw->role[z]; min_id = fw->id.role[z]; }
                }
            }
            if (hits == 1 && single_z >= 0) {
                st->role[i] = fw->role[single_z];
                st->role_read[i] = fw->id.role[single_z];
                mask_score[i] = 1.0;
                st->role_votes[i] = 1;
            } else if (hits > 1) {
                if (n_composed > 1 && min_w < neutral_r) {
                    st->role[i] = min_w;
                    st->role_read[i] = min_id;
                    mask_score[i] = 1.0;
                    st->role_votes[i] = 1;
                } else {
                    st->role[i] = max_w;
                    st->role_read[i] = max_id;
                    mask_score[i] = 1.0;
                }
                for (int z = 0; z < fw->nrole && (size_t)nrcands < rcap; z++) {
                    int64_t slot = lp_highway_slot(hw, upos_bank->list, &fw->id.role[z]);
                    if (slot < 0 || !lp_mask_has(st->occ_mask[i], upos_bank, (uint32_t)slot)) continue;
                    lp_id pair[2] = { st->occ[i], fw->id.role[z] };
                    lp_id cid; lp_id_compose(pair, 2, &cid);
                    rcands[nrcands++] = (RoleCand){ i, z, cid };
                    if (st->has_occ_lower[i] && (size_t)nrcands < rcap) {
                        lp_id lpair[2] = { st->occ_lower[i], fw->id.role[z] };
                        lp_id lcid; lp_id_compose(lpair, 2, &lcid);
                        rcands[nrcands++] = (RoleCand){ i, z, lcid };
                    }
                }
            }
        } else if (upos_bank && !st->oov_occ[i] && (!st->envelope || st->envelope->preset > LP_ENVELOPE_FAST)) {
            for (int z = 0; z < fw->nrole && (size_t)nrcands < rcap; z++) {
                lp_id pair[2] = { st->occ[i], fw->id.role[z] };
                lp_id cid; lp_id_compose(pair, 2, &cid);
                rcands[nrcands++] = (RoleCand){ i, z, cid };
                if (st->has_occ_lower[i] && (size_t)nrcands < rcap) {
                    lp_id lpair[2] = { st->occ_lower[i], fw->id.role[z] };
                    lp_id lcid; lp_id_compose(lpair, 2, &lcid);
                    rcands[nrcands++] = (RoleCand){ i, z, lcid };
                }
            }
        }
    }
    if (nrcands > 0 && st->pg && can_spend_probes(st, 1)) {
        lp_id *cids = malloc(sizeof(lp_id) * (size_t)nrcands);
        lp_rating *crats = malloc(sizeof(lp_rating) * (size_t)nrcands);
        int64_t *cmats = malloc(sizeof(int64_t) * (size_t)nrcands);
        uint8_t *chas = malloc((size_t)nrcands);
        for (int k = 0; k < nrcands; k++) cids[k] = rcands[k].cid;
        standings_of_ids(st->pg, cids, nrcands,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, crats, cmats, chas);
        st->trips++; st->work.db_probes++;
        double best_sc[MAXOCC], init_role[MAXOCC];
        int any_closed_upos = 0;
        for (int i = 0; i < st->nocc; i++) { best_sc[i] = -1.0; init_role[i] = st->role[i]; }
        for (int k = 0; k < nrcands; k++) {
            if (chas[k] && fw->role[rcands[k].role_idx] < neutral_r) { any_closed_upos = 1; break; }
        }
        for (int k = 0; k < nrcands; k++) {
            if (!chas[k]) continue;
            int i = rcands[k].occ, z = rcands[k].role_idx;
            if (!any_closed_upos && init_role[i] < neutral_r && fw->role[z] >= neutral_r && cmats[k] < 8)
                continue;
            double sc = lp_confidence(&crats[k], fw->k) + (double)cmats[k];
            if (sc > best_sc[i] + 1e-9 || (fabs(sc - best_sc[i]) < 1e-9 && fw->role[z] > st->role[i])) {
                best_sc[i] = sc;
                st->role[i] = fw->role[z];
                st->role_read[i] = fw->id.role[z];
                mask_score[i] = 1.0;
            }
        }
        free(cids); free(crats); free(cmats); free(chas);
    }
    free(rcands);
    memset(&st->open, 0, sizeof st->open);
    for (int i = 0; i < st->nocc; i++) if (st->composed[i] && st->role[i] > 0.0) bit_set(&st->open, i);
    apply_salience_roles(st, mask_score);
    /* Synthesize multi-word composed spans for adjacent content anchors (e.g. "Albert Einstein"). */
    if (st->fw->multi_tier) {
        double mean_r = lp_mean_composed_role(st);
        for (int i = 0; i + 1 < st->nocc && st->nspans < MAXOCC; i++) {
            if (lp_is_anchor_occ(st, i, mean_r) && lp_is_anchor_occ(st, i + 1, mean_r)) {
                lp_id seg[2] = { st->occ[i], st->occ[i + 1] };
                lp_id span_id;
                lp_id_compose(seg, 2, &span_id);
                if (!lp_id_eq(&span_id, &st->prompt)) {
                    int dup = 0;
                    for (int k = 0; k < st->nspans && !dup; k++) dup = lp_id_eq(&st->spans[k], &span_id);
                    if (!dup) {
                        memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                        bit_set(&st->span_bits[st->nspans], i);
                        bit_set(&st->span_bits[st->nspans], i + 1);
                        st->spans[st->nspans++] = span_id;
                    }
                }
            }
        }
        for (int i = 0; i + 2 < st->nocc && st->nspans < MAXOCC; i++) {
            if (lp_is_anchor_occ(st, i, mean_r) && !st->composed[i + 1] && lp_is_anchor_occ(st, i + 2, mean_r)) {
                lp_id seg[3] = { st->occ[i], st->occ[i + 1], st->occ[i + 2] };
                lp_id span_id;
                lp_id_compose(seg, 3, &span_id);
                if (!lp_id_eq(&span_id, &st->prompt)) {
                    int dup = 0;
                    for (int k = 0; k < st->nspans && !dup; k++) dup = lp_id_eq(&st->spans[k], &span_id);
                    if (!dup) {
                        memset(&st->span_bits[st->nspans], 0, sizeof(Bits));
                        bit_set(&st->span_bits[st->nspans], i);
                        bit_set(&st->span_bits[st->nspans], i + 2);
                        st->spans[st->nspans++] = span_id;
                    }
                }
            }
        }
    }
}

void resolve_polarity(State *st){
    const Firmware *fw = st->fw;
    double op_tax = fw->lambda > 0.0 ? fw->lambda : fw->salience_floor;
    for (int i = 0; i < st->nocc; i++) st->polarity[i] = 1;
    for (int i = 0; i < st->nocc; i++) {
        int is_neg = 0;
        for (int z = 0; z < fw->nnegate && !is_neg; z++) is_neg = lp_id_eq(&st->occ[i], &fw->id.negate[z]);
        if (!is_neg) continue;
        st->polarity[i] = -1;
        if (st->composed[i] && st->role[i] > 0.0) {
            st->role[i] = lp_cond_parallel(st->role[i], op_tax);
            bit_set(&st->open, i);
        }
        int scoped = 0, best_k = -1;
        double best_sc = -1.0;
        for (int k = i + 1; k < st->nocc && scoped < 3; k++) {
            int stop = 0;
            for (int s = 0; s < fw->nscope_stop && !stop; s++) stop = lp_id_eq(&st->occ[k], &fw->id.scope_stop[s]);
            if (stop) break;
            if (st->composed[k]) {
                st->polarity[k] = -1;
                scoped++;
                double sc = st->salience[k] > 0.0 ? st->salience[k] : st->role[k];
                if (best_k < 0 || sc > best_sc) { best_k = k; best_sc = sc; }
            }
        }
        if (scoped > 0 && st->composed[i]) { st->role[i] = op_tax; bit_set(&st->open, i); }
        if (best_k >= 0) {
            st->role[best_k] = lp_cond_parallel(st->role[best_k], 1.0 - op_tax);
            bit_set(&st->open, best_k);
        }
    }
}

static int is_neg_rel(const State *st, const lp_id *rel){
    const Firmware *fw = st->fw;
    for (int i = 0; i < fw->nnegate_relation; i++) if (lp_id_eq(&fw->id.negate_relation[i], rel)) return 1;
    return 0;
}

void contextual_salience_lift(State *st, const Field *fd){
    double max_s = st->max_salience > 0.0 ? st->max_salience : 1.0;
    double mean_r = lp_mean_composed_role(st);
    double lift_floor = st->fw->salience_floor > 0.0 ? st->fw->salience_floor : st->fw->lambda;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->role[i] <= 0.0) continue;
        if (!st->has_occ_mask[i] && lp_id_eq(&st->role_read[i], &(lp_id){{0}}) &&
            st->df_ready && st->df[i] > st->fw->fan)
            continue;
        double sn = (st->nsalience > 0 && st->max_salience > 0.0) ? lp_clamp01(st->salience[i] / max_s) : 0.0;
        if (!lp_id_eq(&st->role_read[i], &(lp_id){{0}}) && st->role[i] < lift_floor) continue;
        if (st->nsalience > 0 && st->max_salience > 0.0 && sn < lift_floor) continue;
        int multi = 0;
        for (int z = 0; z < fd->n && !multi; z++) {
            const Cell *x = &fd->c[z];
            if (x->segment && x->tier >= 2 && ((x->support.w[i >> 6] >> (i & 63)) & 1) &&
                bit_count_and(&x->support, &x->support) >= 2)
                multi = 1;
        }
        int disc = st->ctx_n[i] > 0 && !st->ctx_hub[i] && st->ctx_total > 0 &&
                   ((double)st->ctx_total / (double)st->ctx_n[i]) >= st->fw->lift;
        if (multi || disc || (st->polarity[i] < 0 && st->role[i] >= mean_r)) {
            double lifted = lp_cond_parallel(st->role[i], sn > 0.0 ? sn : st->fw->lambda);
            if (lifted > st->role[i]) { st->role[i] = lifted; bit_set(&st->open, i); }
        }
    }
}

static int curve_order(const void *a, const void *b){
    const Curve *x = a, *y = b;
    return x->d < y->d ? -1 : x->d > y->d ? 1 : memcmp(&x->id, &y->id, 16);
}
static double shape_measure(int shape, double shape_n, const double *a, size_t na, const double *b, size_t nb){
    switch (shape) {
    case FW_OUTLIERS: return lp_frechet4_outliers(a, na, b, nb, (unsigned)shape_n);
    case FW_DTW: { size_t s; double d = lp_dtw4(a, na, b, nb, &s); return s ? d / (double)s : d; }
    case FW_EDR: return (double)lp_edr4(a, na, b, nb, shape_n);
    default: return lp_frechet4(a, na, b, nb);
    }
}

/* Query-centroid salience weighting: keeps stored entity.coord deterministic while focusing GiST nomination on salient tokens. */
int shape_measured(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *h0, int nh0, Curve *near, int keep){
    if (n < 2 || keep <= 0) return 0;
    const Firmware *fw = st->fw;

    Hold *h = malloc(sizeof(Hold) * (size_t)(nh0 + fw->fan + 1));
    if (nh0 > 0) memcpy(h, h0, sizeof(Hold) * (size_t)nh0);
    int nh = nh0;
    int obs_in_h0 = 0;
    for (int i = 0; i < nh0; i++) {
        if (!h[i].claim && !lp_id_eq(&h[i].entity, &st->prompt) &&
            !lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len))
            obs_in_h0++;
    }
    int allow_knn = fw->nearest > 0 && obs_in_h0 < 4 && can_spend_probes(st, 4);
    if (allow_knn) {
        int knn_k = (st->envelope && fw->nearest > 64) ? 64 : fw->nearest;
        double *pc = malloc(sizeof(double) * 4 * (size_t)n);
        uint8_t *hc = malloc((size_t)n);
        coords_of(st->pg, ids, n, pc, hc);
        st->trips++; st->work.db_probes++;
        double cen[4] = { 0 }, raw_cen[4] = { 0 }, wsum = 0.0;
        int m = 0;
        for (int k = 0; k < n; k++) {
            if (!hc[k]) continue;
            m++;
            for (int d = 0; d < 4; d++) raw_cen[d] += pc[4 * k + d];
            double w = 0.0;
            int occ = occ_of ? occ_of[k] : -1;
            if (occ < 0) {
                for (int j = 0; j < st->nocc; j++) if (lp_id_eq(&ids[k], &st->occ[j])) { occ = j; break; }
            }
            if (occ >= 0 && occ < st->nocc) {
                if (!st->composed[occ]) w = 0.0;
                else if (st->nsalience > 0 && st->salience[occ] > 0.0) w = st->salience[occ];
                else w = st->role[occ] > 0.0 ? st->role[occ] : fw->lambda;
            } else if (lp_is_uax29_word_atom_id(&ids[k])) {
                w = 1.0;
            }
            if (w > 0.0) { for (int d = 0; d < 4; d++) cen[d] += w * pc[4 * k + d]; wsum += w; }
        }
        if (m >= 2) {
            if (wsum > 0.0) { for (int d = 0; d < 4; d++) cen[d] /= wsum; }
            else { for (int d = 0; d < 4; d++) cen[d] = raw_cen[d] / m; }
            uint8_t pt[64]; size_t pl = lp_ewkb_point4(cen, pt, sizeof pt);
            Args a = { 0 }; arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
            PGresult *q = call_st(st, LP_SQL_SHAPE_NEAREST_ENTITIES, &a);
            int nq = PQntuples(q);
            lp_id *gid = malloc(sizeof(lp_id) * (size_t)(nq ? nq : 1));
            for (int r = 0; r < nq; r++) memcpy(gid[r].b, PQgetvalue(q, r, 0), 16);
            PQclear(q); args_free(&a);
            int ng = 0; Hold *g = nq ? paths_of(st->pg, gid, nq, &ng) : NULL;
            if (nq) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ng; }
            for (int i = 0; i < ng && nh < nh0 + fw->fan + 1; i++) h[nh++] = g[i];
            free(g); free(gid);
        }
        free(pc); free(hc);
    }

    lp_idmap *seen = lp_idmap_new();
    int *pick = malloc(sizeof(int) * (size_t)(nh ? nh : 1)), np_ = 0;
    lp_idmap *verts = lp_idmap_new();
    int max_cand = (st->envelope && fw->nearest > 0) ? fw->nearest : 256;
    for (int i = 0; i < nh && np_ < max_cand; i++) {
        if (h[i].claim || lp_id_eq(&h[i].entity, &st->prompt) ||
            lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len))
            continue;
        bool f; lp_idmap_put(seen, &h[i].entity, &f);
        if (f) pick[np_++] = i;
    }
    if (np_ == 0) {
        for (int i = nh0; i < nh; i++) free(h[i].path);
        free(h); free(pick);
        lp_idmap_free(seen); lp_idmap_free(verts);
        return 0;
    }
    lp_id **cv = malloc(sizeof(lp_id *) * (size_t)np_);
    int *cn = malloc(sizeof(int) * (size_t)np_);
    for (int c = 0; c < np_; c++) {
        const Hold *x = &h[pick[c]];
        size_t nv = lp_path_ids(x->path, (size_t)x->path_len, NULL, 0);
        cv[c] = malloc(sizeof(lp_id) * (nv ? nv : 1));
        cn[c] = (int)lp_path_ids(x->path, (size_t)x->path_len, cv[c], nv);
        for (int k = 0; k < cn[c]; k++) { bool f; lp_idmap_put(verts, &cv[c][k], &f); }
    }
    for (int k = 0; k < n; k++) { bool f; lp_idmap_put(verts, &ids[k], &f); }
    size_t nv = lp_idmap_count(verts);
    if (nv > 0 && !can_spend_probes(st, 1)) {
        for (int c = 0; c < np_; c++) free(cv[c]);
        for (int i = nh0; i < nh; i++) free(h[i].path);
        free(h); free(cv); free(cn); free(pick);
        lp_idmap_free(seen); lp_idmap_free(verts);
        return 0;
    }
    double *xyz = malloc(sizeof(double) * 4 * (nv ? nv : 1));
    uint8_t *has = malloc(nv ? nv : 1);
    coords_of(st->pg, lp_idmap_keys(verts), (int)nv, xyz, has);
    if (nv > 0) { st->trips++; st->work.db_probes++; }
    double *pa = malloc(sizeof(double) * 4 * (size_t)n);
    size_t npa = 0;
    for (int k = 0; k < n; k++) {
        int64_t q = lp_idmap_find(verts, &ids[k]);
        if (q >= 0 && has[q]) { memcpy(pa + 4 * npa, xyz + 4 * q, 32); npa++; }
    }
    Curve *all = malloc(sizeof(Curve) * (size_t)(np_ ? np_ : 1));
    int na = 0;
    double *b = malloc(sizeof(double) * 4 * 4096);
    for (int c = 0; c < np_ && npa >= 2; c++) {
        int m = 0;
        for (int k = 0; k < cn[c] && m < 4096; k++) {
            int64_t q = lp_idmap_find(verts, &cv[c][k]);
            if (q >= 0 && has[q]) { memcpy(b + 4 * m, xyz + 4 * q, 32); m++; }
        }
        if (m < 2) continue;
        all[na].id = h[pick[c]].entity;
        all[na].d = shape_measure(fw->shape, fw->shape_n, pa, npa, b, (size_t)m);
        all[na].v = cv[c]; all[na].nv = cn[c]; cv[c] = NULL; na++;
    }
    qsort(all, (size_t)na, sizeof(Curve), curve_order);
    int k = 0;
    for (int i = 0; i < na; i++) {
        if (k < keep && isfinite(all[i].d)) near[k++] = all[i];
        else free(all[i].v);
    }
    for (int c = 0; c < np_; c++) free(cv[c]);
    for (int i = nh0; i < nh; i++) free(h[i].path);
    free(h); free(cv); free(cn); free(all); free(b); free(pa); free(xyz); free(has); free(pick);
    lp_idmap_free(seen); lp_idmap_free(verts);
    return k;
}

static void head_note(State *st, Cell *x, const lp_id *rel, double conf, int occ){
    int have = 0; for (int k = 0; k < x->nheads && k < CELL_HEADS; k++) have |= lp_id_eq(&x->heads[k], rel);
    if (!have) { if (x->nheads < CELL_HEADS) x->heads[x->nheads] = *rel; x->nheads++; }
    if (!st->heads) st->heads = lp_idmap_sized(sizeof(HeadStat));
    bool f; HeadStat *s = lp_idmap_at(st->heads, lp_idmap_put(st->heads, rel, &f));
    if (f) memset(s, 0, sizeof *s);
    s->strands++; s->force += conf;
    if (occ >= 0) bit_set(&s->support, occ);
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

static int match_prompt_predicate_occ(const State *st, const lp_id *v, size_t n, Bits *sup_out, Bits *nsup_out, double *pull_io){
    if (!st || !v || n < 3) return 0;
    int hit = 0;
    for (size_t p = 1; p + 1 < n; p++) {
        for (int j = 0; j < st->nocc; j++) {
            if (!st->composed[j] || !(st->role[j] > 0.0)) continue;
            if (lp_id_eq(&v[p], &st->occ[j]) || (st->has_occ_lower[j] && lp_id_eq(&v[p], &st->occ_lower[j]))) {
                if (st->polarity[j] < 0) { if (nsup_out) bit_set(nsup_out, j); }
                else { if (sup_out) bit_set(sup_out, j); }
                if (pull_io) *pull_io = lp_cond_parallel(*pull_io, st->role[j]);
                hit = 1;
            }
        }
    }
    return hit;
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
    qsort(c, (size_t)m, sizeof(Cell *), by_force_layer);
    int want_times = getenv("LAPLACE_TIMES") != NULL;
    double t_lr0 = now();
    int cap_b = fw->breadth;
    if (!st->envelope || st->envelope->preset <= LP_ENVELOPE_STANDARD) {
        if (cap_b > 48) cap_b = 48;
    }
    /* Fast GIN entry-tree claim-count pre-filter BEFORE breadth truncation: skips dead-end prose containers
     * with 0 claims and claim hubs (claims > fw->fan) so unattested prose lines never starve claim-bearing bridges. */
    if (round >= 1 && m > 0 && st->pg && can_spend_probes(st, 2) &&
        (!st->envelope || st->envelope->preset > LP_ENVELOPE_FAST)) {
        int nprobe = m < 192 ? m : 192;
        lp_id *pkeys = malloc(sizeof(lp_id) * (size_t)nprobe);
        int64_t *ccnts = malloc(sizeof(int64_t) * (size_t)nprobe);
        for (int i = 0; i < nprobe; i++) pkeys[i] = c[i]->id;
        holder_claim_counts_of(st->pg, pkeys, nprobe, ccnts);
        st->trips++; st->work.db_probes++;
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
    lp_rating *cr = malloc(sizeof(lp_rating) * (size_t)m);
    uint8_t *chas_r = malloc((size_t)m);
    for (int i = 0; i < m; i++) {
        keys[i] = c[i]->id; vias[i] = c[i]->via; crels[i] = c[i]->rel;
        sup[i] = c[i]->support; nsup[i] = c[i]->neg_support; dsup[i] = c[i]->direct_support;
        fo[i] = c[i]->force; cconf[i] = c[i]->chain_conf; lat[i] = c[i]->lateral_hop ? 1 : 0;
        cbridge[i] = c[i]->bridge ? 1 : 0;
        cr[i] = c[i]->r; chas_r[i] = c[i]->has_r ? 1 : 0;
    }
    free(c);
    int *hub = malloc(sizeof(int) * 2 * (size_t)m), nh = 0;
    int layer_fan = fw->fan;
    if (st->envelope && st->envelope->preset == LP_ENVELOPE_FAST) {
        if (layer_fan > 512) layer_fan = 512;
    } else if (!st->envelope || st->envelope->preset <= LP_ENVELOPE_STANDARD) {
        if (layer_fan > 1024) layer_fan = 1024;
    }
    Hold *h = holds_capped_scoped(st->pg, keys, m, layer_fan, 1, 1,
        st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
    double t_lr1 = now();
    if (want_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] layer[%d] holds(%d,fan=%d)=%.1fms nh=%d\n", round, m, layer_fan, (t_lr1 - t_lr0) * 1000.0, nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    /* Per-(source, relation) fanout so a rich concept with many hyponyms/synonyms never dilutes its definition or functional strands. */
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
        /* Language scoping via highway.bin ISO-639 list (zero DB trips, zero language hardcoding):
         * drop claims explicitly tagged with a foreign language when the prompt's primary language is resolved. */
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
        int has_pred_occ = match_prompt_predicate_occ(st, rn.v, rn.n, &pred_sup, &pred_nsup, &src_fo);
        double sw = strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n);
        double conf = lp_cond_series(lp_cond_series(edge_c, sw), lp_cond_series(lat_mul, src_fo)) / (double)rdeg;
        int before = fd->n; Cell *x = cell(fd, &rn.v[other]);
        int is_new = (fd->n > before);
        int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
        int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
        int is_gloss_subj = (rn.n >= 3 && other == 0 && is_gloss_rel(st, &rel));
        if ((is_sense_edge && (size_t)other == rn.n - 1) || is_gloss_subj) x->bridge = 1;
        else if (is_sense_edge && other == 0) x->bridge = 0;
        int prev_anc = is_new ? 0 : bit_count_and(&x->support, &LAYER_ANCHORS);
        int prev_danc = is_new ? 0 : bit_count_and(&x->direct_support, &LAYER_ANCHORS);
        int prev_lat = (is_new || first_claim) ? 1 : x->lateral_hop;
        if (is_new) { x->layer = round; fresh_n++; }
        else if (first_claim) x->layer = round;
        x->force = lp_cond_parallel(x->force, conf); x->routes[R_LAYER]++;
        Bits prop_sup = sup[s], prop_nsup = nsup[s], prop_dsup = dsup[s];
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
        int edge_lat = lat[s] || sibling_gloss_bounce || (rn.n == 2 && !forward_bridge_member) || broad_hub_fanout || nary_sibling_spray || (!active_flip && is_lateral_hop_rel(st, &rel)) || (is_sense_edge && other == 0);
        if (is_new || first_claim) x->lateral_hop = edge_lat;
        else if (!edge_lat) x->lateral_hop = 0;
        for (int w = 0; w < MAXOCC / 64; w++) {
            if (flip) {
                x->support.w[w] |= prop_nsup.w[w];
                if (!edge_lat) x->direct_support.w[w] |= prop_nsup.w[w];
                x->neg_support.w[w] |= prop_sup.w[w];
            } else {
                if (is_new || first_claim || !edge_lat || x->lateral_hop) x->support.w[w] |= prop_sup.w[w];
                if (!edge_lat) x->direct_support.w[w] |= prop_dsup.w[w];
                x->neg_support.w[w] |= prop_nsup.w[w];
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
        /* Propagate interior arguments on N-ary strands (np >= 4) via equipartitioned conductance. */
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
                    if (!edge_lat) xa->direct_support.w[w] |= prop_dsup.w[w];
                    xa->neg_support.w[w] |= prop_nsup.w[w];
                }
            }
            if (!xa->has_r) { xa->r = h[r].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[r].entity; }
            if (step_c > xa->chain_conf) xa->chain_conf = step_c;
        }
    }
    /* Apply firmware `order witness` constituent trajectory ordinal across multi-gloss concepts (Zipf harmonic 1/rank). */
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
    /* Batched two-key GIN projection from non-lateral highway concepts down to in-language lemmas
     * via the recipe-declared lexicalization tuple [lemma, language, concept], hydrated with consensus
     * standings and attestation games/position on [lemma, language, concept]. */
    if (hw && st->nlang > 0 && st->lexical.np >= 3 &&
        st->lexical.concept >= 0 && st->lexical.concept < st->lexical.np &&
        st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np && can_spend_probes(st, 1)) {
        size_t ccap = (size_t)m + 16;
        lp_id *ckeys = malloc(sizeof(lp_id) * ccap);
        Bits *csup = malloc(sizeof(Bits) * ccap), *cdsup = malloc(sizeof(Bits) * ccap);
        double *cfo = malloc(sizeof(double) * ccap), *cccf = malloc(sizeof(double) * ccap);
        lp_rating *ccr = malloc(sizeof(lp_rating) * ccap);
        uint8_t *cchr = malloc(ccap);
        int nc = 0;
        for (int i = 0; i < m; i++) {
            if (lat[i] || !is_highway_concept_id(hw, st, &keys[i])) continue;
            ckeys[nc] = keys[i]; csup[nc] = sup[i]; cdsup[nc] = dsup[i];
            cfo[nc] = fo[i]; cccf[nc] = cconf[i]; ccr[nc] = cr[i]; cchr[nc] = chas_r[i];
            nc++;
        }
        /* Include multi-anchor highway concepts newly reached on the final layer round (e.g. Definition -> ILI -> lemma). */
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
                cfo[nc] = cx->force; cccf[nc] = cx->chain_conf; ccr[nc] = cx->r; cchr[nc] = cx->has_r ? 1 : 0;
                nc++;
            }
        }
        if (nc > 0) {
            int lx_cap = (fw->fan > 0 && fw->fan < 256) ? fw->fan : 256;
            static _Thread_local int pwn_init = 0;
            static _Thread_local lp_id pwn_words_rel;
            if (!pwn_init && st->c) {
                pwn_words_rel = lp_text_decompose(st->c, (const uint8_t *)"words in the synset", 19, NULL, NULL).id;
                pwn_init = 1;
            }
            int any_lx_hit = 0;
            for (int y = 0; y < st->nlang && can_spend_probes(st, 1); y++) {
                if (y >= 1 && any_lx_hit && (!st->envelope || st->envelope->preset <= LP_ENVELOPE_STANDARD) && !can_spend_probes(st, 12))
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
                    lp_id *lx_ids = malloc(sizeof(lp_id) * (size_t)nh_lx);
                    lp_id *st_ids = calloc(n_cand_st, sizeof(lp_id));
                    lp_rating *st_rat = calloc(n_cand_st, sizeof(lp_rating));
                    int64_t *st_mat = calloc(n_cand_st, sizeof(int64_t));
                    uint8_t *st_has = calloc(n_cand_st, 1);
                    long long *lx_uses = calloc((size_t)nh_lx, sizeof(long long));
                    double *ci_tot_uses = calloc((size_t)nc, sizeof(double));
                    int *ci_cnt = calloc((size_t)nc, sizeof(int));
                    for (int r = 0; r < nh_lx; r++) {
                        lx_ids[r] = hlx[r].entity;
                        st_ids[(size_t)r * 3u + 0u] = hlx[r].entity;
                        path_into(&rn, lp_path_of(hlx[r].path, (size_t)hlx[r].path_len));
                        if ((int)rn.n == st->lexical.np) {
                            lp_id w1[3] = { rn.v[0], st->lexical.sense, hlx[r].entity };
                            lp_id_compose(w1, 3, &st_ids[(size_t)r * 3u + 1u]);
                            if (pwn_init) {
                                lp_id w2[3] = { rn.v[st->lexical.concept], pwn_words_rel, hlx[r].entity };
                                lp_id_compose(w2, 3, &st_ids[(size_t)r * 3u + 2u]);
                            } else {
                                st_ids[(size_t)r * 3u + 2u] = hlx[r].entity;
                            }
                        } else {
                            st_ids[(size_t)r * 3u + 1u] = hlx[r].entity;
                            st_ids[(size_t)r * 3u + 2u] = hlx[r].entity;
                        }
                    }
                    if (can_spend_probes(st, 3)) {
                        standings_of_ids(st->pg, st_ids, (int)n_cand_st,
                            st->witness_scope, st->nwitness_scope, st->witness_scoped, st_rat, st_mat, st_has);
                        st->trips++; st->work.db_probes++;
                    }
                    if (st->lexical.has_usage && can_spend_probes(st, (!st->envelope || st->envelope->preset > LP_ENVELOPE_STANDARD) ? (round >= 2 ? 10 : 5) : 14)) {
                        int uadd = lexicalization_counts(st->pg, st->rd, &st->lexical, lx_ids, nh_lx, fw->fan, fw->k, lx_uses);
                        st->trips += (uint64_t)uadd; st->work.db_probes += (uint64_t)uadd;
                    }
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
                        static _Thread_local int syn_init = 0;
                        static _Thread_local lp_id syn_rel_id;
                        if (!syn_init && st->c) {
                            syn_rel_id = lp_text_decompose(st->c, (const uint8_t *)"synonym", 7, NULL, NULL).id;
                            syn_init = 1;
                        }
                        int is_new_lx = (fd->n > before_lx);
                        int single_anc_synonym = (round >= 1 && bit_count_and(&csup[ci], &LAYER_ANCHORS) < 2 &&
                                                  (!syn_init || is_lateral_hop_rel(st, &syn_rel_id)));
                        if (single_anc_synonym) {
                            /* On a single-anchor prompt, projecting a concept back to sibling lemmas ("dog"->i46360->"hound")
                             * is a lateral synonym hop unless already grounded by a direct gloss strand. */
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
                        /* Laplace's Rule of Succession across lexicalizations of concept ci: (g + 1) / (G + m). */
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
                            if (!single_anc_synonym)
                                lx_c->direct_support.w[w] |= cdsup[ci].w[w] & LAYER_ANCHORS.w[w];
                        }
                        int has_best = cchr[ci];
                        lp_rating best_r = ccr[ci];
                        lp_id best_cid = hlx[r].entity;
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
                            if (!has_best || vc > lp_confidence(&best_r, fw->k)) {
                                best_r = st_rat[si];
                                best_cid = st_ids[si];
                                has_best = 1;
                            }
                        }
                        if (row_has) {
                            lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], row_hc) : row_hc;
                        } else if (hlx[r].claim && hlx[r].stood) {
                            double hc = lp_confidence(&hlx[r].r, fw->k);
                            lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], hc) : hc;
                            if (!has_best || hc > lp_confidence(&best_r, fw->k)) { best_r = hlx[r].r; has_best = 1; }
                        }
                        if (has_best && (!lx_c->has_r || lx_step_c > lx_c->chain_conf)) {
                            lx_c->r = best_r; lx_c->has_r = 1; lx_c->via = ckeys[ci]; lx_c->rel = st->lexical.sense; lx_c->claim_id = best_cid;
                        }
                        if (lx_step_c > lx_c->chain_conf) lx_c->chain_conf = lx_step_c;
                    }
                    free(lx_ids); free(st_ids); free(st_rat); free(st_mat); free(st_has); free(lx_uses); free(ci_tot_uses); free(ci_cnt);
                }
                holds_free(hlx, nh_lx);
            }
        }
        free(ckeys); free(csup); free(cdsup); free(cfo); free(cccf); free(ccr); free(cchr);
    }
    walk_seed_holds(st, keys, m, h, nh, hub);
    lp_strmap_free(rel_deg);
    holds_free(h, nh); free(hub); free(keys); free(vias); free(crels); free(sup); free(nsup); free(dsup); free(fo); free(cconf); free(lat); free(cbridge); free(cr); free(chas_r); lp_vec_free(&rn);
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

static void context_fill(State *st, int from, int to, const int *at, int nk, const Hold *h, int nh, const int *hub, const lp_id *keys){
    if (!st->ctx_obs) st->ctx_obs = lp_idmap_new();
    if (!st->ctx_all) st->ctx_all = lp_idmap_new();
    lp_idmap *obs = st->ctx_obs; Ids ids = { 0 };
    lp_idmap **km = calloc((size_t)(nk ? nk : 1), sizeof *km);
    int *kn = calloc((size_t)(nk ? nk : 1), sizeof(int));
    for (int k = 0; k < nk; k++) {
        int active = 0; for (int i = from; i < to && !active; i++) active = (at[i - from] == k);
        if (active && !hub[2 * k + 1]) km[k] = lp_idmap_new();
    }
    for (int z = 0; z < nh; z++) {
        int k = h[z].src; if (k < 0 || k >= nk || !km[k] || h[z].claim) continue;
        if (lp_is_internal_metadata_path(st->c, h[z].path, (size_t)h[z].path_len)) continue;
        kn[k]++;
        bool once; lp_idmap_put(obs, &h[z].entity, &once);
        size_t nv = lp_path_ids(h[z].path, (size_t)h[z].path_len, NULL, 0);
        lp_vec_reserve(&ids, nv ? nv : 1);
        nv = lp_path_ids(h[z].path, (size_t)h[z].path_len, ids.v, nv);
        lp_idmap *here = lp_idmap_new();
        for (size_t v = 0; v < nv; v++) {
            bool f1; lp_idmap_put(here, &ids.v[v], &f1); if (!f1) continue;
            bool f; (*lp_idmap_value(km[k], lp_idmap_put(km[k], &ids.v[v], &f)))++;
            if (once) (*lp_idmap_value(st->ctx_all, lp_idmap_put(st->ctx_all, &ids.v[v], &f)))++;
        }
        lp_idmap_free(here); if (once) st->ctx_total++;
    }
    for (int i = from; i < to; i++) {
        int k = at[i - from]; if (k < 0) continue;
        if (hub[2 * k + 1]) { st->ctx_hub[i] = 1; continue; }
        st->ctx[i] = km[k]; st->ctx_n[i] = kn[k];
    }
    free(km); free(kn); lp_vec_free(&ids); (void)keys;
}

/* Fold a pre-fetched Hold[] batch directly into Field + Context + Roles + Walk step-0 adjacency. */
void couple_ingest_holds(State *st, Field *fd, const Hold *h, int nh, const int *hub, const lp_id *keys, const int *of, int nk, const int *occ_of, int kind){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    Ids rn = { 0 };
    int key_to_occ[MAXOCC * 3];
    for (int k = 0; k < nk && k < MAXOCC * 3; k++) key_to_occ[k] = -1;

    if (kind == R_CLAIM && occ_of && nk > 0) {
        int any_prompt_occ = 0;
        for (int s = 0; s < nk && s < MAXOCC * 3; s++) {
            int o = of[s], occ = occ_of[o];
            if (occ >= 0 && occ < st->nocc) { key_to_occ[s] = occ; any_prompt_occ = 1; }
            else if (occ <= -1000) {
                int vo = -(occ + 1000);
                if (vo >= 0 && vo < st->nocc) { key_to_occ[s] = vo; any_prompt_occ = 1; }
            }
        }
        if (any_prompt_occ)
            roles_fallback_from_holds(st, h, nh, keys, key_to_occ, nk < MAXOCC * 3 ? nk : MAXOCC * 3);
    }

    int prompt_words = 0;
    for (int j = 0; j < st->nocc; j++) {
        if (st->composed[j] && st->role[j] > 0.0) prompt_words++;
    }

    /* Count per-(src, rel) fanout degree so broad relation hubs do not drown specific predicates. */
    lp_strmap *rel_deg = lp_strmap_sized(sizeof(int));
    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk || !h[i].claim || !h[i].stood) continue;
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
        if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
        int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
        if (other < 0 || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle)) continue;
        lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        bool fresh = false;
        int *cnt = lp_strmap_get(rel_deg, sr_key, 20, &fresh);
        if (fresh) *cnt = 0;
        (*cnt)++;
    }

    lp_id sense_claim[64], sense_target[64], sense_subj[64];
    int nsense = 0;

    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk) continue;
        int o = of[s];
        int raw_occ = occ_of ? occ_of[o] : -1;
        int is_case_var = (raw_occ <= -1000);
        int occ = raw_occ >= 0 ? raw_occ : (is_case_var ? -(raw_occ + 1000) : -1);
        if (occ >= st->nocc) occ = -1;
        int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
        Bits span_sup = { 0 };
        if (occ < 0 && raw_occ != -2) {
            if (raw_occ == -1 && occ_of && lp_id_eq(&keys[s], &st->prompt)) {
                for (int j = 0; j < st->nocc; j++) if (st->composed[j]) bit_set(&span_sup, j);
            } else if (raw_occ <= -3 && raw_occ > -1000) {
                int si = -raw_occ - 3;
                if (si >= 0 && si < st->nspans) span_sup = st->span_bits[si];
            }
        }
        double hop_keep = lp_clamp01(1.0 - fw->lambda);
        double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
        double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        if (h[i].claim) {
            if (!h[i].stood) continue;
            path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
            if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) { st->refused += !head_read(fw, rn.v, rn.n); continue; }
            if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->handle) ||
                              lp_id_eq(&rn.v[0], &st->prompt) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
            int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
            if (other < 0 || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle)) continue;
            lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
            uint8_t sr_key[20];
            memcpy(sr_key, &s, 4);
            memcpy(sr_key + 4, rel.b, 16);
            const int *pdeg = lp_strmap_lookup(rel_deg, sr_key, 20);
            int rdeg = (pdeg && *pdeg > 0) ? *pdeg : 1;
            int flip_occ = 0;
            for (size_t p = 1; p + 1 < rn.n && !flip_occ; p++) flip_occ = is_neg_rel(st, &rn.v[p]);
            double raw_c = lp_confidence(&h[i].r, fw->k);
            double conf = lp_cond_series(raw_c, strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
            double eff_pull = pull;
            Bits pred_sup = { 0 }, pred_nsup = { 0 };
            int has_pred_occ = (occ >= 0 || bit_count_and(&span_sup, &span_sup) > 0)
                ? match_prompt_predicate_occ(st, rn.v, rn.n, &pred_sup, &pred_nsup, &eff_pull)
                : 0;
            int edge_lat_rel = is_lateral_hop_rel(st, &rel);
            double lat_mul = (edge_lat_rel && !has_pred_occ) ? fw->lambda : 1.0;
            double step_g = lp_cond_series(conf, lp_cond_series(lat_mul, eff_pull)) / (double)rdeg;
            int before = fd->n; Cell *x = cell(fd, &rn.v[other]);
            int is_new = (fd->n > before);
            int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
            int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
            if (is_sense_edge && (size_t)other == rn.n - 1) {
                x->bridge = 1;
                if (fw->order_witness && kind == R_CLAIM && nsense < 64) {
                    sense_claim[nsense] = h[i].entity;
                    sense_target[nsense] = rn.v[other];
                    sense_subj[nsense] = rn.v[0];
                    nsense++;
                }
            }
            else if (is_sense_edge && other == 0) x->bridge = 0;
            x->force = lp_cond_parallel(x->force, step_g);
            x->routes[eff_kind]++;
            int edge_lat = ((rn.n == 2) || edge_lat_rel) && !has_pred_occ;
            if (is_new || first_claim) x->lateral_hop = edge_lat;
            else if (!edge_lat) x->lateral_hop = 0;
            int recouple_direct = 0;
            if (raw_occ == -2) {
                /* Stateful RECOUPLE: bridge newly coupled claims from the emitted step to remaining open obligations. */
                for (size_t p = 0; p < rn.n; p++) {
                    if (lp_id_eq(&rn.v[p], &keys[s])) continue;
                    for (int j = 0; j < st->nocc; j++) {
                        if (((st->open.w[j >> 6] >> (j & 63)) & 1) && lp_id_eq(&rn.v[p], &st->occ[j])) {
                            bit_set(&span_sup, j);
                            recouple_direct = 1;
                        }
                    }
                    const Cell *pc = cell_find(fd, &rn.v[p]);
                    if (pc) {
                        for (int w = 0; w < MAXOCC / 64; w++) {
                            uint64_t m = pc->support.w[w] & st->open.w[w];
                            if (m) { span_sup.w[w] |= m; recouple_direct = 1; }
                        }
                    }
                }
                if (!bit_count_and(&span_sup, &span_sup)) {
                    int best_j = -1; double best_sal = -1.0;
                    for (int j = 0; j < st->nocc; j++) {
                        if (!((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
                        double sc = st->salience[j] > 0.0 ? st->salience[j] : st->role[j];
                        if (sc > best_sal) { best_sal = sc; best_j = j; }
                    }
                    if (best_j >= 0) bit_set(&span_sup, best_j);
                }
            }
            if (occ >= 0) {
                int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ flip_occ;
                if (neg) bit_set(&x->neg_support, occ);
                else { bit_set(&x->support, occ); if (!edge_lat) bit_set(&x->direct_support, occ); }
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                Bits *dst = flip_occ ? &x->neg_support : &x->support;
                for (int w = 0; w < MAXOCC / 64; w++) dst->w[w] |= span_sup.w[w];
                if (!flip_occ && !edge_lat && (raw_occ != -2 || recouple_direct)) {
                    for (int w = 0; w < MAXOCC / 64; w++) x->direct_support.w[w] |= span_sup.w[w];
                }
            }
            if (has_pred_occ) {
                for (int w = 0; w < MAXOCC / 64; w++) {
                    if (flip_occ) {
                        x->support.w[w] |= pred_nsup.w[w];
                        x->direct_support.w[w] |= pred_nsup.w[w];
                        x->neg_support.w[w] |= pred_sup.w[w];
                    } else {
                        x->support.w[w] |= pred_sup.w[w];
                        x->direct_support.w[w] |= pred_sup.w[w];
                        x->neg_support.w[w] |= pred_nsup.w[w];
                    }
                }
            }
            if (eff_pull > 0.0 && !edge_lat) head_note(st, x, &rel, step_g, occ);
            if (!x->has_r || has_pred_occ || conf > lp_confidence(&x->r, fw->k)) {
                x->r = h[i].r; x->has_r = 1; x->via = keys[s]; x->rel = rel; x->claim_id = h[i].entity;
            }
            if (raw_c > x->chain_conf) x->chain_conf = raw_c;

            /* Propagate N-ary (np >= 4) interior arguments via equipartitioned conductance. */
            double arg_g = rn.n > 2 ? (step_g / (double)(rn.n - 2)) : step_g;
            for (size_t p = 0; p < rn.n; p++) {
                if ((int)p == other || p == 1 || lp_id_eq(&rn.v[p], &keys[s]) || lp_id_eq(&rn.v[p], &st->prompt)) continue;
                if (hw && lp_highway_bank_of(hw, &rn.v[p], NULL)) continue;
                Cell *xa = cell(fd, &rn.v[p]);
                xa->force = lp_cond_parallel(xa->force, arg_g); xa->routes[eff_kind]++;
                if (occ >= 0) {
                    int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ flip_occ;
                    if (neg) bit_set(&xa->neg_support, occ);
                    else { bit_set(&xa->support, occ); if (!edge_lat) bit_set(&xa->direct_support, occ); }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    Bits *dst = flip_occ ? &xa->neg_support : &xa->support;
                    for (int w = 0; w < MAXOCC / 64; w++) dst->w[w] |= span_sup.w[w];
                    if (!flip_occ && !edge_lat) {
                        for (int w = 0; w < MAXOCC / 64; w++) xa->direct_support.w[w] |= span_sup.w[w];
                    }
                }
                if (has_pred_occ) {
                    for (int w = 0; w < MAXOCC / 64; w++) {
                        xa->support.w[w] |= pred_sup.w[w];
                        if (!edge_lat) xa->direct_support.w[w] |= pred_sup.w[w];
                        xa->neg_support.w[w] |= pred_nsup.w[w];
                    }
                }
                if (!xa->has_r || conf > lp_confidence(&xa->r, fw->k)) {
                    xa->r = h[i].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[i].entity;
                }
                if (raw_c > xa->chain_conf) xa->chain_conf = raw_c;
            }
        } else {
            Bits obs_sup = { 0 }, obs_nsup = { 0 };
            if (occ >= 0) {
                if (occ < st->nocc && st->polarity[occ] < 0) bit_set(&obs_nsup, occ);
                else bit_set(&obs_sup, occ);
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                obs_sup = span_sup;
            }
            size_t nv = lp_path_ids(h[i].path, (size_t)h[i].path_len, NULL, 0);
            if (nv > 0) {
                lp_vec_reserve(&rn, nv);
                nv = lp_path_ids(h[i].path, (size_t)h[i].path_len, rn.v, nv);
                for (int j = 0; j < st->nocc; j++) {
                    if (!st->composed[j]) continue;
                    for (size_t q = 0; q < nv; q++) {
                        if (lp_id_eq(&rn.v[q], &st->occ[j]) ||
                            (st->has_occ_lower[j] && lp_id_eq(&rn.v[q], &st->occ_lower[j]))) {
                            if (st->polarity[j] < 0) bit_set(&obs_nsup, j);
                            else bit_set(&obs_sup, j);
                            break;
                        }
                    }
                }
            }
            int obs_anchors = bit_count_and(&obs_sup, &obs_sup) + bit_count_and(&obs_nsup, &obs_nsup);
            int joint_obs = (obs_anchors >= 2);
            /* Never let 1-word observation containers (e.g. idioms sharing one prompt word) hijack multi-word prompts. */
            if (prompt_words >= 2 && !joint_obs) continue;
            if (!joint_obs && !fw->multi_tier) continue;
            int is_coord = (kind == R_CLAIM && joint_obs) ? lp_program_anchors_coordinated(st, hw) : 0;
            int before_obs = fd->n;
            Cell *x = cell(fd, &h[i].entity);
            int is_new_obs = (fd->n > before_obs);
            x->segment = 1; x->tier = h[i].tier;
            x->routes[R_CONTAIN]++;
            if (is_new_obs && (!joint_obs || is_coord)) x->lateral_hop = 1;
            else if (joint_obs && !is_coord) x->lateral_hop = 0;
            size_t plen = nv > 0 ? nv : (size_t)(obs_anchors > 0 ? obs_anchors : 1);
            double density = lp_clamp01((double)obs_anchors / (double)plen);
            double obs_g = lp_cond_series((joint_obs && !is_coord) ? 1.0 : fw->lambda, lp_cond_series(pull, density));
            x->force = lp_cond_parallel(x->force, obs_g);
            for (int w = 0; w < MAXOCC / 64; w++) {
                x->support.w[w] |= obs_sup.w[w];
                x->neg_support.w[w] |= obs_nsup.w[w];
                if (joint_obs && !is_coord) x->direct_support.w[w] |= obs_sup.w[w];
            }
        }
    }

    if (fw->nup) {
        lp_id hk[MAXOCC]; int hof[MAXOCC], nhk = 0;
        for (int k = 0; k < nk && nhk < MAXOCC; k++) {
            if (hub[2 * k] && lp_tier0_codepoint(T0, &keys[k]) < 0) { hk[nhk] = keys[k]; hof[nhk++] = of[k]; }
        }
        for (int u = 0; u < fw->nup && nhk; u++) {
            int n2 = 0;
            Hold *h2 = holds_both_scoped(st->pg, hk, nhk, &fw->id.up[u],
                st->witness_scope, st->nwitness_scope, st->witness_scoped, &n2);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n2;
            for (int i = 0; i < n2; i++) {
                int s = h2[i].src; if (s < 0 || s >= nhk || !h2[i].claim || !h2[i].stood) continue;
                int o = hof[s], raw_occ = occ_of ? occ_of[o] : -1;
                int occ = raw_occ, is_case_var = 0;
                Bits span_sup = { 0 };
                if (raw_occ <= -1000) { occ = -raw_occ - 1000; is_case_var = 1; }
                else if (raw_occ <= -3 && raw_occ > -1000) {
                    int si = -raw_occ - 3;
                    if (si >= 0 && si < st->nspans) span_sup = st->span_bits[si];
                    occ = -1;
                }
                int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
                double hop_keep = lp_clamp01(1.0 - fw->lambda);
                double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
                double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
                path_into(&rn, lp_path_of(h2[i].path, (size_t)h2[i].path_len));
                if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
                if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
                int other = lp_tuple_other(rn.v, rn.n, &hk[s]); if (other < 0) continue;
                lp_rating rt = h2[i].r; lp_id rel = rn.n >= 3 ? rn.v[1] : hk[s];
                double raw_c = lp_confidence(&rt, fw->k);
                double conf = lp_cond_series(raw_c, strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
                double step_g = lp_cond_series(conf, pull) / (double)(n2 > 0 ? n2 : 1);
                Cell *x = cell(fd, &rn.v[other]);
                int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
                if (is_sense_edge && (size_t)other == rn.n - 1) {
                    x->bridge = 1;
                    if (fw->order_witness && kind == R_CLAIM && nsense < 64) {
                        sense_claim[nsense] = h2[i].entity;
                        sense_target[nsense] = rn.v[other];
                        sense_subj[nsense] = rn.v[0];
                        nsense++;
                    }
                } else if (is_sense_edge && other == 0) x->bridge = 0;
                x->force = lp_cond_parallel(x->force, step_g); x->routes[eff_kind]++;
                int edge_lat = (rn.n == 2) || is_lateral_hop_rel(st, &rel);
                if (occ >= 0) {
                    int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ is_neg_rel(st, &rel);
                    if (neg) bit_set(&x->neg_support, occ);
                    else { bit_set(&x->support, occ); if (!edge_lat) bit_set(&x->direct_support, occ); }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    for (int w = 0; w < MAXOCC / 64; w++) {
                        x->support.w[w] |= span_sup.w[w];
                        if (!edge_lat) x->direct_support.w[w] |= span_sup.w[w];
                    }
                }
                if (pull > 0.0) head_note(st, x, &rel, step_g, occ);
                if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) { x->r = rt; x->has_r = 1; x->via = hk[s]; x->rel = rel; x->claim_id = h2[i].entity; }
                if (raw_c > x->chain_conf) x->chain_conf = raw_c;
            }
            holds_free(h2, n2);
        }
    }

    if (fw->order_witness && nsense >= 1 && st->pg && can_spend_probes(st, 3)) {
        Claim sc[64];
        for (int k = 0; k < nsense; k++) {
            memset(&sc[k], 0, sizeof sc[k]);
            sc[k].id = sense_claim[k];
            sc[k].part = &sense_subj[k];
            sc[k].np = 1;
        }
        positions_of(st->pg, sc, nsense);
        st->trips += 2; st->work.db_probes += 2;
        for (int k = 0; k < nsense; k++) {
            if (sc[k].position > 0) {
                Cell *sx = cell_find(fd, &sense_target[k]);
                if (sx) {
                    if (!sx->best_pos || sc[k].position < sx->best_pos) sx->best_pos = sc[k].position;
                    if (sc[k].position > 1) {
                        double pdecay = 1.0 / (double)sc[k].position;
                        sx->force = lp_cond_series(sx->force, pdecay);
                        sx->chain_conf = lp_cond_series(sx->chain_conf, pdecay);
                    }
                }
            }
        }
    }
    lp_strmap_free(rel_deg);
    lp_vec_free(&rn);

    if (kind == R_CLAIM && occ_of && nk > 0) {
        int at[MAXOCC]; for (int i = 0; i < st->nocc; i++) at[i] = -1;
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || st->role[i] <= 0.0) continue;
            for (int k = 0; k < nk; k++) if (lp_id_eq(&keys[k], &st->occ[i])) { at[i] = k; break; }
            if (at[i] < 0 && st->has_occ_lower[i]) {
                for (int k = 0; k < nk; k++) if (lp_id_eq(&keys[k], &st->occ_lower[i])) { at[i] = k; break; }
            }
        }
        context_fill(st, 0, st->nocc, at, nk, h, nh, hub, keys);
        walk_seed_holds(st, keys, nk, h, nh, hub);
    }
}

int couple(State *st, Field *fd, const lp_id *ids, int n, const int *occ_of, int kind, Curve *near, int keep){
    if (!n) return 0;
    const Firmware *fw = st->fw;
    if (!getenv("LAPLACE_COUPLE_SQL")) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n);
        int *of = malloc(sizeof(int) * (size_t)n), nk = 0;
        for (int o = 0; o < n; o++) {
            if (occ_of && occ_of[o] >= 0 && occ_of[o] < st->nocc && !st->composed[occ_of[o]]) continue;
            keys[nk] = ids[o]; of[nk++] = o;
        }
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        Hold *h = nk ? holds_capped_scoped(st->pg, keys, nk, fw->fan, 1, 3,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh) : NULL;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        couple_ingest_holds(st, fd, h, nh, hub, keys, of, nk, occ_of, kind);
        int nn = keep > 0 ? shape_measured(st, ids, n, occ_of, h, nh, near, keep) : 0;
        holds_free(h, nh); free(hub); free(keys); free(of);
        return nn;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    Args a = { 0 };
    arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)(keep > 0 ? fw->shape : -1)); arg_f64_bin(&a, fw->shape_n);
    arg_i32(&a, (int32_t)(keep > 0 ? keep + 1 : keep));
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_COUPLE_SCOPED : LP_SQL_COUPLE, &a);
    int *held = calloc((size_t)n + 1, sizeof(int)), nn = 0;
    for (int r = 0; r < PQntuples(q); r++) if (col_i16(q, r, 2) == 0) { int o = col_i32(q, r, 1); if (o >= 1 && o <= n) held[o - 1]++; }
    static const int OC[] = { 2, 1, 9, 0, 6, 7 };
    int *ord = rows_in_order(q, OC, 6);
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    for (int r_ = 0; r_ < PQntuples(q); r_++) {
        int r = ord[r_]; const lp_id *id = col_id(q, r, 0); int o = col_i32(q, r, 1) - 1, route = col_i16(q, r, 2);
        if (lp_id_eq(id, &st->prompt)) continue;
        int occ = o >= 0 && o < n && occ_of ? occ_of[o] : -1;
        double pull = occ >= 0 && occ < st->nocc ? st->role[occ] : kind == R_CLAIM ? 1.0 : hop_keep;
        if (route == 2) {
            if (nn < keep) {
                Curve *c = &near[nn++]; c->id = *id; c->d = col_f64(q, r, 9);
                const uint8_t *v = (const uint8_t *)PQgetvalue(q, r, 10); size_t vl = (size_t)PQgetlength(q, r, 10), na = lp_pg_ids_read(v, vl, NULL, 0);
                c->v = malloc(sizeof(lp_id) * (na ? na : 1)); c->nv = (int)lp_pg_ids_read(v, vl, c->v, na);
            }
            continue;
        }
        Cell *x = cell(fd, id);
        if (route == 1) {
            x->segment = 1; x->tier = col_i16(q, r, 8);
            x->force = lp_cond_parallel(x->force, lp_cond_series(fw->lambda, pull));
            x->routes[R_CONTAIN]++;
            if (occ >= 0) bit_set(&x->support, occ);
            continue;
        }
        lp_rating rt = col_rating(q, r, 3); lp_id part[3] = { *col_id(q, r, 6), *col_id(q, r, 7), *id };
        double conf = lp_cond_series(lp_confidence(&rt, fw->k), strand_weight(fw, fw->id.weigh, part, 3));
        x->force = lp_cond_parallel(x->force, lp_cond_series(conf, pull));
        x->routes[kind]++; if (occ >= 0) bit_set(&x->support, occ);
        if (o >= 0 && held[o] > fw->fan) x->hub = 1;
        if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) { x->r = rt; x->has_r = 1; x->via = part[0]; x->rel = part[1]; }
    }
    PQclear(q); args_free(&a); free(held); free(ord);
    return nn;
}

int follows(State *st, Next *out, int cap){
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    int from = st->ntraj > 24 ? st->ntraj - 24 : 0, n = st->ntraj - from;
    if (n <= 0) return 0;
    Args a = { 0 };
    arg_ids(&a, st->traj + from, (size_t)n);
    arg_i64(&a, (int64_t)st->fw->fan);
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &a);
    int m = 0; lp_idmap *seen = lp_idmap_new();
    for (int r = 0; r < PQntuples(q) && m < cap; r++) {
        int len = col_i32(q, r, 1) - col_i32(q, r, 0) + 1;
        bool fresh; lp_idmap_put(seen, col_id(q, r, 2), &fresh); if (!fresh) continue;
        out[m].id = *col_id(q, r, 2); out[m].times = (long)col_i64(q, r, 3); out[m].len = len; m++;
    }
    lp_idmap_free(seen); PQclear(q); args_free(&a);
    return m;
}

int shape_near(State *st, const lp_id *ids, int n, Curve *near, int keep){
    if (n < 2 || keep <= 0) return 0;
    const Firmware *fw = st->fw;
    if (!getenv("LAPLACE_COUPLE_SQL")) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n); int nk = 0;
        for (int i = 0; i < n; i++) if (lp_tier0_codepoint(T0, &ids[i]) < 0) keys[nk++] = ids[i];
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        Hold *h = nk ? holds_capped_scoped(st->pg, keys, nk, fw->fan, 0, 2,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh) : NULL;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        int k = shape_measured(st, ids, n, NULL, h, nh, near, keep);
        holds_free(h, nh); free(hub); free(keys);
        return k;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    Args a = { 0 }; arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)fw->shape); arg_f64_bin(&a, fw->shape_n); arg_i32(&a, (int32_t)(keep + 4));
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_COUPLE_SCAN_SCOPED : LP_SQL_COUPLE_SCAN, &a);
    int m = PQntuples(q), nn = 0;
    Curve *all = malloc(sizeof(Curve) * (size_t)(m ? m : 1));
    for (int r = 0; r < m; r++) {
        const lp_id *id = col_id(q, r, 0); if (lp_id_eq(id, &st->prompt)) continue;
        Curve *c = &all[nn++]; c->id = *id; c->d = col_f64(q, r, 9);
        const uint8_t *v = (const uint8_t *)PQgetvalue(q, r, 10); size_t vl = (size_t)PQgetlength(q, r, 10), na = lp_pg_ids_read(v, vl, NULL, 0);
        c->v = malloc(sizeof(lp_id) * (na ? na : 1)); c->nv = (int)lp_pg_ids_read(v, vl, c->v, na);
    }
    qsort(all, (size_t)nn, sizeof(Curve), curve_order);
    int k = nn < keep ? nn : keep;
    for (int i = 0; i < k; i++) near[i] = all[i];
    for (int i = k; i < nn; i++) free(all[i].v);
    free(all); PQclear(q); args_free(&a);
    return k;
}

typedef struct { lp_id to; double w; } Hop_;
typedef struct Adj_ { Hop_ *h; int n; size_t cap; int hub; } Adj;
static int hop_cmp(const void *a, const void *b){
    const Hop_ *x = a, *y = b; int c = memcmp(&x->to, &y->to, 16);
    return c ? c : (x->w < y->w ? -1 : x->w > y->w);
}

/* Pre-seed step-0 walk adjacency from the initial COUPLE holds batch so walk(0, nocc) needs no step-0 DB trip. */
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
        if (x->n > 1) qsort(x->h, (size_t)x->n, sizeof(Hop_), hop_cmp);
    }
    st->walk_read += nk;
    lp_vec_free(&rn); free(counts); free(idx_of);
}

void walk(State *st, int from, int to){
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
            for (int e = 0; e < nn; e++) { Adj *x = &adj[lp_idmap_find(am, &need[e])]; if (x->n > 1) qsort(x->h, (size_t)x->n, sizeof(Hop_), hop_cmp); }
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

void context(State *st, int from, int to){
    lp_id keys[MAXOCC]; int at[MAXOCC], nk = 0;
    for (int i = from; i < to; i++) {
        if (st->ctx[i] || st->ctx_hub[i]) continue;
        st->ctx[i] = NULL; st->ctx_n[i] = 0; st->ctx_hub[i] = 0; at[i - from] = -1;
        if (!st->composed[i] || st->role[i] <= 0.0) continue;
        int dup = -1; for (int j = 0; j < from && dup < 0; j++) if (lp_id_eq(&st->occ[j], &st->occ[i]) && (st->ctx[j] || st->ctx_hub[j])) dup = j;
        if (dup >= 0) { st->ctx[i] = st->ctx[dup]; st->ctx_n[i] = st->ctx_n[dup]; st->ctx_hub[i] = st->ctx_hub[dup]; continue; }
        int k = -1; for (int z = 0; z < nk; z++) if (lp_id_eq(&keys[z], &st->occ[i])) k = z;
        if (k < 0) { keys[nk] = st->occ[i]; k = nk++; }
        at[i - from] = k;
    }
    if (!nk) return;
    int *hub = malloc(sizeof(int) * 2 * (size_t)nk), nh = 0;
    Hold *h = holds_capped_scoped(st->pg, keys, nk, st->fw->fan, 0, 2,
        st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    context_fill(st, from, to, at, nk, h, nh, hub, keys);
    holds_free(h, nh); free(hub);
}

int beside_grounds(const State *st, int i, const lp_id *id){
    int c = beside(st, i, id); if (c < 2 || !st->ctx_n[i] || !st->ctx_total) return 0;
    int64_t k = lp_idmap_find(st->ctx_all, id);
    double base = k < 0 ? 0.0 : (double)*lp_idmap_value(st->ctx_all, (size_t)k) / st->ctx_total;
    return base > 0.0 && ((double)c / st->ctx_n[i]) >= st->fw->lift * base;
}

int langs_of(State *st, const lp_id *w, int n, lp_id (*out)[LANGS], int *nout){
    const Firmware *fw = st->fw; memset(nout, 0, sizeof(int) * (size_t)n);
    if (!n || !fw->lexical[0][0]) return 0;
    if (!st->lexical.np && !lexicalization_of(st->c, fw, &st->lexical)) return 0;
    const Lexicalization *lx = &st->lexical;
    int nc = 0, *src = NULL;
    Claim *cl = claims_each(st->pg, w, n, &lx->sense, CLAIM_FIRST, fw->fan, fw->k, &nc, &src);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nc;
    lp_id *sense = malloc(sizeof(lp_id) * (size_t)(nc ? nc : 1));
    for (int entry = 0; entry < nc; entry++) sense[entry] = cl[entry].part[cl[entry].np - 1];
    int nh = 0; Hold *h = nc ? paths_of(st->pg, sense, nc, &nh) : NULL;
    if (nc > 0) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
    Ids parts = { 0 };
    for (int row = 0; row < nh; row++) {
        int entry = h[row].src; if (entry < 0 || entry >= nc) continue;
        int word = src[entry]; if (word < 0 || word >= n) continue;
        path_into(&parts, lp_path_of(h[row].path, (size_t)h[row].path_len));
        if (parts.n != (size_t)lx->np) continue;
        const lp_id *language = &parts.v[lx->lang]; int duplicate = 0;
        for (int index = 0; index < nout[word]; index++) duplicate |= lp_id_eq(&out[word][index], language);
        if (!duplicate && nout[word] < LANGS) out[word][nout[word]++] = *language;
    }
    int known = 0; for (int word = 0; word < n; word++) known += nout[word] > 0;
    lp_vec_free(&parts); holds_free(h, nh); free(sense); free(src); free(cl);
    return known;
}

/* Populate st->lang / st->nlang from the prompt's already-coupled [lemma, language, ILI] bridge senses
 * and unpack in-language concept handles (parts[lx->concept]) directly into the layer-0 field (zero extra DB trips). */
void resolve_prompt_langs(State *st, Field *fd){
    if (!st || !fd || !st->rd || !st->fw->lexical[0][0]) return;
    st->nlang = 0;
    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return;

    lp_id sense_ids[MAXOCC * 2];
    lp_id sense_cid[MAXOCC * 2];
    Bits sense_occ[MAXOCC * 2];
    Bits sense_nocc[MAXOCC * 2];
    Bits sense_docc[MAXOCC * 2];
    double sense_force[MAXOCC * 2];
    double sense_cc[MAXOCC * 2];
    lp_rating sense_r[MAXOCC * 2];
    int sense_has_r[MAXOCC * 2];
    int sense_pos[MAXOCC * 2];
    int64_t sense_uses[MAXOCC * 2];
    int ns = 0;
    for (int z = 0; z < fd->n && ns < MAXOCC * 2; z++) {
        const Cell *x = &fd->c[z];
        if (!x->bridge) continue;
        if (!bit_count_and(&x->support, &x->support) && !bit_count_and(&x->neg_support, &x->neg_support)) continue;
        sense_ids[ns] = x->id;
        sense_cid[ns] = x->claim_id;
        sense_occ[ns] = x->support;
        sense_nocc[ns] = x->neg_support;
        sense_docc[ns] = x->direct_support;
        sense_force[ns] = x->force;
        sense_cc[ns] = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r ? lp_confidence(&x->r, st->fw->k) : 0.0);
        sense_r[ns] = x->r;
        sense_has_r[ns] = x->has_r;
        sense_pos[ns] = x->best_pos;
        sense_uses[ns] = x->best_uses;
        ns++;
    }
    if (!ns) return;

    reader_prefetch_direct(st->rd, sense_ids, (size_t)ns);
    lp_id parts[16];

    /* Hydrate consensus Glicko-2 standings AND empirical usage counts (`wordnet-cntlist` games)
     * BEFORE language voting so observed usage + multi-witness consensus determine prompt language,
     * rather than raw untagged homograph count across uneven lexicons. */
    if (ns > 0 && st->pg && can_spend_probes(st, 3)) {
        lp_rating *lex_r = calloc((size_t)ns, sizeof(lp_rating));
        int64_t *lex_m = calloc((size_t)ns, sizeof(int64_t));
        uint8_t *lex_has = calloc((size_t)ns, 1);
        standings_of_ids(st->pg, sense_ids, ns,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, lex_r, lex_m, lex_has);
        st->trips++; st->work.db_probes++;
        for (int i = 0; i < ns; i++) {
            if (!lex_has[i]) continue;
            double lc = lp_confidence(&lex_r[i], st->fw->k);
            sense_cc[i] = sense_cc[i] > 0.0 ? lp_cond_parallel(sense_cc[i], lc) : lc;
            if (!sense_has_r[i] || lc > lp_confidence(&sense_r[i], st->fw->k)) {
                sense_r[i] = lex_r[i];
                sense_has_r[i] = 1;
                sense_cid[i] = sense_ids[i];
            }
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx) {
                scx->force = lp_cond_parallel(scx->force, lp_cond_series(sense_force[i], lc));
                if (!scx->has_r || lc > lp_confidence(&scx->r, st->fw->k)) {
                    scx->r = lex_r[i]; scx->has_r = 1; scx->claim_id = sense_ids[i];
                }
                if (sense_cc[i] > scx->chain_conf) scx->chain_conf = sense_cc[i];
                sense_force[i] = scx->force;
            }
        }
        free(lex_r); free(lex_m); free(lex_has);
    }
    if (lx->has_usage && ns > 0 && st->pg && can_spend_probes(st, 3)) {
        long long *uses = calloc((size_t)ns, sizeof(long long));
        int added = lexicalization_counts(st->pg, st->rd, lx, sense_ids, ns, st->fw->fan, st->fw->k, uses);
        st->trips += (uint64_t)added;
        st->work.db_probes += (uint64_t)added;
        typedef struct { double tot; int cnt; } LemmaUsage;
        lp_idmap *lu = lp_idmap_sized(sizeof(LemmaUsage));
        for (int i = 0; i < ns; i++) {
            if (uses[i] > sense_uses[i]) sense_uses[i] = (int64_t)uses[i];
            size_t np = reader_parts(st->rd, &sense_ids[i], parts, 16);
            if ((int)np != lx->np) continue;
            bool fresh = false;
            LemmaUsage *m = lp_idmap_at(lu, lp_idmap_put(lu, &parts[0], &fresh));
            if (fresh) memset(m, 0, sizeof *m);
            m->cnt++;
            if (uses[i] > 0) m->tot += (double)uses[i];
        }
        for (int i = 0; i < ns; i++) {
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx && sense_uses[i] > scx->best_uses) scx->best_uses = sense_uses[i];
            size_t np = reader_parts(st->rd, &sense_ids[i], parts, 16);
            if ((int)np != lx->np) continue;
            int64_t sl = lp_idmap_find(lu, &parts[0]);
            if (sl < 0) continue;
            const LemmaUsage *m = lp_idmap_at(lu, (size_t)sl);
            if (m->tot > 0.0 && m->cnt > 1) {
                double share = ((double)(uses[i] > 0 ? uses[i] : 0) + 1.0) / (m->tot + (double)m->cnt);
                sense_force[i] = lp_cond_series(sense_force[i], share);
                sense_cc[i] = lp_cond_parallel(sense_cc[i], share);
                if (scx) scx->force = sense_force[i];
            }
        }
        lp_idmap_free(lu);
        free(uses);
    }

    typedef struct { Bits b; double force; int64_t uses; double max_cc; } LangVote;
    lp_idmap *votes = lp_idmap_sized(sizeof(LangVote));
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], parts, 16);
        if ((int)np != lx->np) continue;
        const lp_id *lid = &parts[lx->lang];
        bool fresh = false;
        LangVote *lv = lp_idmap_at(votes, lp_idmap_put(votes, lid, &fresh));
        if (fresh) memset(lv, 0, sizeof *lv);
        for (int w = 0; w < MAXOCC / 64; w++) lv->b.w[w] |= sense_occ[i].w[w] | sense_nocc[i].w[w];
        if (sense_uses[i] > 0) lv->uses += sense_uses[i];
        if (sense_cc[i] > lv->max_cc) lv->max_cc = sense_cc[i];
        lv->force = lp_cond_parallel(lv->force, sense_force[i]);
    }

    int best_cnt = 0; int64_t best_uses = -1; double best_cc = -1.0, best_force = -1.0;
    size_t nv = lp_idmap_count(votes);
    for (size_t i = 0; i < nv; i++) {
        const LangVote *lv = lp_idmap_at(votes, i);
        int cnt = bit_count_and(&lv->b, &lv->b);
        if (cnt > best_cnt ||
            (cnt == best_cnt && lv->uses > best_uses) ||
            (cnt == best_cnt && lv->uses == best_uses && lv->max_cc > best_cc + 1e-6) ||
            (cnt == best_cnt && lv->uses == best_uses && fabs(lv->max_cc - best_cc) <= 1e-6 && lv->force > best_force)) {
            best_cnt = cnt; best_uses = lv->uses; best_cc = lv->max_cc; best_force = lv->force;
        }
    }
    if (best_cnt > 0) {
        for (size_t i = 0; i < nv && st->nlang < 8; i++) {
            const LangVote *lv = lp_idmap_at(votes, i);
            if (bit_count_and(&lv->b, &lv->b) == best_cnt && lv->uses == best_uses &&
                lv->max_cc >= best_cc - 1e-6 && lv->force >= best_force - 1e-6) {
                st->lang[st->nlang++] = *lp_idmap_key(votes, i);
            }
        }
    }
    lp_idmap_free(votes);

    /* Expand st->lang across firmware-declared ISO-639 equivalents (e.g. en <-> eng, ja <-> jpn) in 1 batched probe. */
    if (st->nlang > 0 && lx->neq > 0 && st->pg && can_spend_probes(st, 1)) {
        int base_nl = st->nlang;
        for (int k = 0; k < lx->neq && st->nlang < 8; k++) {
            if (st->nlang >= 2 && (!st->envelope || st->envelope->preset <= LP_ENVELOPE_STANDARD) && !can_spend_probes(st, 12))
                break;
            int neq_h = 0;
            Hold *eh = holds_both_scoped(st->pg, st->lang, base_nl, &lx->eq[k],
                st->witness_scope, st->nwitness_scope, st->witness_scoped, &neq_h);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)neq_h;
            Ids eq_pts = { 0 };
            for (int r = 0; r < neq_h && st->nlang < 8; r++) {
                int s_ = eh[r].src;
                if (s_ < 0 || s_ >= base_nl || !eh[r].claim || !eh[r].stood) continue;
                path_into(&eq_pts, lp_path_of(eh[r].path, (size_t)eh[r].path_len));
                int o = lp_tuple_other(eq_pts.v, eq_pts.n, &st->lang[s_]);
                if (o < 0) continue;
                int dup = 0;
                for (int y = 0; y < st->nlang && !dup; y++) dup = lp_id_eq(&st->lang[y], &eq_pts.v[o]);
                if (!dup) st->lang[st->nlang++] = eq_pts.v[o];
            }
            lp_vec_free(&eq_pts);
            holds_free(eh, neq_h);
        }
    }

    /* Mark foreign-language bridge senses lateral so layer_round never wastes expansion slots on other languages,
     * and unpack in-language concept handles (e.g. synset ILI) directly from the lexicalization tuple into layer 0. */
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], parts, 16);
        if ((int)np != lx->np) continue;
        int lang_ok = (st->nlang == 0);
        for (int y = 0; y < st->nlang && !lang_ok; y++) {
            if (lp_id_eq(&parts[lx->lang], &st->lang[y])) lang_ok = 1;
        }
        Cell *scx = cell_find(fd, &sense_ids[i]);
        if (!lang_ok) {
            if (scx) scx->lateral_hop = 1;
            continue;
        }
        if (scx) scx->inlang = 1;
        if (lx->concept >= 0 && lx->concept < lx->np) {
            Cell *cx = cell(fd, &parts[lx->concept]);
            cx->layer = 0;
            cx->lateral_hop = 0;
            cx->inlang = 1;
            cx->force = lp_cond_parallel(cx->force, sense_force[i]);
            if (sense_uses[i] > cx->best_uses) cx->best_uses = sense_uses[i];
            if (sense_pos[i] > 0 && (!cx->best_pos || sense_pos[i] < cx->best_pos)) cx->best_pos = sense_pos[i];
            cx->routes[R_CLAIM]++;
            for (int w = 0; w < MAXOCC / 64; w++) {
                cx->support.w[w] |= sense_occ[i].w[w];
                cx->neg_support.w[w] |= sense_nocc[i].w[w];
                cx->direct_support.w[w] |= sense_docc[i].w[w];
            }
            if (sense_has_r[i] && (!cx->has_r || sense_cc[i] > cx->chain_conf)) {
                cx->r = sense_r[i];
                cx->has_r = 1;
                cx->via = sense_ids[i];
                cx->rel = lx->sense;
                cx->claim_id = sense_cid[i];
            }
            if (sense_cc[i] > cx->chain_conf) cx->chain_conf = sense_cc[i];
            if (st->fw->walks > 0 && st->fw->steps > 0) {
                if (!st->walk_am) st->walk_am = lp_idmap_new();
                if (!st->walk_at) st->walk_at = lp_idmap_new();
                bool f_s = false;
                size_t sl_s = lp_idmap_put(st->walk_am, &sense_ids[i], &f_s);
                if (f_s) {
                    lp_reserve((void **)&st->walk_adj, &st->walk_acap, (size_t)st->walk_nadj + 1, sizeof(Adj));
                    memset(&st->walk_adj[st->walk_nadj], 0, sizeof(Adj));
                    sl_s = (size_t)st->walk_nadj++;
                }
                Adj *ax = &st->walk_adj[sl_s];
                int dup_h = 0;
                for (int hk = 0; hk < ax->n && !dup_h; hk++) dup_h = lp_id_eq(&ax->h[hk].to, &parts[lx->concept]);
                if (!dup_h) {
                    double hw_w = sense_cc[i] > 0.0 ? sense_cc[i] : 1.0;
                    lp_reserve((void **)&ax->h, &ax->cap, (size_t)ax->n + 1, sizeof(Hop_));
                    ax->h[ax->n++] = (Hop_){ parts[lx->concept], hw_w };
                }
            }
        }
    }
}

typedef struct { State *st; const lp_id *word; int last_hold, last_n; } ForkCtx;
static int fork_choice(void *vc, const Claim *cl, int n){
    ForkCtx *fc = vc; State *st = fc->st; const Firmware *fw = st->fw;
    lp_id *ends = malloc(sizeof(lp_id) * (size_t)n);
    for (int k = 0; k < n; k++) ends[k] = cl[k].part[cl[k].np - 1];
    lp_idmap **rec = calloc((size_t)n, sizeof *rec);
    for (int k = 0; k < n; k++) { bool f; rec[k] = lp_idmap_new(); lp_idmap_put(rec[k], &ends[k], &f); }
    lp_id *k1 = malloc(sizeof(lp_id) * (size_t)n * 17); int *b1 = malloc(sizeof(int) * (size_t)n * 17), nk1 = 0;
    for (int k = 0; k < n; k++) { k1[nk1] = ends[k]; b1[nk1++] = k; reader_want(st->rd, &ends[k]); }
    for (int k = 0; k < n; k++) {
        lp_id pp[16]; size_t np = reader_parts(st->rd, &ends[k], pp, 16); if (np > 16) np = 16;
        for (size_t v = 0; v < np; v++) {
            if (lp_tier0_codepoint(T0, &pp[v]) >= 0 || lp_id_eq(&pp[v], fc->word) || table_find(&pp[v])) continue;
            bool f; lp_idmap_put(rec[k], &pp[v], &f); if (f) { k1[nk1] = pp[v]; b1[nk1++] = k; }
        }
    }
    int *hb = malloc(sizeof(int) * 2 * (size_t)nk1), m1 = 0;
    Hold *c1 = holds_capped_scoped(st->pg, k1, nk1, fw->fan, 0, 1,
        st->witness_scope, st->nwitness_scope, st->witness_scoped, hb, &m1);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)m1;
    Ids rv = { 0 };
    for (int r = 0; r < m1; r++) {
        int s1_ = c1[r].src; if (s1_ < 0 || s1_ >= nk1 || !c1[r].claim) continue;
        int b = b1[s1_]; path_into(&rv, lp_path_of(c1[r].path, (size_t)c1[r].path_len));
        int o = lp_tuple_other(rv.v, rv.n, &k1[s1_]); if (o < 0) continue;
        bool f; lp_idmap_put(rec[b], &rv.v[o], &f);
    }
    holds_free(c1, m1); free(hb); free(k1); free(b1); lp_vec_free(&rv);

    lp_id parts[256]; size_t *done = calloc((size_t)n, sizeof(size_t));
    for (int level = 0; level < 4; level++) {
        for (int k = 0; k < n; k++) for (size_t i = done[k]; i < lp_idmap_count(rec[k]); i++) reader_want(st->rd, lp_idmap_key(rec[k], i));
        int grew = 0;
        for (int k = 0; k < n; k++) {
            size_t cnt = lp_idmap_count(rec[k]);
            for (size_t i = done[k]; i < cnt; i++) {
                lp_id x = *lp_idmap_key(rec[k], i);
                size_t np = reader_parts(st->rd, &x, parts, 256); if (np > 256) np = 256;
                size_t atoms = 0; for (size_t v = 0; v < np; v++) atoms += lp_tier0_codepoint(T0, &parts[v]) >= 0;
                if (!np || atoms == np) continue;
                for (size_t v = 0; v < np; v++) {
                    if (lp_tier0_codepoint(T0, &parts[v]) >= 0) continue;
                    bool f; lp_idmap_put(rec[k], &parts[v], &f); grew |= f;
                }
            }
            done[k] = cnt;
        }
        if (!grew) break;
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
        long long *uses = calloc((size_t)n, sizeof(long long));
        st->trips += (uint64_t)lexicalization_counts(st->pg, st->rd, &st->lexical, ends, n, fw->fan, fw->k, uses);
        for (int branch = 0; branch < n; branch++) { prev[branch] = (double)uses[branch]; ptotal += prev[branch]; }
        free(uses);
    } else if (fw->prevalence[0]) {
        lp_id *cc = malloc(sizeof(lp_id) * (size_t)n * 4); int *cof = malloc(sizeof(int) * (size_t)n * 4), ncc = 0;
        for (int k = 0; k < n; k++) {
            lp_id pp[8]; size_t np = reader_parts(st->rd, &ends[k], pp, 8); if (np > 8) np = 8;
            for (size_t v = 0; v < np && ncc < n * 4; v++)
                if (!lp_id_eq(&pp[v], fc->word) && lp_tier0_codepoint(T0, &pp[v]) < 0) { cc[ncc] = pp[v]; cof[ncc++] = k; }
        }
        int n2 = 0;
        Hold *h2 = ncc ? holds_both_scoped(st->pg, cc, ncc, fc->word,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, &n2) : NULL;
        if (ncc) st->trips++;
        Ids pv = { 0 };
        for (int r = 0; r < n2; r++) {
            int s_ = h2[r].src; if (s_ < 0 || s_ >= ncc || !h2[r].claim || !h2[r].stood) continue;
            path_into(&pv, lp_path_of(h2[r].path, (size_t)h2[r].path_len));
            int as_pair = fw->prevalence_pair && pv.n == 2 && lp_id_eq(&pv.v[0], fc->word) && lp_id_eq(&pv.v[1], &cc[s_]);
            int as_rel = !fw->prevalence_pair && pv.n == 3 && lp_id_eq(&pv.v[0], fc->word) && lp_id_eq(&pv.v[1], &fw->id.prevalence) && lp_id_eq(&pv.v[2], &cc[s_]);
            if (!as_pair && !as_rel) continue;
            prev[cof[s_]] += (double)h2[r].matches; ptotal += (double)h2[r].matches;
        }
        holds_free(h2, n2); lp_vec_free(&pv); free(cc); free(cof);
    }
    if (ptotal > 0.0) for (int k = 0; k < n; k++) score[k] = log((1.0 + prev[k]) / (1.0 + ptotal)) + hold[k];

    double *inlang = calloc((size_t)n, sizeof(double));
    if (st->nlang) {
        lp_id (*bw)[64] = calloc((size_t)n, sizeof *bw); int *nbw = calloc((size_t)n, sizeof(int));
        lp_id all[4096]; int na = 0;
        for (int k = 0; k < n; k++) {
            lp_id pp[256]; size_t np = reader_parts(st->rd, &ends[k], pp, 256); if (np > 256) np = 256;
            for (size_t v = 0; v < np; v++) {
                if (lp_tier0_codepoint(T0, &pp[v]) >= 0) continue;
                lp_id sub_[64]; size_t ns = reader_parts(st->rd, &pp[v], sub_, 64);
                size_t atoms = 0; for (size_t q = 0; q < ns && q < 64; q++) atoms += lp_tier0_codepoint(T0, &sub_[q]) >= 0;
                if (ns && atoms == ns && nbw[k] < 64 && na < 4096) { bw[k][nbw[k]++] = pp[v]; all[na++] = pp[v]; }
            }
        }
        lp_id (*lg)[LANGS] = calloc((size_t)(na ? na : 1), sizeof *lg); int *nlg = calloc((size_t)(na ? na : 1), sizeof(int));
        langs_of(st, all, na, lg, nlg);
        int at = 0;
        for (int k = 0; k < n; k++) {
            int known = 0, ours = 0;
            for (int v = 0; v < nbw[k]; v++, at++) {
                if (!nlg[at]) continue; known++;
                int hit = 0; for (int z = 0; z < nlg[at] && z < LANGS && !hit; z++) for (int y = 0; y < st->nlang; y++) hit |= lp_id_eq(&lg[at][z], &st->lang[y]);
                ours += hit;
            }
            inlang[k] = known ? (double)ours / known : 0.0;
        }
        free(bw); free(nbw); free(lg); free(nlg);
    }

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

int chain_from(State *st, const lp_id *word, const lp_id *reading, lp_id *answer, lp_rating *rating){
    ClaimStanding last; int alt; ForkCtx fc = { st, word, 0, 0 };
    chain_follow(st->pg, st->rd, (Firmware *)st->fw, word, reading, NULL, fork_choice, &fc, answer, &last, &alt);
    if (alt < 0) return 0;
    *rating = last.r;
    return 1;
}

void lp_spectral_field_free(SpectralField *sf){
    if (!sf) return;
    lp_idmap_free(sf->idx_of);
    free(sf->Y);
    memset(sf, 0, sizeof *sf);
}

/* Build the local coupled candidate conductance matrix W (N x N, 4 <= N <= LP_SPEC_MAX_NODES) and compute
 * Laplacian eigenmaps (lp_eigenmap) for intrinsic Fiedler sense-basin separation and commute-time conductance. */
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

    /* 1. Active open prompt word anchors. */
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

    /* 2. Top coupled non-hub candidate cells in Field ordered by force/layer. */
    if (fd->n > 0 && nr < LP_SPEC_MAX_NODES) {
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
        LAYER_ST = st;
        const Cell **sorted = malloc(sizeof(const Cell *) * (size_t)fd->n);
        for (int i = 0; i < fd->n; i++) sorted[i] = &fd->c[i];
        qsort(sorted, (size_t)fd->n, sizeof(const Cell *), by_force_layer);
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

    if (nr < 4) {
        lp_idmap_free(raw_map);
        return;
    }

    double *Wraw = calloc((size_t)nr * (size_t)nr, sizeof(double));
    double hop_keep = fw ? lp_clamp01(1.0 - fw->lambda) : 0.95;
    double lam = fw ? lp_clamp01(fw->lambda) : 0.05;

    /* Assemble symmetric parallel conductances across direct strands, anchor support, walks, co-occurrences, and highway crosswalks. */
    for (int r = 0; r < nr; r++) {
        const Cell *x = cell_find(fd, &raw_nodes[r]);
        if (x) {
            int64_t iv = lp_idmap_find(raw_map, &x->via);
            if (iv >= 0 && iv < nr && (int)iv != r) {
                double edge_g = x->chain_conf > 0.0 ? x->chain_conf
                              : (x->has_r && fw ? lp_confidence(&x->r, fw->k) : x->force);
                if (x->lateral_hop) edge_g = lp_cond_series(edge_g, lam);
                double p = lp_cond_parallel(Wraw[(size_t)r * (size_t)nr + (size_t)iv], edge_g);
                Wraw[(size_t)r * (size_t)nr + (size_t)iv] = p;
                Wraw[(size_t)iv * (size_t)nr + (size_t)r] = p;
            } else if (!lp_id_eq(&x->via, &(lp_id){{0}})) {
                /* 2-step series reduction through an unpacked bridge intermediate x->via not in raw_nodes. */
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

    /* Filter out degree-0 isolated vertices before calling lp_eigenmap. */
    int keep_idx[LP_SPEC_MAX_NODES];
    int n = 0;
    for (int i = 0; i < nr; i++) {
        double deg = 0.0;
        for (int j = 0; j < nr; j++) if (j != i) deg += Wraw[(size_t)i * (size_t)nr + (size_t)j];
        if (deg > 1e-12) keep_idx[n++] = i;
    }
    lp_idmap_free(raw_map);

    if (n < 4) {
        free(Wraw);
        return;
    }

    int k = (n - 2) < LP_SPEC_MAX_DIMS ? (n - 2) : LP_SPEC_MAX_DIMS;
    double *W = calloc((size_t)n * (size_t)n, sizeof(double));
    for (int i = 0; i < n; i++) {
        int ri = keep_idx[i];
        for (int j = 0; j < n; j++) {
            W[(size_t)i * (size_t)n + (size_t)j] = Wraw[(size_t)ri * (size_t)nr + (size_t)keep_idx[j]];
        }
    }
    free(Wraw);

    double *Y = calloc((size_t)n * (size_t)k, sizeof(double));
    double lambda[LP_SPEC_MAX_DIMS] = { 0 };
    int rc = lp_eigenmap(W, (size_t)n, (size_t)k, Y, lambda);
    free(W);
    if (rc != 0) {
        free(Y);
        return;
    }

    SpectralField *sf = &st->spectral;
    sf->idx_of = lp_idmap_new();
    for (int i = 0; i < n; i++) {
        bool fresh = false;
        lp_idmap_put(sf->idx_of, &raw_nodes[keep_idx[i]], &fresh);
    }
    sf->Y = Y;
    sf->n = n;
    sf->k = k;
    for (int m = 0; m < k; m++) sf->lambda[m] = lambda[m];
    int f_mode = -1;
    for (int m = 0; m < k; m++) {
        if (lambda[m] > 1e-6) { f_mode = m; break; }
    }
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
    sf->basin_pos = bpos;
    sf->basin_neg = bneg;
    sf->dom_basin = (bpos >= bneg) ? 1.0 : -1.0;
    sf->ready = 1;
}

/* Exact multi-path commute-time conductance 1 / (1 + R_eff(a, b)) over Laplacian eigenmaps modes:
 * R_eff(a, b) = sum_m lambda_m^-1 * (Y[a, m] - Y[b, m])^2; disconnected components yield 0.0. */
double lp_spectral_commute_cond(const SpectralField *sf, const lp_id *a, const lp_id *b){
    if (!sf || !sf->ready || !a || !b) return 0.0;
    if (lp_id_eq(a, b)) return 1.0;
    int64_t ia = lp_idmap_find(sf->idx_of, a);
    int64_t ib = lp_idmap_find(sf->idx_of, b);
    if (ia < 0 || ib < 0 || ia >= sf->n || ib >= sf->n) return 0.0;
    double r_eff = 0.0;
    int used = 0;
    for (int m = 0; m < sf->k; m++) {
        double d = sf->Y[(size_t)ia * (size_t)sf->k + (size_t)m] - sf->Y[(size_t)ib * (size_t)sf->k + (size_t)m];
        double d2 = d * d;
        if (sf->lambda[m] <= 1e-6) {
            if (d2 > 1e-9) return 0.0;
            continue;
        }
        r_eff += d2 / sf->lambda[m];
        used++;
    }
    if (!used || !isfinite(r_eff)) return 0.0;
    return 1.0 / (1.0 + r_eff);
}

/* Fiedler sense-basin alignment: when open prompt anchors concentrate in one Fiedler basin, attenuate
 * unanchored opposing-basin polysemous candidates by Cheeger cut conductance lp_clamp01(fiedler_gap). */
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

void state_free(State *st){
    if (!st) return;
    free(st->salience_rows);
    free(st->owned_witness_scope);
    lp_spectral_field_free(&st->spectral);
    for (int i = 0; i < MAXOCC; i++) {
        if (!st->ctx[i]) continue;
        lp_idmap *m = st->ctx[i];
        lp_idmap_free(m);
        for (int j = i + 1; j < MAXOCC; j++) if (st->ctx[j] == m) st->ctx[j] = NULL;
        st->ctx[i] = NULL;
    }
    lp_idmap_free(st->ctx_all);
    lp_idmap_free(st->ctx_obs);
    lp_idmap_free(st->heads);
    lp_idmap_free(st->walk_at);
    free(st->walk_visits);
    lp_idmap_free(st->walk_am);
    for (int i = 0; i < st->walk_nadj; i++) free(st->walk_adj[i].h);
    free(st->walk_adj);
    free(st);
}
