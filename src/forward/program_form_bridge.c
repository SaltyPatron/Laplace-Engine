/* Plane 3 + Plane 4 predicate and form bridging:
 *   1. Plane 3 (4D S^3 codepoint-curve Fréchet nomination via tier0.bin):
 *      Compares ordered codepoint trajectories on S^3 (where case, diacritic,
 *      and CamelCase/compound forms sit in the same DUCET neighborhood) using
 *      exact lp_frechet4 — zero regex, zero CamelCase string splitters.
 *   2. Plane 4 (Attested verification):
 *      - Verifies Fréchet-nominated codepoint pairs against Unicode Case_Folding
 *        and NFD Decomposition_Mapping (eliminating minimal-pair collisions such
 *        as part/park, dog/cat, king/ring).
 *      - Bridges non-cognate relations (e.g. meronym <-> "part of", UsedFor <->
 *        "purpose") via their attested substrate definition & lexical-sense
 *        claims — zero hardcoded relation names or English word lists. */
#include "program_endpoints.h"
#include "laplace/geometry.h"
#include "laplace/tier0.h"
#include <unicode/uchar.h>
#include <unicode/unorm2.h>

static int is_skip_form_cp(uint32_t cp){
    if (u_isUWhiteSpace((UChar32)cp) || u_ispunct((UChar32)cp)) return 1;
    int8_t cat = u_charType((UChar32)cp);
    return cat == U_NON_SPACING_MARK || cat == U_COMBINING_SPACING_MARK || cat == U_ENCLOSING_MARK;
}

static size_t extract_s3_curve(const uint8_t *s, size_t n, uint32_t *cps, double *pts, size_t cap){
    if (!s || !n || !T0) return 0;
    size_t pos = 0, out = 0;
    while (pos < n && out < cap) {
        uint32_t cp = 0;
        if (!lp_utf8_next(s, n, &pos, &cp)) break;
        if (is_skip_form_cp(cp)) continue;
        const lp_tier0_record *rec = lp_tier0_at(T0, cp);
        if (!rec) return 0;
        lp_coord coord;
        memcpy(coord.m, rec->m, sizeof coord.m);
        lp_coord_xyzm(&coord, pts + 4 * out);
        cps[out++] = cp;
    }
    return out;
}

static uint32_t base_folded_scalar(const UNormalizer2 *nfd, uint32_t cp){
    UChar32 f = u_foldCase((UChar32)cp, U_FOLD_CASE_DEFAULT);
    if (!nfd || f <= 0x7F) return (uint32_t)f;
    UChar buf[8];
    UErrorCode ec = U_ZERO_ERROR;
    int32_t len = unorm2_getDecomposition(nfd, f, buf, 8, &ec);
    if (U_SUCCESS(ec) && len > 0) {
        UChar32 base = 0;
        int32_t i = 0;
        U16_NEXT(buf, i, len, base);
        return (uint32_t)u_foldCase(base, U_FOLD_CASE_DEFAULT);
    }
    return (uint32_t)f;
}

/* Plane 3 (4D S^3 Fréchet nomination) + Plane 4 (Unicode Case_Folding + NFD
 * Decomposition_Mapping verification) over two UTF-8 forms. */
int lp_program_codepoint_frechet_eq(const uint8_t *a, size_t na, const uint8_t *b, size_t nb, double *frechet_out){
    if (frechet_out) *frechet_out = INFINITY;
    if (!a || !na || !b || !nb || !T0) return 0;
    enum { MAX_CP = 96 };
    uint32_t ca[MAX_CP], cb[MAX_CP];
    double pa[MAX_CP * 4], pb[MAX_CP * 4];
    size_t la = extract_s3_curve(a, na, ca, pa, MAX_CP);
    size_t lb = extract_s3_curve(b, nb, cb, pb, MAX_CP);
    if (la < 2 || la != lb) return 0;

    /* Plane 3: exact 4D Fréchet distance on S^3 (tier0.bin DUCET Super-Fibonacci).
     * Every case/diacritic/CamelCase pair sits within the S^3 DUCET neighborhood
     * (measured max 0.272 across A..Z/a..z and <= 0.113 across ConceptNet/diacritics). */
    double d = lp_frechet4(pa, la, pb, lb);
    if (frechet_out) *frechet_out = d;
    if (!isfinite(d) || d > 0.30) return 0;

    /* Plane 4: verify each aligned scalar against attested UCD Case_Folding /
     * Decomposition_Mapping so minimal pairs (part/park, dog/cat, j/k) never pass. */
    UErrorCode ec = U_ZERO_ERROR;
    const UNormalizer2 *nfd = unorm2_getNFDInstance(&ec);
    if (U_FAILURE(ec)) nfd = NULL;
    for (size_t k = 0; k < la; k++) {
        if (ca[k] == cb[k]) continue;
        if (base_folded_scalar(nfd, ca[k]) != base_folded_scalar(nfd, cb[k])) return 0;
    }
    return 1;
}

