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
    if (!ps || !words || !n) return;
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

/* The answer remains a scoped lexical handle until REALIZE. Preserve
 * the proposition's proof separately from the claim naming its verdict. */
static FrameProjection polar_answer(State *st,int positive,double confidence,
                                    lp_id proof,lp_id explanation){
    FrameProjection out={.active=1,.ordinal=-1,
        .reason="abstained: no attested verdict in the prompt language"};
    AttestedReading name;
    if (st->fw->npolar!=2 || !lexicalize_concept(st,st->fw->polar_id[!positive],&name)) return out;
    out.ordinal=0;
    out.reason=NULL;
    out.prior_stored=out.attested_surface=1;
    out.polar_lexical_claim=name.proof;
    out.polar_explanation=explanation;
    out.proposal=(Prop){.id=name.row.word,.chain_claim=proof,.kind=P_COMPUTED,
                         .occ=-1,.shape=INFINITY,.conf=confidence,.force=confidence};
    bit_union(st->pool,&out.proposal.by[CH_STRAND],&st->open);
    out.proposal.grounds=lp_owed(st,&out.proposal.by[CH_STRAND],&st->open);
    return out;
}

/* A polar operand keeps its whole identity, including the separators between
 * its original occurrences. The final occurrence supplies the grammatical role. */
typedef struct {
    lp_id id;
    int begin, last;
    bool nominal;
} PolarTerm;

static int term_keys(const State *st, PolarTerm term, lp_id keys[2]){
    keys[0] = term.id;
    if (term.begin != term.last || !st->has_occ_lower[term.last] ||
        lp_id_eq(&term.id, &st->occ_lower[term.last])) return 1;
    keys[1] = st->occ_lower[term.last];
    return 2;
}

static void term_forms(const State *st, PolarTerm term, lp_idmap *forms){
    lp_id keys[2];
    int n = term_keys(st, term, keys);
    for (int i = 0; i < n; i++) {
        lp_idmap_put(forms, keys+i, NULL);
        for (int y = 0; y < st->nlang; y++) {
            lp_id pair[2] = {keys[i], st->lang[y]}, qualified;
            lp_id_compose(pair, 2, &qualified);
            lp_idmap_put(forms, &qualified, NULL);
        }
    }
}

/* A modifier can describe an independent property of another branch.
 * Shared ancestry alone cannot establish that this property is absent. */
static bool qualified_term(const State *st, const lp_highway *hw, PolarTerm t){
    const lp_bank *upos = lp_highway_bank(hw, "upos");
    for (int i = t.begin; i < t.last; i++)
        if (st->composed[i] && occ_has_upos(st, hw, upos, i, LP_UPOS_SLOT_ADJ)) return true;
    return false;
}

static int term_supported(const State *st, const Bits *support, PolarTerm term){
    for (int i = term.begin; i <= term.last; i++)
        if (st->composed[i] && !bit_test(support, i)) return 0;
    return 1;
}

