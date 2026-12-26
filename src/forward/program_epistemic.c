/* Epistemic perspective binding (SELF via UD Person=2/Person=1) and
 * CILI-bound provenance_reading backed by lp_provenance_of().
 *
 * Enforces four structural invariants:
 *   1. Clause-structure gating: provenance_reading fires ONLY on an embedded
 *      proposition / clausal complement (ccomp with >= 1 embedded predicate),
 *      never on bare direct objects such as "Do you know Python?" or
 *      "Do you know the capital of France?".
 *   2. Embedded claim resolution: substitutes addressee deixis -> SELF,
 *      resolves embedded anchor pairs (both direct entity claims and CILI
 *      concept / attested gloss claims across active & passive order), and
 *      requires coverage of both disjoint core entity anchors so false
 *      propositions about real entities (e.g. "capital of France is London")
 *      honestly abstain rather than matching partial facts.
 *   3. Witness-class authority ordering: sorts returned provenance strictly by
 *      witness trust class (curated/operator >> session turns) and canonical ID,
 *      never allowing session turns to masquerade as curated witnesses.
 *   4. Firmware-anchored realization: formats witness/standing/verdict output
 *      through firmware-declared provenance_predicate labels and canonical
 *      LP_SQL_WITNESSES_NAMED display names (zero hardcoded English templates
 *      or trigger word lists in C). */
#include "program_internal.h"
#include "program_evidence.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int occ_has_upos(const State *st, int i, uint32_t slot){
    if (i < 0 || i >= st->nocc || !st->has_occ_mask[i]) return 0;
    return ((st->occ_mask[i] >> (8u + slot)) & 1ull) != 0;
}

static int occ_dominant_upos(const State *st, const lp_highway *hw, int i, uint32_t slot){
    if (!hw || i < 0 || i >= st->nocc || lp_id_eq(&st->role_read[i], &(lp_id){{0}})) return 0;
    const lp_bank *upos = lp_highway_bank(hw, "upos");
    if (!upos || !upos->list) return 0;
    return lp_highway_slot(hw, upos->list, &st->role_read[i]) == (int64_t)slot;
}

typedef struct {
    int    occ_start;
    int    occ_end;
    int    is_self_sub;
    int    is_verb_only;
    lp_id  id;
    lp_id  alt_id;
    int    has_alt;
    double salience;
} EmbAnchor;

static int anchors_disjoint(const EmbAnchor *a, const EmbAnchor *b){
    return a->occ_end < b->occ_start || b->occ_end < a->occ_start;
}

typedef struct {
    lp_id  trunk;
    lp_id  lineage;
    int    has_lineage;
    double trust;
    double games;
    double score;
} UniqueWitness;

static int cmp_witness_desc(const void *a, const void *b){
    const UniqueWitness *x = a, *y = b;
    if (x->trust != y->trust) return x->trust > y->trust ? -1 : 1;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    return memcmp(&x->trunk, &y->trunk, sizeof(lp_id));
}

/* Resolve registered witness display names via the canonical LP_SQL_WITNESSES_NAMED
 * contract without realizing corpus trunks. */
static lp_idmap *load_witness_names(PGconn *pg){
    lp_idmap *map = lp_idmap_sized(sizeof(char *));
    if (!pg) return map;
    Args wa = { 0 };
    PGresult *wq = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &wa, NULL, 0);
    args_free(&wa);
    if (!wq) return map;
    for (int r = 0; r < PQntuples(wq); r++) {
        const lp_id *wid = col_id(wq, r, 0);
        const char *wname = PQgetisnull(wq, r, 4) ? NULL : PQgetvalue(wq, r, 4);
        if (!wname || !*wname) continue;
        bool fresh = false;
        char **slot = lp_idmap_get(map, wid, &fresh);
        if (fresh) *slot = strdup(wname);
    }
    PQclear(wq);
    return map;
}

static void free_witness_names(lp_idmap *map){
    if (!map) return;
    size_t n = lp_idmap_count(map);
    for (size_t i = 0; i < n; i++) {
        char **slot = lp_idmap_at(map, i);
        if (slot && *slot) free(*slot);
    }
    lp_idmap_free(map);
}

static char *witness_label_for(const lp_idmap *wmap, const lp_id *trunk){
    if (wmap && trunk) {
        char **slot = lp_idmap_lookup((lp_idmap *)wmap, trunk);
        if (slot && *slot && **slot) return strdup(*slot);
    }
    char *hex = malloc(33);
    if (hex) lp_id_hex(trunk, hex);
    return hex;
}

/* Check whether a non-auxiliary lexical verb occurrence maps (directly or via
 * its UD lemma) to a CILI concept declared in fw->provenance_reading_id[]. */
