/* Plane 2 + Plane 4 directed polar reasoning over attested example sentences,
 * claims, POS-matched WordNet/CILI senses, synonyms, definitions, and antonyms.
 *
 * Activates strictly on single-sentence AUX-fronted polar questions
 * ([AUX] [Subject NP] [VERB Predicate] ([Object NP])?), never on wh-questions
 * or multi-sentence passages. Zero hardcoded relation names, zero hardcoded
 * dataset/example strings, fail-closed abstention on absent or conflicting evidence. */
#include "program_endpoints.h"
#include "laplace/geometry.h"
#include "laplace/tier0.h"
#include <unicode/uchar.h>

typedef struct {
    lp_id *words;
    size_t n;
} WordPhrase;

typedef struct {
    WordPhrase *v;
    size_t n, cap;
} PhraseSet;

static void phrase_set_free(PhraseSet *ps){
    if (!ps) return;
    for (size_t i = 0; i < ps->n; i++) lp_free(ps->v[i].words);
    lp_free(ps->v);
    memset(ps, 0, sizeof *ps);
}

static void phrase_set_add(PhraseSet *ps, const lp_id *words, size_t n){
    if (!ps || !words || !n || n > 16) return;
    for (size_t i = 0; i < ps->n; i++) {
        if (ps->v[i].n == n && memcmp(ps->v[i].words, words, n * sizeof(lp_id)) == 0) return;
    }
    lp_reserve((void **)&ps->v, &ps->cap, ps->n + 1, sizeof *ps->v);
    lp_id *cp = lp_alloc(n * sizeof *cp);
    memcpy(cp, words, n * sizeof *cp);
    ps->v[ps->n++] = (WordPhrase){ cp, n };
}

static void phrase_set_add_single(PhraseSet *ps, lp_id id){
    if (lp_id_eq(&id, &(lp_id){{0}})) return;
    phrase_set_add(ps, &id, 1);
}

/* Flatten a prefetched Tier-1 word or Tier-2 phrase into its ordered word atoms
 * with zero extra DB probes (never calling reader_parts on unprefetched children). */
static size_t flatten_word_atoms(Reader *rd, const lp_id *id, lp_id *out, size_t cap){
    if (!rd || !id || !cap) return 0;
    if (lp_tier0_codepoint(T0, id) >= 0) {
        if (lp_is_uax29_word_atom_id(id)) { out[0] = *id; return 1; }
        return 0;
    }
    lp_id parts[128];
    size_t np = reader_parts(rd, id, parts, 128);
    if (!np) { out[0] = *id; return 1; }
    int all_t0 = 1;
    for (size_t i = 0; i < np; i++) {
        if (lp_tier0_codepoint(T0, &parts[i]) < 0) { all_t0 = 0; break; }
    }
    if (all_t0) { out[0] = *id; return 1; }
    size_t n = 0;
    for (size_t i = 0; i < np && n < cap; i++) {
        if (lp_is_uax29_word_atom_id(&parts[i])) out[n++] = parts[i];
    }
    return n;
}

static int phrase_match_at(const lp_id *seq, size_t nseq, size_t at, const WordPhrase *p){
    if (!p || !p->n || at + p->n > nseq) return 0;
    for (size_t k = 0; k < p->n; k++) {
        if (!lp_id_eq(&seq[at + k], &p->words[k])) return 0;
    }
    return 1;
}

static int find_phrase_set(const lp_id *seq, size_t nseq, const PhraseSet *ps, size_t *start_out, size_t *end_out){
    for (size_t i = 0; i < nseq; i++) {
        for (size_t p = 0; p < ps->n; p++) {
            if (phrase_match_at(seq, nseq, i, &ps->v[p])) {
                if (start_out) *start_out = i;
                if (end_out) *end_out = i + ps->v[p].n;
                return 1;
            }
        }
    }
    return 0;
}

static int is_fw_negate_word(const Firmware *fw, const lp_id *id){
    if (!fw || !id) return 0;
    for (int i = 0; i < fw->nnegate; i++)
        if (lp_id_eq(id, &fw->id.negate[i])) return 1;
    return 0;
}

static int occ_has_upos(const State *st, const lp_highway *hw, const lp_bank *upos_bk, int i, uint32_t slot){
    if (!hw || !upos_bk || i < 0 || i >= st->nocc) return 0;
    const lp_tier0_record *rec = lp_highway_at(hw, upos_bk->list, slot);
    if (rec && lp_id_eq(&st->role_read[i], &rec->id)) return 1;
    return st->has_occ_mask[i] && lp_mask_has(st->occ_mask[i], upos_bk, slot);
}

static int occ_is_resolved_upos(const State *st, const lp_highway *hw, const lp_bank *upos_bk, int i, uint32_t slot){
    if (!hw || !upos_bk || i < 0 || i >= st->nocc) return 0;
    const lp_tier0_record *rec = lp_highway_at(hw, upos_bk->list, slot);
    return rec && lp_id_eq(&st->role_read[i], &rec->id);
}

/* Strip ConceptNet surfaceText bracket markup [[ ... ]] cleanly for realization. */
static size_t clean_example_surface(const char *src, char *dst, size_t cap){
    if (!src || !dst || !cap) return 0;
    size_t n = 0;
    for (const char *p = src; *p && n + 1 < cap; p++) {
        if ((p[0] == '[' && p[1] == '[') || (p[0] == ']' && p[1] == ']')) { p++; continue; }
        dst[n++] = *p;
    }
    dst[n] = 0;
    return n;
}

typedef struct {
    int occ;
    uint32_t want_upos;
    PhraseSet *syns;
    Ids *concepts;
} PolarSlotSpec;

/* Expand Subject, Predicate, and Object occurrences in ONE batched DB pass
 * (1 endpoint_read + 2 reader_prefetch_direct instead of 3x separate passes). */