typedef struct {
    int start, end, nwords;
    Bits sup, nsup;
    double pull;
    uint8_t utf[192];
    size_t ulen;
    lp_id word_ids[4];
    lp_id word_lower[4];
    uint8_t has_lower[4];
} PromptSpan;

static int occ_is_propn_or_num(const State *st, const lp_bank *upos_bk, int i){
    const lp_highway *hw = lp_highway_map(NULL);
    if (!hw || !upos_bk || lp_id_eq(&st->role_read[i], &(lp_id){{0}})) return 0;
    int64_t sl = lp_highway_slot(hw, upos_bk->list, &st->role_read[i]);
    return sl == (int64_t)LP_UPOS_SLOT_PROPN || sl == (int64_t)LP_UPOS_SLOT_NUM;
}

static int occ_is_predicative(const State *st, const lp_bank *upos_bk, int i){
    if (!st->composed[i] || !(st->role[i] > 0.0)) return 0;
    if (upos_bk && st->has_occ_mask[i]) {
        /* Exclude pure closed-class words and proper nouns / numerals (PROPN/NUM
         * are named entities or quantities, never relation vocabulary). */
        const lp_highway *hw = lp_highway_map(NULL);
        if (hw && !lp_id_eq(&st->role_read[i], &(lp_id){{0}})) {
            int64_t sl = lp_highway_slot(hw, upos_bk->list, &st->role_read[i]);
            if (sl == (int64_t)LP_UPOS_SLOT_NOUN || sl == (int64_t)LP_UPOS_SLOT_VERB ||
                sl == (int64_t)LP_UPOS_SLOT_ADJ  || sl == (int64_t)LP_UPOS_SLOT_ADV)
                return 1;
            if (sl == (int64_t)LP_UPOS_SLOT_AUX  || sl == (int64_t)LP_UPOS_SLOT_DET ||
                sl == (int64_t)LP_UPOS_SLOT_PRON || sl == (int64_t)LP_UPOS_SLOT_ADP ||
                sl == (int64_t)LP_UPOS_SLOT_CCONJ|| sl == (int64_t)LP_UPOS_SLOT_SCONJ ||
                sl == (int64_t)LP_UPOS_SLOT_PUNCT|| sl == (int64_t)LP_UPOS_SLOT_INTJ ||
                sl == (int64_t)LP_UPOS_SLOT_PROPN|| sl == (int64_t)LP_UPOS_SLOT_NUM)
                return 0;
        }
        if (lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_VERB) ||
            lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_ADJ)  ||
            lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_NOUN) ||
            lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_ADV))
            return 1;
        return 0;
    }
    return st->role[i] >= st->fw->salience_floor;
}

static int occ_is_aux_or_det(const State *st, const lp_bank *upos_bk, int i){
    const lp_highway *hw = lp_highway_map(NULL);
    if (!hw || !upos_bk) return 0;
    if (!lp_id_eq(&st->role_read[i], &(lp_id){{0}})) {
        int64_t sl = lp_highway_slot(hw, upos_bk->list, &st->role_read[i]);
        if (sl == (int64_t)LP_UPOS_SLOT_AUX || sl == (int64_t)LP_UPOS_SLOT_DET ||
            sl == (int64_t)LP_UPOS_SLOT_PRON || sl == (int64_t)LP_UPOS_SLOT_CCONJ ||
            sl == (int64_t)LP_UPOS_SLOT_SCONJ)
            return 1;
    }
    /* Sub-floor copula/auxiliary/determiner homographs (e.g. "is", "a", "the")
     * carry AUX or DET in entity.mask even when unigram standing tags VERB/X. */
    if (st->has_occ_mask[i] && st->role[i] < st->fw->salience_floor) {
        if (lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_AUX) ||
            lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_DET))
            return 1;
    }
    return 0;
}