typedef struct {
    PolarTerm term;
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
        PolarTerm term = specs[s].term;
        phrase_set_add_single(specs[s].syns, term.id);
        if (term.begin != term.last) {
            /* Attested examples expose the ordered atoms of a phrase. */
            Ids atoms = {0};
            for (int i = term.begin; i <= term.last; i++)
                if (st->composed[i]) lp_push(&atoms, st->occ[i]);
            phrase_set_add(specs[s].syns, atoms.v, atoms.n);
            lp_vec_free(&atoms);
        } else {
            int occ = term.last;
            if (st->has_occ_lower[occ]) phrase_set_add_single(specs[s].syns, st->occ_lower[occ]);
            if (st->forms) {
                for (size_t i = 0; i < lp_idmap_count(st->forms); i++) {
                    const Bits *bs = lp_idmap_at(st->forms, i);
                    if (bs && bit_test(bs, occ)) phrase_set_add_single(specs[s].syns, *lp_idmap_key(st->forms, i));
                }
            }
        }
        if (!hw || !st->rd || !st->pg) continue;
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if (!(x->lexical_conf > 0.0) || !x->inlang) continue;
            if (!term_supported(st, &x->lexical_support, term)) continue;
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
    if (!st->fw->npolar_evidence) return 0;
    lp_id feat=st->fw->comparative_feature_id;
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

/* Copular taxonomic & attributive polar evaluation ([AUX] [Subj NP] [Pred NP/ADJ]?,
 * e.g. "Is a whale a fish?", "Is a whale a mammal?", "Is a dog an animal?").
 * Queries POS-matched CILI/Synset senses directly via positive GIN intersection
 * (immune to single-key claim saturation on frequent nouns like "fish"), walks
 * upward firmware-declared taxonomic_isa/generalize chains across ili <-> Synset,
 * and proves taxonomic inclusion (Yes), direct negation/antonymy or proper
 * sub-domain taxonomic sibling disjointness (No), or fail-closed abstention. */
typedef struct {
    lp_id id, proof;
    uint64_t mask;
    int64_t uses;
    double conf;
    int lexfile;
} CopConcept;

static void add_ili_synset_equivalents(const lp_highway *hw, lp_idmap *set, const lp_id *cid){
    if (!hw || !set || !cid) return;
    int list = -1; uint32_t slot = 0;
    if (!lp_concept_reading(hw, cid, &list, &slot)) return;
    const char *lname = hw->list[list].name;
    const char *other = !strcmp(lname, "ili") ? "Synset" : (!strcmp(lname, "Synset") ? "ili" : NULL);
    if (!other) return;
    const lp_list *olist = lp_highway_list(hw, other);
    if (!olist) return;
    const lp_edge *edges = NULL;
    size_t ne = lp_highway_edges(hw, lname, slot, other, &edges);
    for (size_t k = 0; k < ne; k++) {
        const lp_tier0_record *rec = lp_highway_at(hw, olist, edges[k].to);
        if (rec) lp_idmap_put(set, &rec->id, NULL);
    }
}

static void fill_concept_lexfiles_from_claims(State *st, const lp_highway *hw, const lp_bank *lf_bk,
                                              const lp_id *cids, size_t nc, int *lf_out){
    if (!st || !st->pg || !hw || !lf_bk || !lf_bk->list || !cids || !nc || !lf_out || !require_probes(st, 1))
        return;
    uint32_t nlf = lf_bk->list->count;
    if (!nlf) return;
    size_t need = 0;
    for (size_t i = 0; i < nc; i++) if (lf_out[i] <= 0) need++;
    if (!need) return;

    size_t ntests = need * (size_t)nlf;
    lp_id *tests = lp_alloc(ntests * sizeof *tests);
    uint32_t *owner_idx = lp_alloc(ntests * sizeof *owner_idx);
    uint32_t *slot_idx = lp_alloc(ntests * sizeof *slot_idx);
    size_t nt = 0;
    for (size_t i = 0; i < nc; i++) {
        if (lf_out[i] > 0) continue;
        for (uint32_t s = 0; s < nlf; s++) {
            const lp_tier0_record *rec = lp_highway_at(hw, lf_bk->list, s);
            if (!rec) continue;
            lp_id pair[2] = { cids[i], rec->id };
            lp_id_compose(pair, 2, &tests[nt]);
            owner_idx[nt] = (uint32_t)i;
            slot_idx[nt] = s;
            nt++;
        }
    }
    if (!nt) { lp_free(slot_idx); lp_free(owner_idx); lp_free(tests); return; }

    lp_rating *rs = lp_alloc(nt * sizeof *rs);
    uint8_t *has = lp_zalloc(nt);
    for (size_t at = 0; at < nt; ) {
        if (!require_probes(st, 1)) break;
        size_t n = nt-at;
        if (n > DB_ID_WINDOW) n = DB_ID_WINDOW;
        standings_of_ids(st->pg, tests+at, (int)n, st->witness_scope, st->nwitness_scope,
                         st->witness_scoped, rs+at, NULL, has+at);
        st->trips++; st->work.db_probes++;
        at += n;
    }
    double *best_r = lp_alloc(nc * sizeof *best_r);
    for (size_t i = 0; i < nc; i++) best_r[i] = LP_GLICKO_RATING;
    for (size_t t = 0; t < nt; t++) {
        if (!has[t]) continue;
        st->work.rows_scanned++;
        uint32_t i = owner_idx[t];
        if (rs[t].rating > best_r[i]) {
            best_r[i] = rs[t].rating;
            lf_out[i] = (int)(slot_idx[t] + 1);
        }
    }
    lp_free(best_r);
    lp_free(has);
    lp_free(rs);
    lp_free(slot_idx);
    lp_free(owner_idx);
    lp_free(tests);
}

static size_t collect_copular_concepts(State *st, const lp_highway *hw, PolarTerm term, uint32_t want_upos,
                                       CopConcept **result){
    *result = NULL;
    if (!st || !st->pg || !st->rd || !hw || term.begin < 0 || term.last >= st->nocc) return 0;
    const lp_bank *upos_bk = lp_highway_bank(hw, "upos");
    const lp_bank *lf_bk = lp_highway_bank(hw, "lexfile");
    if (st->lexical.np != 3 || lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) || !require_probes(st, 1)) return 0;

    lp_id keys[2];
    int nk = term_keys(st, term, keys);
    EndpointRows sr = read_filtered_endpoints(st, keys, nk, &st->lexical.sense, 1);
    typedef struct { lp_id tuple,proof; double conf; } SenseHit;
    lp_vec(SenseHit) hits = {0};
    Ids pts = {0}, tpre = {0};
    for (int r = 0; r < sr.n; r++) {
        if (!sr.rows[r].claim || !sr.rows[r].stood || !(sr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
        path_into(&pts, endpoint_path(&sr.rows[r]));
        if (pts.n != 3 || !lp_id_eq(&pts.v[1], &st->lexical.sense)) continue;
        int match_w = 0;
        for (int k = 0; k < nk && !match_w; k++) match_w = lp_id_eq(&pts.v[0], &keys[k]);
        if (!match_w) continue;
        double c = lp_confidence(&sr.rows[r].r, st->fw->k);
        if (!(c > 0.0)) continue;
        lp_push(&hits, ((SenseHit){ pts.v[2], sr.rows[r].entity, c }));
        lp_push(&tpre, pts.v[2]);
    }
    release_endpoint_rows(&sr);
    lp_vec_free(&pts);
    if (!hits.n) { lp_vec_free(&tpre); return 0; }

    {
        uint64_t r0 = reader_trips(st->rd);
        reader_prefetch_direct(st->rd, tpre.v, tpre.n);
        uint64_t rt = reader_trips(st->rd) - r0;
        st->trips += rt; st->work.db_probes += rt;
    }

    /* Also query standing/matches on the [word, lang, concept] tuple itself for usage counts. */
    lp_rating *trat = lp_alloc(tpre.n * sizeof *trat);
    int64_t *tmat = lp_zalloc(tpre.n * sizeof *tmat);
    uint8_t *thas = lp_zalloc(tpre.n);
    if (require_probes(st, 1)) {
        standings_of_ids(st->pg, tpre.v, (int)tpre.n, st->witness_scope, st->nwitness_scope,
                         st->witness_scoped, trat, tmat, thas);
        st->trips++; st->work.db_probes++;
    }
    lp_vec_free(&tpre);

    lp_idmap *cmap = lp_idmap_sized(sizeof(CopConcept));
    for (size_t i = 0; i < hits.n; i++) {
        lp_id sp[3];
        if (reader_parts(st->rd, &hits.v[i].tuple, sp, 3) != 3) continue;
        int lang_ok = (st->nlang == 0);
        for (int y = 0; y < st->nlang && !lang_ok; y++)
            lang_ok = lp_id_eq(&sp[st->lexical.lang], &st->lang[y]);
        if (!lang_ok) continue;
        lp_id cid = sp[st->lexical.concept];
        int64_t uses = thas[i] ? tmat[i] : 0;
        bool fresh = false;
        CopConcept *cc = lp_idmap_get(cmap, &cid, &fresh);
        if (fresh) {
            *cc = (CopConcept){ .id = cid, .proof = hits.v[i].proof, .uses = uses, .conf = hits.v[i].conf, .lexfile = -1 };
        } else {
            if (uses > cc->uses) cc->uses = uses;
            if (hits.v[i].conf > cc->conf) { cc->conf=hits.v[i].conf; cc->proof=hits.v[i].proof; }
        }
    }
    lp_free(thas); lp_free(tmat); lp_free(trat);
    lp_vec_free(&hits);

    size_t nc = lp_idmap_count(cmap);
    if (!nc) { lp_idmap_free(cmap); return 0; }
    lp_mask *cmasks = lp_zalloc(nc * sizeof *cmasks);
    uint8_t *chas = lp_zalloc(nc);
    lp_program_entity_masks(st,lp_idmap_keys(cmap),nc,cmasks,chas);
    size_t nout = 0;
    CopConcept *out = *result = lp_alloc(nc * sizeof *out);
    for (size_t i = 0; i < nc; i++) {
        CopConcept cc = *(const CopConcept *)lp_idmap_at(cmap, i);
        if (chas[i]) {
            cc.mask = cmasks[i];
            if (upos_bk && (cc.mask & lp_mask_field(upos_bk)) && !lp_mask_has(cc.mask, upos_bk, want_upos))
                continue;
            if (lf_bk) {
                int ms = lp_mask_get(cc.mask, lf_bk);
                if (ms >= 0) cc.lexfile = ms + 1;
            }
        }
        out[nout++] = cc;
    }
    lp_free(chas); lp_free(cmasks);
    lp_idmap_free(cmap);

    if (lf_bk && nout > 0) {
        size_t nb = nout;
        lp_id *cids = lp_alloc(nb * sizeof *cids);
        int *lfs = lp_alloc(nb * sizeof *lfs);
        for (size_t i = 0; i < nb; i++) { cids[i] = out[i].id; lfs[i] = out[i].lexfile; }
        fill_concept_lexfiles_from_claims(st, hw, lf_bk, cids, nb, lfs);
        for (size_t i = 0; i < nb; i++) out[i].lexfile = lfs[i];
        lp_free(lfs); lp_free(cids);
    }

    for (size_t a = 1; a < nout; a++) {
        CopConcept cur = out[a];
        size_t p = a;
        while (p > 0) {
            int better = (cur.uses != out[p - 1].uses) ? (cur.uses > out[p - 1].uses)
                       : (cur.conf != out[p - 1].conf) ? (cur.conf > out[p - 1].conf)
                       : (memcmp(cur.id.b, out[p - 1].id.b, 16) < 0);
            if (!better) break;
            out[p] = out[p - 1];
            p--;
        }
        out[p] = cur;
    }
    return nout;
}

typedef struct {
    int depth;
    double conf;
    lp_id first_claim;
    int lexfile;
    int seed_idx;
} TaxAncInfo;

/* Never hold a pointer into a growing map across insertion of an alias. */
static void admit_ancestor(const lp_highway *hw, lp_idmap *anc, lp_idmap *next,
                           lp_id id, TaxAncInfo value){
    bool fresh = false;
    TaxAncInfo *dest = lp_idmap_get(anc, &id, &fresh);
    if (!fresh && (dest->depth < value.depth ||
                   (dest->depth == value.depth && dest->conf >= value.conf))) return;
    *dest = value;
    lp_idmap_put(next, &id, NULL);
    lp_idmap *eqs = lp_idmap_new();
    add_ili_synset_equivalents(hw, eqs, &id);
    for (size_t e = 0; e < lp_idmap_count(eqs); e++) {
        const lp_id *alias = lp_idmap_key(eqs, e);
        TaxAncInfo *eq = lp_idmap_get(anc, alias, &fresh);
        if (fresh || value.depth < eq->depth || (value.depth == eq->depth && value.conf > eq->conf)) {
            *eq = value;
            lp_idmap_put(next, alias, NULL);
        }
    }
    lp_idmap_free(eqs);
}

/* Both sides read the same indexed operator. Read their union once per
 * depth, retaining independent shortest paths and origins on either side. */
static void walk_taxonomic_ancestors(State *st, const lp_highway *hw,
                                     const CopConcept *s, size_t ns, const CopConcept *p, size_t np,
                                     const lp_id *isa_rels, int nisa, const lp_id *sub_rels, int nsub,
                                     lp_idmap *sa, lp_idmap *pa){
    lp_idmap *frontier = lp_idmap_new();
    lp_idmap *anc[2] = {sa,pa};
    const CopConcept *seeds[2] = {s,p};
    const size_t counts[2] = {ns,np};
    for (int side = 0; side < 2; side++) {
        for (size_t i = 0; i < counts[side]; i++) {
            const CopConcept *seed = &seeds[side][i];
            admit_ancestor(hw, anc[side], frontier, seed->id,
                           (TaxAncInfo){0, seed->conf, {{0}}, seed->lexfile, (int)i});
        }
    }
    lp_idmap *all_rels = lp_idmap_new();
    for (int i = 0; i < nisa; i++) lp_idmap_put(all_rels, &isa_rels[i], NULL);
    for (int i = 0; i < nsub; i++) lp_idmap_put(all_rels, &sub_rels[i], NULL);
    if (!lp_idmap_count(all_rels)) { lp_idmap_free(all_rels); lp_idmap_free(frontier); return; }

    for (int hop = 1; hop <= st->fw->hops && lp_idmap_count(frontier) > 0; hop++) {
        /* A witnessed path to the predicate proves inclusion. Finish a
         * complete breadth before stopping, so row order cannot decide it. */
        int included = 0;
        for (size_t i = 0; i < np && !included; i++)
            included = lp_idmap_lookup(sa, &p[i].id) != NULL;
        if (included || !require_depth(st, (uint32_t)hop) || !require_probes(st, 1)) break;
        if ((uint32_t)hop > st->work.hops) st->work.hops = (uint32_t)hop;
        int nf = (int)lp_idmap_count(frontier);
        EndpointRows er = read_filtered_endpoints(st, lp_idmap_keys(frontier), nf,
            lp_idmap_keys(all_rels), (int)lp_idmap_count(all_rels));
        lp_idmap *next_f = lp_idmap_new();
        Ids pts = {0};
        for (int r = 0; r < er.n; r++) {
            int s = er.rows[r].src;
            if (s < 0 || s >= nf || !er.rows[r].claim || !er.rows[r].stood ||
                !(er.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&er.rows[r]));
            if (pts.n != 3) continue;
            const lp_id *src_id = lp_idmap_key(frontier, (size_t)s);
            int is_isa = 0, is_sub = 0;
            for (int k = 0; k < nisa && !is_isa; k++) is_isa = lp_id_eq(&pts.v[1], &isa_rels[k]);
            for (int k = 0; k < nsub && !is_sub; k++) is_sub = lp_id_eq(&pts.v[1], &sub_rels[k]);
            lp_id parent = {{0}};
            if (is_isa && lp_id_eq(&pts.v[0], src_id)) parent = pts.v[2];
            else if (is_sub && lp_id_eq(&pts.v[2], src_id)) parent = pts.v[0];
            else continue;

            double ec = lp_confidence(&er.rows[r].r, st->fw->k);
            if (!(ec > 0.0)) continue;
            for (int side = 0; side < 2; side++) {
                const TaxAncInfo *src = lp_idmap_lookup(anc[side], src_id);
                if (!src || src->depth != hop - 1) continue;
                TaxAncInfo value = {hop, sqrt(lp_clamp01(src->conf) * lp_clamp01(ec)),
                                    src->first_claim, -1, src->seed_idx};
                if (lp_id_eq(&value.first_claim, &(lp_id){{0}})) value.first_claim = er.rows[r].entity;
                admit_ancestor(hw, anc[side], next_f, parent, value);
            }
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&er);
        lp_idmap_free(frontier);
        frontier = next_f;
    }
    lp_idmap_free(all_rels);
    lp_idmap_free(frontier);
}

/* Only the common-ancestor decision consumes lexfiles. Reading them during
 * expansion issues two unused queries per hop on each side. */
static void ancestor_lexfiles(State *st, const lp_highway *hw, lp_idmap *anc){
    const lp_bank *bank = hw ? lp_highway_bank(hw, "lexfile") : NULL;
    if (!bank) return;
    size_t count = lp_idmap_count(anc);
    for (size_t at = 0; at < count; ) {
        size_t n = count - at;
        if (n > DB_ID_WINDOW) n = DB_ID_WINDOW;
        const lp_id *ids = lp_idmap_keys(anc) + at;
        lp_mask *masks = lp_zalloc(n * sizeof *masks);
        uint8_t *has = lp_zalloc(n);
        int *lfs = lp_alloc(n * sizeof *lfs);
        lp_program_entity_masks(st,ids,n,masks,has);
        for (size_t i = 0; i < n; i++) {
            const TaxAncInfo *ti = lp_idmap_at(anc, at+i);
            lfs[i] = ti->lexfile;
            if (!has[i]) continue;
            int ms = lp_mask_get(masks[i], bank);
            if (ms >= 0) lfs[i] = ms + 1;
        }
        fill_concept_lexfiles_from_claims(st, hw, bank, ids, n, lfs);
        for (size_t i = 0; i < n; i++) {
            TaxAncInfo *ti = lp_idmap_at(anc, at+i);
            ti->lexfile = lfs[i];
        }
        lp_free(lfs); lp_free(has); lp_free(masks);
        at += n;
    }
}

static int has_lexfile(const CopConcept *items,size_t n,int lexfile){
    if (lexfile<=0) return 0;
    for (size_t i=0;i<n;i++) if (items[i].lexfile==lexfile) return 1;
    return 0;
}

static FrameProjection solve_copular_polar(State *st, Field *fd, const lp_highway *hw,
                                           PolarTerm subject, PolarTerm predicate, uint32_t cop_upos,
                                           int prompt_pol, FILE *receipt_out){
    int subj_occ = subject.last, cop_occ = predicate.last;
    FrameProjection out = { .active = 1, .ordinal = -1,
        .reason = "abstained: no attested polar evidence confirms or refutes the predication" };
    if ((subject.begin == subj_occ && st->oov_occ[subj_occ]) ||
        (predicate.begin == cop_occ && st->oov_occ[cop_occ])) {
        out.reason = "abstained: unknown entity in polar question has no grounding in substrate";
        return out;
    }

    if (receipt_out) {
        char sh[33], ph[33];
        lp_id_hex(&subject.id, sh);
        lp_id_hex(&predicate.id, ph);
        fprintf(receipt_out, "{\"event\":\"polar_operands\",\"subject\":\"%s\",\"predicate\":\"%s\","
                "\"subject_range\":[%d,%d],\"predicate_range\":[%d,%d]}\n",
                sh, ph, subject.begin, subject.last+1, predicate.begin, predicate.last+1);
    }
    int pos_votes = 0, neg_votes = 0;
    double best_pos_conf = 0.0, best_neg_conf = 0.0;
    lp_id best_pos_claim = {{0}}, best_neg_claim = {{0}};
    lp_id best_pos_ev_text = {{0}}, best_neg_ev_text = {{0}};

    /* 1. Direct surface / language-qualified taxonomic & negation claims
     *    (e.g. [dog, IsA, pet], [whale, NotIsA, fish], [hot, antonym, cold]). */
    lp_idmap *s_forms = lp_idmap_new(), *p_forms = lp_idmap_new();
    term_forms(st, subject, s_forms);
    term_forms(st, predicate, p_forms);

    lp_idmap *isa_rels = lp_idmap_new();
    for (int i = 0; i < st->fw->ntaxonomic_isa; i++) lp_idmap_put(isa_rels, &st->fw->id.taxonomic_isa[i], NULL);
    for (int i = 0; i < st->fw->ngeneralize_relation; i++) lp_idmap_put(isa_rels, &st->fw->id.generalize[i], NULL);
    for (int i = 0; i < st->fw->ntaxonomic_equiv; i++) lp_idmap_put(isa_rels, &st->fw->id.taxonomic_equiv[i], NULL);
    if (cop_upos == LP_UPOS_SLOT_ADJ) {
        for (int i = 0; i < st->fw->nattribute_predicate; i++) lp_idmap_put(isa_rels, &st->fw->id.attribute[i], NULL);
    }
    lp_idmap *sub_rels = lp_idmap_new();
    for (int i = 0; i < st->fw->ntaxonomic_sub; i++) lp_idmap_put(sub_rels, &st->fw->id.taxonomic_sub[i], NULL);
    for (int i = 0; i < st->fw->nspecialize_relation; i++) lp_idmap_put(sub_rels, &st->fw->id.specialize[i], NULL);

    lp_idmap *dir_rels = lp_idmap_new();
    for (size_t i = 0; i < lp_idmap_count(isa_rels); i++) lp_idmap_put(dir_rels, lp_idmap_key(isa_rels, i), NULL);
    for (int i = 0; i < st->fw->nnegate_relation; i++) lp_idmap_put(dir_rels, &st->fw->id.negate_relation[i], NULL);

    if (lp_idmap_count(dir_rels) > 0 && require_probes(st, 1)) {
        EndpointRows dr = read_filtered_endpoints(st, lp_idmap_keys(s_forms), (int)lp_idmap_count(s_forms),
            lp_idmap_keys(dir_rels), (int)lp_idmap_count(dir_rels));
        Ids pts = {0};
        for (int r = 0; r < dr.n; r++) {
            if (!dr.rows[r].claim || !dr.rows[r].stood || !(dr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&dr.rows[r]));
            if (pts.n != 3) continue;
            if (lp_idmap_find(s_forms, &pts.v[0]) < 0 || lp_idmap_find(p_forms, &pts.v[2]) < 0) continue;
            double c = lp_confidence(&dr.rows[r].r, st->fw->k);
            if (!(c > 0.0)) continue;
            int is_neg = is_neg_rel(st, &pts.v[1]);
            int vote = (is_neg ? -1 : 1) * prompt_pol;
            if (vote > 0) {
                pos_votes++;
                if (c > best_pos_conf) { best_pos_conf = c; best_pos_claim = dr.rows[r].entity; }
            } else {
                neg_votes++;
                if (c > best_neg_conf) { best_neg_conf = c; best_neg_claim = dr.rows[r].entity; }
            }
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&dr);
    }
    lp_idmap_free(dir_rels);
    lp_idmap_free(s_forms);
    lp_idmap_free(p_forms);

    /* 1b. Catalog entity classification check (e.g. "Is France a country?" ->
     *     [Q142, P31, Q6256] -> Yes, using label_origin == 1 cells in fd). */
    if (fd && pos_votes == 0 && neg_votes == 0 && require_probes(st, 1)) {
        lp_id *s_cat = lp_alloc((size_t)fd->n * sizeof *s_cat);
        lp_id *p_cat = lp_alloc((size_t)fd->n * sizeof *p_cat);
        double *s_cc = lp_alloc((size_t)fd->n * sizeof *s_cc);
        double *p_cc = lp_alloc((size_t)fd->n * sizeof *p_cc);
        int nscat = 0, npcat = 0;
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (cx->label_origin != 1 || cx->label_indirect || !(cx->label_conf > 0.0)) continue;
            int s_match = term_supported(st, &cx->label_support, subject);
            int p_match = term_supported(st, &cx->label_support, predicate);
            if (s_match && !p_match) {
                s_cat[nscat] = cx->id; s_cc[nscat++] = cx->label_conf;
            }
            if (p_match && !s_match) {
                p_cat[npcat] = cx->id; p_cc[npcat++] = cx->label_conf;
            }
        }
        if (nscat > 0 && npcat > 0) {
            EndpointRows cr = read_opposite_endpoints(st, s_cat, nscat, p_cat, npcat);
            Ids cpts = {0};
            for (int r = 0; r < cr.n; r++) {
                int s = cr.rows[r].src;
                if (s < 0 || s >= nscat || !cr.rows[r].claim || !cr.rows[r].stood ||
                    !(cr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&cpts, endpoint_path(&cr.rows[r]));
                if (cpts.n != 3 || !lp_id_eq(&cpts.v[0], &s_cat[s])) continue;
                int g = -1;
                for (int k = 0; k < npcat; k++) if (lp_id_eq(&cpts.v[2], &p_cat[k])) { g = k; break; }
                if (g < 0) continue;
                int is_isa = 0, is_neg = is_neg_rel(st, &cpts.v[1]);
                for (size_t k = 0; k < lp_idmap_count(isa_rels) && !is_isa; k++)
                    is_isa = lp_id_eq(&cpts.v[1], lp_idmap_key(isa_rels, k));
                if (!is_isa && !is_neg) continue;
                double ec = lp_confidence(&cr.rows[r].r, st->fw->k);
                if (!(ec > 0.0)) continue;
                double jc = cbrt(lp_clamp01(s_cc[s]) * lp_clamp01(p_cc[g]) * lp_clamp01(ec));
                int vote = (is_neg ? -1 : 1) * prompt_pol;
                if (vote > 0) {
                    pos_votes++;
                    if (jc > best_pos_conf) { best_pos_conf = jc; best_pos_claim = cr.rows[r].entity; }
                } else {
                    neg_votes++;
                    if (jc > best_neg_conf) { best_neg_conf = jc; best_neg_claim = cr.rows[r].entity; }
                }
            }
            lp_vec_free(&cpts);
            release_endpoint_rows(&cr);
        }
        lp_free(s_cat); lp_free(p_cat); lp_free(s_cc); lp_free(p_cc);
    }

    /* 2. POS-matched CILI/Synset taxonomic tree evaluation. */
    CopConcept *s_con, *p_con;
    size_t nsc = collect_copular_concepts(st, hw, subject, LP_UPOS_SLOT_NOUN, &s_con);
    size_t npc = collect_copular_concepts(st, hw, predicate, cop_upos, &p_con);

    if (st->trace_out){
        fprintf(st->trace_out,"POLAR      subject[%d]=%zu predicate[%d]=%zu; languages",subj_occ,nsc,cop_occ,npc);
        for (int y=0;y<st->nlang;y++){ char hex[33]; lp_id_hex(st->lang+y,hex); fprintf(st->trace_out," %s",hex); }
        fputc('\n',st->trace_out);
    }
    if (nsc > 0 && npc > 0) {
        /* Inclusion can cross lexical domains (a class may have a more
         * general parent). Keep all attested senses in the walk. Only
         * the sibling comparison below requires a common lexfile. */
        int shared=0;
        for (size_t i=0;i<npc && !shared;i++) shared=has_lexfile(s_con,nsc,p_con[i].lexfile);

        lp_idmap *s_anc = lp_idmap_sized(sizeof(TaxAncInfo));
        lp_idmap *p_anc = lp_idmap_sized(sizeof(TaxAncInfo));
        walk_taxonomic_ancestors(st, hw, s_con, nsc, p_con, npc,
            lp_idmap_keys(isa_rels), (int)lp_idmap_count(isa_rels),
            lp_idmap_keys(sub_rels), (int)lp_idmap_count(sub_rels), s_anc, p_anc);

        /* Check taxonomic inclusion: is any selected Pred concept an ancestor of Subj? */
        int included = 0;
        int matched_seed = 0;
        for (size_t pi = 0; pi < npc; pi++) {
            const TaxAncInfo *hit = lp_idmap_lookup(s_anc, &p_con[pi].id);
            if (!hit) continue;
            included = 1;
            int vote = 1 * prompt_pol;
            lp_id evc = !lp_id_eq(&hit->first_claim, &(lp_id){{0}}) ? hit->first_claim : p_con[pi].proof;
            if (vote > 0) {
                pos_votes++;
                if (hit->conf > best_pos_conf) {
                    best_pos_conf = hit->conf;
                    best_pos_claim = evc;
                    if (hit->seed_idx >= 0 && (size_t)hit->seed_idx < nsc) matched_seed = hit->seed_idx;
                }
            } else {
                neg_votes++;
                if (hit->conf > best_neg_conf) {
                    best_neg_conf = hit->conf;
                    best_neg_claim = evc;
                    if (hit->seed_idx >= 0 && (size_t)hit->seed_idx < nsc) matched_seed = hit->seed_idx;
                }
            }
        }

        /* Check proper sub-domain taxonomic sibling disjointness when not included
         * (e.g. whale -> mammal -> vertebrate vs fish -> aquatic vertebrate -> vertebrate):
         * neither is an ancestor of the other, and they meet at a non-root sub-domain
         * LCA (within shared_lf) that itself still has at least one hypernym in the
         * same lexfile domain (excluding vague domain roots like `animal`). */
        if (!included && !envelope_hit(st) && pos_votes == 0 && shared && cop_upos == LP_UPOS_SLOT_NOUN &&
            !qualified_term(st, hw, subject) && !qualified_term(st, hw, predicate)) {
            int rev_included = 0;
            for (size_t si = 0; si < nsc && !rev_included; si++)
                if (lp_idmap_lookup(p_anc, &s_con[si].id)) rev_included = 1;
            if (!rev_included) {
                ancestor_lexfiles(st, hw, s_anc);
                int best_lca_sum = INT_MAX;
                int best_lca_seed = 0;
                double lca_conf = 0.0;
                lp_id lca_claim = {{0}};
                for (size_t i = 0; i < lp_idmap_count(s_anc); i++) {
                    const lp_id *aid = lp_idmap_key(s_anc, i);
                    const TaxAncInfo *sa = lp_idmap_at(s_anc, i);
                    const TaxAncInfo *pa = lp_idmap_lookup(p_anc, aid);
                    if (!pa || sa->depth < 1 || pa->depth < 1) continue;
                    if (sa->seed_idx<0 || pa->seed_idx<0 ||
                        (size_t)sa->seed_idx>=nsc || (size_t)pa->seed_idx>=npc) continue;
                    int shared_lf=s_con[sa->seed_idx].lexfile;
                    if (shared_lf<=0 || p_con[pa->seed_idx].lexfile!=shared_lf || sa->lexfile!=shared_lf) continue;
                    /* Require at least one strictly deeper ancestor in s_anc still inside
                     * shared_lf so `aid` is a proper sub-taxon (e.g. vertebrate), never
                     * the top-level kingdom root (`animal`). */
                    int has_higher_same_lf = 0;
                    for (size_t j = 0; j < lp_idmap_count(s_anc) && !has_higher_same_lf; j++) {
                        const TaxAncInfo *hi = lp_idmap_at(s_anc, j);
                        if (hi->depth > sa->depth && hi->lexfile == shared_lf) has_higher_same_lf = 1;
                    }
                    if (!has_higher_same_lf) continue;
                    int dsum = sa->depth + pa->depth;
                    double c = sqrt(lp_clamp01(sa->conf) * lp_clamp01(pa->conf));
                    if (dsum < best_lca_sum || (dsum == best_lca_sum && c > lca_conf)) {
                        best_lca_sum = dsum;
                        lca_conf = c;
                        lca_claim = sa->first_claim;
                        if (sa->seed_idx >= 0 && (size_t)sa->seed_idx < nsc) best_lca_seed = sa->seed_idx;
                    }
                }
                if (best_lca_sum < INT_MAX && lca_conf > 0.0) {
                    matched_seed = best_lca_seed;
                    int vote = -1 * prompt_pol;
                    if (vote > 0) {
                        pos_votes++;
                        if (lca_conf > best_pos_conf) { best_pos_conf = lca_conf; best_pos_claim = lca_claim; }
                    } else {
                        neg_votes++;
                        if (lca_conf > best_neg_conf) { best_neg_conf = lca_conf; best_neg_claim = lca_claim; }
                    }
                }
            }
        }

        /* Fetch the matched Subj sense's highest-standing in-language definition as explanatory evidence text. */
        if ((pos_votes > 0) != (neg_votes > 0) && require_probes(st, 1)) {
            lp_idmap *grels = lp_idmap_new();
            if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
            for (int g = 0; g < st->fw->ngloss_predicate; g++)
                lp_idmap_put(grels, st->fw->id.gloss_rel + g, NULL);
            if (lp_idmap_count(grels) > 0) {
                EndpointRows gr = read_filtered_endpoints(st, &s_con[matched_seed].id, 1,
                    lp_idmap_keys(grels), (int)lp_idmap_count(grels));
                Ids pts={0},descriptions={0};
                lp_vec(double) ratings={0};
                for (int r=0;r<gr.n;r++){
                    if (!gr.rows[r].claim || !gr.rows[r].stood || gr.rows[r].r.rating<=LP_GLICKO_RATING) continue;
                    path_into(&pts,endpoint_path(&gr.rows[r]));
                    if (pts.n!=3 || !lp_id_eq(&pts.v[0],&s_con[matched_seed].id) ||
                        !is_gloss_rel(st,&pts.v[1])) continue;
                    lp_push(&descriptions,pts.v[2]);
                    lp_push(&ratings,gr.rows[r].r.rating);
                }
                if (descriptions.n){
                    uint8_t *matched=lp_alloc(descriptions.n);
                    lp_program_language_matches(st,descriptions.v,descriptions.n,matched);
                    double best=0.0;
                    for (size_t j=0;j<descriptions.n;j++) if (matched[j] && ratings.v[j]>best){
                        best=ratings.v[j];
                        if (pos_votes>0) best_pos_ev_text=descriptions.v[j];
                        if (neg_votes>0) best_neg_ev_text=descriptions.v[j];
                    }
                    lp_free(matched);
                }
                lp_vec_free(&ratings); lp_vec_free(&descriptions); lp_vec_free(&pts);
                release_endpoint_rows(&gr);
            }
            lp_idmap_free(grels);
        }

        lp_idmap_free(s_anc);
        lp_idmap_free(p_anc);
    }
    lp_free(s_con); lp_free(p_con);
    lp_idmap_free(isa_rels);
    lp_idmap_free(sub_rels);

    if (pos_votes > 0 && neg_votes > 0) {
        out.reason = "abstained: conflicting polar evidence in substrate";
        return out;
    }
    if (pos_votes == 0 && neg_votes == 0) {
        if (st->disc.n > 0) { out.active = 0; out.reason = NULL; }
        return out;
    }

    int is_yes = (pos_votes > 0);
    double conf = is_yes ? best_pos_conf : best_neg_conf;
    if (!(conf > 0.0)) return out;
    lp_id ev_claim = is_yes ? best_pos_claim : best_neg_claim;
    lp_id ev_text_id = is_yes ? best_pos_ev_text : best_neg_ev_text;

    out=polar_answer(st,is_yes,conf,ev_claim,ev_text_id);
    if (out.ordinal < 0) return out;
    if (receipt_out) {
        char ch[33]; lp_id_hex(&ev_claim, ch);
        fprintf(receipt_out, "{\"event\":\"polar\",\"verdict\":\"%s\",\"copular\":true,\"confidence\":%.6f,\"claim\":\"%s\"}\n",
                is_yes ? "yes" : "no", conf, ch);
    }
    return out;
}

/* Use the already retrieved, positively witnessed lexical subjects. A
 * window, an incidental holder or a hit on only its final word is insufficient.
 * Index by occurrence so repeated phrases retain their separate roles. */
static int polar_terms(State *st, const lp_highway *hw, const lp_bank *upos,
                       const Hold *rows, int nrows, int *words, int nw,
                       uint8_t *articles, PolarTerm *terms){
    lp_idmap *lexemes = lp_idmap_new();
    for (int i = 0; i < nrows; i++) {
        lp_claim_parts claim;
        if (catalog_statement(rows+i, &claim) && lp_id_eq(&claim.rel, &st->lexical.sense))
            lp_idmap_put(lexemes, &claim.subj, NULL);
    }
    for (size_t i = 0; i < st->span_addresses.n; i++) {
        const SpanAddress *a = st->span_addresses.v+i;
        int last = a->end-1;
        if (a->begin <= words[0] || last <= a->begin || last <= terms[a->begin].last ||
            !st->composed[last]) continue;
        const lp_id *key = &st->spans[a->slot].id;
        if (lp_idmap_find(lexemes, key) < 0) continue;
        if (occ_has_upos(st, hw, upos, last, LP_UPOS_SLOT_NOUN) ||
            occ_is_resolved_upos(st, hw, upos, last, LP_UPOS_SLOT_PROPN))
            terms[a->begin] = (PolarTerm){*key, a->begin, last, true};
    }
    int n = 0;
    bool has_argument = false;
    for (int i = 0; i < nw; i++) {
        int begin = words[i];
        PolarTerm t = terms[begin];
        /* Never consume all remaining words as the subject. A homonymous
         * compound must leave a separate predicate in a polar frame. */
        bool determiner = articles[i] || occ_is_resolved_upos(st, hw, upos, begin, LP_UPOS_SLOT_DET);
        if (determiner || t.last <= begin || (!has_argument && t.last == words[nw-1])) {
            /* A tied role leaves a noun reading open. Only nominate it when
             * the lexical subject is witnessed. Sense and language are still
             * checked by the evidence stage before accepting any verdict. */
            bool tied = st->role_confidence[begin] > 0.0 &&
                lp_id_eq(st->role_read+begin, &(lp_id){{0}}) &&
                occ_has_upos(st, hw, upos, begin, LP_UPOS_SLOT_NOUN) &&
                lp_idmap_find(lexemes, st->occ+begin) >= 0;
            t = (PolarTerm){st->occ[begin], begin, begin, tied ||
                occ_is_resolved_upos(st, hw, upos, begin, LP_UPOS_SLOT_NOUN) ||
                occ_is_resolved_upos(st, hw, upos, begin, LP_UPOS_SLOT_PROPN)};
        }
        while (i+1 < nw && words[i+1] <= t.last) i++;
        words[n] = t.last;
        articles[n] = determiner;
        if (n && !determiner && t.nominal) has_argument = true;
        terms[n++] = t;
    }
    lp_idmap_free(lexemes);

    /* An unattested modifier is still a required part of the proposition.
     * Retain the complete ordered surface for the usual evidence probes.
     * Do not let an unqualified suffix answer a more specific question. */
    int out = 0, start = -1;
    bool prior = false, nominal = false;
    for (int i = 0; i < n; i++) {
        PolarTerm t = terms[i];
        int head = t.last;
        if (articles[i] || (!t.nominal && occ_is_resolved_upos(st, hw, upos, head, LP_UPOS_SLOT_ADP))) {
            start = out+1;
            prior = nominal;
        } else if (t.nominal) {
            /* Without a second argument the final nominal may itself be
             * the predicate. Never consume both sides of the frame. */
            if (start >= 0 && start < out && (prior || i+1 < n)) {
                t.begin = terms[start].begin;
                lp_id_compose(st->occ+t.begin, (size_t)(head-t.begin+1), &t.id);
                out = start;
            }
            nominal = true;
            if (terms[i].begin != head) start = -1;
        } else if (!st->oov_occ[head] && !occ_is_resolved_upos(st, hw, upos, head, LP_UPOS_SLOT_ADJ)) {
            start = -1;
        }
        terms[out] = t;
        words[out] = head;
        articles[out++] = articles[i];
    }
    return out;
}

static FrameProjection polar_words(State *st, Field *fd, const lp_highway *hw,
                                    FILE *receipt_out, const lp_bank *upos_bk, int *widx, int nw,
                                    const Hold *rows, int nrows, PolarTerm *terms);

FrameProjection lp_program_polar(State *st, Field *fd, const lp_highway *hw, FILE *receipt_out,
                                 const Hold *rows, int nrows){
    FrameProjection out = { .ordinal = -1 };
    if (!st || !st->pg || !st->rd || !st->fw || !fd || !hw || st->witness_scoped ||
        st->nlang <= 0 || st->nocc < 3 || envelope_hit(st))
        return out;

    /* 1. Strict single-sentence AUX-fronted polar question structural check (Plane 2 UPOS). */
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && st->sentence[i] != st->sentence[0]) return out;
    }
    /* Keep the original occurrence identities. Only a firmware-declared
     * terminal may authorize a polar projection. */
    int terminal=0;
    for (int i=st->nocc-1;i>=0;i--){
        int64_t cp=lp_tier0_codepoint(T0,st->occ+i);
        if (cp>=0 && u_isUWhiteSpace((UChar32)cp)) continue;
        for (int j=0;j<st->fw->npolar_terminals;j++)
            if (lp_id_eq(st->occ+i,st->fw->polar_terminal_id+j)){ terminal=1; break; }
        break;
    }
    if (!terminal) return out;

    const lp_bank *upos_bk = lp_highway_bank(hw, "upos");
    if (!upos_bk) return out;

    int *widx = lp_alloc((size_t)st->nocc * sizeof *widx);
    int nw = 0;
    for (int i = 0; i < st->nocc; i++)
        if (st->composed[i]) widx[nw++] = i;
    if (nw >= 3) {
        PolarTerm *terms = lp_zalloc((size_t)st->nocc * sizeof *terms);
        out = polar_words(st, fd, hw, receipt_out, upos_bk, widx, nw, rows, nrows, terms);
        lp_free(terms);
    }
    lp_free(widx);
    return out;
}

