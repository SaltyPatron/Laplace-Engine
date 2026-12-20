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
            st->occ_tier[i] = value->tier;
            f->next_occ = i + 1;
            return;
        }
    }
}

/* Neighbouring anchors may enclose any number of UAX segments.
 * Keep every separator and intervening word in the content identity. */
static void collect_spans(State *st, Bits anchors){
    int previous = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (!((anchors.w[i >> 6] >> (i & 63)) & 1)) continue;
        if (previous >= 0 && st->sentence[previous] == st->sentence[i]) {
            lp_id span;
            lp_id_compose(st->occ + previous, (size_t)(i - previous + 1), &span);
            int k = 0;
            while (k < st->nspans && !lp_id_eq(&st->spans[k], &span)) k++;
            if (k < MAXOCC && !lp_id_eq(&span, &st->prompt)) {
                if (k == st->nspans) {
                    st->span_bits[k] = (Bits){0};
                    st->spans[st->nspans++] = span;
                }
                /* One match is not evidence for a second occurrence. */
                if (!bit_count_and(&st->span_bits[k], &st->span_bits[k])) {
                    for (int j = previous; j <= i; j++)
                        if (st->composed[j]) bit_set(&st->span_bits[k], j);
                }
            }
        }
        previous = i;
    }
}

/* Only the mask and alternate-frequency lookups are sets. At most one
 * original and one Unicode case variant can be inserted per occurrence. */
static int salience_key(lp_id *keys, int *count, const lp_id *id){
    for (int i = 0; i < *count; i++) if (lp_id_eq(&keys[i], id)) return i;
    keys[*count] = *id;
    return (*count)++;
}

int resolve_salience(State *st){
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
    if (!st->pg || st->nocc <= 0) return 0;

    init_composed_words(st);

    if (st->prompt_text && st->prompt_len > 0) {
        AllSegFind af = { .st = st, .next_occ = 0 };
        lp_text_segments(st->c, st->prompt_text, st->prompt_len, all_seg_cb, &af);
        size_t ends[MAXOCC];
        size_t count=lp_text_sentence_ends(st->c,ends,MAXOCC);
        unsigned sentence=0;
        for(int i=0;i<af.next_occ;i++) {
            while (sentence<count && sentence<MAXOCC && st->occ_off[i]>=ends[sentence]) sentence++;
            st->sentence[i]=sentence;
        }
    }

    lp_id keys[MAXOCC * 2]; int nkeys = 0;
    int exact[MAXOCC], lower[MAXOCC];
    for (int i = 0; i < st->nocc; i++) {
        exact[i] = st->composed[i] ? salience_key(keys, &nkeys, &st->occ[i]) : -1;
        lower[i] = -1;
    }
    int nexact = nkeys;

    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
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
                    if (!lp_id_eq(&lid, &st->occ[i])) lower[i] = salience_key(keys, &nkeys, &lid);
                }
            }
        }
    }
    if (!nkeys) return 0;

    int nsal = 0, nvariants = nkeys - nexact;
    int64_t frequencies[MAXOCC * 2] = {0};
    /* The server already shares posting lists by ID. It needs every
     * occurrence, in order, to form neighboring pairs and normalize once. */
    LpSalienceRow *rows = salience_with_variants_of(st->pg, st->occ, st->nocc,
        st->witness_scoped ? st->witness_scope : NULL,
        st->witness_scoped ? st->nwitness_scope : 0,
        keys + nexact, nvariants, frequencies + nexact, &nsal);
    st->trips++; st->work.db_probes++;
    if (!rows || nsal != st->nocc) { free(rows); return -1; }
    st->work.rows_scanned += (uint64_t)(nsal + nvariants);
    st->salience_rows = rows;
    st->nsalience = nsal;
    st->df_ready = 1;
    for (int i = 0; i < nsal; i++) {
        if (rows[i].total > st->substrate_total) st->substrate_total = rows[i].total;
        if (exact[i] >= 0) frequencies[exact[i]] = rows[i].df;
    }

    uint64_t masks[MAXOCC * 2]; uint8_t masked[MAXOCC * 2] = {0};
    /* A shared lexical union includes evidence outside a restricted view.
     * In that view only the scoped standing probes can resolve a role. */
    if (!st->witness_scoped) {
        entity_masks_of(st->pg, keys, nkeys, masks, masked);
        st->trips++; st->work.db_probes++;
    }
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        int k = exact[i], alt = lower[i];
        if ((!masked[k] || !masks[k]) && alt >= 0 && masked[alt]) k = alt;
        if (masked[k]) {
            st->occ_mask[i] = masks[k];
            st->has_occ_mask[i] = 1;
        }
        const LpSalienceRow *row = &rows[i];
        st->df_exact[i] = st->df[i] = row->df > LONG_MAX ? LONG_MAX : (long)row->df;
        st->salience[i] = row->salience;
        st->info_bits[i] = row->info_bits;
        /* A case variant can supply a route for the original position.
         * Its frequency does not replace the exact position's score. */
        if (alt >= 0 && frequencies[alt] > 0 &&
            (row->df == 0 || (i == 0 && frequencies[alt] > row->df))) {
            st->occ_lower[i] = keys[alt];
            st->has_occ_lower[i] = 1;
            st->df[i] = frequencies[alt] > LONG_MAX ? LONG_MAX : (long)frequencies[alt];
        }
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
        Bits anchors = {0};
        for (int i = 0; i < st->nocc; i++)
            if (st->composed[i] && st->salience[i] >= thresh) bit_set(&anchors, i);
        collect_spans(st, anchors);
    }
    return 0;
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
        /* Frequency measures specificity, not whether a positively
         * witnessed grammatical role can be omitted. Preserve the minimum
         * policy-weighted support shared by all its possible readings.
         * The same evidence went into the role, so never add it twice. */
        if (has_upos && st->role_lower[i] > st->role[i]) st->role[i]=st->role_lower[i];
        if (st->role[i] > 0.0) bit_set(&st->open, i);
    }
}