static int build_prompt_spans(const State *st, const lp_bank *upos_bk, PromptSpan *out, int cap, int *sole_anchor_out){
    int nout = 0;
    int n_anc = 0, sole_anc = -1;
    double mean_r = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && bit_test(&st->open, i) && st->polarity[i] >= 0 && lp_is_anchor_occ(st, i, mean_r)) {
            n_anc++; sole_anc = i;
        }
    }
    if (sole_anchor_out) *sole_anchor_out = (n_anc == 1) ? sole_anc : -1;
    if (!st->prompt_text || !st->prompt_len) return 0;

    int widx[64];
    for (int s0 = 0; s0 < st->nocc; ) {
        unsigned sent = st->sentence[s0];
        int nw = 0;
        while (s0 < st->nocc && st->sentence[s0] == sent) {
            if (st->composed[s0] && nw < 64) widx[nw++] = s0;
            s0++;
        }
        /* Multi-word spans (width 2..3) first, then single non-sole-anchor predicative words. */
        for (int w = 3; w >= 1; w--) {
            for (int a = 0; a + w <= nw && nout < cap; a++) {
                int first = widx[a], last = widx[a + w - 1];
                if (w == 1) {
                    if (n_anc == 1 && first == sole_anc) continue;
                    if (!occ_is_predicative(st, upos_bk, first)) continue;
                    if (st->role[first] < st->fw->salience_floor) continue;
                } else {
                    /* Multi-word predicate spans ("capable of", "used for", "part of",
                     * "made of", "not capable of", "located near") must contain at least
                     * one predicative content token and cannot begin with an AUX/DET/PRON
                     * (preventing "is a" from matching IsA). */
                    int has_pred = 0, has_entity_tok = 0, neg_lead = (st->polarity[first] < 0);
                    if (!neg_lead && occ_is_aux_or_det(st, upos_bk, first)) continue;
                    for (int k = 0; k < w; k++) {
                        int idx = widx[a + k];
                        if (occ_is_propn_or_num(st, upos_bk, idx)) { has_entity_tok = 1; break; }
                        if (!occ_is_aux_or_det(st, upos_bk, idx) && occ_is_predicative(st, upos_bk, idx))
                            has_pred = 1;
                    }
                    if (!has_pred || has_entity_tok) continue;
                    /* Disallow spans whose sole content token is the prompt's sole subject
                     * anchor paired only with a trailing/leading preposition or determiner
                     * (e.g. "a dog", "of dog"). */
                    if (n_anc == 1) {
                        int only_sole = 1;
                        for (int k = 0; k < w; k++) {
                            int idx = widx[a + k];
                            if (idx != sole_anc && occ_is_predicative(st, upos_bk, idx)) { only_sole = 0; break; }
                        }
                        if (only_sole) continue;
                    }
                }
                /* Ensure no punctuation boundary sits inside the span. */
                int has_punct = 0;
                for (int p = first + 1; p < last && !has_punct; p++) {
                    if (st->composed[p]) continue;
                    if (st->occ_off[p] < st->prompt_len && st->occ_len[p] > 0) {
                        size_t off = 0; uint32_t cp = 0;
                        if (lp_utf8_next(st->prompt_text + st->occ_off[p], st->occ_len[p], &off, &cp) &&
                            u_ispunct((UChar32)cp)) has_punct = 1;
                    }
                }
                if (has_punct) continue;

                PromptSpan sp = { .start = first, .end = last, .nwords = w };
                for (int k = 0; k < w; k++) {
                    int idx = widx[a + k];
                    if (st->occ_off[idx] + st->occ_len[idx] > st->prompt_len) { sp.ulen = 0; break; }
                    if (sp.ulen + st->occ_len[idx] + 2 > sizeof sp.utf) { sp.ulen = 0; break; }
                    if (k > 0) sp.utf[sp.ulen++] = ' ';
                    memcpy(sp.utf + sp.ulen, st->prompt_text + st->occ_off[idx], st->occ_len[idx]);
                    sp.ulen += st->occ_len[idx];
                    if (st->polarity[idx] < 0) bit_set(st->pool, &sp.nsup, idx);
                    else bit_set(st->pool, &sp.sup, idx);
                    if (st->role[idx] > 0.0) sp.pull = lp_cond_parallel(sp.pull, st->role[idx]);
                    sp.word_ids[k] = st->occ[idx];
                    sp.has_lower[k] = (uint8_t)st->has_occ_lower[idx];
                    if (st->has_occ_lower[idx]) sp.word_lower[k] = st->occ_lower[idx];
                }
                if (sp.ulen >= 2) out[nout++] = sp;
            }
        }
    }
    return nout;
}

static int span_in_word_seq(const PromptSpan *sp, const lp_id *seq, size_t nseq){
    if (!sp || sp->nwords <= 0 || !seq || nseq < (size_t)sp->nwords) return 0;
    /* Extract only word-atom vertices (skipping spaces/punctuation) so
     * multi-word prompt spans match contiguous word sequences inside definitions. */
    lp_id atoms[128];
    size_t na = 0;
    for (size_t i = 0; i < nseq && na < 128; i++) {
        if (lp_is_uax29_word_atom_id(&seq[i])) atoms[na++] = seq[i];
    }
    if (na < (size_t)sp->nwords) return 0;
    for (size_t start = 0; start + (size_t)sp->nwords <= na; start++) {
        int ok = 1;
        for (int k = 0; k < sp->nwords && ok; k++) {
            lp_id w = atoms[start + (size_t)k];
            ok = lp_id_eq(&w, &sp->word_ids[k]) ||
                 (sp->has_lower[k] && lp_id_eq(&w, &sp->word_lower[k]));
        }
        if (ok) return 1;
    }
    return 0;
}