/* A firmware pull weight measures salience, not grammatical frequency.
 * Resolve a disputed leading auxiliary and articles in one scoped probe.
 * An AUX mask alone never promotes a nominal to a question operator. */
static void polar_roles(State *st,const lp_highway *hw,const lp_bank *upos,const int *words,
                        int n,uint8_t *supported){
    const lp_tier0_record *aux=lp_highway_at(hw,upos->list,LP_UPOS_SLOT_AUX);
    if (!aux || !st->fw->narticle_feature || !require_probes(st,1)) return;
    const lp_id *scope=NULL;
    int ns=0,scoped=0;
    lp_morph_scope(st,&scope,&ns,&scoped);
    lp_idmap *claims=lp_idmap_new();
    int64_t *slots=lp_alloc((size_t)n*2*sizeof *slots);
    for (int i=0;i<n;i++){
        int k=words[i];
        lp_id pair[2]={st->occ[k],i ? st->fw->article_feature_id : aux->id},claim;
        lp_id_compose(pair,2,&claim);
        slots[2*(size_t)i]=lp_idmap_put(claims,&claim,NULL);
        slots[2*(size_t)i+1]=lp_id_eq(&st->role_claim[k],&(lp_id){{0}}) ? -1 :
                            (int64_t)lp_idmap_put(claims,&st->role_claim[k],NULL);
    }
    size_t width=lp_idmap_count(claims);
    lp_rating *ratings=lp_zalloc(width*sizeof *ratings);
    int64_t *uses=lp_zalloc(width*sizeof *uses);
    uint8_t *ok=lp_zalloc(width);
    for (size_t base=0;base<width && require_probes(st,1);){
        size_t len=width-base;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        standings_of_ids(st->pg,lp_idmap_keys(claims)+base,(int)len,scope,ns,scoped,
                         ratings+base,uses+base,ok+base);
        st->trips++; st->work.db_probes++;
        for (size_t j=base;j<base+len;j++) st->work.rows_scanned+=ok[j]!=0;
        base+=len;
    }
    for (size_t i=0;i<(size_t)n;i++){
        int64_t a=slots[i*2],b=slots[i*2+1];
        supported[i]=ok[a] && ratings[a].rating>LP_GLICKO_RATING &&
                     uses[a]>(b>=0 && ok[b] ? uses[b] : 0);
    }
    lp_free(slots); lp_idmap_free(claims); lp_free(ratings); lp_free(uses); lp_free(ok);
}