static int find_epistemic_occ(State *st, const Field *fd, int *ep_occ_out, lp_id *ep_cili_out){
    const Firmware *fw = st->fw;
    if (!fw || !fw->nprovenance_reading || !st->pg || !st->rd) return 0;

    /* 1. Fast path: check cells already populated in Field by LP_OP_COUPLE. */
    const lp_highway *hw = lp_highway_map(NULL);
    if (fd && fd->m) {
        for (int j = 0; j < fw->nprovenance_reading; j++) {
            const Cell *cx = cell_find(fd, &fw->provenance_reading_id[j]);
            if (!cx || !(cx->lexical_conf > 0.0) || !bit_any(&cx->lexical_support)) continue;
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_AUX)) continue;
                if (!occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_VERB)) continue;
                if (bit_test(&cx->lexical_support, i)) {
                    *ep_occ_out = i;
                    *ep_cili_out = fw->provenance_reading_id[j];
                    return 1;
                }
            }
        }
    }

    /* 2. Batched lexical-sense & lemma resolution for verbal occurrences that
     *    were query-conditioned deferred or inflected (e.g. "told" -> "tell").
     *    Zero-probe local fast guard: only query PG if a candidate verb is
     *    actually followed in the same sentence by >= 2 composed tokens
     *    containing an embedded clause predicate (AUX or VERB). */
    if (!st->lexical.np || lp_id_eq(&st->lexical.sense, &(lp_id){{0}})) return 0;
    lp_id *vkeys = lp_alloc((size_t)(st->nocc * 2 + 1) * sizeof *vkeys);
    int *vocc = lp_alloc((size_t)(st->nocc * 2 + 1) * sizeof *vocc);
    int nv = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_AUX)) continue;
        if (!occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_VERB)) continue;
        int aft_comp = 0, aft_pred = 0;
        for (int k = i + 1; k < st->nocc && st->sentence[k] == st->sentence[i]; k++) {
            if (!st->composed[k]) continue;
            aft_comp++;
            if (occ_has_upos(st, k, LP_UPOS_SLOT_AUX) || occ_has_upos(st, k, LP_UPOS_SLOT_VERB)) aft_pred++;
        }
        if (aft_comp < 2 || aft_pred < 1) continue;
        vkeys[nv] = st->occ[i]; vocc[nv++] = i;
        if (st->has_occ_lower[i] && !lp_id_eq(&st->occ_lower[i], &st->occ[i])) {
            vkeys[nv] = st->occ_lower[i]; vocc[nv++] = i;
        }
    }
    if (!nv) { lp_free(vocc); lp_free(vkeys); return 0; }

    /* Expand UD lemmas ([word, lemma, base]) in one batched probe so inflected
     * forms ("told", "knew", "proven") map cleanly to their CILI synsets. */
    lp_id *all_forms = lp_alloc((size_t)(nv * 4 + 8) * sizeof *all_forms);
    int *all_occ = lp_alloc((size_t)(nv * 4 + 8) * sizeof *all_occ);
    int nf = 0;
    for (int i = 0; i < nv; i++) { all_forms[nf] = vkeys[i]; all_occ[nf++] = vocc[i]; }

    if (fw->nframe >= FB_LEMMA + 1 && !lp_id_eq(&fw->id.frame[FB_LEMMA], &(lp_id){{0}}) && require_probes(st, 1)) {
        int nl = 0;
        const lp_id *wscope = NULL; int nwscope = 0, is_scoped = 0;
        lp_morph_scope(st, &wscope, &nwscope, &is_scoped);
        Hold *lh = holds_relations_scoped(st->pg, vkeys, nv, &fw->id.frame[FB_LEMMA],
                                          wscope, nwscope, is_scoped, &nl);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nl;
        for (int r = 0; r < nl && nf < nv * 4; r++) {
            int s = lh[r].src;
            if (s < 0 || s >= nv || !lh[r].claim || !lh[r].stood || !(lh[r].r.rating > LP_GLICKO_RATING)) continue;
            lp_path lp = lp_path_of(lh[r].path, (size_t)lh[r].path_len);
            if (lp.n != 3) continue;
            lp_id w0 = lp_path_id(lp, 0), w1 = lp_path_id(lp, 1), w2 = lp_path_id(lp, 2);
            if (!lp_id_eq(&w0, &vkeys[s]) || !lp_id_eq(&w1, &fw->id.frame[FB_LEMMA])) continue;
            int dup = 0;
            for (int k = 0; k < nf && !dup; k++) dup = (all_occ[k] == vocc[s] && lp_id_eq(&all_forms[k], &w2));
            if (!dup) { all_forms[nf] = w2; all_occ[nf++] = vocc[s]; }
        }
        holds_free(lh, nl);
    }
    lp_free(vocc); lp_free(vkeys);

    int found = 0;
    if (nf > 0 && require_probes(st, 1)) {
        int nhs = 0;
        Hold *hs = holds_relations_scoped(st->pg, all_forms, nf, &st->lexical.sense,
                                          st->witness_scope, st->nwitness_scope, st->witness_scoped, &nhs);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nhs;
        if (nhs > 0) {
            lp_id *senses = lp_alloc((size_t)nhs * sizeof *senses);
            int *s_occ = lp_alloc((size_t)nhs * sizeof *s_occ);
            int ns = 0;
            for (int r = 0; r < nhs; r++) {
                int s = hs[r].src;
                if (s < 0 || s >= nf || !hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
                lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
                if (sp.n != 3) continue;
                lp_id p0 = lp_path_id(sp, 0), p1 = lp_path_id(sp, 1), p2 = lp_path_id(sp, 2);
                if (!lp_id_eq(&p0, &all_forms[s]) || !lp_id_eq(&p1, &st->lexical.sense)) continue;
                senses[ns] = p2;
                s_occ[ns++] = all_occ[s];
            }
            if (ns > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, senses, (size_t)ns);
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
                lp_id *sparts = lp_alloc((size_t)st->lexical.np * sizeof *sparts);
                for (int i = 0; i < ns && !found; i++) {
                    size_t np = reader_parts(st->rd, &senses[i], sparts, (size_t)st->lexical.np);
                    if (np != (size_t)st->lexical.np) continue;
                    lp_id cid = sparts[st->lexical.concept];
                    for (int j = 0; j < fw->nprovenance_reading; j++) {
                        if (lp_id_eq(&cid, &fw->provenance_reading_id[j])) {
                            *ep_occ_out = s_occ[i];
                            *ep_cili_out = cid;
                            found = 1;
                            break;
                        }
                    }
                }
                lp_free(sparts);
            }
            lp_free(s_occ); lp_free(senses);
        }
        holds_free(hs, nhs);
    }
    lp_free(all_occ); lp_free(all_forms);
    return found;
}

static FrameProjection make_epistemic_answer(State *st, const char *text, double conf,
                                             const lp_id *claims, size_t nclaims){
    FrameProjection out = { .ordinal = -1 };
    if (!text || !*text) return out;
    size_t len = strlen(text);
    lp_id tid;
    if (!lp_text_id(st->c, text, len, &tid)) return out;
    char *copy = strdup(text);
    if (!copy) return out;
    out.active = 1;
    out.attested_surface = 1;
    out.prior_answer = copy;
    out.prior_length = len;
    out.proposal = (Prop){ .id = tid, .kind = P_COMPUTED, .occ = -1, .agree = 1, .conf = conf > 0.0 ? conf : 0.5 };
    bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
    for (size_t i = 0; i < nclaims; i++) lp_push(&out.operation_claims, claims[i]);
    return out;
}

/* Direct self-identity check ("Who are you?", "Qui es-tu?", "Wer bist du?")
 * executed before the heavy COUPLE pass using UD PronType=Int (PRON) + AUX +
 * addressee Person=2 (restricted strictly to PRON/DET so inflected AUX "are"
 * never misclassifies as a second-person pronoun). */