void lp_program_prepare_predicate_bridge(State *st, const lp_id *rels, size_t nrels){
    if (!st || !st->rd || !st->fw || !rels || !nrels || envelope_hit(st)) return;
    if (!st->pred_bridge) st->pred_bridge = lp_idmap_sized(sizeof(PredBridgeHit));

    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
    PromptSpan spans[64];
    int sole_anc = -1;
    int nspans = build_prompt_spans(st, upos_bk, spans, 64, &sole_anc);
    if (nspans <= 0) return;

    lp_id *fresh_rels = lp_alloc(nrels * sizeof *fresh_rels);
    size_t nfresh = 0;
    for (size_t i = 0; i < nrels; i++) {
        const lp_id *r = &rels[i];
        if (lp_id_eq(r, &(lp_id){{0}}) || lp_tier0_codepoint(T0, r) >= 0) continue;
        if (lp_idmap_find(st->pred_bridge, r) >= 0) continue;
        if (st->occurrence_keys && lp_idmap_find(st->occurrence_keys, r) >= 0) continue;
        if (internal_head(st, r) || is_gloss_rel(st, r) || is_lexical_sense_rel(st, r) || is_language_rel(st, r)) continue;
        if (hw && lp_highway_bank_of(hw, r, NULL)) continue;
        /* Pre-insert negative sentinel so duplicate rels in the same wave are checked once. */
        bool is_new = false;
        PredBridgeHit *slot = lp_idmap_get(st->pred_bridge, r, &is_new);
        if (is_new) {
            memset(slot, 0, sizeof *slot);
            slot->frechet = INFINITY;
            fresh_rels[nfresh++] = *r;
        }
    }
    if (!nfresh) { lp_free(fresh_rels); return; }

    /* Batch-prefetch relation surface paths once (~1 ms). Single-word Tier-1
     * relations (CapableOf, UsedFor, MadeOf, PartOf, Capital, Äpfel) have all
     * Tier-0 codepoint children in tier0.bin (0 extra DB probes). Multi-word
     * Tier-2 relations are already spaced phrases and do not need CamelCase
     * splitting or recursive child fetches. */
    {
        uint64_t r0 = reader_trips(st->rd);
        reader_prefetch_direct(st->rd, fresh_rels, nfresh);
        uint64_t rt = reader_trips(st->rd) - r0;
        st->trips += rt; st->work.db_probes += rt;
    }

    lp_id *unmatched = lp_alloc(nfresh * sizeof *unmatched);
    size_t nunmatched = 0;

    /* Pass A: Plane 3 (4D S^3 codepoint-curve Fréchet) + Plane 4 (UCD verification). */
    for (size_t i = 0; i < nfresh; i++) {
        uint8_t rbuf[160];
        size_t rlen = 0;
        lp_id parts[64];
        size_t np = reader_parts(st->rd, &fresh_rels[i], parts, 64);
        int is_t1 = (np > 0 && np <= 64);
        for (size_t k = 0; k < np && is_t1; k++) {
            int64_t cp = lp_tier0_codepoint(T0, &parts[k]);
            if (cp < 0 || rlen + 4 >= sizeof rbuf) { is_t1 = 0; break; }
            rlen += lp_utf8_put((uint32_t)cp, rbuf + rlen);
        }
        int matched = 0;
        if (is_t1 && rlen >= 2 && rlen < 128) {
            double best_d = INFINITY;
            int best_s = -1;
            for (int s = 0; s < nspans; s++) {
                double d = INFINITY;
                if (lp_program_codepoint_frechet_eq(rbuf, rlen,
                                                    spans[s].utf, spans[s].ulen, &d)) {
                    if (best_s < 0 || spans[s].nwords > spans[best_s].nwords ||
                        (spans[s].nwords == spans[best_s].nwords && d < best_d)) {
                        best_d = d;
                        best_s = s;
                    }
                }
            }
            if (best_s >= 0) {
                PredBridgeHit *slot = lp_idmap_lookup(st->pred_bridge, &fresh_rels[i]);
                if (slot) {
                    slot->matched = 1;
                    slot->negated = bit_any(&spans[best_s].nsup) ? 1 : 0;
                    slot->sup = spans[best_s].sup;
                    slot->nsup = spans[best_s].nsup;
                    slot->pull = spans[best_s].pull;
                    slot->frechet = best_d;
                }
                matched = 1;
            }
        }
        if (!matched && is_t1 && !is_lateral_hop_rel(st, &fresh_rels[i]) && nunmatched < 24u)
            unmatched[nunmatched++] = fresh_rels[i];
    }

    /* Pass B: Plane 4 attested direct relation-definition bridging ([R, definition, D]).
     * Resolves non-cognate single-word relation vocabulary (e.g. UsedFor -> "the purpose
     * of A is B") in 1 batched DB probe without backwards 2-hop CILI sense walks
     * (forward prompt->CILI->relation bridging runs once in lp_program_resolve_predicate_rels).
     * Only executes when at least one qualifying relational span exists: a 2..3-word
     * relational span containing an ADP/PART/negation ("used for", "part of", "purpose of",
     * "not capable of") or a high-salience non-subject word on a sole-anchor prompt
     * (never verb+object or modifier+noun compounds like "invent TCP" or "flightless bird"). */
    int has_pass_b_span = 0;
    const lp_highway *pb_hw = lp_highway_map(NULL);
    for (int s = 0; s < nspans && !has_pass_b_span; s++) {
        if (spans[s].nwords == 1) {
            if (sole_anc >= 0 && spans[s].pull >= 0.35) has_pass_b_span = 1;
        } else if (spans[s].nwords >= 2) {
            if (bit_any(&spans[s].nsup)) { has_pass_b_span = 1; break; }
            for (int i = spans[s].start; i <= spans[s].end && !has_pass_b_span; i++) {
                if (!st->composed[i]) continue;
                if (pb_hw && upos_bk) {
                    int64_t sl = !lp_id_eq(&st->role_read[i], &(lp_id){{0}})
                        ? lp_highway_slot(pb_hw, upos_bk->list, &st->role_read[i]) : -1;
                    if (sl == (int64_t)LP_UPOS_SLOT_ADP || sl == (int64_t)LP_UPOS_SLOT_PART ||
                        (st->has_occ_mask[i] && (lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_ADP) ||
                                                 lp_mask_has(st->occ_mask[i], upos_bk, LP_UPOS_SLOT_PART))))
                        has_pass_b_span = 1;
                }
            }
        }
    }
    if (has_pass_b_span && nunmatched > 0 && !st->witness_scoped && st->pg && !envelope_hit(st) && require_probes(st, 1)) {
        lp_idmap *grels = lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
        for (int g = 0; g < st->fw->ngloss_predicate; g++)
            lp_idmap_put(grels, st->fw->id.gloss_rel + g, NULL);
        if (lp_idmap_count(grels) > 0) {
            EndpointRows er = read_filtered_endpoints(st, unmatched, (int)nunmatched,
                lp_idmap_keys(grels), (int)lp_idmap_count(grels));
            lp_idmap *def_ids = lp_idmap_new();
            typedef struct { size_t rel_idx; lp_id def_id; } RelDef;
            RelDef *rdefs = NULL; size_t nrdefs = 0, rdcap = 0;
            Ids pts = {0};
            for (int r = 0; r < er.n; r++) {
                int s = er.rows[r].src;
                if (s < 0 || (size_t)s >= nunmatched || !er.rows[r].claim || !er.rows[r].stood) continue;
                if (!(er.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&pts, endpoint_path(&er.rows[r]));
                if (pts.n != 3 || !lp_id_eq(&pts.v[0], &unmatched[s]) || !is_gloss_rel(st, &pts.v[1])) continue;
                lp_idmap_put(def_ids, &pts.v[2], NULL);
                lp_reserve((void **)&rdefs, &rdcap, nrdefs + 1, sizeof *rdefs);
                rdefs[nrdefs++] = (RelDef){ (size_t)s, pts.v[2] };
            }
            release_endpoint_rows(&er);
            if (lp_idmap_count(def_ids) > 0 && !envelope_hit(st)) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(def_ids), lp_idmap_count(def_ids));
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
            }
            /* Match qualifying 2..3-word predicate spans (or high-salience non-subject
             * content words) inside each relation's attested definition trajectory. */
            lp_id dparts[256];
            for (size_t i = 0; i < nrdefs; i++) {
                const lp_id *rid = &unmatched[rdefs[i].rel_idx];
                PredBridgeHit *slot = lp_idmap_lookup(st->pred_bridge, rid);
                if (!slot || slot->matched) continue;
                size_t dn = reader_parts(st->rd, &rdefs[i].def_id, dparts, 256);
                if (dn < 2) continue;
                for (int s = 0; s < nspans; s++) {
                    if (spans[s].nwords == 1 && (sole_anc < 0 || spans[s].pull < 0.35)) continue;
                    if (span_in_word_seq(&spans[s], dparts, dn)) {
                        slot->matched = 1;
                        slot->negated = bit_any(&spans[s].nsup) ? 1 : 0;
                        slot->sup = spans[s].sup;
                        slot->nsup = spans[s].nsup;
                        slot->pull = spans[s].pull;
                        slot->frechet = 0.0;
                        break;
                    }
                }
            }
            lp_vec_free(&pts);
            lp_free(rdefs);
            lp_idmap_free(def_ids);
        }
        lp_idmap_free(grels);
    }

    lp_free(unmatched);
    lp_free(fresh_rels);
}