static FrameProjection polar_words(State *st, Field *fd, const lp_highway *hw,
                                    FILE *receipt_out, const lp_bank *upos_bk, int *widx, int nw,
                                    const Hold *rows, int nrows, PolarTerm *terms){
    FrameProjection out = { .ordinal = -1 };
    int aux_pos = 0;
    int aux_occ = widx[0];
    /* First word must be an AUX (not an interrogative PRON/ADV/DET/NOUN/PROPN). */
    if (!occ_has_upos(st, hw, upos_bk, aux_occ, LP_UPOS_SLOT_AUX)) return out;
    uint8_t *supported=lp_zalloc((size_t)nw);
    int disputed=occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_NOUN) ||
                 occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_PROPN);
    if (occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_PRON) ||
        occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_ADV) ||
        occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_DET) ||
        occ_is_resolved_upos(st,hw,upos_bk,aux_occ,LP_UPOS_SLOT_SCONJ)) { lp_free(supported); return out; }
    if (disputed) polar_roles(st,hw,upos_bk,widx,nw,supported);
    if (disputed && !supported[0]) { lp_free(supported); return out; }

    nw = polar_terms(st, hw, upos_bk, rows, nrows, widx, nw, supported, terms);
    /* Locate main VERB predicate after at least one subject nominal. */
    int pred_w = -1, subj_w = -1, obj_w = -1;
    for (int w = aux_pos + 1; w < nw; w++) {
        int o = widx[w];
        if (supported[w]) continue;
        if (subj_w < 0) {
            if (terms[w].nominal) {
                subj_w = w;
            }
            continue;
        }
        if (pred_w < 0) {
            if (terms[w].nominal) continue;
            if (occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_VERB) ||
                (occ_has_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_VERB) &&
                 !occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_DET) &&
                 !occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_ADP))) {
                pred_w = w;
            }
            continue;
        }
        if (terms[w].nominal) {
            obj_w = w;
        }
    }
    if (subj_w < 0 || pred_w < 0) {
        /* Copular polar question ([AUX] [Subj NP] [Pred NP/ADJ]?, e.g. "Is a whale a fish?"). */
        if (subj_w >= 0 && pred_w < 0) {
            int cop_w = -1;
            uint32_t cop_upos = LP_UPOS_SLOT_NOUN;
            for (int w = subj_w + 1; w < nw; w++) {
                int o = widx[w];
                if (supported[w]) continue;
                if (terms[w].nominal) {
                    cop_w = w; cop_upos = LP_UPOS_SLOT_NOUN;
                } else if (cop_w < 0 && occ_is_resolved_upos(st, hw, upos_bk, o, LP_UPOS_SLOT_ADJ)) {
                    cop_w = w; cop_upos = LP_UPOS_SLOT_ADJ;
                }
            }
            if (cop_w >= 0) {
                int cpol = (st->polarity[widx[cop_w]] < 0 || st->polarity[widx[subj_w]] < 0 || st->polarity[aux_occ] < 0) ? -1 : 1;
                lp_free(supported);
                if (disputed) lp_program_resolve_lang_witnesses(st,true);
                return solve_copular_polar(st, fd, hw, terms[subj_w], terms[cop_w], cop_upos, cpol, receipt_out);
            }
        }
        if (st->trace_out) fprintf(st->trace_out, "POLAR skip nw=%d subj_w=%d pred_w=%d obj_w=%d\n", nw, subj_w, pred_w, obj_w);
        lp_free(supported);
        return out;
    }
    lp_free(supported);
    if (disputed) lp_program_resolve_lang_witnesses(st,true);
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
                    lp_program_posting_stats(st, lp_idmap_keys(neg_cands), (int)nnc, NULL, nhas, nstats);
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
    term_forms(st, terms[subj_w], probe_ents);
    if (obj_w >= 0) term_forms(st, terms[obj_w], probe_ents);

    EndpointRows polar_er = {0};
    if (lp_idmap_count(probe_ents) > 0 && lp_idmap_count(allowed_rels) > 0 && require_probes(st, 1)) {
        polar_er = read_filtered_endpoints(st, lp_idmap_keys(probe_ents), (int)lp_idmap_count(probe_ents),
            lp_idmap_keys(allowed_rels), (int)lp_idmap_count(allowed_rels));
    }
    lp_idmap_free(probe_ents);

    /* Early exit for transitive polar questions when ZERO modal-compatible claims
     * touch Subject or Object (e.g. "Did Napoleon invent TCP/IP?"): zero wasted
     * synonym/definition probes, fail closed on stateless turns. */
    if (obj_occ >= 0 && polar_er.n == 0) {
        release_endpoint_rows(&polar_er);
        lp_idmap_free(allowed_rels);
        if (st->disc.n == 0) {
            out.active = 1;
            out.ordinal = -1;
            out.reason = "abstained: no attested polar evidence confirms or refutes the predication";
        }
        return out;
    }

    /* 3. Expand Subject, Predicate, and Object via POS-matched WordNet/CILI senses in 1 batched pass. */
    PhraseSet subj_syns = {0}, obj_syns = {0}, pred_phrases = {0};
    Ids subj_concepts = {0}, obj_concepts = {0}, pred_concepts = {0};
    PolarSlotSpec specs[3] = {
        { terms[subj_w], LP_UPOS_SLOT_NOUN, &subj_syns,    &subj_concepts },
        { terms[pred_w], LP_UPOS_SLOT_VERB, &pred_phrases, &pred_concepts },
        { obj_w >= 0 ? terms[obj_w] : (PolarTerm){0}, LP_UPOS_SLOT_NOUN, &obj_syns,     &obj_concepts  }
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
        if (matched_claims.n > 0 && st->fw->npolar_evidence && require_probes(st, 1)) {
            lp_idmap *ex_keys = lp_idmap_new();
            for (size_t k = 0; k < matched_claims.n; k++) {
                const MatchedClaim *mc = &matched_claims.v[k];
                lp_idmap_put(ex_keys, &mc->claim, NULL);
                for (int y = 0; y < st->nlang; y++) {
                    lp_id s2[2] = { mc->subj_e, st->lang[y] }, o2[2] = { mc->obj_e, st->lang[y] };
                    lp_id sc, oc, lc;
                    lp_id_compose(s2, 2, &sc);
                    lp_id_compose(o2, 2, &oc);
                    lp_id l3[3] = { sc, mc->p1, oc };
                    lp_id_compose(l3, 3, &lc);
                    lp_idmap_put(ex_keys, &lc, NULL);
                }
            }
            lp_id ex_rel=st->fw->example_relation_id;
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
            if (nmw > 0) {
                lp_mask *mm = lp_zalloc(nmw * sizeof *mm);
                uint8_t *mh = lp_zalloc(nmw);
                lp_program_entity_masks(st,lp_idmap_keys(mod_words),nmw,mm,mh);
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
                                if (mc > 0.0) {
                                    neg_votes++;
                                    if (mc > best_neg_conf) {
                                        best_neg_conf = mc;
                                        best_neg_claim = mgr.rows[r].entity;
                                        best_neg_ev_text = pts.v[2];
                                    }
                                }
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

    /* 5. Fail-closed consensus check: abstain on absent or conflicting evidence
     *    rather than falling through to emit an unrelated noun continuation. */
    if (pos_votes == 0 && neg_votes == 0) {
        if (st->disc.n == 0) {
            out.active = 1;
            out.ordinal = -1;
            out.reason = "abstained: no attested polar evidence confirms or refutes the predication";
        }
        return out;
    }
    if (pos_votes > 0 && neg_votes > 0) {
        out.active = 1;
        out.ordinal = -1;
        out.reason = "abstained: conflicting polar evidence in substrate";
        return out;
    }

    int is_yes = (pos_votes > 0);
    double conf = is_yes ? best_pos_conf : best_neg_conf;
    if (!(conf > 0.0)) return out;
    lp_id ev_claim = is_yes ? best_pos_claim : best_neg_claim;
    lp_id ev_text_id = is_yes ? best_pos_ev_text : best_neg_ev_text;

    out=polar_answer(st,is_yes,conf,ev_claim,ev_text_id);
    if (out.ordinal < 0) return out;
    if (receipt_out) {
        char ch[33]; lp_id_hex(&ev_claim, ch);
        fprintf(receipt_out, "{\"event\":\"polar\",\"verdict\":\"%s\",\"asymmetric\":%s,\"confidence\":%.6f,\"claim\":\"%s\"}\n",
                is_yes ? "yes" : "no", pred_is_asymmetric ? "true" : "false", conf, ch);
    }
    return out;
}