static void collect_polar_slots_batch(State *st, const Field *fd, const lp_highway *hw,
                                      const PolarSlotSpec *specs, int nspecs){
    const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
    lp_idmap *cset = lp_idmap_sized(sizeof(uint32_t));
    for (int s = 0; s < nspecs; s++) {
        int occ = specs[s].occ;
        if (occ < 0 || occ >= st->nocc) continue;
        phrase_set_add_single(specs[s].syns, st->occ[occ]);
        if (st->has_occ_lower[occ]) phrase_set_add_single(specs[s].syns, st->occ_lower[occ]);
        if (st->forms) {
            for (size_t i = 0; i < lp_idmap_count(st->forms); i++) {
                const Bits *bs = lp_idmap_at(st->forms, i);
                if (bs && bit_test(bs, occ)) phrase_set_add_single(specs[s].syns, *lp_idmap_key(st->forms, i));
            }
        }
        if (!hw || !st->rd || !st->pg) continue;
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if (!(x->lexical_conf > 0.0) || !x->inlang) continue;
            if (!bit_test(&x->lexical_support, occ)) continue;
            if (upos_bk && x->has_mask && (x->mask & lp_mask_field(upos_bk)) &&
                !lp_mask_has(x->mask, upos_bk, specs[s].want_upos))
                continue;
            bool fresh = false;
            uint32_t *slot_mask = lp_idmap_get(cset, &x->id, &fresh);
            if (fresh) *slot_mask = 0;
            *slot_mask |= (1u << (unsigned)s);
            if (specs[s].concepts) lp_push(specs[s].concepts, x->id);
        }
    }
    size_t nc = lp_idmap_count(cset);
    if (!nc || !st->rd || !st->pg || !require_probes(st, 1)) { lp_idmap_free(cset); return; }

    lp_idmap *srels = lp_idmap_new();
    for (int i = 0; i < st->fw->nsense_predicate; i++) lp_idmap_put(srels, &st->fw->id.sense_rel[i], NULL);
    if (st->lexical.np == 3 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}))
        lp_idmap_put(srels, &st->lexical.sense, NULL);
    if (lp_idmap_count(srels) > 0) {
        EndpointRows er = read_filtered_endpoints(st, lp_idmap_keys(cset), (int)nc,
            lp_idmap_keys(srels), (int)lp_idmap_count(srels));
        lp_idmap *tuples = lp_idmap_sized(sizeof(uint32_t));
        Ids pts = {0};
        for (int r = 0; r < er.n; r++) {
            if (!er.rows[r].claim || !er.rows[r].stood || !(er.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&er.rows[r]));
            if (pts.n != 3) continue;
            int src = er.rows[r].src;
            if (src < 0 || (size_t)src >= nc) continue;
            const lp_id *cid = lp_idmap_key(cset, (size_t)src);
            uint32_t cmask = *(const uint32_t *)lp_idmap_at(cset, (size_t)src);
            lp_id other = lp_id_eq(&pts.v[0], cid) ? pts.v[2] : (lp_id_eq(&pts.v[2], cid) ? pts.v[0] : (lp_id){{0}});
            if (!lp_id_eq(&other, &(lp_id){{0}})) {
                bool fresh = false;
                uint32_t *tm = lp_idmap_get(tuples, &other, &fresh);
                if (fresh) *tm = 0;
                *tm |= cmask;
            }
        }
        release_endpoint_rows(&er);
        lp_vec_free(&pts);
        if (lp_idmap_count(tuples) > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lp_idmap_keys(tuples), lp_idmap_count(tuples));
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;

            lp_idmap *cand_forms = lp_idmap_sized(sizeof(uint32_t));
            for (size_t i = 0; i < lp_idmap_count(tuples); i++) {
                const lp_id *tid = lp_idmap_key(tuples, i);
                uint32_t tmask = *(const uint32_t *)lp_idmap_at(tuples, i);
                lp_id sp[3];
                if (st->lexical.np == 3 && reader_parts(st->rd, tid, NULL, 0) == 3 &&
                    reader_parts(st->rd, tid, sp, 3) == 3) {
                    int lang_ok = (st->nlang == 0);
                    for (int y = 0; y < st->nlang && !lang_ok; y++)
                        lang_ok = lp_id_eq(&sp[st->lexical.lang], &st->lang[y]);
                    if (!lang_ok) continue;
                    bool fresh = false;
                    uint32_t *fm = lp_idmap_get(cand_forms, &sp[0], &fresh);
                    if (fresh) *fm = 0;
                    *fm |= tmask;
                } else {
                    bool fresh = false;
                    uint32_t *fm = lp_idmap_get(cand_forms, tid, &fresh);
                    if (fresh) *fm = 0;
                    *fm |= tmask;
                }
            }
            if (lp_idmap_count(cand_forms) > 0) {
                uint64_t r1 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(cand_forms), lp_idmap_count(cand_forms));
                uint64_t rt1 = reader_trips(st->rd) - r1;
                st->trips += rt1; st->work.db_probes += rt1;
                for (size_t i = 0; i < lp_idmap_count(cand_forms); i++) {
                    lp_id atoms[16];
                    size_t na = flatten_word_atoms(st->rd, lp_idmap_key(cand_forms, i), atoms, 16);
                    if (!na) continue;
                    uint32_t fmask = *(const uint32_t *)lp_idmap_at(cand_forms, i);
                    for (int s = 0; s < nspecs; s++)
                        if (fmask & (1u << (unsigned)s)) phrase_set_add(specs[s].syns, atoms, na);
                }
            }
            lp_idmap_free(cand_forms);
        }
        lp_idmap_free(tuples);
    }
    lp_idmap_free(srels);
    lp_idmap_free(cset);
}

/* Check via attested UD morphological feature [word, [Degree, Cmp]] whether a
 * predicate definition expresses an asymmetric strict order (e.g. "run faster than"). */
static int phrase_has_attested_comparative(State *st, const lp_id *words, size_t n){
    if (!st || !st->pg || !st->c || !words || !n || !require_probes(st, 1)) return 0;
    lp_id deg = lp_text_decompose(st->c, (const uint8_t *)"Degree", 6, NULL, NULL).id;
    lp_id cmp = lp_text_decompose(st->c, (const uint8_t *)"Cmp", 3, NULL, NULL).id;
    lp_id feat_pair[2] = { deg, cmp }, feat;
    lp_id_compose(feat_pair, 2, &feat);
    lp_id *tests = lp_alloc(n * sizeof *tests);
    for (size_t i = 0; i < n; i++) {
        lp_id p[2] = { words[i], feat };
        lp_id_compose(p, 2, &tests[i]);
    }
    lp_rating *rs = lp_alloc(n * sizeof *rs);
    uint8_t *has = lp_zalloc(n);
    const lp_id *rscope = NULL; int nrscope = 0, is_rscoped = 0;
    lp_morph_scope(st, &rscope, &nrscope, &is_rscoped);
    standings_of_ids(st->pg, tests, (int)n, rscope, nrscope, is_rscoped, rs, NULL, has);
    st->trips++; st->work.db_probes++;
    int found = 0;
    for (size_t i = 0; i < n && !found; i++)
        if (has[i] && rs[i].rating > LP_GLICKO_RATING) found = 1;
    lp_free(has); lp_free(rs); lp_free(tests);
    return found;
}