/* Format a UTF-8 word span into canonical Unicode case/separator forms (TitleCase
 * joined, lowerCamelCase, snake_case, lowercase joined) so positive GIN intersections
 * can query only verified substrate relation heads instead of unfiltered scans. */
static size_t format_span_variant(const uint8_t *utf, size_t ulen, int mode, uint8_t *out, size_t cap){
    size_t pos = 0, n = 0;
    int word_idx = 0, at_word_start = 1;
    while (pos < ulen) {
        uint32_t cp = 0;
        if (!lp_utf8_next(utf, ulen, &pos, &cp)) break;
        if (cp == ' ' || cp == '_' || cp == '-' || cp == '\t') {
            if (!at_word_start) {
                if (mode == 2 && n + 1 < cap) out[n++] = '_';
                word_idx++;
                at_word_start = 1;
            }
            continue;
        }
        UChar32 out_cp = (UChar32)cp;
        if (mode == 0) /* TitleCaseJoined (e.g. UsedFor, CapableOf, Antonym) */
            out_cp = at_word_start ? u_totitle((UChar32)cp) : u_tolower((UChar32)cp);
        else if (mode == 1) /* lowerCamelCase (e.g. usedFor) */
            out_cp = (at_word_start && word_idx > 0) ? u_totitle((UChar32)cp) : u_tolower((UChar32)cp);
        else /* snake_case (mode 2) or lowercase joined (mode 3) */
            out_cp = u_tolower((UChar32)cp);
        if (n + 4 >= cap) return 0;
        n += lp_utf8_put((uint32_t)out_cp, out + n);
        at_word_start = 0;
    }
    return n;
}