FrameProjection lp_program_self_identity(State *st, const LpForwardRequest *req){
    FrameProjection out = { .ordinal = -1 };
    const Firmware *fw = st ? st->fw : NULL;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!st || !fw || !st->pg || st->witness_scoped || st->nocc <= 0 || st->nocc > 16 || envelope_hit(st)) return out;
    const char *self_label = fw->self_name[0] ? fw->self_name : ((req && req->responder && *req->responder) ? req->responder : NULL);
    lp_id self_id = !lp_id_eq(&fw->id.self_entity, &(lp_id){{0}}) ? fw->id.self_entity
                  : (self_label ? entity_named(st->c, self_label, NULL, 0, NULL).id : (lp_id){{0}});
    if (!self_label || !*self_label || lp_id_eq(&self_id, &(lp_id){{0}})) return out;
    if (fw->nperspective != 4 || lp_id_eq(&fw->id.perspective_addressee, &(lp_id){{0}}) ||
        fw->nframe < FB_INTERROGATIVE + 1 || lp_id_eq(&fw->id.frame[FB_PRON_TYPE], &(lp_id){{0}}) ||
        lp_id_eq(&fw->id.frame[FB_INTERROGATIVE], &(lp_id){{0}}))
        return out;

    /* Zero-probe local pre-check: single sentence of 2..4 composed tokens,
     * >= 1 AUX, >= 2 PRON-possible tokens, and zero nominal content words. */
    int ncomp = 0, pre_aux = 0, pre_pron = 0, pre_nom = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (st->sentence[i] != st->sentence[0]) return out;
        ncomp++;
        if (occ_has_upos(st, i, LP_UPOS_SLOT_AUX)) pre_aux++;
        if (occ_has_upos(st, i, LP_UPOS_SLOT_PRON)) pre_pron++;
        if (occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_NOUN) || occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_PROPN)) pre_nom++;
    }
    if (ncomp < 2 || ncomp > 4 || pre_aux < 1 || pre_pron < 2 || pre_nom > 0 || !require_probes(st, 1)) return out;

    lp_id pron_int_feat = {{0}};
    lp_id pfeat[2] = { fw->id.frame[FB_PRON_TYPE], fw->id.frame[FB_INTERROGATIVE] };
    lp_id_compose(pfeat, 2, &pron_int_feat);

    lp_id fids[64];
    int focc[64], fkind[64], nfq = 0;
    for (int i = 0; i < st->nocc && nfq + 6 <= 64; i++) {
        if (!st->composed[i]) continue;
        lp_id forms[2] = { st->occ[i], st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i] };
        int nf = (st->has_occ_lower[i] && !lp_id_eq(&forms[0], &forms[1])) ? 2 : 1;
        if (occ_has_upos(st, i, LP_UPOS_SLOT_PRON) || occ_has_upos(st, i, LP_UPOS_SLOT_ADV) || occ_has_upos(st, i, LP_UPOS_SLOT_DET)) {
            for (int fi = 0; fi < nf; fi++) {
                lp_id pr0[2] = { forms[fi], pron_int_feat };
                lp_id_compose(pr0, 2, &fids[nfq]); focc[nfq] = i; fkind[nfq++] = 0;
            }
        }
        if (occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_PRON)) {
            for (int fi = 0; fi < nf; fi++) {
                lp_id pr2[2] = { forms[fi], fw->id.perspective_addressee };
                lp_id_compose(pr2, 2, &fids[nfq]); focc[nfq] = i; fkind[nfq++] = 1;
                lp_id pr1[2] = { forms[fi], fw->id.perspective_speaker };
                lp_id_compose(pr1, 2, &fids[nfq]); focc[nfq] = i; fkind[nfq++] = 2;
            }
        }
    }
    if (!nfq) return out;
    lp_rating rats[64]; uint8_t has[64];
    standings_of_ids(st->pg, fids, nfq, st->witness_scope, st->nwitness_scope, st->witness_scoped, rats, NULL, has);
    st->trips++; st->work.db_probes++;
    uint8_t is_int[16] = {0}; double rp2[16] = {0}, rp1[16] = {0};
    for (int k = 0; k < nfq; k++) {
        if (!has[k] || !(rats[k].rating > LP_GLICKO_RATING)) continue;
        st->work.rows_scanned++;
        int o = focc[k];
        if (fkind[k] == 0) is_int[o] = 1;
        else if (fkind[k] == 1 && rats[k].rating > rp2[o]) rp2[o] = rats[k].rating;
        else if (fkind[k] == 2 && rats[k].rating > rp1[o]) rp1[o] = rats[k].rating;
    }
    int n_int = 0, n_int_pron = 0, n_aux = 0, n_p2 = 0, n_other = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (is_int[i]) {
            n_int++;
            if (occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_PRON) ||
                (occ_has_upos(st, i, LP_UPOS_SLOT_PRON) && !occ_has_upos(st, i, LP_UPOS_SLOT_ADV)))
                n_int_pron++;
        } else if (rp2[i] > LP_GLICKO_RATING && rp2[i] >= rp1[i]) n_p2++;
        else if (occ_has_upos(st, i, LP_UPOS_SLOT_AUX)) n_aux++;
        else n_other++;
    }
    if (n_int == 1 && n_int_pron == 1 && n_aux >= 1 && n_p2 == 1 && n_other == 0) {
        if (req && req->receipt_out) {
            char sh[33]; lp_id_hex(&self_id, sh);
            fprintf(req->receipt_out, "{\"event\":\"self_identity\",\"self\":\"%s\",\"label\":", sh);
            lp_fput_json(req->receipt_out, self_label);
            fputs("}\n", req->receipt_out);
        }
        return make_epistemic_answer(st, self_label, 1.0, NULL, 0);
    }
    return out;
}

typedef struct {
    lp_id   id;
    int     anc_hits;
    double  rating, deviation;
    int64_t matches;
} MatchedClaim;

static int popcount64(uint64_t x){
    int c = 0;
    while (x) { x &= (x - 1); c++; }
    return c;
}