static int is_active_negate_operator(const State *st, int i){
    const Firmware *fw = st->fw;
    int is_neg = 0;
    for (int z = 0; z < fw->nnegate && !is_neg; z++) is_neg = lp_id_eq(&st->occ[i], &fw->id.negate[z]);
    if (!is_neg || !st->composed[i]) return 0;
    for (int k = i + 1; k < st->nocc; k++) {
        if (st->sentence[k]!=st->sentence[i]) return 0;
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

/* Trajectory candidates obey the same witness selection as the prompt.
 * Only unrestricted reads can use the persisted union. Scoped reads build
 * a transient role mask from the selected witnesses' positive claims. */
const lp_bank *lp_program_candidate_roles(State *st, const lp_highway *hw,
        const lp_id *ids, int n, lp_mask *masks){
    const Firmware *fw=st->fw;
    const lp_bank *bank=resolve_role_bank(hw,fw);
    if (n<=0) return bank;
    memset(masks,0,(size_t)n*sizeof *masks);
    if (!bank || fw->nrole<=0) return NULL;
    if (!st->witness_scoped) {
        entity_masks_of(st->pg,ids,n,masks,NULL);
    } else {
        if (!st->nwitness_scope) return bank;
        int count=n*fw->nrole;
        lp_id *claims=malloc((size_t)count*sizeof *claims);
        lp_rating *ratings=malloc((size_t)count*sizeof *ratings);
        uint8_t *has=malloc((size_t)count);
        for (int i=0;i<n;i++) for (int j=0;j<fw->nrole;j++) {
            lp_id pair[2]={ids[i],fw->id.role[j]};
            lp_id_compose(pair,2,&claims[i*fw->nrole+j]);
        }
        standings_of_ids(st->pg,claims,count,st->witness_scope,st->nwitness_scope,1,ratings,NULL,has);
        for (int k=0;k<count;k++) if (has[k]) {
            st->work.rows_scanned++;
            if (!(ratings[k].rating > LP_GLICKO_RATING)) continue;
            int64_t slot=lp_highway_slot(hw,bank->list,&fw->id.role[k%fw->nrole]);
            if (slot>=0) lp_mask_put(&masks[k/fw->nrole],bank,(uint32_t)slot);
        }
        free(has); free(ratings); free(claims);
    }
    st->trips++;
    st->work.db_probes++;
    return bank;
}

/* A tag standing already accounts for repeated observations and their
 * lineage. Compare it once, whether read by exact ID or encountered in
 * COUPLE. A firmware weight applies after selection. It is not evidence.
 * Equal support for different tags leaves the occurrence unresolved. */
void lp_program_role_vote(const Firmware *fw, int role, lp_id claim, const lp_rating *rating,
                          lp_id *winner, lp_id *proof, double *best, double *lower){
    /* Even a refuted role has a nonzero logistic probability. */
    if (!(rating->rating > LP_GLICKO_RATING)) return;
    double confidence = lp_confidence(rating, fw->k);
    if (!(confidence > 0.0)) return;
    lp_id tag=fw->id.role[role];
    double support=lp_cond_series(confidence,fw->role[role]);
    if ((*best)==0.0 || support<(*lower)) (*lower)=support;
    if (confidence < (*best)) return;
    if (confidence == (*best)) {
        if (!lp_id_eq(&tag, &(*winner))) {
            (*winner) = (lp_id){{0}};
            (*proof) = (lp_id){{0}};
            return;
        }
        if (memcmp(claim.b, (*proof).b, sizeof claim.b) >= 0) return;
    }
    (*winner) = tag;
    (*proof) = claim;
    (*best) = confidence;
}
static void consider_role(State *st, int i, int role, lp_id claim, const lp_rating *rating){
    lp_program_role_vote(st->fw,role,claim,rating,&st->role_read[i],&st->role_claim[i],
                         &st->role_confidence[i],&st->role_lower[i]);
}

static void weight_roles(State *st, double *resolved){
    const Firmware *fw = st->fw;
    double neutral = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
    for (int i = 0; i < st->nocc; i++) {
        resolved[i] = 0.0;
        st->role[i] = st->composed[i] ? neutral : 0.0;
        if (!st->composed[i] || lp_id_eq(&st->role_read[i], &(lp_id){{0}})) continue;
        for (int z = 0; z < fw->nrole; z++) {
            if (!lp_id_eq(&fw->id.role[z], &st->role_read[i])) continue;
            st->role[i] = fw->role[z];
            resolved[i] = 1.0;
            break;
        }
    }
}

/* Reuse the same ordered [word, tag] claims when the direct probe was
 * unavailable. A frame containing the word is not an occurrence tag. */
void lp_program_roles_fallback(State *st, const Hold *h, int nh, const lp_id *keys, const int *key_to_occ, int nk){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = resolve_role_bank(hw, fw);
    double best_score[MAXOCC];
    int claim_cnt[MAXOCC] = {0}, any_claimed = 0;
    for (int r = 0; h && r < nh; r++) {
        int s = h[r].src;
        if (!h[r].claim || !h[r].stood || s < 0 || s >= nk) continue;
        int occ = key_to_occ[s];
        if (occ < 0 || occ >= st->nocc || !st->composed[occ]) continue;
        claim_cnt[occ]++;
        any_claimed = 1;
        if (!upos_bank || !h[r].path || h[r].path_len <= 0) continue;
        if (!lp_id_eq(&keys[s], &st->occ[occ]) &&
            !(st->has_occ_lower[occ] && lp_id_eq(&keys[s], &st->occ_lower[occ]))) continue;
        lp_path path = lp_path_of(h[r].path, (size_t)h[r].path_len);
        if (path.n != 2) continue;
        lp_id word = lp_path_id(path, 0), tag = lp_path_id(path, 1);
        if (!lp_id_eq(&word, &keys[s]) || lp_highway_slot(hw, upos_bank->list, &tag) < 0) continue;
        for (int z = 0; z < fw->nrole; z++) {
            if (!lp_id_eq(&fw->id.role[z], &tag)) continue;
            consider_role(st, occ, z, h[r].entity, &h[r].r);
            break;
        }
    }
    weight_roles(st, best_score);
    apply_salience_roles(st, best_score);
    /* A missing tag cannot erase measured salience. */
    if (any_claimed && !st->witness_scoped && st->df_ready) {
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || st->oov_occ[i] || claim_cnt[i] > 0 || best_score[i] > 0.0 ||
                st->df[i] > fw->fan || st->has_occ_mask[i]) continue;
            st->oov_occ[i] = 1;
            st->role[i] = 1.0;
            bit_set(&st->open, i);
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
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = resolve_role_bank(hw, fw);
    init_composed_words(st);
    double mask_score[MAXOCC];
    /* A stored lexical union may be partial and belongs to one exact
     * form. It cannot veto another attested reading of that form or of
     * its separate variant. Resolve the finite firmware vocabulary once
     * and send one set of exact pair IDs, as for historical words.
     * standings_of_ids deduplicates IDs and restores repeated ordinals. */
    int eligible[FW_WEIGHS],neligible=0;
    if (upos_bank) for (int z=0;z<fw->nrole;z++)
        if (lp_highway_slot(hw,upos_bank->list,&fw->id.role[z])>=0)
            eligible[neligible++]=z;
    typedef struct { int occ, role_idx; } RoleCand;
    size_t rcap = (size_t)(st->nocc > 0 ? st->nocc : 1) * (size_t)(fw->nrole > 0 ? fw->nrole * 2 : 2);
    RoleCand *rcands = malloc(sizeof(RoleCand) * rcap);
    lp_id *cids = lp_alloc(rcap*sizeof *cids);
    int nrcands = 0;
    for (int i = 0; i < st->nocc; i++) {
        st->role_read[i] = st->role_claim[i] = (lp_id){{0}};
        st->role_confidence[i] = 0.0;
        st->role_lower[i] = 0.0;
        if (!st->composed[i]) continue;
        for (int j=0;j<neligible;j++) {
            int z=eligible[j];
            lp_id pair[2] = { st->occ[i], fw->id.role[z] };
            lp_id_compose(pair, 2, cids+nrcands);
            rcands[nrcands++] = (RoleCand){ i, z };
            if (st->has_occ_lower[i]) {
                pair[0] = st->occ_lower[i];
                lp_id_compose(pair, 2, cids+nrcands);
                rcands[nrcands++] = (RoleCand){ i, z };
            }
        }
        /* Even a single mask bit only nominates a reading. Its claim must
         * have a standing in the effective scope, just like an ambiguous one. */
    }
    if (nrcands > 0 && st->pg && (!st->witness_scoped || st->nwitness_scope) && can_spend_probes(st, 1)) {
        lp_rating *crats = malloc(sizeof(lp_rating) * (size_t)nrcands);
        uint8_t *chas = malloc((size_t)nrcands);
        standings_of_ids(st->pg, cids, nrcands,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, crats, NULL, chas);
        st->trips++; st->work.db_probes++;
        for (int k = 0; k < nrcands; k++) {
            if (!chas[k]) continue;
            st->work.rows_scanned++;
            consider_role(st, rcands[k].occ, rcands[k].role_idx, cids[k], &crats[k]);
        }
        free(crats); free(chas);
    }
    lp_free(cids);
    weight_roles(st, mask_score);
    free(rcands);
    memset(&st->open, 0, sizeof st->open);
    for (int i = 0; i < st->nocc; i++) if (st->composed[i] && st->role[i] > 0.0) bit_set(&st->open, i);
    apply_salience_roles(st, mask_score);

    if (st->fw->multi_tier) {
        double mean_r = lp_mean_composed_role(st);
        Bits anchors = {0};
        for (int i = 0; i < st->nocc; i++)
            if (lp_is_anchor_occ(st, i, mean_r)) bit_set(&anchors, i);
        collect_spans(st, anchors);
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
            int stop = st->sentence[k]!=st->sentence[i];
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

void word_languages(State *st, const lp_id *w, int n, WordLanguage *out){
    const Firmware *fw = st->fw;
    if (!n || !fw->lexical[0][0]) return;
    if (!st->lexical.np && !lexicalization_of(st->c, fw, &st->lexical)) return;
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
        /* A word contributes once. Test every witnessed language, including
         * matches that arrive after many alternative readings. */
        out[word].known=true;
        for (int y=0;y<st->nlang && !out[word].matches;y++)
            out[word].matches=lp_id_eq(&parts.v[lx->lang],&st->lang[y]);
    }
    lp_vec_free(&parts); holds_free(h, nh); free(sense); free(src); free(cl);
}

void resolve_prompt_langs(State *st, Field *fd){
    if (!st || !fd || !st->rd || !st->fw->lexical[0][0]) return;
    st->nlang = 0;
    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return;

    /* Bridges belong to the field. Their count is independent of the
     * prompt's occurrence bitset. Keep every supported bridge in order. */
    typedef struct {
        lp_id cid; Bits occ, nocc, docc; double force, cc;
        lp_rating r; int has_r; uint64_t pos; int64_t uses;
    } Sense;
    size_t bridges=0;
    for (int z=0;z<fd->n;z++) bridges+=fd->c[z].bridge!=0;
    if (!bridges) return;
    lp_id *sense_ids=lp_alloc(bridges*sizeof *sense_ids);
    Sense *sense=lp_alloc(bridges*sizeof *sense);
    int ns = 0;
    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (!x->bridge) continue;
        if (!bit_count_and(&x->support, &x->support) && !bit_count_and(&x->neg_support, &x->neg_support)) continue;
        sense_ids[ns] = x->id;
        sense[ns].cid = x->claim_id;
        sense[ns].occ = x->support;
        sense[ns].nocc = x->neg_support;
        sense[ns].docc = x->direct_support;
        sense[ns].force = x->force;
        sense[ns].cc = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r ? lp_confidence(&x->r, st->fw->k) : 0.0);
        sense[ns].r = x->r;
        sense[ns].has_r = x->has_r;
        sense[ns].pos = x->best_pos;
        sense[ns].uses = x->best_uses;
        ns++;
    }
    if (!ns) { lp_free(sense_ids); lp_free(sense); return; }

    reader_prefetch_direct(st->rd, sense_ids, (size_t)ns);
    lp_id *parts=lp_alloc((size_t)lx->np*sizeof *parts);

    if (ns > 0 && st->pg && can_spend_probes(st, 3)) {
        lp_rating *lex_r = calloc((size_t)ns, sizeof(lp_rating));
        int64_t *lex_m = calloc((size_t)ns, sizeof(int64_t));
        uint8_t *lex_has = calloc((size_t)ns, 1);
        standings_of_ids(st->pg, sense_ids, ns,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, lex_r, lex_m, lex_has);
        st->trips++; st->work.db_probes++;
        for (int i = 0; i < ns; i++) {
            if (!lex_has[i]) continue;
            /* The standing already sums games for this exact selection. */
            if (lx->has_usage && lex_m[i] > sense[i].uses) sense[i].uses = lex_m[i];
            double lc = lp_confidence(&lex_r[i], st->fw->k);
            sense[i].cc = sense[i].cc > 0.0 ? lp_cond_parallel(sense[i].cc, lc) : lc;
            if (!sense[i].has_r || lc > lp_confidence(&sense[i].r, st->fw->k)) {
                sense[i].r = lex_r[i];
                sense[i].has_r = 1;
                sense[i].cid = sense_ids[i];
            }
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx) {
                scx->force = lp_cond_parallel(scx->force, lp_cond_series(sense[i].force, lc));
                if (!scx->has_r || lc > lp_confidence(&scx->r, st->fw->k)) {
                    scx->r = lex_r[i]; scx->has_r = 1; scx->claim_id = sense_ids[i];
                }
                if (sense[i].cc > scx->chain_conf) scx->chain_conf = sense[i].cc;
                sense[i].force = scx->force;
            }
        }
        free(lex_r); free(lex_m); free(lex_has);
    }
    if (lx->has_usage && ns > 0 && st->pg) {
        typedef struct { double tot; int cnt; } LemmaUsage;
        lp_idmap *lu = lp_idmap_sized(sizeof(LemmaUsage));
        for (int i = 0; i < ns; i++) {
            size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
            if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
            bool fresh = false;
            LemmaUsage *m = lp_idmap_at(lu, lp_idmap_put(lu, &parts[0], &fresh));
            if (fresh) memset(m, 0, sizeof *m);
            m->cnt++;
            if (sense[i].uses > 0) m->tot += (double)sense[i].uses;
        }
        for (int i = 0; i < ns; i++) {
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx && sense[i].uses > scx->best_uses) scx->best_uses = sense[i].uses;
            size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
            if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
            int64_t sl = lp_idmap_find(lu, &parts[0]);
            if (sl < 0) continue;
            const LemmaUsage *m = lp_idmap_at(lu, (size_t)sl);
            if (m->tot > 0.0 && m->cnt > 1) {
                double share = ((double)(sense[i].uses > 0 ? sense[i].uses : 0) + 1.0) / (m->tot + (double)m->cnt);
                sense[i].force = lp_cond_series(sense[i].force, share);
                sense[i].cc = lp_cond_parallel(sense[i].cc, share);
                if (scx) scx->force = sense[i].force;
            }
        }
        lp_idmap_free(lu);
    }

    typedef struct { Bits b; double force; int64_t uses; double max_cc; } LangVote;
    lp_idmap *votes = lp_idmap_sized(sizeof(LangVote));
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
        if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
        const lp_id *lid = &parts[lx->lang];
        bool fresh = false;
        LangVote *lv = lp_idmap_at(votes, lp_idmap_put(votes, lid, &fresh));
        if (fresh) memset(lv, 0, sizeof *lv);
        for (int w = 0; w < MAXOCC / 64; w++) lv->b.w[w] |= sense[i].occ.w[w] | sense[i].nocc.w[w];
        if (sense[i].uses > 0) lv->uses += sense[i].uses;
        if (sense[i].cc > lv->max_cc) lv->max_cc = sense[i].cc;
        lv->force = lp_cond_parallel(lv->force, sense[i].force);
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
        for (size_t i = 0; i < nv; i++) {
            const LangVote *lv = lp_idmap_at(votes, i);
            if (bit_count_and(&lv->b, &lv->b) == best_cnt && lv->uses == best_uses &&
                lv->max_cc >= best_cc - 1e-6 && lv->force >= best_force - 1e-6) {
                lp_reserve((void **)&st->lang,&st->lang_cap,(size_t)st->nlang+1,sizeof *st->lang);
                st->lang[st->nlang++] = *lp_idmap_key(votes, i);
            }
        }
    }
    lp_idmap_free(votes);

    if (st->nlang > 0 && lx->neq > 0 && st->pg && can_spend_probes(st, 1)) {
        int base_nl = st->nlang;
        for (int k = 0; k < lx->neq; k++) {
            if (!require_probes(st,1)) break;
            int neq_h = 0;
            Hold *eh = holds_both_scoped(st->pg, st->lang, base_nl, &lx->eq[k],
                st->witness_scope, st->nwitness_scope, st->witness_scoped, &neq_h);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)neq_h;
            Ids eq_pts = { 0 };
            for (int r = 0; r < neq_h; r++) {
                int s_ = eh[r].src;
                if (s_ < 0 || s_ >= base_nl || !eh[r].claim || !eh[r].stood) continue;
                path_into(&eq_pts, lp_path_of(eh[r].path, (size_t)eh[r].path_len));
                int o = lp_tuple_other(eq_pts.v, eq_pts.n, &st->lang[s_]);
                if (o < 0) continue;
                int dup = 0;
                for (int y = 0; y < st->nlang && !dup; y++) dup = lp_id_eq(&st->lang[y], &eq_pts.v[o]);
                if (!dup) {
                    lp_reserve((void **)&st->lang,&st->lang_cap,(size_t)st->nlang+1,sizeof *st->lang);
                    st->lang[st->nlang++] = eq_pts.v[o];
                }
            }
            lp_vec_free(&eq_pts);
            holds_free(eh, neq_h);
        }
    }

    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
        if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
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
            /* Verify the incoming sense edge before the concept is
             * promoted. Allocating the concept may relocate the field. */
            lp_id origin[3] = {parts[0], lx->sense, sense_ids[i]}, joined;
            lp_id_compose(origin, 3, &joined);
            Bits coverage = {0};
            double confidence = 0.0;
            if (scx && lp_id_eq(&scx->evidence, &joined) &&
                bit_count_and(&scx->evidence_support, &st->open) > 0) {
                coverage = scx->evidence_support;
                confidence = scx->evidence_conf;
            }
            Cell *cx = cell(fd, &parts[lx->concept]);
            int covered = bit_count_and(&coverage, &st->open);
            int prior = bit_count_and(&cx->lexical_support, &st->open);
            if (confidence > 0.0 && (covered > prior || (covered == prior &&
                (confidence > cx->lexical_conf || (confidence == cx->lexical_conf &&
                 memcmp(joined.b, cx->origin_claim.b, sizeof joined.b) < 0))))) {
                cx->origin_claim = joined;
                cx->origin_sense = sense_ids[i];
                cx->lexical_support = coverage;
                cx->lexical_conf = confidence;
            }
            cx->layer = 0;
            cx->lateral_hop = 0;
            cx->inlang = 1;
            cx->force = lp_cond_parallel(cx->force, sense[i].force);
            if (sense[i].uses > cx->best_uses) cx->best_uses = sense[i].uses;
            if (sense[i].pos > 0 && (!cx->best_pos || sense[i].pos < cx->best_pos)) cx->best_pos = sense[i].pos;
            cx->routes[R_CLAIM]++;
            for (int w = 0; w < MAXOCC / 64; w++) {
                cx->support.w[w] |= sense[i].occ.w[w];
                cx->neg_support.w[w] |= sense[i].nocc.w[w];
                cx->direct_support.w[w] |= sense[i].docc.w[w];
            }
            if (sense[i].has_r && (!cx->has_r || sense[i].cc > cx->chain_conf)) {
                cx->r = sense[i].r;
                cx->has_r = 1;
                cx->via = sense_ids[i];
                cx->rel = lx->sense;
                cx->claim_id = sense[i].cid;
            }
            if (sense[i].cc > cx->chain_conf) cx->chain_conf = sense[i].cc;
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
                    double hw_w = sense[i].cc > 0.0 ? sense[i].cc : 1.0;
                    lp_reserve((void **)&ax->h, &ax->cap, (size_t)ax->n + 1, sizeof(Hop_));
                    ax->h[ax->n++] = (Hop_){ .to=parts[lx->concept], .entity=sense_ids[i],
                        .relation=lx->sense, .arity=(uint32_t)np, .position=(uint32_t)lx->concept, .w=hw_w };
                    if (ax->complete) lp_program_walk_index(ax);
                }
            }
        }
    }
    lp_free(parts); lp_free(sense_ids); lp_free(sense);
}

void state_free(State *st){
    if (!st) return;
    lp_free(st->lang);
    lp_vec_free(&st->disc);
    lp_vec_free(&st->traj);
    lp_vec_free(&st->pass);
    lp_vec_free(&st->emitted);
    lp_vec_free(&st->emitted_claims);
    lp_vec_free(&st->emitted_parts);
    for (size_t i=0; i<st->activities.n; i++) free(st->activities.v[i]);
    lp_vec_free(&st->activities);
    lp_idmap_free(st->occurrence_keys);
    lp_idmap_free(st->witness_positions);
    lp_idmap_free(st->forms);
    lp_idmap_free(st->internal_heads);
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
