/* Forward stage RESOLVE: salience, UPOS mask roles, polarity, multi-tier spans, and language resolution. */
#include "program_internal.h"
#include <unicode/uchar.h>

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

    if (st->fw->multi_tier && st->max_salience > 0.0) {
        double sal_sum = 0.0; int sal_cnt = 0;
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && st->salience[i] > 0.0) { sal_sum += st->salience[i]; sal_cnt++; }
        }
        double mean_sal = sal_cnt > 0 ? (sal_sum / (double)sal_cnt) : st->max_salience;
        double floor_sal = st->fw->salience_floor * st->max_salience;
        double thresh = floor_sal > 0.0 ? floor_sal : mean_sal;
        for (int i = 0; i + 1 < st->nocc && st->nspans < MAXOCC; i++) {
            if (st->composed[i] && st->composed[i + 1] && st->salience[i] >= thresh && st->salience[i + 1] >= thresh) {
                lp_id seg[2] = { st->occ[i], st->occ[i + 1] }, span_id;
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
                lp_id seg[3] = { st->occ[i], st->occ[i + 1], st->occ[i + 2] }, span_id;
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
                lp_id seg[5] = { st->occ[i], st->occ[i + 1], st->occ[i + 2], st->occ[i + 3], st->occ[i + 4] }, span_id;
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

static const lp_bank *resolve_role_bank(const lp_highway *hw, const Firmware *fw){
    if (!hw || !fw || !fw->role_by[0]) return NULL;
    char bn[96]; size_t bi = 0;
    for (; fw->role_by[bi] && bi + 1 < sizeof bn; bi++) {
        unsigned char ch = (unsigned char)fw->role_by[bi];
        bn[bi] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 'a' - 'A') : (char)ch;
    }
    bn[bi] = 0;
    return lp_highway_bank(hw, bn);
}

/* Fallback POS weighting directly from claims already fetched in COUPLE (zero extra DB trip, zero hardcoded POS strings). */
void lp_program_roles_fallback(State *st, const Hold *h, int nh, const lp_id *keys, const int *key_to_occ, int nk){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = resolve_role_bank(hw, fw);
    double neutral_r = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
    const lp_list *pb_list = hw ? lp_highway_list(hw, "pbroleset") : NULL;
    const lp_list *vn_list = hw ? lp_highway_list(hw, "vnclass") : NULL;
    const lp_list *va_list = hw ? lp_highway_list(hw, "vaframe") : NULL;
    const lp_tier0_record *verb_rec = (hw && upos_bank) ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_VERB) : NULL;

    double best_score[MAXOCC], best_role_w[MAXOCC], verb_frame_sc[MAXOCC];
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

    if (verb_rec && upos_bank && st->nocc >= 3 && st->composed[0] && verb_frame_sc[0] > best_score[0]) {
        double vw = neutral_r;
        int vmatched = 0;
        for (int z = 0; z < fw->nrole; z++) {
            if (lp_id_eq(&verb_rec->id, &fw->id.role[z])) { vw = fw->role[z]; vmatched = 1; break; }
        }
        if (vmatched) {
            best_score[0] = verb_frame_sc[0];
            best_role_w[0] = vw;
            best_tag[0] = verb_rec->id;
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
    const lp_bank *upos_bank = resolve_role_bank(hw, fw);
    double neutral_r = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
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
                    lp_id pair[2] = { st->occ[i], fw->id.role[z] }, cid;
                    lp_id_compose(pair, 2, &cid);
                    rcands[nrcands++] = (RoleCand){ i, z, cid };
                    if (st->has_occ_lower[i] && (size_t)nrcands < rcap) {
                        lp_id lpair[2] = { st->occ_lower[i], fw->id.role[z] }, lcid;
                        lp_id_compose(lpair, 2, &lcid);
                        rcands[nrcands++] = (RoleCand){ i, z, lcid };
                    }
                }
            }
        } else if (upos_bank && !st->oov_occ[i] && (!st->envelope || st->envelope->preset > LP_ENVELOPE_FAST)) {
            for (int z = 0; z < fw->nrole && (size_t)nrcands < rcap; z++) {
                lp_id pair[2] = { st->occ[i], fw->id.role[z] }, cid;
                lp_id_compose(pair, 2, &cid);
                rcands[nrcands++] = (RoleCand){ i, z, cid };
                if (st->has_occ_lower[i] && (size_t)nrcands < rcap) {
                    lp_id lpair[2] = { st->occ_lower[i], fw->id.role[z] }, lcid;
                    lp_id_compose(lpair, 2, &lcid);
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

    if (st->fw->multi_tier) {
        double mean_r = lp_mean_composed_role(st);
        for (int i = 0; i + 1 < st->nocc && st->nspans < MAXOCC; i++) {
            if (lp_is_anchor_occ(st, i, mean_r) && lp_is_anchor_occ(st, i + 1, mean_r)) {
                lp_id seg[2] = { st->occ[i], st->occ[i + 1] }, span_id;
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
                lp_id seg[3] = { st->occ[i], st->occ[i + 1], st->occ[i + 2] }, span_id;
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

void resolve_prompt_langs(State *st, Field *fd){
    if (!st || !fd || !st->rd || !st->fw->lexical[0][0]) return;
    st->nlang = 0;
    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return;

    lp_id sense_ids[MAXOCC * 2], sense_cid[MAXOCC * 2];
    Bits sense_occ[MAXOCC * 2], sense_nocc[MAXOCC * 2], sense_docc[MAXOCC * 2];
    double sense_force[MAXOCC * 2], sense_cc[MAXOCC * 2];
    lp_rating sense_r[MAXOCC * 2];
    int sense_has_r[MAXOCC * 2], sense_pos[MAXOCC * 2];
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