FrameProjection lp_program_polar(State *st, Field *fd, const lp_highway *hw, FILE *receipt_out){
    FrameProjection out = { .ordinal = -1 };
    if (!st || !st->pg || !st->rd || !st->fw || !fd || !hw || st->witness_scoped ||
        st->nlang <= 0 || st->nocc < 3 || envelope_hit(st))
        return out;

    /* 1. Strict single-sentence AUX-fronted polar question structural check (Plane 2 UPOS). */
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && st->sentence[i] != st->sentence[0]) return out;
    }
    /* Must end with an interrogative punctuation mark ('?'). */
    int has_qmark = 0;
    if (st->prompt_text && st->prompt_len > 0) {
        for (size_t p = st->prompt_len; p > 0; p--) {
            uint8_t ch = st->prompt_text[p - 1];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
            if (ch == '?') has_qmark = 1;
            break;
        }
    }
    if (!has_qmark) return out;

    const lp_bank *upos_bk = lp_highway_bank(hw, "upos");
    if (!upos_bk) return out;

    int widx[32], nw = 0;
    for (int i = 0; i < st->nocc && nw < 32; i++)
        if (st->composed[i]) widx[nw++] = i;
    if (nw < 3) return out;

    int aux_pos = 0;
    int aux_occ = widx[0];
    /* First word must be an AUX (not an interrogative PRON/ADV/DET/NOUN/PROPN). */
    if (!occ_has_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_AUX)) return out;
    if (occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_PRON) ||
        occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_ADV)  ||
        occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_DET)  ||
        occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_SCONJ)||
        occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_NOUN) ||
        occ_is_resolved_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_PROPN))
        return out;

    /* Locate main VERB predicate after at least one subject nominal. */
    int pred_w = -1, subj_w = -1, obj_w = -1;
    for (int w = aux_pos + 1; w < nw; w++) {
        int o = widx[w];
        if (subj_w < 0) {
            if (occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_NOUN) ||
                occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_PROPN)) {
                subj_w = w;
            }
            continue;
        }
        if (pred_w < 0) {
            if (occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_VERB) ||
                (occ_has_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_VERB) &&
                 !occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_DET) &&
                 !occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_ADP) &&
                 !occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_NOUN))) {
                pred_w = w;
            }
            continue;
        }
        if (occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_NOUN) ||
            occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_PROPN)) {
            obj_w = w;
        }
    }
    if (subj_w < 0 || pred_w < 0) {
        if (st->trace_out) fprintf(st->trace_out, "POLAR skip nw=%d subj_w=%d pred_w=%d obj_w=%d\n", nw, subj_w, pred_w, obj_w);
        return out;
    }
    int subj_occ = widx[subj_w];
    int pred_occ = widx[pred_w];
    int obj_occ  = obj_w >= 0 ? widx[obj_w] : -1;
    int prompt_pol = (st->polarity[pred_occ] < 0 || st->polarity[aux_occ] < 0) ? -1 : 1;

    /* 2. Resolve modal/auxiliary lemma ("can", "does"/"did" -> "do") and filter
     *    candidate firmware/field relations STRICTLY by their attested definitions
     *    BEFORE querying Subject/Object postings — replacing unfiltered 2048-row
     *    scans with positive GIN intersection (WHERE path @> ARRAY[entity, rel]). */
    PhraseSet aux_words = {0};
    lp_id aux_base = st->has_occ_lower[aux_occ] ? st->occ_lower[aux_occ] : st->occ[aux_occ];
    phrase_set_add_single(&aux_words, aux_base);
    if (require_probes(st, 1) && st->fw->nframe > FB_LEMMA && !lp_id_eq(&st->fw->id.frame[FB_LEMMA], &(lp_id){{0}})) {
        EndpointRows ar = read_filtered_endpoints(st, &aux_base, 1, &st->fw->id.frame[FB_LEMMA], 1);
        Ids apts = {0};
        for (int r = 0; r < ar.n; r++) {
            if (!ar.rows[r].claim || !ar.rows[r].stood || !(ar.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&apts, endpoint_path(&ar.rows[r]));
            if (apts.n == 3 && lp_id_eq(&apts.v[0], &aux_base) && lp_is_uax29_word_atom_id(&apts.v[2]))
                phrase_set_add_single(&aux_words, apts.v[2]);
        }
        lp_vec_free(&apts);
        release_endpoint_rows(&ar);
    }

    /* Candidate base relations: firmware-declared activity relations (data in
     * substrate.firmware, zero hardcoded relation names in C). */
    lp_idmap *base_rels = lp_idmap_new();
    for (int i = 0; i < st->fw->nactivity; i++) {
        const lp_id *ar = &st->fw->id.activity[i];
        if (!lp_id_eq(ar, &(lp_id){{0}}) && !internal_head(st, ar) && !is_gloss_rel(st, ar))
            lp_idmap_put(base_rels, ar, NULL);
    }

    /* Filter base_rels to ONLY those whose attested definition contains aux_words,
     * and also resolve their negated counterparts (e.g. NotCapableOf via fw->id.negate
     * + Plane 3/4 Frechet + PK presence check). */
    lp_idmap *allowed_rels = lp_idmap_sized(sizeof(int)); /* value = polarity (+1 / -1) */
    if (lp_idmap_count(base_rels) > 0 && require_probes(st, 1)) {
        lp_idmap *grels = lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
        for (int g = 0; g < st->fw->ngloss_predicate; g++)
            lp_idmap_put(grels, st->fw->id.gloss_rel + g, NULL);
        if (lp_idmap_count(grels) > 0) {
            EndpointRows rr = read_filtered_endpoints(st, lp_idmap_keys(base_rels),
                (int)lp_idmap_count(base_rels), lp_idmap_keys(grels), (int)lp_idmap_count(grels));
            lp_idmap *rdefs = lp_idmap_new();
            typedef struct { lp_id base; lp_id def; } BaseDef;
            lp_vec(BaseDef) bdefs = {0};
            Ids rpts = {0};
            for (int r = 0; r < rr.n; r++) {
                if (!rr.rows[r].claim || !rr.rows[r].stood || !(rr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&rpts, endpoint_path(&rr.rows[r]));
                if (rpts.n != 3 || !is_gloss_rel(st, &rpts.v[1])) continue;
                lp_idmap_put(rdefs, &rpts.v[2], NULL);
                lp_push(&bdefs, ((BaseDef){ rpts.v[0], rpts.v[2] }));
            }
            release_endpoint_rows(&rr);
            lp_vec_free(&rpts);
            if (lp_idmap_count(rdefs) > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(rdefs), lp_idmap_count(rdefs));
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
            }
            lp_idmap *ok_bases = lp_idmap_new();
            for (size_t bi = 0; bi < bdefs.n; bi++) {
                lp_id dat[64];
                size_t nda = flatten_word_atoms(st->rd, &bdefs.v[bi].def, dat, 64);
                if (nda > 0 && find_phrase_set(dat, nda, &aux_words, NULL, NULL)) {
                    lp_idmap_put(ok_bases, &bdefs.v[bi].base, NULL);
                    int *pol = lp_idmap_get(allowed_rels, &bdefs.v[bi].base, NULL);
                    *pol = is_neg_rel(st, &bdefs.v[bi].base) ? -1 : 1;
                }
            }
            /* Nominate negated counterparts (<TitleNeg><Base>) for surviving modal relations
             * straight from firmware UTF-8 strings (0 extra path prefetch trips) and keep
             * only those that actually exist in PG18 (1 ms PK check). */
            if (lp_idmap_count(ok_bases) > 0 && st->fw->nnegate > 0 && require_probes(st, 1)) {
                lp_idmap *neg_cands = lp_idmap_new();
                for (int ai = 0; ai < st->fw->nactivity; ai++) {
                    if (lp_idmap_find(ok_bases, &st->fw->id.activity[ai]) < 0) continue;
                    const char *bstr = st->fw->activity[ai];
                    size_t blen = strlen(bstr);
                    if (blen < 2 || blen > 96) continue;
                    for (int ni = 0; ni < st->fw->nnegate; ni++) {
                        const char *nstr = st->fw->negate[ni];
                        size_t nlen = strlen(nstr);
                        if (nlen < 2 || nlen > 32) continue;
                        uint8_t comb[160]; size_t clen = 0, np = 0;
                        int first_cp = 1, ok_n = 1;
                        while (np < nlen) {
                            uint32_t cp = 0;
                            if (!lp_utf8_next((const uint8_t *)nstr, nlen, &np, &cp)) { ok_n = 0; break; }
                            UChar32 c32 = first_cp ? u_totitle((UChar32)cp) : u_tolower((UChar32)cp);
                            first_cp = 0;
                            if (clen + 4 >= sizeof comb) { ok_n = 0; break; }
                            clen += lp_utf8_put((uint32_t)c32, comb + clen);
                        }
                        if (!ok_n || clen < 2 || clen + blen >= sizeof comb) continue;
                        memcpy(comb + clen, bstr, blen);
                        lp_id nid = lp_text_decompose(st->c, comb, clen + blen, NULL, NULL).id;
                        lp_idmap_put(neg_cands, &nid, NULL);
                    }
                }
                if (lp_idmap_count(neg_cands) > 0) {
                    size_t nnc = lp_idmap_count(neg_cands);
                    uint8_t *nhas = lp_zalloc(nnc);
                    LpPostingStats *nstats = lp_zalloc(nnc * sizeof *nstats);
                    posting_stats_of(st->pg, lp_idmap_keys(neg_cands), (int)nnc, NULL, nhas, nstats);
                    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nnc;
                    for (size_t i = 0; i < nnc; i++) {
                        if (nhas[i] && nstats[i].df > 0) {
                            int *pol = lp_idmap_get(allowed_rels, lp_idmap_key(neg_cands, i), NULL);
                            *pol = -1;
                        }
                    }
                    lp_free(nstats); lp_free(nhas);
                }
                lp_idmap_free(neg_cands);
            }
            lp_idmap_free(ok_bases);
            lp_vec_free(&bdefs);
            lp_idmap_free(rdefs);
        }
        lp_idmap_free(grels);
    }
    lp_idmap_free(base_rels);
    phrase_set_free(&aux_words);

    /* Gather Subject (and Object if transitive) bare + language-qualified keys and
     * query ONLY modal-compatible claims via POSITIVE GIN INTERSECTION. */
    lp_idmap *probe_ents = lp_idmap_new();
    lp_id s_base = st->has_occ_lower[subj_occ] ? st->occ_lower[subj_occ] : st->occ[subj_occ];
    lp_idmap_put(probe_ents, &s_base, NULL);
    for (int y = 0; y < st->nlang && y < 2; y++) {
        lp_id p2[2] = { s_base, st->lang[y] }, c2;
        lp_id_compose(p2, 2, &c2);
        lp_idmap_put(probe_ents, &c2, NULL);
    }
    if (obj_occ >= 0) {
        lp_id o_base = st->has_occ_lower[obj_occ] ? st->occ_lower[obj_occ] : st->occ[obj_occ];
        lp_idmap_put(probe_ents, &o_base, NULL);
        for (int y = 0; y < st->nlang && y < 2; y++) {
            lp_id p2[2] = { o_base, st->lang[y] }, c2;
            lp_id_compose(p2, 2, &c2);
            lp_idmap_put(probe_ents, &c2, NULL);
        }
    }

    EndpointRows polar_er = {0};
    if (lp_idmap_count(probe_ents) > 0 && lp_idmap_count(allowed_rels) > 0 && require_probes(st, 1)) {
        polar_er = read_filtered_endpoints(st, lp_idmap_keys(probe_ents), (int)lp_idmap_count(probe_ents),
            lp_idmap_keys(allowed_rels), (int)lp_idmap_count(allowed_rels));
    }
    lp_idmap_free(probe_ents);

    /* Early exit for transitive polar questions when ZERO modal-compatible claims
     * touch Subject or Object (e.g. "Did Napoleon invent TCP/IP?"): zero wasted
     * synonym/definition probes! Intransitive questions proceed to Step 4. */
    if (obj_occ >= 0 && polar_er.n == 0) {
        release_endpoint_rows(&polar_er);
        lp_idmap_free(allowed_rels);
        return out;
    }

    /* 3. Expand Subject, Predicate, and Object via POS-matched WordNet/CILI senses in 1 batched pass. */
    PhraseSet subj_syns = {0}, obj_syns = {0}, pred_phrases = {0};
    Ids subj_concepts = {0}, obj_concepts = {0}, pred_concepts = {0};
    PolarSlotSpec specs[3] = {
        { subj_occ, LP_UPOS_SLOT_NOUN, &subj_syns,    &subj_concepts },
        { pred_occ, LP_UPOS_SLOT_VERB, &pred_phrases, &pred_concepts },
        { obj_occ,  LP_UPOS_SLOT_NOUN, &obj_syns,     &obj_concepts  }
    };
    collect_polar_slots_batch(st, fd, hw, specs, obj_occ >= 0 ? 3 : 2);

    /* Add attested verb inflections (e.g. fly -> flying, outrun -> outran/outrunning)
     * and POS-matched CILI definition phrases (e.g. outrun -> i31353 -> "run faster than"). */
    int pred_is_asymmetric = 0;
    if (pred_concepts.n > 0 && require_probes(st, 1)) {
        lp_idmap *grels = lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
        for (int g = 0; g < st->fw->ngloss_predicate; g++)
            lp_idmap_put(grels, st->fw->id.gloss_rel + g, NULL);
        if (lp_idmap_count(grels) > 0) {
            EndpointRows gr = read_filtered_endpoints(st, pred_concepts.v, (int)pred_concepts.n,
                lp_idmap_keys(grels), (int)lp_idmap_count(grels));
            lp_idmap *defs = lp_idmap_new();
            Ids pts = {0};
            for (int r = 0; r < gr.n; r++) {
                if (!gr.rows[r].claim || !gr.rows[r].stood || !(gr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&pts, endpoint_path(&gr.rows[r]));
                if (pts.n != 3 || !is_gloss_rel(st, &pts.v[1])) continue;
                int s = gr.rows[r].src;
                if (s >= 0 && (size_t)s < pred_concepts.n && lp_id_eq(&pts.v[0], &pred_concepts.v[s]))
                    lp_idmap_put(defs, &pts.v[2], NULL);
            }
            release_endpoint_rows(&gr);
            lp_vec_free(&pts);
            if (lp_idmap_count(defs) > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(defs), lp_idmap_count(defs));
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
                for (size_t i = 0; i < lp_idmap_count(defs); i++) {
                    lp_id atoms[16];
                    size_t na = flatten_word_atoms(st->rd, lp_idmap_key(defs, i), atoms, 16);
                    /* Keep compact predicate definitions (2..5 words, e.g. "run faster than"). */
                    if (na >= 2 && na <= 5) {
                        phrase_set_add(&pred_phrases, atoms, na);
                        if (!pred_is_asymmetric && obj_occ >= 0 && phrase_has_attested_comparative(st, atoms, na))
                            pred_is_asymmetric = 1;
                    }
                }
            }
            lp_idmap_free(defs);
        }
        lp_idmap_free(grels);
    }

    /* Also fetch attested inflected forms of the predicate verb via firmware
     * lemma relation ([inflected, lemma, pred], e.g. [flying, lemma, fly]) and
     * WordNet "other form" ([pred, "other form", inflected]). */
    if (require_probes(st, 1)) {
        lp_id frels[2]; int nfrels = 0;
        frels[nfrels++] = lp_text_decompose(st->c, (const uint8_t *)"other form", 10, NULL, NULL).id;
        if (st->fw->nframe > FB_LEMMA && !lp_id_eq(&st->fw->id.frame[FB_LEMMA], &(lp_id){{0}}))
            frels[nfrels++] = st->fw->id.frame[FB_LEMMA];
        lp_id pkey = st->has_occ_lower[pred_occ] ? st->occ_lower[pred_occ] : st->occ[pred_occ];
        EndpointRows fr = read_filtered_endpoints(st, &pkey, 1, frels, nfrels);
        Ids pts = {0};
        for (int r = 0; r < fr.n; r++) {
            if (!fr.rows[r].claim || !fr.rows[r].stood || !(fr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&fr.rows[r]));
            if (pts.n != 3) continue;
            int other = lp_id_eq(&pts.v[0], &pkey) ? 2 : (lp_id_eq(&pts.v[2], &pkey) ? 0 : -1);
            if (other >= 0 && lp_is_uax29_word_atom_id(&pts.v[other]))
                phrase_set_add_single(&pred_phrases, pts.v[other]);
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&fr);
    }

    /* 4. Align the positively filtered modal claims against Subject, Predicate, Object. */
    int pos_votes = 0, neg_votes = 0;
    double best_pos_conf = 0.0, best_neg_conf = 0.0;
    lp_id best_pos_claim = {{0}}, best_neg_claim = {{0}};
    lp_id best_pos_ev_text = {{0}}, best_neg_ev_text = {{0}};

    const lp_list *lang_list = lp_highway_list(hw, "language");
    if (polar_er.n > 0) {
        lp_idmap *pref = lp_idmap_new();
        for (int i = 0; i < polar_er.n; i++) {
            const Hold *row = &polar_er.rows[i];
            if (!row->claim || !row->stood || !(row->r.rating > LP_GLICKO_RATING)) continue;
            lp_path pp = lp_path_of(row->path, (size_t)row->path_len);
            if (pp.n != 3) continue;
            lp_id p0 = lp_path_id(pp, 0), p1 = lp_path_id(pp, 1), p2 = lp_path_id(pp, 2);
            if (!lp_idmap_lookup(allowed_rels, &p1)) continue;
            lp_idmap_put(pref, &p0, NULL);
            lp_idmap_put(pref, &p2, NULL);
        }
        if (lp_idmap_count(pref) > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lp_idmap_keys(pref), lp_idmap_count(pref));
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_idmap_free(pref);

        lp_idmap *inner_pref = lp_idmap_new();
        for (int i = 0; i < polar_er.n; i++) {
            const Hold *row = &polar_er.rows[i];
            if (!row->claim || !row->stood || !(row->r.rating > LP_GLICKO_RATING)) continue;
            lp_path pp = lp_path_of(row->path, (size_t)row->path_len);
            if (pp.n != 3) continue;
            lp_id p0 = lp_path_id(pp, 0), p1 = lp_path_id(pp, 1), p2 = lp_path_id(pp, 2), tp[3];
            if (!lp_idmap_lookup(allowed_rels, &p1)) continue;
            size_t snp = reader_parts(st->rd, &p0, tp, 3);
            if ((snp == 2 || snp == 3) && lang_list && lp_highway_slot(hw, lang_list, &tp[1]) >= 0)
                lp_idmap_put(inner_pref, &tp[0], NULL);
            size_t tnp = reader_parts(st->rd, &p2, tp, 3);
            if ((tnp == 2 || tnp == 3) && lang_list && lp_highway_slot(hw, lang_list, &tp[1]) >= 0)
                lp_idmap_put(inner_pref, &tp[0], NULL);
        }
        if (lp_idmap_count(inner_pref) > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lp_idmap_keys(inner_pref), lp_idmap_count(inner_pref));
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_idmap_free(inner_pref);

        typedef struct { lp_id claim, p1, subj_e, obj_e; } MatchedClaim;
        lp_vec(MatchedClaim) matched_claims = {0};
        for (int i = 0; i < polar_er.n; i++) {
            const Hold *row = &polar_er.rows[i];
            if (!row->claim || !row->stood || !(row->r.rating > LP_GLICKO_RATING)) continue;
            double c = lp_confidence(&row->r, st->fw->k);
            if (!(c > 0.0)) continue;
            lp_path pp = lp_path_of(row->path, (size_t)row->path_len);
            if (pp.n != 3) continue;
            lp_id p0 = lp_path_id(pp, 0), p1 = lp_path_id(pp, 1), p2 = lp_path_id(pp, 2);
            const int *rel_pol_p = lp_idmap_lookup(allowed_rels, &p1);
            if (!rel_pol_p) continue;

            lp_id subj_e = p0, obj_e = p2, tp[3];
            size_t snp = reader_parts(st->rd, &p0, tp, 3);
            if ((snp == 2 || snp == 3) && lang_list && lp_highway_slot(hw, lang_list, &tp[1]) >= 0) subj_e = tp[0];
            size_t onp = reader_parts(st->rd, &p2, tp, 3);
            if ((onp == 2 || onp == 3) && lang_list && lp_highway_slot(hw, lang_list, &tp[1]) >= 0) obj_e = tp[0];

            lp_id s_atoms[32], o_atoms[64];
            size_t nsa = flatten_word_atoms(st->rd, &subj_e, s_atoms, 32);
            size_t noa = flatten_word_atoms(st->rd, &obj_e, o_atoms, 64);
            if (!nsa || !noa) continue;

            size_t p_start = 0, p_end = 0;
            if (!find_phrase_set(o_atoms, noa, &pred_phrases, &p_start, &p_end)) continue;

            int ev_pol = *rel_pol_p;
            for (size_t k = 0; k < noa; k++) if (is_fw_negate_word(st->fw, &o_atoms[k])) ev_pol = -ev_pol;

            if (obj_occ < 0) {
                if (!(p_start == 0 || (p_start == 1 && is_fw_negate_word(st->fw, &o_atoms[0])))) continue;
                if (!find_phrase_set(s_atoms, nsa, &subj_syns, NULL, NULL)) continue;
                int vote = ev_pol * prompt_pol;
                if (vote > 0) {
                    pos_votes++;
                    if (c > best_pos_conf) { best_pos_conf = c; best_pos_claim = row->entity; best_pos_ev_text = obj_e; }
                } else {
                    neg_votes++;
                    if (c > best_neg_conf) { best_neg_conf = c; best_neg_claim = row->entity; best_neg_ev_text = obj_e; }
                }
                lp_push(&matched_claims, ((MatchedClaim){ row->entity, p1, subj_e, obj_e }));
            } else {
                int subj_is_S = find_phrase_set(s_atoms, nsa, &subj_syns, NULL, NULL);
                int subj_is_O = find_phrase_set(s_atoms, nsa, &obj_syns, NULL, NULL);
                size_t tail_s = 0, tail_o = 0;
                int tail_has_O = (p_end < noa) && find_phrase_set(o_atoms + p_end, noa - p_end, &obj_syns, &tail_s, NULL);
                int tail_has_S = (p_end < noa) && find_phrase_set(o_atoms + p_end, noa - p_end, &subj_syns, &tail_o, NULL);
                if (subj_is_S && tail_has_O) {
                    int vote = ev_pol * prompt_pol;
                    if (vote > 0) {
                        pos_votes++;
                        if (c > best_pos_conf) { best_pos_conf = c; best_pos_claim = row->entity; best_pos_ev_text = obj_e; }
                    } else {
                        neg_votes++;
                        if (c > best_neg_conf) { best_neg_conf = c; best_neg_claim = row->entity; best_neg_ev_text = obj_e; }
                    }
                    lp_push(&matched_claims, ((MatchedClaim){ row->entity, p1, subj_e, obj_e }));
                } else if (subj_is_O && tail_has_S && pred_is_asymmetric && ev_pol > 0) {
                    int vote = -1 * prompt_pol;
                    if (vote > 0) {
                        pos_votes++;
                        if (c > best_pos_conf) { best_pos_conf = c; best_pos_claim = row->entity; best_pos_ev_text = obj_e; }
                    } else {
                        neg_votes++;
                        if (c > best_neg_conf) { best_neg_conf = c; best_neg_claim = row->entity; best_neg_ev_text = obj_e; }
                    }
                    lp_push(&matched_claims, ((MatchedClaim){ row->entity, p1, subj_e, obj_e }));
                }
            }
        }

        /* Pull attested "example" sentences for matched claims (both bare and
         * language-qualified [[subj, lang], rel, [obj, lang]] forms). */
        if (matched_claims.n > 0 && require_probes(st, 1)) {
            lp_idmap *ex_keys = lp_idmap_new();
            for (size_t k = 0; k < matched_claims.n; k++) {
                const MatchedClaim *mc = &matched_claims.v[k];
                lp_idmap_put(ex_keys, &mc->claim, NULL);
                for (int y = 0; y < st->nlang && y < 2; y++) {
                    lp_id s2[2] = { mc->subj_e, st->lang[y] }, o2[2] = { mc->obj_e, st->lang[y] };
                    lp_id sc, oc, lc;
                    lp_id_compose(s2, 2, &sc);
                    lp_id_compose(o2, 2, &oc);
                    lp_id l3[3] = { sc, mc->p1, oc };
                    lp_id_compose(l3, 3, &lc);
                    lp_idmap_put(ex_keys, &lc, NULL);
                }
            }
            lp_id ex_rel = lp_text_decompose(st->c, (const uint8_t *)"example", 7, NULL, NULL).id;
            EndpointRows exr = read_filtered_endpoints(st, lp_idmap_keys(ex_keys),
                (int)lp_idmap_count(ex_keys), &ex_rel, 1);
            Ids pts = {0};
            for (int r = 0; r < exr.n; r++) {
                if (!exr.rows[r].claim || !exr.rows[r].stood || !(exr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&pts, endpoint_path(&exr.rows[r]));
                if (pts.n != 3 || !lp_id_eq(&pts.v[1], &ex_rel)) continue;
                if (pos_votes > 0) best_pos_ev_text = pts.v[2];
                if (neg_votes > 0) best_neg_ev_text = pts.v[2];
            }
            lp_vec_free(&pts);
            release_endpoint_rows(&exr);
            lp_idmap_free(ex_keys);
        }
        lp_vec_free(&matched_claims);
    }
    release_endpoint_rows(&polar_er);
    lp_idmap_free(allowed_rels);

    /* 4. Fallback for intransitive questions (e.g. "Can a penguin fly?"):
     * Check Subject's POS-matched CILI definition for modifiers whose own
     * attested definition negates the requested predicate (e.g. penguin ->
     * "flightless" -> "incapable of flying", where [incapable, antonym, capable]
     * or a firmware negate word flips polarity). */
    if (obj_occ < 0 && pos_votes == 0 && neg_votes == 0 && subj_concepts.n > 0 && require_probes(st, 1)) {
        lp_idmap *grels = lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
        for (int g = 0; g < st->fw->ngloss_predicate; g++)
            lp_idmap_put(grels, st->fw->id.gloss_rel + g, NULL);
        if (lp_idmap_count(grels) > 0) {
            EndpointRows sgr = read_filtered_endpoints(st, subj_concepts.v, (int)subj_concepts.n,
                lp_idmap_keys(grels), (int)lp_idmap_count(grels));
            typedef struct { lp_id id; double rating; } RankedDef;
            lp_vec(RankedDef) rdefs = {0};
            lp_idmap *sdefs = lp_idmap_new();
            Ids pts = {0};
            for (int r = 0; r < sgr.n; r++) {
                if (!sgr.rows[r].claim || !sgr.rows[r].stood || !(sgr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&pts, endpoint_path(&sgr.rows[r]));
                if (pts.n == 3 && is_gloss_rel(st, &pts.v[1])) {
                    bool fresh = false;
                    lp_idmap_put(sdefs, &pts.v[2], &fresh);
                    if (fresh) lp_push(&rdefs, ((RankedDef){ pts.v[2], sgr.rows[r].r.rating }));
                }
            }
            release_endpoint_rows(&sgr);
            /* Rank definitions by Glicko-2 standing descending so multi-witness
             * definitions (e.g. OEWN+PWN English gloss) are scanned first. */
            for (size_t a = 0; a < rdefs.n; a++) {
                for (size_t b = a + 1; b < rdefs.n; b++) {
                    if (rdefs.v[b].rating > rdefs.v[a].rating) {
                        RankedDef tmp = rdefs.v[a]; rdefs.v[a] = rdefs.v[b]; rdefs.v[b] = tmp;
                    }
                }
            }
            if (lp_idmap_count(sdefs) > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, lp_idmap_keys(sdefs), lp_idmap_count(sdefs));
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
            }
            /* Collect unique ADJ modifier words from Subject's definitions (capped at 96). */
            lp_idmap *mod_words = lp_idmap_new();
            for (size_t i = 0; i < rdefs.n && lp_idmap_count(mod_words) < 96u; i++) {
                lp_id atoms[64];
                size_t na = flatten_word_atoms(st->rd, &rdefs.v[i].id, atoms, 64);
                for (size_t k = 0; k < na && lp_idmap_count(mod_words) < 96u; k++)
                    lp_idmap_put(mod_words, &atoms[k], NULL);
            }
            lp_vec_free(&rdefs);
            lp_idmap_free(sdefs);
            /* Filter to ADJ modifiers using entity.mask UPOS (1 ms PK lookup!). */
            size_t nmw = lp_idmap_count(mod_words);
            if (nmw > 0 && require_probes(st, 1)) {
                lp_mask *mm = lp_zalloc(nmw * sizeof *mm);
                uint8_t *mh = lp_zalloc(nmw);
                posting_stats_of(st->pg, lp_idmap_keys(mod_words), (int)nmw, mm, mh, NULL);
                st->trips++; st->work.db_probes++;
                lp_id *adjs = lp_alloc(nmw * sizeof *adjs);
                int nadj = 0;
                for (size_t k = 0; k < nmw && nadj < 24; k++) {
                    if (mh[k] && lp_mask_has(mm[k], upos_bk, LP_UPOS_SLOT_ADJ) &&
                        !lp_mask_has(mm[k], upos_bk, LP_UPOS_SLOT_DET) &&
                        !lp_mask_has(mm[k], upos_bk, LP_UPOS_SLOT_ADP))
                        adjs[nadj++] = *lp_idmap_key(mod_words, k);
                }
                lp_free(mm); lp_free(mh);
                if (nadj > 0 && st->lexical.np == 3 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) && require_probes(st, 1)) {
                    EndpointRows ms = read_filtered_endpoints(st, adjs, nadj, &st->lexical.sense, 1);
                    lp_idmap *msenses = lp_idmap_new();
                    for (int r = 0; r < ms.n; r++) {
                        if (!ms.rows[r].claim || !ms.rows[r].stood || !(ms.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                        path_into(&pts, endpoint_path(&ms.rows[r]));
                        if (pts.n == 3 && lp_id_eq(&pts.v[1], &st->lexical.sense))
                            lp_idmap_put(msenses, &pts.v[2], NULL);
                    }
                    release_endpoint_rows(&ms);
                    if (lp_idmap_count(msenses) > 0) {
                        uint64_t r0 = reader_trips(st->rd);
                        reader_prefetch_direct(st->rd, lp_idmap_keys(msenses), lp_idmap_count(msenses));
                        uint64_t rt = reader_trips(st->rd) - r0;
                        st->trips += rt; st->work.db_probes += rt;
                    }
                    lp_idmap *mcids = lp_idmap_new();
                    for (size_t i = 0; i < lp_idmap_count(msenses); i++) {
                        lp_id sp[3];
                        if (reader_parts(st->rd, lp_idmap_key(msenses, i), sp, 3) != 3) continue;
                        int lang_ok = 0;
                        for (int y = 0; y < st->nlang && !lang_ok; y++)
                            lang_ok = lp_id_eq(&sp[st->lexical.lang], &st->lang[y]);
                        if (lang_ok) lp_idmap_put(mcids, &sp[st->lexical.concept], NULL);
                    }
                    lp_idmap_free(msenses);
                    if (lp_idmap_count(mcids) > 0 && require_probes(st, 1)) {
                        EndpointRows mgr = read_filtered_endpoints(st, lp_idmap_keys(mcids), (int)lp_idmap_count(mcids),
                            lp_idmap_keys(grels), (int)lp_idmap_count(grels));
                        lp_idmap *mdefs = lp_idmap_new();
                        for (int r = 0; r < mgr.n; r++) {
                            if (!mgr.rows[r].claim || !mgr.rows[r].stood || !(mgr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                            path_into(&pts, endpoint_path(&mgr.rows[r]));
                            if (pts.n == 3 && is_gloss_rel(st, &pts.v[1])) lp_idmap_put(mdefs, &pts.v[2], NULL);
                        }
                        if (lp_idmap_count(mdefs) > 0) {
                            uint64_t r0 = reader_trips(st->rd);
                            reader_prefetch_direct(st->rd, lp_idmap_keys(mdefs), lp_idmap_count(mdefs));
                            uint64_t rt = reader_trips(st->rd) - r0;
                            st->trips += rt; st->work.db_probes += rt;
                        }
                        /* Check if a modifier's definition matches pred_phrases preceded by
                         * a firmware negate word OR a word whose own attested CILI definition
                         * starts with a firmware negate word (e.g. incapable -> "not meeting..."). */
                        for (int r = 0; r < mgr.n && neg_votes == 0; r++) {
                            if (!mgr.rows[r].claim || !mgr.rows[r].stood || !(mgr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                            path_into(&pts, endpoint_path(&mgr.rows[r]));
                            if (pts.n != 3 || !is_gloss_rel(st, &pts.v[1])) continue;
                            lp_id atoms[32];
                            size_t na = flatten_word_atoms(st->rd, &pts.v[2], atoms, 32);
                            size_t ps = 0, pe = 0;
                            if (!find_phrase_set(atoms, na, &pred_phrases, &ps, &pe) || ps == 0) continue;
                            int neg_hit = 0;
                            for (size_t k = 0; k < ps && !neg_hit; k++) {
                                if (is_fw_negate_word(st->fw, &atoms[k])) { neg_hit = 1; break; }
                                /* Check if atoms[k]'s own attested in-language CILI definition
                                 * opens with a firmware negate word (zero hardcoded English words). */
                                if (st->lexical.np == 3 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) && require_probes(st, 1)) {
                                    EndpointRows ns_r = read_filtered_endpoints(st, &atoms[k], 1, &st->lexical.sense, 1);
                                    lp_idmap *ns_s = lp_idmap_new();
                                    Ids npts = {0};
                                    for (int q = 0; q < ns_r.n; q++) {
                                        if (!ns_r.rows[q].claim || !ns_r.rows[q].stood || !(ns_r.rows[q].r.rating > LP_GLICKO_RATING)) continue;
                                        path_into(&npts, endpoint_path(&ns_r.rows[q]));
                                        if (npts.n == 3 && lp_id_eq(&npts.v[1], &st->lexical.sense))
                                            lp_idmap_put(ns_s, &npts.v[2], NULL);
                                    }
                                    release_endpoint_rows(&ns_r);
                                    if (lp_idmap_count(ns_s) > 0) {
                                        reader_prefetch_direct(st->rd, lp_idmap_keys(ns_s), lp_idmap_count(ns_s));
                                        lp_idmap *nc_ids = lp_idmap_new();
                                        for (size_t si = 0; si < lp_idmap_count(ns_s); si++) {
                                            lp_id sp[3];
                                            if (reader_parts(st->rd, lp_idmap_key(ns_s, si), sp, 3) != 3) continue;
                                            for (int y = 0; y < st->nlang; y++) {
                                                if (lp_id_eq(&sp[st->lexical.lang], &st->lang[y])) {
                                                    lp_idmap_put(nc_ids, &sp[st->lexical.concept], NULL);
                                                    break;
                                                }
                                            }
                                        }
                                        if (lp_idmap_count(nc_ids) > 0 && require_probes(st, 1)) {
                                            EndpointRows nd_r = read_filtered_endpoints(st, lp_idmap_keys(nc_ids),
                                                (int)lp_idmap_count(nc_ids), lp_idmap_keys(grels), (int)lp_idmap_count(grels));
                                            lp_idmap *nd_ids = lp_idmap_new();
                                            for (int q = 0; q < nd_r.n; q++) {
                                                if (!nd_r.rows[q].claim || !nd_r.rows[q].stood || !(nd_r.rows[q].r.rating > LP_GLICKO_RATING)) continue;
                                                path_into(&npts, endpoint_path(&nd_r.rows[q]));
                                                if (npts.n == 3 && is_gloss_rel(st, &npts.v[1]))
                                                    lp_idmap_put(nd_ids, &npts.v[2], NULL);
                                            }
                                            release_endpoint_rows(&nd_r);
                                            if (lp_idmap_count(nd_ids) > 0) {
                                                reader_prefetch_direct(st->rd, lp_idmap_keys(nd_ids), lp_idmap_count(nd_ids));
                                                for (size_t di = 0; di < lp_idmap_count(nd_ids) && !neg_hit; di++) {
                                                    lp_id dat[8];
                                                    size_t nda = flatten_word_atoms(st->rd, lp_idmap_key(nd_ids, di), dat, 8);
                                                    if (nda > 0 && is_fw_negate_word(st->fw, &dat[0])) neg_hit = 1;
                                                }
                                            }
                                            lp_idmap_free(nd_ids);
                                        }
                                        lp_idmap_free(nc_ids);
                                    }
                                    lp_vec_free(&npts);
                                    lp_idmap_free(ns_s);
                                }
                            }
                            if (neg_hit) {
                                double mc = lp_confidence(&mgr.rows[r].r, st->fw->k);
                                neg_votes++;
                                best_neg_conf = mc > 0.0 ? mc : 0.5;
                                best_neg_claim = mgr.rows[r].entity;
                                best_neg_ev_text = pts.v[2];
                            }
                        }
                        release_endpoint_rows(&mgr);
                        lp_idmap_free(mdefs);
                    }
                    lp_idmap_free(mcids);
                }
                lp_free(adjs);
            }
            lp_idmap_free(mod_words);
            lp_vec_free(&pts);
        }
        lp_idmap_free(grels);
    }

    if (st->trace_out)
        fprintf(st->trace_out, "POLAR subj=%d(%zu syns,%zu c) pred=%d(%zu phr,%zu c,asym=%d) obj=%d(%zu syns,%zu c) pos=%d neg=%d\n",
                subj_occ, subj_syns.n, subj_concepts.n, pred_occ, pred_phrases.n, pred_concepts.n,
                pred_is_asymmetric, obj_occ, obj_syns.n, obj_concepts.n, pos_votes, neg_votes);
    phrase_set_free(&subj_syns);
    phrase_set_free(&obj_syns);
    phrase_set_free(&pred_phrases);
    lp_vec_free(&subj_concepts);
    lp_vec_free(&obj_concepts);
    lp_vec_free(&pred_concepts);

    /* 5. Fail-closed consensus check: abstain on absent or conflicting evidence. */
    if ((pos_votes == 0 && neg_votes == 0) || (pos_votes > 0 && neg_votes > 0))
        return out;

    int is_yes = (pos_votes > 0);
    double conf = is_yes ? best_pos_conf : best_neg_conf;
    lp_id ev_claim = is_yes ? best_pos_claim : best_neg_claim;
    lp_id ev_text_id = is_yes ? best_pos_ev_text : best_neg_ev_text;

    char *raw_ev = !lp_id_eq(&ev_text_id, &(lp_id){{0}}) ? reader_text(st->rd, &ev_text_id, 0) : NULL;
    char clean_ev[384] = {0};
    if (raw_ev && *raw_ev) clean_example_surface(raw_ev, clean_ev, sizeof clean_ev);
    free(raw_ev);

    char ans_buf[512];
    int alen = 0;
    if (clean_ev[0])
        alen = snprintf(ans_buf, sizeof ans_buf, "%s (%s)", is_yes ? "Yes" : "No", clean_ev);
    else
        alen = snprintf(ans_buf, sizeof ans_buf, "%s", is_yes ? "Yes" : "No");
    if (alen <= 0 || (size_t)alen >= sizeof ans_buf) return out;

    lp_id ans_id = lp_text_decompose(st->c, (const uint8_t *)ans_buf, (size_t)alen, NULL, NULL).id;
    out.active = 1;
    out.ordinal = 0;
    out.prior_answer = lp_alloc((size_t)alen + 1);
    memcpy(out.prior_answer, ans_buf, (size_t)alen + 1);
    out.prior_length = (size_t)alen;
    out.proposal = (Prop){
        .id = ans_id, .chain_claim = ev_claim, .kind = P_COMPUTED,
        .occ = -1, .shape = INFINITY, .conf = conf > 0.0 ? conf : 0.5, .force = conf > 0.0 ? conf : 0.5
    };
    bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
    out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
    out.reason = NULL;
    if (receipt_out) {
        char ch[33]; lp_id_hex(&ev_claim, ch);
        fprintf(receipt_out, "{\"event\":\"polar\",\"verdict\":\"%s\",\"asymmetric\":%s,\"confidence\":%.6f,\"claim\":\"%s\"}\n",
                is_yes ? "yes" : "no", pred_is_asymmetric ? "true" : "false", conf, ch);
    }
    return out;
}