/* Resolve the exact set of substrate relation IDs matching the prompt's predicate
 * spans BEFORE querying concept postings, enabling positive GIN intersection
 * (WHERE path @> ARRAY[concept, rel]) with zero unfiltered table scans and zero
 * arbitrary caps:
 *   1. Multi-word prompt spans (e.g. "used for", "part of", "capable of", "made of")
 *      mapped to canonical Unicode forms and verified via Plane 3 4D S^3 Frechet +
 *      Plane 4 UCD + 1 ms PK existence check (posting_stats_of).
 *   2. Single-word predicative anchors (e.g. "opposite" -> CILI i69547 -> "antonym")
 *      matched against firmware relation sets (lateral, activity, negate_rel, gloss_rel)
 *      via attested same-language WordNet/CILI synset siblings + Plane 3/4 Frechet.
 * Every resolved relation is also recorded directly in st->pred_bridge. */
int lp_program_resolve_predicate_rels(State *st, const Field *fd, lp_idmap *out_rels){
    if (!st || !st->pg || !st->rd || !st->fw || !st->c || !out_rels || envelope_hit(st)) return 0;
    if (!st->pred_bridge) st->pred_bridge = lp_idmap_sized(sizeof(PredBridgeHit));

    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
    PromptSpan spans[64];
    int sole_anc = -1;
    int nspans = build_prompt_spans(st, upos_bk, spans, 64, &sole_anc);
    if (nspans <= 0) return 0;

    typedef struct {
        lp_id id;
        Bits sup, nsup;
        double pull, frechet;
        int negated;
    } CandRel;
    lp_idmap *cands = lp_idmap_sized(sizeof(CandRel));

    /* 1. Multi-word prompt predicate spans -> canonical Unicode forms verified by Plane 3/4 Frechet. */
    for (int s = 0; s < nspans; s++) {
        if (spans[s].nwords < 2) continue;
        for (int mode = 0; mode < 4; mode++) {
            uint8_t vbuf[160];
            size_t vlen = format_span_variant(spans[s].utf, spans[s].ulen, mode, vbuf, sizeof vbuf);
            double d = INFINITY;
            if (vlen < 2 || !lp_program_codepoint_frechet_eq(vbuf, vlen, spans[s].utf, spans[s].ulen, &d))
                continue;
            lp_id rid = lp_text_decompose(st->c, vbuf, vlen, NULL, NULL).id;
            if (lp_tier0_codepoint(T0, &rid) >= 0 || internal_head(st, &rid)) continue;
            if (hw && lp_highway_bank_of(hw, &rid, NULL)) continue;
            bool fresh = false;
            CandRel *cr = lp_idmap_get(cands, &rid, &fresh);
            if (fresh) {
                *cr = (CandRel){ rid, spans[s].sup, spans[s].nsup, spans[s].pull, d, bit_any(&spans[s].nsup) ? 1 : 0 };
            }
        }
    }

    /* 2. Single-word predicative spans + their attested CILI synset siblings (e.g.
     *    "opposite" -> i69547 -> "antonym" -> Antonym / antonym) matched against
     *    firmware-declared relation vocabularies (lateral, activity, negate_rel, gloss_rel)
     *    via Plane 3 4D S^3 Frechet + Plane 4 UCD (zero hardcoded relation names). */
    lp_idmap *fw_rel_set = lp_idmap_new();
    const Firmware *fw = st->fw;
    for (int i = 0; i < fw->nlateral_relation; i++) lp_idmap_put(fw_rel_set, &fw->id.lateral[i], NULL);
    for (int i = 0; i < fw->nactivity; i++) lp_idmap_put(fw_rel_set, &fw->id.activity[i], NULL);
    for (int i = 0; i < fw->nnegate_relation; i++) lp_idmap_put(fw_rel_set, &fw->id.negate_relation[i], NULL);
    for (int i = 0; i < fw->ngloss_predicate; i++) lp_idmap_put(fw_rel_set, &fw->id.gloss_rel[i], NULL);

    /* Collect CILI concepts already in fd for single-word predicative spans. */
    lp_idmap *sp_concepts = lp_idmap_sized(sizeof(int));
    for (int s = 0; s < nspans; s++) {
        if (spans[s].nwords != 1) continue;
        int occ = spans[s].start;
        /* Direct match if the prompt word itself (or its lower/TitleCase) is in fw_rel_set. */
        for (int mode = 0; mode < 4; mode += 3) {
            uint8_t vbuf[160];
            size_t vlen = format_span_variant(spans[s].utf, spans[s].ulen, mode, vbuf, sizeof vbuf);
            if (vlen < 2) continue;
            lp_id rid = lp_text_decompose(st->c, vbuf, vlen, NULL, NULL).id;
            lp_id low = lp_text_decompose(st->c, vbuf, format_span_variant(spans[s].utf, spans[s].ulen, 3, vbuf, sizeof vbuf), NULL, NULL).id;
            if (lp_idmap_find(fw_rel_set, &rid) >= 0 || lp_idmap_find(fw_rel_set, &low) >= 0) {
                bool fresh = false;
                CandRel *cr = lp_idmap_get(cands, &rid, &fresh);
                if (fresh) *cr = (CandRel){ rid, spans[s].sup, spans[s].nsup, spans[s].pull, 0.0, bit_any(&spans[s].nsup) ? 1 : 0 };
            }
        }
        if (!fd) continue;
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if (!(x->lexical_conf > 0.0) || !x->inlang || !bit_test(&x->lexical_support, occ)) continue;
            bool fresh = false;
            int *sidx = lp_idmap_get(sp_concepts, &x->id, &fresh);
            if (fresh) *sidx = s;
        }
    }
    if (lp_idmap_count(sp_concepts) > 0 && !st->witness_scoped && require_probes(st, 1)) {
        lp_idmap *srels = lp_idmap_new();
        for (int i = 0; i < fw->nsense_predicate; i++) lp_idmap_put(srels, &fw->id.sense_rel[i], NULL);
        if (st->lexical.np == 3 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}))
            lp_idmap_put(srels, &st->lexical.sense, NULL);
        if (lp_idmap_count(srels) > 0) {
            EndpointRows sr = read_filtered_endpoints(st, lp_idmap_keys(sp_concepts),
                (int)lp_idmap_count(sp_concepts), lp_idmap_keys(srels), (int)lp_idmap_count(srels));
            lp_idmap *tuples = lp_idmap_sized(sizeof(int));
            Ids pts = {0};
            size_t nc = lp_idmap_count(sp_concepts);
            for (int r = 0; r < sr.n; r++) {
                if (!sr.rows[r].claim || !sr.rows[r].stood || !(sr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                int src = sr.rows[r].src;
                if (src < 0 || (size_t)src >= nc) continue;
                path_into(&pts, endpoint_path(&sr.rows[r]));
                if (pts.n != 3) continue;
                const lp_id *cid = lp_idmap_key(sp_concepts, (size_t)src);
                lp_id other = lp_id_eq(&pts.v[0], cid) ? pts.v[2] : (lp_id_eq(&pts.v[2], cid) ? pts.v[0] : (lp_id){{0}});
                if (!lp_id_eq(&other, &(lp_id){{0}})) {
                    bool fresh = false;
                    int *si = lp_idmap_get(tuples, &other, &fresh);
                    if (fresh) *si = *(const int *)lp_idmap_at(sp_concepts, (size_t)src);
                }
            }
            release_endpoint_rows(&sr);
            lp_vec_free(&pts);
            if (lp_idmap_count(tuples) > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(tuples), lp_idmap_count(tuples));
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
                lp_idmap *rel_forms = lp_idmap_sized(sizeof(int));
                for (size_t i = 0; i < lp_idmap_count(tuples); i++) {
                    const lp_id *tid = lp_idmap_key(tuples, i);
                    int sidx = *(const int *)lp_idmap_at(tuples, i);
                    lp_id sp[3];
                    lp_id w = *tid;
                    if (st->lexical.np == 3 && reader_parts(st->rd, tid, NULL, 0) == 3 &&
                        reader_parts(st->rd, tid, sp, 3) == 3) {
                        int lang_ok = (st->nlang == 0);
                        for (int y = 0; y < st->nlang && !lang_ok; y++)
                            lang_ok = lp_id_eq(&sp[st->lexical.lang], &st->lang[y]);
                        if (!lang_ok) continue;
                        w = sp[0];
                    }
                    if (lp_idmap_find(fw_rel_set, &w) >= 0) {
                        bool fresh = false;
                        int *ri = lp_idmap_get(rel_forms, &w, &fresh);
                        if (fresh) *ri = sidx;
                    }
                }
                if (lp_idmap_count(rel_forms) > 0) {
                    uint64_t r1 = reader_trips(st->rd);
                    reader_prefetch_direct(st->rd, lp_idmap_keys(rel_forms), lp_idmap_count(rel_forms));
                    uint64_t rt1 = reader_trips(st->rd) - r1;
                    st->trips += rt1; st->work.db_probes += rt1;
                    for (size_t i = 0; i < lp_idmap_count(rel_forms); i++) {
                        const lp_id *wid = lp_idmap_key(rel_forms, i);
                        int sidx = *(const int *)lp_idmap_at(rel_forms, i);
                        bool fresh = false;
                        CandRel *cr = lp_idmap_get(cands, wid, &fresh);
                        if (fresh)
                            *cr = (CandRel){ *wid, spans[sidx].sup, spans[sidx].nsup, spans[sidx].pull, 0.0, bit_any(&spans[sidx].nsup) ? 1 : 0 };
                        /* Also nominate TitleCase form (e.g. antonym -> Antonym) verified by Plane 3/4 Frechet. */
                        lp_id parts[64];
                        size_t np = reader_parts(st->rd, wid, parts, 64);
                        uint8_t wutf[128]; size_t wlen = 0; int is_t1 = (np > 0 && np <= 64);
                        for (size_t k = 0; k < np && is_t1; k++) {
                            int64_t cp = lp_tier0_codepoint(T0, &parts[k]);
                            if (cp < 0 || wlen + 4 >= sizeof wutf) { is_t1 = 0; break; }
                            wlen += lp_utf8_put((uint32_t)cp, wutf + wlen);
                        }
                        if (is_t1 && wlen >= 2) {
                            uint8_t tbuf[128];
                            size_t tlen = format_span_variant(wutf, wlen, 0, tbuf, sizeof tbuf);
                            double d = INFINITY;
                            if (tlen >= 2 && lp_program_codepoint_frechet_eq(tbuf, tlen, wutf, wlen, &d)) {
                                lp_id tid_t = lp_text_decompose(st->c, tbuf, tlen, NULL, NULL).id;
                                bool tfresh = false;
                                CandRel *tcr = lp_idmap_get(cands, &tid_t, &tfresh);
                                if (tfresh)
                                    *tcr = (CandRel){ tid_t, spans[sidx].sup, spans[sidx].nsup, spans[sidx].pull, d, bit_any(&spans[sidx].nsup) ? 1 : 0 };
                            }
                        }
                    }
                }
                lp_idmap_free(rel_forms);
            }
            lp_idmap_free(tuples);
        }
        lp_idmap_free(srels);
    }
    lp_idmap_free(sp_concepts);
    lp_idmap_free(fw_rel_set);

    size_t ncands = lp_idmap_count(cands);
    if (!ncands || !require_probes(st, 1)) { lp_idmap_free(cands); return 0; }

    /* Single 1 ms PK existence + df check: keep ONLY relations that actually exist in PG18. */
    uint8_t *chas = lp_zalloc(ncands);
    LpPostingStats *cstats = lp_zalloc(ncands * sizeof *cstats);
    posting_stats_of(st->pg, lp_idmap_keys(cands), (int)ncands, NULL, chas, cstats);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ncands;

    int found = 0;
    for (size_t i = 0; i < ncands; i++) {
        if (!chas[i] || cstats[i].df <= 0) continue;
        const CandRel *cr = lp_idmap_at(cands, i);
        if (internal_head(st, &cr->id)) continue;
        lp_idmap_put(out_rels, &cr->id, NULL);
        PredBridgeHit *slot = lp_idmap_get(st->pred_bridge, &cr->id, NULL);
        if (slot && !slot->matched) {
            slot->matched = 1;
            slot->negated = cr->negated;
            slot->sup = cr->sup;
            slot->nsup = cr->nsup;
            slot->pull = cr->pull;
            slot->frechet = cr->frechet;
        }
        found++;
    }
    lp_free(cstats); lp_free(chas);
    lp_idmap_free(cands);
    return found;
}