FrameProjection lp_program_epistemic(State *st, const LpForwardRequest *req, const Field *fd){
    FrameProjection out = { .ordinal = -1 };
    const Firmware *fw = st ? st->fw : NULL;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!st || !fw || !st->pg || !st->rd || st->nocc <= 0 || envelope_hit(st)) return out;

    const char *self_label = fw->self_name[0] ? fw->self_name : ((req && req->responder && *req->responder) ? req->responder : NULL);
    lp_id self_id = !lp_id_eq(&fw->id.self_entity, &(lp_id){{0}}) ? fw->id.self_entity
                  : (self_label ? entity_named(st->c, self_label, NULL, 0, NULL).id : (lp_id){{0}});
    int has_self = self_label && *self_label && !lp_id_eq(&self_id, &(lp_id){{0}});

    /* 1. CILI-bound epistemic verb lookup (fast exit before extra probes if absent). */
    int ep_occ = -1;
    lp_id ep_cili = {{0}};
    if (!fw->nprovenance_reading || !find_epistemic_occ(st, fd, &ep_occ, &ep_cili))
        return out;

    /* 2. Batched UD morphological probe for PronType=Int and perspective (Person=2 / Person=1). */
    lp_id pron_int_feat = {{0}};
    int has_pron_int = (fw->nframe >= FB_INTERROGATIVE + 1 &&
                        !lp_id_eq(&fw->id.frame[FB_PRON_TYPE], &(lp_id){{0}}) &&
                        !lp_id_eq(&fw->id.frame[FB_INTERROGATIVE], &(lp_id){{0}}));
    if (has_pron_int) {
        lp_id pair[2] = { fw->id.frame[FB_PRON_TYPE], fw->id.frame[FB_INTERROGATIVE] };
        lp_id_compose(pair, 2, &pron_int_feat);
    }
    int has_persp = (fw->nperspective == 4 &&
                     !lp_id_eq(&fw->id.perspective_addressee, &(lp_id){{0}}) &&
                     !lp_id_eq(&fw->id.perspective_speaker, &(lp_id){{0}}));

    uint8_t *is_int = lp_zalloc((size_t)st->nocc);
    uint8_t *is_p2  = lp_zalloc((size_t)st->nocc);
    uint8_t *is_p1  = lp_zalloc((size_t)st->nocc);

    if ((has_pron_int || has_persp) && require_probes(st, 1)) {
        typedef struct { int occ, kind; } FeatQ;
        lp_id *fids = lp_alloc((size_t)(st->nocc * 6 + 1) * sizeof *fids);
        FeatQ *fqs  = lp_alloc((size_t)(st->nocc * 6 + 1) * sizeof *fqs);
        int nfq = 0;
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i]) continue;
            lp_id forms[2] = { st->occ[i], st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i] };
            int nf = (st->has_occ_lower[i] && !lp_id_eq(&forms[0], &forms[1])) ? 2 : 1;
            if (has_pron_int && (occ_has_upos(st, i, LP_UPOS_SLOT_PRON) || occ_has_upos(st, i, LP_UPOS_SLOT_ADV) || occ_has_upos(st, i, LP_UPOS_SLOT_DET))) {
                for (int fi = 0; fi < nf; fi++) {
                    lp_id pr[2] = { forms[fi], pron_int_feat };
                    lp_id_compose(pr, 2, &fids[nfq]);
                    fqs[nfq++] = (FeatQ){ i, 0 };
                }
            }
            if (has_persp && occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_PRON)) {
                for (int fi = 0; fi < nf; fi++) {
                    lp_id pr2[2] = { forms[fi], fw->id.perspective_addressee };
                    lp_id_compose(pr2, 2, &fids[nfq]);
                    fqs[nfq++] = (FeatQ){ i, 1 };
                    lp_id pr1[2] = { forms[fi], fw->id.perspective_speaker };
                    lp_id_compose(pr1, 2, &fids[nfq]);
                    fqs[nfq++] = (FeatQ){ i, 2 };
                }
            }
        }
        if (nfq > 0) {
            double *r_p2 = lp_zalloc((size_t)st->nocc * sizeof *r_p2);
            double *r_p1 = lp_zalloc((size_t)st->nocc * sizeof *r_p1);
            lp_rating *rats = lp_alloc((size_t)nfq * sizeof *rats);
            uint8_t *has = lp_alloc((size_t)nfq);
            standings_of_ids(st->pg, fids, nfq, st->witness_scope, st->nwitness_scope, st->witness_scoped, rats, NULL, has);
            st->trips++; st->work.db_probes++;
            for (int k = 0; k < nfq; k++) {
                if (!has[k] || !(rats[k].rating > LP_GLICKO_RATING)) continue;
                st->work.rows_scanned++;
                int o = fqs[k].occ;
                if (fqs[k].kind == 0) is_int[o] = 1;
                else if (fqs[k].kind == 1 && rats[k].rating > r_p2[o]) r_p2[o] = rats[k].rating;
                else if (fqs[k].kind == 2 && rats[k].rating > r_p1[o]) r_p1[o] = rats[k].rating;
            }
            for (int i = 0; i < st->nocc; i++) {
                if (r_p2[i] > LP_GLICKO_RATING && r_p2[i] >= r_p1[i]) is_p2[i] = 1;
                else if (r_p1[i] > LP_GLICKO_RATING && r_p1[i] > r_p2[i]) is_p1[i] = 1;
            }
            lp_free(has); lp_free(rats); lp_free(r_p1); lp_free(r_p2);
        }
        lp_free(fqs); lp_free(fids);
    }

    /* 3. Extract the embedded clausal complement after ep_occ. */
    unsigned ep_sent = st->sentence[ep_occ];
    int emb_start = ep_occ + 1;
    while (emb_start < st->nocc && st->sentence[emb_start] == ep_sent) {
        if (!st->composed[emb_start]) { emb_start++; continue; }
        if (is_p2[emb_start]) {
            int next_c = emb_start + 1;
            while (next_c < st->nocc && st->sentence[next_c] == ep_sent && !st->composed[next_c]) next_c++;
            if (next_c < st->nocc && st->sentence[next_c] == ep_sent &&
                (occ_dominant_upos(st, hw, next_c, LP_UPOS_SLOT_AUX) || occ_dominant_upos(st, hw, next_c, LP_UPOS_SLOT_VERB)))
                break;
            emb_start++;
            continue;
        }
        if (occ_dominant_upos(st, hw, emb_start, LP_UPOS_SLOT_SCONJ) ||
            (occ_has_upos(st, emb_start, LP_UPOS_SLOT_SCONJ) &&
             !occ_dominant_upos(st, hw, emb_start, LP_UPOS_SLOT_NOUN) &&
             !occ_dominant_upos(st, hw, emb_start, LP_UPOS_SLOT_PROPN))) {
            emb_start++;
            continue;
        }
        break;
    }

    /* Constraint 0: Epistemic provenance queries ask about the system's own
     * knowledge or witness source (addressee Person=2 or SELF in the matrix
     * clause, e.g. "Who told you ...", "How do you know ...", "Do you know ..."),
     * never third-party historical reporting events ("when Obama told Christianity
     * Today, '...'"). Check for Person=2 or SELF in [0..emb_start) of ep_sent. */
    int matrix_addresses_self = 0;
    for (int i = 0; i < emb_start && !matrix_addresses_self; i++) {
        if (st->sentence[i] != ep_sent || !st->composed[i]) continue;
        if (is_p2[i] || (has_self && lp_id_eq(&st->occ[i], &self_id)))
            matrix_addresses_self = 1;
    }
    if (!matrix_addresses_self) {
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }

    EmbAnchor emb[64];
    int n_emb = 0;
    int emb_pred_count = 0;
    for (int i = emb_start; i < st->nocc && st->sentence[i] == ep_sent && n_emb < 64; i++) {
        if (!st->composed[i]) continue;
        if (is_p2[i] && has_self) {
            emb[n_emb++] = (EmbAnchor){ .occ_start = i, .occ_end = i, .is_self_sub = 1, .is_verb_only = 0,
                                        .id = self_id, .has_alt = 0, .salience = 1.0 };
            continue;
        }
        int is_aux_cop = occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_AUX) ||
                         (occ_has_upos(st, i, LP_UPOS_SLOT_AUX) && !occ_has_upos(st, i, LP_UPOS_SLOT_NOUN) && !occ_has_upos(st, i, LP_UPOS_SLOT_PROPN));
        int is_verb = occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_VERB);
        if (is_aux_cop || is_verb) emb_pred_count++;
        if (is_aux_cop) continue;
        if (occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_DET) ||
            occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_ADP) ||
            occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_CCONJ) ||
            occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_SCONJ) ||
            occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_PART))
            continue;
        int verb_only = is_verb && !occ_has_upos(st, i, LP_UPOS_SLOT_NOUN) && !occ_has_upos(st, i, LP_UPOS_SLOT_PROPN);
        emb[n_emb++] = (EmbAnchor){
            .occ_start = i, .occ_end = i, .is_self_sub = 0, .is_verb_only = verb_only,
            .id = st->occ[i],
            .alt_id = st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i],
            .has_alt = st->has_occ_lower[i] && !lp_id_eq(&st->occ_lower[i], &st->occ[i]),
            .salience = st->salience[i] > 0.0 ? st->salience[i] : st->role[i]
        };
    }

    /* Constraint 1: Strict clause-structure gate — MUST contain an embedded
     * predicate (AUX/VERB) and >= 2 content anchors. Bare NPs like "Python"
     * or "the capital of France" yield cleanly to the normal forward pass. */
    if (n_emb < 2 || emb_pred_count < 1) {
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }

    /* Determine interrogative projection mode from PronType=Int before ep_occ:
     *   0 = polar (verdict + witnesses)
     *   1 = witness/person (PronType=Int + PRON, e.g. "Who told you ...")
     *   2 = full provenance (PronType=Int + ADV, e.g. "How do you know ..."). */
    int proj_mode = 0;
    for (int i = 0; i < ep_occ; i++) {
        if (st->sentence[i] != ep_sent || !is_int[i]) continue;
        if (occ_dominant_upos(st, hw, i, LP_UPOS_SLOT_ADV) ||
            (occ_has_upos(st, i, LP_UPOS_SLOT_ADV) && !occ_has_upos(st, i, LP_UPOS_SLOT_PRON)))
            proj_mode = 2;
        else
            proj_mode = 1;
        break;
    }

    /* Include verified contiguous multi-word entity compounds inside [emb_start, end]
     * (e.g. "Anthony Hart", "United States"), strictly excluding spans that cross
     * clausal/functional words (AUX, VERB, ADP, DET, SCONJ, CCONJ, PRON, PART). */
    for (int sp = 0; sp < st->nspans && n_emb < 64; sp++) {
        int s0 = st->spans[sp].start, s1 = s0 + st->spans[sp].length - 1;
        if (s0 >= emb_start && s1 < st->nocc && st->sentence[s0] == ep_sent && st->sentence[s1] == ep_sent) {
            int clean_compound = 1;
            double max_sub_sal = 0.0;
            for (int t = s0; t <= s1 && clean_compound; t++) {
                if (!st->composed[t]) continue;
                if (occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_AUX) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_VERB) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_ADP) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_DET) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_SCONJ) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_CCONJ) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_PRON) ||
                    occ_dominant_upos(st, hw, t, LP_UPOS_SLOT_PART)) {
                    clean_compound = 0;
                } else {
                    double ts = st->salience[t] > 0.0 ? st->salience[t] : st->role[t];
                    if (ts > max_sub_sal) max_sub_sal = ts;
                }
            }
            if (!clean_compound) continue;
            int dup = 0;
            for (int k = 0; k < n_emb && !dup; k++) dup = lp_id_eq(&emb[k].id, &st->spans[sp].id);
            if (!dup) {
                emb[n_emb++] = (EmbAnchor){ .occ_start = s0, .occ_end = s1, .is_self_sub = 0, .is_verb_only = 0,
                                            .id = st->spans[sp].id, .has_alt = 0, .salience = max_sub_sal + 1e-4 };
            }
        }
    }

    /* Sort embedded anchors by descending salience so the two highest-salience
     * disjoint entity anchors lead. */
    for (int i = 1; i < n_emb; i++) {
        EmbAnchor tmp = emb[i]; int j = i;
        while (j > 0 && emb[j - 1].salience < tmp.salience) { emb[j] = emb[j - 1]; j--; }
        emb[j] = tmp;
    }
    int n_pair_anc = n_emb < 6 ? n_emb : 6;

    /* Identify the two highest-salience disjoint entity anchors (req_a, req_b),
     * prioritizing proper nouns & SELF substitutions first, then other non-verb
     * nominals, so named entities (e.g. France & Paris, Laplace & Anthony Hart)
     * are always jointly required regardless of clause word order. */
    int req_a = -1, req_b = -1;
    for (int pass = 0; pass < 3 && req_b < 0; pass++) {
        for (int i = 0; i < n_pair_anc; i++) {
            int is_named = emb[i].is_self_sub ||
                           (emb[i].occ_start == emb[i].occ_end && occ_has_upos(st, emb[i].occ_start, LP_UPOS_SLOT_PROPN));
            if (pass == 0 && !is_named) continue;
            if (pass == 1 && emb[i].is_verb_only) continue;
            if (req_a < 0) req_a = i;
            else if (req_b < 0 && i != req_a && anchors_disjoint(&emb[req_a], &emb[i])) {
                req_b = i;
                break;
            }
        }
    }
    if (req_a < 0 || req_b < 0) {
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }
    uint64_t req_mask = (1ull << (unsigned)req_a) | (1ull << (unsigned)req_b);

    MatchedClaim matched[32];
    int n_matched = 0;
    lp_idmap *seen_claims = lp_idmap_new();

    /* Constraint 2A: Direct entity-level claims (Wikidata, ConceptNet, operator seeds,
     * session turns) via exact pairwise GIN containment (active & passive order). */
    for (int a = 0; a < n_pair_anc && n_matched < 32 && !envelope_hit(st); a++) {
        for (int b = a + 1; b < n_pair_anc && n_matched < 32 && !envelope_hit(st); b++) {
            if (!anchors_disjoint(&emb[a], &emb[b]) || lp_id_eq(&emb[a].id, &emb[b].id)) continue;
            /* Only pair combinations that can satisfy req_mask (at least one of req_a/req_b). */
            uint64_t pmask = (1ull << (unsigned)a) | (1ull << (unsigned)b);
            if (!(pmask & req_mask)) continue;
            if (!require_probes(st, 1)) break;
            lp_id pair[2] = { emb[a].id, emb[b].id };
            int nh = 0;
            Hold *h = holds_claims_above(st->pg, pair, 2, &nh);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
            if (nh > 0) {
                lp_id *cids = lp_alloc((size_t)nh * sizeof *cids);
                int *cidx = lp_alloc((size_t)nh * sizeof *cidx);
                int nc = 0;
                for (int r = 0; r < nh; r++) {
                    if (!h[r].claim || !h[r].path || h[r].path_len <= 0) continue;
                    bool fresh = false;
                    lp_idmap_put(seen_claims, &h[r].entity, &fresh);
                    if (!fresh) continue;
                    lp_path cp = lp_path_of(h[r].path, (size_t)h[r].path_len);
                    lp_claim_parts parts;
                    if (!lp_claim_decode(cp, &parts)) continue;
                    if (fw->nrefuse_predicate && lp_path_middle_any(cp, fw->id.refuse, fw->nrefuse_predicate)) continue;
                    if (parts.has_relation && internal_head(st, &parts.rel)) continue;
                    cids[nc] = h[r].entity;
                    cidx[nc++] = r;
                }
                if (nc > 0 && require_probes(st, 1)) {
                    lp_rating *rs = lp_alloc((size_t)nc * sizeof *rs);
                    int64_t *ms = lp_alloc((size_t)nc * sizeof *ms);
                    uint8_t *hs = lp_alloc((size_t)nc);
                    standings_of_ids(st->pg, cids, nc, st->witness_scope, st->nwitness_scope, st->witness_scoped, rs, ms, hs);
                    st->trips++; st->work.db_probes++;
                    for (int k = 0; k < nc && n_matched < 32; k++) {
                        if (!hs[k] || ms[k] <= 0 || !(rs[k].rating > LP_GLICKO_RATING)) continue;
                        lp_path cp = lp_path_of(h[cidx[k]].path, (size_t)h[cidx[k]].path_len);
                        uint64_t cov = 0;
                        for (int e = 0; e < n_pair_anc; e++) {
                            for (size_t v = 0; v < cp.n; v++) {
                                lp_id vid = lp_path_id(cp, v);
                                if (lp_id_eq(&vid, &emb[e].id) || (emb[e].has_alt && lp_id_eq(&vid, &emb[e].alt_id))) {
                                    cov |= (1ull << (unsigned)e);
                                    break;
                                }
                            }
                        }
                        if ((cov & req_mask) != req_mask) continue;
                        matched[n_matched++] = (MatchedClaim){
                            .id = cids[k], .anc_hits = popcount64(cov),
                            .rating = rs[k].rating, .deviation = rs[k].deviation, .matches = ms[k]
                        };
                    }
                    lp_free(hs); lp_free(ms); lp_free(rs);
                }
                lp_free(cidx); lp_free(cids);
            }
            holds_free(h, nh);
        }
    }

    /* Constraint 2B: CILI concept-level claims & attested definitions (language-agnostic).
     * Resolves embedded anchors to their witnessed CILI concepts (from Field first,
     * then one batched lexical-sense probe for any missing anchor), fetches their
     * concept claims in one batched call, and matches inter-concept claims or
     * gloss definitions that cover BOTH disjoint core entity anchors (req_mask). */
    if (n_matched < 32 && !envelope_hit(st) && st->lexical.np && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}})) {
        lp_id    all_cili[64];
        uint64_t cili_mask[64];
        int      n_cili = 0;
        uint8_t  anc_has_cili[8] = {0};

        /* Collect CILI concepts per anchor from Field, prioritizing core anchors
         * req_a/req_b first and capping per-anchor slots so a polysemous noun
         * (e.g. "capital") can never starve another anchor's synsets regardless
         * of clause word order. */
        if (fd && fd->m) {
            int order[8], nord = 0;
            order[nord++] = req_a;
            order[nord++] = req_b;
            for (int e = 0; e < n_pair_anc && nord < 8; e++) {
                if (e != req_a && e != req_b) order[nord++] = e;
            }
            for (int oi = 0; oi < nord && n_cili < 64; oi++) {
                int e = order[oi];
                if (emb[e].occ_start != emb[e].occ_end) continue;
                int cap_e = (e == req_a || e == req_b) ? 12 : 6;
                typedef struct { lp_id id; double conf; } AncC;
                AncC best[12];
                int nb = 0;
                for (int z = 0; z < fd->n; z++) {
                    const Cell *cx = &fd->c[z];
                    if (!(cx->lexical_conf > 0.0) || !bit_test(&cx->lexical_support, emb[e].occ_start)) continue;
                    int ins;
                    if (nb < cap_e) {
                        ins = nb++;
                    } else {
                        if (!(cx->lexical_conf > best[cap_e - 1].conf)) continue;
                        ins = cap_e - 1;
                    }
                    best[ins] = (AncC){ cx->id, cx->lexical_conf };
                    while (ins > 0 && best[ins].conf > best[ins - 1].conf) {
                        AncC tmp = best[ins]; best[ins] = best[ins - 1]; best[ins - 1] = tmp;
                        ins--;
                    }
                }
                for (int b = 0; b < nb && n_cili < 64; b++) {
                    anc_has_cili[e] = 1;
                    int dup = -1;
                    for (int k = 0; k < n_cili; k++) if (lp_id_eq(&all_cili[k], &best[b].id)) { dup = k; break; }
                    if (dup >= 0) cili_mask[dup] |= (1ull << (unsigned)e);
                    else { all_cili[n_cili] = best[b].id; cili_mask[n_cili++] = (1ull << (unsigned)e); }
                }
            }
        }

        /* Batch-resolve senses for any embedded anchor not yet covered by Field. */
        lp_id qforms[24];
        int   qanc[24], nqf = 0;
        for (int e = 0; e < n_pair_anc && nqf + 2 <= 24; e++) {
            if (anc_has_cili[e]) continue;
            qforms[nqf] = emb[e].id; qanc[nqf++] = e;
            if (emb[e].has_alt) { qforms[nqf] = emb[e].alt_id; qanc[nqf++] = e; }
        }
        if (nqf > 0 && n_cili < 64 && require_probes(st, 1)) {
            int nhs = 0;
            Hold *hs = holds_relations_scoped(st->pg, qforms, nqf, &st->lexical.sense,
                                              st->witness_scope, st->nwitness_scope, st->witness_scoped, &nhs);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nhs;
            if (nhs > 0) {
                lp_id *senses = lp_alloc((size_t)nhs * sizeof *senses);
                int *s_anc = lp_alloc((size_t)nhs * sizeof *s_anc);
                int ns = 0;
                int per_anc[8] = {0};
                for (int r = 0; r < nhs; r++) {
                    int s = hs[r].src;
                    if (s < 0 || s >= nqf || !hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
                    int e = qanc[s];
                    if (per_anc[e] >= 8) continue;
                    lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
                    if (sp.n != 3) continue;
                    lp_id p0 = lp_path_id(sp, 0), p1 = lp_path_id(sp, 1), p2 = lp_path_id(sp, 2);
                    if (!lp_id_eq(&p0, &qforms[s]) || !lp_id_eq(&p1, &st->lexical.sense)) continue;
                    senses[ns] = p2; s_anc[ns++] = e;
                    per_anc[e]++;
                }
                if (ns > 0) {
                    uint64_t r0 = reader_trips(st->rd);
                    reader_prefetch_direct(st->rd, senses, (size_t)ns);
                    uint64_t rt = reader_trips(st->rd) - r0;
                    st->trips += rt; st->work.db_probes += rt;
                    lp_id *sparts = lp_alloc((size_t)st->lexical.np * sizeof *sparts);
                    for (int i = 0; i < ns && n_cili < 64; i++) {
                        size_t np = reader_parts(st->rd, &senses[i], sparts, (size_t)st->lexical.np);
                        if (np != (size_t)st->lexical.np) continue;
                        lp_id cid = sparts[st->lexical.concept];
                        int dup = -1;
                        for (int k = 0; k < n_cili; k++) if (lp_id_eq(&all_cili[k], &cid)) { dup = k; break; }
                        if (dup >= 0) cili_mask[dup] |= (1ull << (unsigned)s_anc[i]);
                        else { all_cili[n_cili] = cid; cili_mask[n_cili++] = (1ull << (unsigned)s_anc[i]); }
                    }
                    lp_free(sparts);
                }
                lp_free(s_anc); lp_free(senses);
            }
            holds_free(hs, nhs);
        }

        if (n_cili > 0 && require_probes(st, 1)) {
            int *hub = lp_zalloc((size_t)(2 * n_cili) * sizeof *hub);
            int nh = 0;
            Hold *h = holds_capped_scoped(st->pg, all_cili, n_cili, 512, 1, 1,
                                          st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;

            typedef struct {
                lp_id    claim_id, gloss_id;
                uint64_t base_cov;
                double   rating, deviation;
                int64_t  matches;
            } GlossCand;
            GlossCand gcands[64];
            int n_gcands = 0;

            for (int r = 0; r < nh && n_matched < 32; r++) {
                if (!h[r].claim || !h[r].stood || h[r].matches <= 0 || !(h[r].r.rating > LP_GLICKO_RATING)) continue;
                if (!h[r].path || h[r].path_len <= 0) continue;
                lp_path cp = lp_path_of(h[r].path, (size_t)h[r].path_len);
                lp_claim_parts parts;
                if (!lp_claim_decode(cp, &parts)) continue;
                if (fw->nrefuse_predicate && lp_path_middle_any(cp, fw->id.refuse, fw->nrefuse_predicate)) continue;
                if (parts.has_relation && internal_head(st, &parts.rel)) continue;

                uint64_t cov = 0;
                for (size_t v = 0; v < cp.n; v++) {
                    lp_id vid = lp_path_id(cp, v);
                    for (int c = 0; c < n_cili; c++) {
                        if (lp_id_eq(&vid, &all_cili[c])) cov |= cili_mask[c];
                    }
                    for (int e = 0; e < n_pair_anc; e++) {
                        if (lp_id_eq(&vid, &emb[e].id) || (emb[e].has_alt && lp_id_eq(&vid, &emb[e].alt_id)))
                            cov |= (1ull << (unsigned)e);
                    }
                }
                if ((cov & req_mask) == req_mask) {
                    bool fresh = false;
                    lp_idmap_put(seen_claims, &h[r].entity, &fresh);
                    if (fresh) {
                        matched[n_matched++] = (MatchedClaim){
                            .id = h[r].entity, .anc_hits = popcount64(cov),
                            .rating = h[r].r.rating, .deviation = h[r].r.deviation, .matches = h[r].matches
                        };
                    }
                } else if (parts.has_relation && is_gloss_rel(st, &parts.rel) && (cov & req_mask) && n_gcands < 64) {
                    int dup = 0;
                    for (int g = 0; g < n_gcands && !dup; g++) dup = lp_id_eq(&gcands[g].claim_id, &h[r].entity);
                    if (!dup) {
                        gcands[n_gcands++] = (GlossCand){
                            .claim_id = h[r].entity, .gloss_id = parts.obj, .base_cov = cov,
                            .rating = h[r].r.rating, .deviation = h[r].r.deviation, .matches = h[r].matches
                        };
                    }
                }
            }
            holds_free(h, nh);
            lp_free(hub);

            /* Inspect candidate glosses of core concepts in one batched prefetch,
             * decomposing each gloss locally (zero DB trips, script-agnostic) to check
             * exact BLAKE3 anchor coverage against req_mask. */
            if (n_gcands > 0 && n_matched < 32 && !envelope_hit(st)) {
                lp_id gids[64];
                for (int g = 0; g < n_gcands; g++) gids[g] = gcands[g].gloss_id;
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch(st->rd, gids, (size_t)n_gcands, 512);
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;

                for (int g = 0; g < n_gcands && n_matched < 32; g++) {
                    char *gtxt = reader_text(st->rd, &gcands[g].gloss_id, 512);
                    if (!gtxt || !*gtxt) { free(gtxt); continue; }
                    PromptSegments gparts = {0};
                    PromptParents gnodes = {0};
                    Ref groot = {0};
                    uint64_t cov = gcands[g].base_cov;
                    if (lp_program_text_parts(st->c, (const uint8_t *)gtxt, strlen(gtxt), 0, &groot, &gparts, &gnodes)) {
                        for (size_t p = 0; p < gparts.n; p++) {
                            for (int e = 0; e < n_pair_anc; e++) {
                                if (lp_id_eq(&gparts.v[p].id, &emb[e].id) ||
                                    (emb[e].has_alt && lp_id_eq(&gparts.v[p].id, &emb[e].alt_id)))
                                    cov |= (1ull << (unsigned)e);
                            }
                        }
                    }
                    lp_vec_free(&gnodes);
                    lp_vec_free(&gparts);
                    free(gtxt);
                    if ((cov & req_mask) == req_mask) {
                        bool fresh = false;
                        lp_idmap_put(seen_claims, &gcands[g].claim_id, &fresh);
                        if (fresh) {
                            matched[n_matched++] = (MatchedClaim){
                                .id = gcands[g].claim_id, .anc_hits = popcount64(cov),
                                .rating = gcands[g].rating, .deviation = gcands[g].deviation, .matches = gcands[g].matches
                            };
                        }
                    }
                }
            }
        }
    }
    lp_idmap_free(seen_claims);

    if (st->trace_out) {
        fprintf(st->trace_out, "EPISTEMIC  ep_occ=%d emb_start=%d n_emb=%d req=(%d:%d..%d,%d:%d..%d) matched=%d [",
                ep_occ, emb_start, n_emb, req_a, emb[req_a].occ_start, emb[req_a].occ_end,
                req_b, emb[req_b].occ_start, emb[req_b].occ_end, n_matched);
        for (int i = 0; i < n_emb; i++)
            fprintf(st->trace_out, "%s%d:%d..%d(%.3f)", i ? " " : "", i, emb[i].occ_start, emb[i].occ_end, emb[i].salience);
        fputs("]\n", st->trace_out);
    }
    if (n_matched == 0) {
        out.active = 1;
        out.reason = "abstained: no attested provenance supports the embedded claim";
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }

    /* Order matched claims by descending anchor coverage, then standing confidence, then ID. */
    for (int i = 1; i < n_matched; i++) {
        MatchedClaim tmp = matched[i]; int j = i;
        while (j > 0) {
            int better = (tmp.anc_hits > matched[j - 1].anc_hits) ||
                         (tmp.anc_hits == matched[j - 1].anc_hits && tmp.rating > matched[j - 1].rating) ||
                         (tmp.anc_hits == matched[j - 1].anc_hits && tmp.rating == matched[j - 1].rating &&
                          memcmp(&tmp.id, &matched[j - 1].id, sizeof(lp_id)) < 0);
            if (!better) break;
            matched[j] = matched[j - 1]; j--;
        }
        matched[j] = tmp;
    }
    int use_claims = n_matched < 4 ? n_matched : 4;
    lp_id claim_ids[4];
    for (int i = 0; i < use_claims; i++) claim_ids[i] = matched[i].id;

    /* Call lp_provenance_of() on the actual attested substrate claim IDs. */
    int nprov = 0;
    Attested *prov = require_probes(st, 1) ? lp_provenance_of(st->pg, claim_ids, (size_t)use_claims, 0, &nprov) : NULL;
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nprov;

    if (!prov || nprov <= 0) {
        free(prov);
        out.active = 1;
        out.reason = "abstained: attested claim has no registered provenance witnesses in scope";
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }

    /* Constraint 3: Deduplicate witnesses respecting active authority scope &
     * sort strictly by witness trust class descending, then games, then ID. */
    UniqueWitness wits[32];
    int nwits = 0;
    for (int i = 0; i < nprov && nwits < 32; i++) {
        if (st->witness_scoped) {
            int ok = 0;
            for (int s = 0; s < st->nwitness_scope && !ok; s++)
                ok = lp_id_eq(&prov[i].trunk, &st->witness_scope[s]);
            if (!ok) continue;
        }
        int dup = -1;
        for (int k = 0; k < nwits; k++) {
            if (lp_id_eq(&wits[k].trunk, &prov[i].trunk)) { dup = k; break; }
        }
        if (dup >= 0) {
            wits[dup].games += prov[i].games;
            wits[dup].score += prov[i].score;
            if (prov[i].trust > wits[dup].trust) wits[dup].trust = prov[i].trust;
        } else {
            wits[nwits++] = (UniqueWitness){
                .trunk = prov[i].trunk, .lineage = prov[i].lineage,
                .has_lineage = prov[i].has_lineage, .trust = prov[i].trust,
                .games = prov[i].games, .score = prov[i].score
            };
        }
    }
    free(prov);

    if (nwits <= 0) {
        out.active = 1;
        out.reason = "abstained: no authorized provenance witnesses in scope";
        lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
        return out;
    }
    lp_sort(wits, (size_t)nwits, sizeof(UniqueWitness), cmp_witness_desc);

    lp_idmap *wmap = require_probes(st, 1) ? load_witness_names(st->pg) : NULL;
    if (wmap) { st->trips++; st->work.db_probes++; }

    int show_w = nwits < 5 ? nwits : 5;
    char *wnames[5] = { 0 };
    int nnames = 0;
    for (int i = 0; i < show_w; i++) {
        char *nm = witness_label_for(wmap, &wits[i].trunk);
        if (!nm || !*nm) { free(nm); continue; }
        int dup = 0;
        for (int k = 0; k < nnames && !dup; k++) dup = !strcmp(wnames[k], nm);
        if (dup) { free(nm); continue; }
        wnames[nnames++] = nm;
    }
    free_witness_names(wmap);

    /* Constraint 4: Realize through firmware-declared provenance_predicate labels. */
    const char *pred_lbl = (fw->nprovenance_predicate > 0 && fw->provenance_predicate[0][0])
        ? fw->provenance_predicate[0] : "attested by";
    const MatchedClaim *top = &matched[0];
    lp_rating top_r = { .rating = top->rating, .deviation = top->deviation, .volatility = 0.06 };
    double conf = lp_confidence(&top_r, fw->k);
    lp_verdict verd = lp_claim_verdict(top->rating, top->deviation, (uint64_t)top->matches);
    const char *vstr = verd == LP_VERDICT_CONFIRMED ? "confirmed"
                     : verd == LP_VERDICT_CONTESTED ? "contested"
                     : verd == LP_VERDICT_REFUTED   ? "refuted" : "unrated";

    char buf[1024] = "";
    size_t pos = 0;
    if (proj_mode == 1) {
        for (int i = 0; i < nnames && pos + 8 < sizeof buf; i++) {
            pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s%s", i ? ", " : "", wnames[i]);
        }
    } else if (proj_mode == 0) {
        pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s (%s ", vstr, pred_lbl);
        for (int i = 0; i < nnames && pos + 16 < sizeof buf; i++) {
            pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s%s", i ? ", " : "", wnames[i]);
        }
        snprintf(buf + pos, sizeof buf - pos, ")");
    } else {
        pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s ", pred_lbl);
        for (int i = 0; i < nnames && pos + 64 < sizeof buf; i++) {
            pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s%s", i ? ", " : "", wnames[i]);
        }
        snprintf(buf + pos, sizeof buf - pos, " (standing %.0f +- %.0f, %lld matches, %d %s)",
                 top->rating, top->deviation, (long long)top->matches,
                 nwits, nwits == 1 ? "witness" : "witnesses");
    }

    if (req && req->receipt_out) {
        char ec[33], cid0[33];
        lp_id_hex(&ep_cili, ec);
        lp_id_hex(&top->id, cid0);
        fprintf(req->receipt_out,
                "{\"event\":\"provenance\",\"cili\":\"%s\",\"mode\":%d,\"claim\":\"%s\","
                "\"rating\":%.2f,\"deviation\":%.2f,\"matches\":%lld,\"verdict\":\"%s\",\"witnesses\":[",
                ec, proj_mode, cid0, top->rating, top->deviation, (long long)top->matches, vstr);
        for (int i = 0; i < nnames; i++) {
            if (i) fputc(',', req->receipt_out);
            lp_fput_json(req->receipt_out, wnames[i]);
        }
        fputs("]}\n", req->receipt_out);
    }

    for (int i = 0; i < nnames; i++) free(wnames[i]);
    out = make_epistemic_answer(st, buf, conf, claim_ids, (size_t)use_claims);
    lp_free(is_p1); lp_free(is_p2); lp_free(is_int);
    return out;
}
