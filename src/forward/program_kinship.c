/* CILI-grounded compositional kinship & relation graph reasoning.
 * Zero hardcoded language strings: all kinship concepts and their algebraic
 * {U=parent, D=child, S=spouse} words come from firmware declarations
 * (`kinship CILI WORD GENDER CANONICAL`) and UD features (`possessive_feature`,
 * `agreement`). Output concepts are lexicalized back into the prompt's language
 * via `st->lexical.sense` and attested usage standings (`matches`). */
#include "program_frames_internal.h"
#include "program_endpoints.h"
#include <ctype.h>
#include <unicode/uchar.h>

static int word_is_capitalized(const FrameWord *w){
    if (!w || !w->composed || !w->bytes || !w->len) return 0;
    size_t p = 0; uint32_t cp = 0;
    return lp_utf8_next(w->bytes, w->len, &p, &cp) && u_isupper((UChar32)cp);
}

static int token_is_apos(const FrameWord *w){
    if (!w || !w->bytes || !w->len) return 0;
    if (w->len == 1 && w->bytes[0] == '\'') return 1;
    if (w->len == 3 && w->bytes[0] == 0xE2 && w->bytes[1] == 0x80 && w->bytes[2] == 0x99) return 1;
    return 0;
}

static int token_is_comma(const FrameWord *w){
    return w && w->bytes && w->len == 1 && w->bytes[0] == ',';
}

static int token_is_hyphen(const FrameWord *w){
    return w && w->bytes && w->len == 1 && w->bytes[0] == '-';
}

static int token_is_single_s(const FrameWord *w){
    return w && w->bytes && w->len == 1 && (w->bytes[0] == 's' || w->bytes[0] == 'S');
}

/* Strip trailing English-style genitive ('s / ' / ’s / ’) from bytes and check
 * for an adjacent split apostrophe token (' + optional s) following words[idx]. */
static void clean_genitive(const Evidence *e, int idx, int total,
                           const uint8_t **out_b, size_t *out_n, int *out_has_gen, int *out_end){
    const uint8_t *b = e->words[idx].bytes;
    size_t n = e->words[idx].len;
    int gen = 0, end = idx;
    if (b && n >= 3 && b[n - 2] == '\'' && (b[n - 1] == 's' || b[n - 1] == 'S')) { n -= 2; gen = 1; }
    else if (b && n >= 5 && b[n - 4] == 0xE2 && b[n - 3] == 0x80 && b[n - 2] == 0x99 &&
             (b[n - 1] == 's' || b[n - 1] == 'S')) { n -= 4; gen = 1; }
    else if (b && n >= 2 && b[n - 1] == '\'') { n -= 1; gen = 1; }
    else if (b && n >= 4 && b[n - 3] == 0xE2 && b[n - 2] == 0x80 && b[n - 1] == 0x99) { n -= 3; gen = 1; }
    if (!gen && idx + 1 < total && e->words[idx + 1].sentence == e->words[idx].sentence &&
        token_is_apos(&e->words[idx + 1])) {
        gen = 1; end = idx + 1;
        while (end + 1 < total && e->words[end + 1].sentence == e->words[idx].sentence &&
               token_is_apos(&e->words[end + 1])) end++;
        if (end + 1 < total && e->words[end + 1].sentence == e->words[idx].sentence &&
            token_is_single_s(&e->words[end + 1])) end++;
    }
    *out_b = b; *out_n = n; *out_has_gen = gen; *out_end = end;
}

static int bytes_ci_eq(const uint8_t *a, size_t na, const uint8_t *b, size_t nb){
    if (!a || !b || na != nb || !na) return 0;
    size_t pa = 0, pb = 0;
    while (pa < na && pb < nb) {
        uint32_t ca, cb;
        if (!lp_utf8_next(a, na, &pa, &ca) || !lp_utf8_next(b, nb, &pb, &cb)) return 0;
        if (u_tolower((UChar32)ca) != u_tolower((UChar32)cb)) return 0;
    }
    return pa == na && pb == nb;
}

static lp_id lower_id(lp_text *c, const uint8_t *b, size_t n){
    if (!c || !b || !n || n >= 120) return (lp_id){{0}};
    uint8_t low[256]; size_t nl = 0;
    for (size_t p = 0; p < n; ) {
        uint32_t cp;
        if (!lp_utf8_next(b, n, &p, &cp)) break;
        if (nl + 4 >= sizeof low) break;
        nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
    }
    return nl ? lp_text_decompose(c, low, nl, NULL, NULL).id : (lp_id){{0}};
}

static int is_function_word_tag(const Evidence *e, int i){
    return tag(e, i, LP_UPOS_SLOT_DET) || tag(e, i, LP_UPOS_SLOT_PRON) ||
           tag(e, i, LP_UPOS_SLOT_ADP) || tag(e, i, LP_UPOS_SLOT_AUX) ||
           tag(e, i, LP_UPOS_SLOT_CCONJ) || tag(e, i, LP_UPOS_SLOT_SCONJ) ||
           tag(e, i, LP_UPOS_SLOT_ADV) || tag(e, i, LP_UPOS_SLOT_INTJ) ||
           tag(e, i, LP_UPOS_SLOT_PUNCT) || tag(e, i, LP_UPOS_SLOT_PART);
}

/* Invert a kinship monoid word over {U, D, S}: reverse and swap U <-> D. */
static void monoid_invert(const char *src, char *dst, size_t cap){
    size_t n = strlen(src);
    if (n + 1 > cap) n = cap - 1;
    for (size_t i = 0; i < n; i++) {
        char ch = src[n - 1 - i];
        dst[i] = (ch == 'U') ? 'D' : (ch == 'D' ? 'U' : ch);
    }
    dst[n] = 0;
}

/* Reduce a free-monoid kinship path over {U, D, S} to canonical normal form:
 *   SS -> ""    (spouse's spouse = self)
 *   SD -> D     (spouse's child = child)
 *   US -> U     (parent's spouse = parent)
 *   DU -> ""    (child's parent = self/spouse along the bloodline)
 *   UDS -> SUD  (canonicalize sibling-in-law)
 */
static void monoid_reduce(char *w){
    int changed = 1;
    while (changed) {
        changed = 0;
        size_t n = strlen(w);
        for (size_t i = 0; i + 1 < n; i++) {
            if ((w[i] == 'S' && w[i + 1] == 'S') || (w[i] == 'D' && w[i + 1] == 'U')) {
                memmove(w + i, w + i + 2, n - i - 1);
                changed = 1; break;
            }
            if (w[i] == 'S' && w[i + 1] == 'D') {
                memmove(w + i, w + i + 1, n - i);
                changed = 1; break;
            }
            if (w[i] == 'U' && w[i + 1] == 'S') {
                memmove(w + i + 1, w + i + 2, n - i - 1);
                changed = 1; break;
            }
        }
        if (!changed && !strcmp(w, "UDS")) { strcpy(w, "SUD"); changed = 1; }
    }
}

typedef struct {
    const uint8_t *bytes;
    size_t len;
    int first_occ;
    int gender;        /* 0=unk, 1=M, 2=F */
    int gender_strong; /* 1 if explicitly attested by a gendered kinship role */
} KinPerson;

typedef struct {
    int u, v;
    char word[12];
} KinEdge;

static int find_or_add_person(KinPerson *ppl, int *np, int cap,
                              const uint8_t *b, size_t n, int occ){
    for (int i = 0; i < *np; i++)
        if (bytes_ci_eq(ppl[i].bytes, ppl[i].len, b, n)) return i;
    if (*np >= cap) return -1;
    int id = (*np)++;
    ppl[id] = (KinPerson){ .bytes = b, .len = n, .first_occ = occ, .gender = 0, .gender_strong = 0 };
    return id;
}

static int add_anon_node(KinPerson *ppl, int *np, int cap){
    if (*np >= cap) return -1;
    int id = (*np)++;
    ppl[id] = (KinPerson){ .bytes = NULL, .len = 0, .first_occ = -1, .gender = 0, .gender_strong = 0 };
    return id;
}

static void set_gender(KinPerson *p, int g, int strong){
    if (!p || g == 0) return;
    if (strong || !p->gender_strong) {
        p->gender = g;
        if (strong) p->gender_strong = 1;
    }
}

static void add_kin_edge(KinEdge *edges, int *ne, int cap, int u, int v, const char *word){
    if (u < 0 || v < 0 || u == v || !word || !*word) return;
    for (int i = 0; i < *ne; i++)
        if (edges[i].u == u && edges[i].v == v && !strcmp(edges[i].word, word)) return;
    if (*ne < cap) {
        edges[*ne].u = u; edges[*ne].v = v;
        strncpy(edges[*ne].word, word, sizeof(edges[*ne].word) - 1);
        edges[*ne].word[sizeof(edges[*ne].word) - 1] = 0;
        (*ne)++;
    }
    char inv[12]; monoid_invert(word, inv, sizeof inv);
    for (int i = 0; i < *ne; i++)
        if (edges[i].u == v && edges[i].v == u && !strcmp(edges[i].word, inv)) return;
    if (*ne < cap) {
        edges[*ne].u = v; edges[*ne].v = u;
        strncpy(edges[*ne].word, inv, sizeof(edges[*ne].word) - 1);
        edges[*ne].word[sizeof(edges[*ne].word) - 1] = 0;
        (*ne)++;
    }
}

/* Lexicalize a CILI concept into the prompt's language (preferring the attested
 * single word without spaces that has the highest wordnet-cntlist `matches`,
 * then highest Glicko-2 standing rating). */
static int lexicalize_cili_concept(Evidence *e, lp_id concept_id, lp_id *out_word, double *out_conf){
    State *st = e->st;
    if (!st || !st->pg || !st->rd || !st->lexical.np || st->lexical.np != 3 ||
        st->lexical.lang < 1 || st->lexical.lang > 2 || st->lexical.concept < 1 || st->lexical.concept > 2 ||
        !room(e)) return 0;
    int nh = 0;
    Hold *h = holds_capped_scoped(st->pg, &concept_id, 1, 256, 0, 3,
                                  st->witness_scope, st->nwitness_scope, st->witness_scoped, NULL, &nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    if (nh <= 0) { holds_free(h, nh); return 0; }

    /* Collect matching 3-part lexicalization tuples for prompt language (or fallback eng). */
    lp_id eng_id = lp_text_decompose(st->c, (const uint8_t *)"eng", 3, NULL, NULL).id;
    lp_id tids[128], wids[128];
    int nt = 0;
    for (int i = 0; i < nh && nt < 128; i++) {
        lp_path p = lp_path_of(h[i].path, (size_t)h[i].path_len);
        if (p.n != 3) continue;
        lp_id cid = lp_path_id(p, (uint32_t)st->lexical.concept);
        if (!eq(cid, concept_id)) continue;
        lp_id lid = lp_path_id(p, (uint32_t)st->lexical.lang);
        int lang_ok = 0;
        if (st->nlang > 0) {
            for (int y = 0; y < st->nlang && !lang_ok; y++) lang_ok = eq(lid, st->lang[y]);
        } else {
            lang_ok = eq(lid, eng_id);
        }
        if (!lang_ok) continue;
        tids[nt] = h[i].entity;
        wids[nt] = lp_path_id(p, 0);
        nt++;
    }
    holds_free(h, nh);
    if (!nt || !room(e)) return 0;

    lp_rating rs[128]; int64_t uses[128]; uint8_t ok[128];
    memset(rs, 0, sizeof rs); memset(uses, 0, sizeof uses); memset(ok, 0, sizeof ok);
    standings_of_ids(st->pg, tids, nt, st->witness_scope, st->nwitness_scope, st->witness_scoped, rs, uses, ok);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nt;

    uint64_t r0 = reader_trips(st->rd);
    reader_prefetch(st->rd, wids, (size_t)nt, 64);
    uint64_t rt = reader_trips(st->rd) - r0;
    st->trips += rt; st->work.db_probes += rt;

    int best = -1; int64_t best_u = -1; double best_r = -1.0; size_t best_len = 0;
    for (int i = 0; i < nt; i++) {
        char *tx = reader_text(st->rd, &wids[i], 64);
        if (!tx || !*tx) { free(tx); continue; }
        int has_space = strchr(tx, ' ') != NULL;
        size_t tlen = strlen(tx);
        free(tx);
        if (has_space) continue;
        int64_t u = ok[i] ? uses[i] : 0;
        double rv = ok[i] ? rs[i].rating : 0.0;
        int better = 0;
        if (best < 0) better = 1;
        else if (u != best_u) better = (u > best_u);
        else if (rv != best_r) better = (rv > best_r);
        else if (tlen != best_len) better = (tlen > best_len); /* prefer canonical full lemma over informal clipping on zero-count ties */
        if (better) { best = i; best_u = u; best_r = rv; best_len = tlen; }
    }
    if (best < 0) return 0;
    *out_word = wids[best];
    double c = (ok[best] && rs[best].rating > LP_GLICKO_RATING) ? lp_confidence(&rs[best], st->fw->k) : 0.75;
    *out_conf = c > 0.0 ? c : 0.75;
    return 1;
}

int lp_pf_try_kinship_graph(Evidence *e, int total, int focus,
                            lp_id *out_word_id, double *out_conf, int *out_ambig){
    const Firmware *fw = e->st->fw;
    *out_word_id = (lp_id){{0}};
    *out_conf = 0.0;
    *out_ambig = 0;
    if (!fw || !fw->nkinship || !e->st->pg || !e->st->rd || !e->st->lexical.np ||
        missing(e->st->lexical.sense) || total <= 4 || focus < 0) return 0;

    /* Locate the question clause boundary from the UD interrogative focus
     * rather than assuming the last sentence has a preceding period (many real
     * stories omit a period before "How is X related to Y?"). Step back over
     * one immediately preceding ADP if attached to focus (e.g. "To whom"). */
    int qstart = focus;
    for (int j = focus - 1; j >= 0 && e->words[j].sentence == e->words[focus].sentence; j--) {
        if (!e->words[j].composed) continue;
        if (possible(e, j, LP_UPOS_SLOT_ADP) && !tag(e, j, LP_UPOS_SLOT_NOUN) && !tag(e, j, LP_UPOS_SLOT_PROPN))
            qstart = j;
        break;
    }
    if (qstart <= 2) return 0;

    /* Quick syntactic gate on question sentence BEFORE any DB probes:
     * must contain two distinct capitalized named entities (Q_B before ADP,
     * Q_A after ADP), e.g., "How is Michael related to Clarence?". */
    int q_adp = -1, qb_occ = -1, qa_occ = -1;
    for (int i = qstart; i < total; i++) {
        if (!e->words[i].composed || i == focus) continue;
        if (q_adp < 0 && i > qstart && possible(e, i, LP_UPOS_SLOT_ADP) &&
            !tag(e, i, LP_UPOS_SLOT_NOUN) && !tag(e, i, LP_UPOS_SLOT_PROPN) &&
            !tag(e, i, LP_UPOS_SLOT_DET) && !tag(e, i, LP_UPOS_SLOT_AUX) && qb_occ >= 0) {
            q_adp = i;
            continue;
        }
        if (word_is_capitalized(&e->words[i]) && !is_function_word_tag(e, i) && i > qstart) {
            if (q_adp < 0 && qb_occ < 0) qb_occ = i;
            else if (q_adp >= 0 && qa_occ < 0) qa_occ = i;
        }
    }
    if (qb_occ < 0 || qa_occ < 0 || q_adp < 0) return 0;

    const uint8_t *qb_b, *qa_b; size_t qb_n, qa_n; int qb_g, qa_g, qb_e, qa_e;
    clean_genitive(e, qb_occ, total, &qb_b, &qb_n, &qb_g, &qb_e);
    clean_genitive(e, qa_occ, total, &qa_b, &qa_n, &qa_g, &qa_e);
    if (!qb_n || !qa_n || bytes_ci_eq(qb_b, qb_n, qa_b, qa_n)) return 0;

    /* 1. Resolve all kinship CILI words from the compact firmware kinship basis
     *    via one indexed CILI->word lookup (read_lexical_rows_langs on the ~31
     *    rare CILI concepts, ~5 ms instead of scanning 80+ story words against
     *    FB_LEMMA and lexical.sense), then expand UD lemmas ONLY for unmatched
     *    dominant-NOUN premise tokens (e.g. plural "Grandsons", "siblings"). */
    int *kin_at = lp_alloc((size_t)qstart * sizeof *kin_at);
    int *kin_end = lp_alloc((size_t)qstart * sizeof *kin_end);
    for (int i = 0; i < qstart; i++) { kin_at[i] = -1; kin_end[i] = i; }

    lp_idmap *word_to_kin = lp_idmap_sized(sizeof(int));
    {
        lp_id *kcids = lp_alloc((size_t)fw->nkinship * sizeof *kcids);
        for (int j = 0; j < fw->nkinship; j++) kcids[j] = fw->kinship[j].concept_id;
        lp_id eng_id = lp_text_decompose(e->st->c, (const uint8_t *)"eng", 3, NULL, NULL).id;
        const lp_id *langs = e->st->nlang > 0 ? e->st->lang : &eng_id;
        int nlangs = e->st->nlang > 0 ? e->st->nlang : 1;
        LexicalRows klex = read_lexical_rows_langs(e->st, kcids, fw->nkinship, langs, nlangs);
        for (int r = 0; r < klex.n; r++) {
            int j = klex.rows[r].src;
            if (j < 0 || j >= fw->nkinship) continue;
            bool fresh = false;
            int *slot = lp_idmap_get(word_to_kin, &klex.rows[r].word, &fresh);
            if (fresh || (fw->kinship[j].canonical && !fw->kinship[*slot].canonical)) *slot = j;
        }
        lp_free(klex.rows);
        lp_free(kcids);
    }

    lp_id *tok_low = lp_zalloc((size_t)qstart * sizeof *tok_low);
    lp_idmap *unmatched_nouns = lp_idmap_new();
    for (int i = 0; i < qstart; i++) {
        if (!e->words[i].composed || is_function_word_tag(e, i) || !lp_pf_premise_word_allowed(e, i)) continue;
        const uint8_t *cb; size_t cn; int cg, ce;
        clean_genitive(e, i, qstart, &cb, &cn, &cg, &ce);
        if (!cn || cn >= 64) continue;
        /* Check 5-token hyphenated compound first (e.g. mother-in-law, father-in-law). */
        if (i + 4 < qstart && e->words[i + 4].sentence == e->words[i].sentence &&
            token_is_hyphen(&e->words[i + 1]) && e->words[i + 2].composed &&
            token_is_hyphen(&e->words[i + 3]) && e->words[i + 4].composed) {
            const uint8_t *b4; size_t n4; int g4, e4;
            clean_genitive(e, i + 4, qstart, &b4, &n4, &g4, &e4);
            if (cn + 1 + e->words[i + 2].len + 1 + n4 < 96) {
                uint8_t buf[100]; size_t pos = 0;
                memcpy(buf + pos, cb, cn); pos += cn; buf[pos++] = '-';
                memcpy(buf + pos, e->words[i + 2].bytes, e->words[i + 2].len); pos += e->words[i + 2].len; buf[pos++] = '-';
                memcpy(buf + pos, b4, n4); pos += n4;
                lp_id hid = lower_id(e->st->c, buf, pos);
                int *hit = !missing(hid) ? lp_idmap_lookup(word_to_kin, &hid) : NULL;
                if (hit) { kin_at[i] = *hit; kin_end[i] = e4; continue; }
            }
        }
        lp_id lid = lower_id(e->st->c, cb, cn);
        if (missing(lid)) continue;
        tok_low[i] = lid;
        int *hit = lp_idmap_lookup(word_to_kin, &lid);
        if (hit) { kin_at[i] = *hit; kin_end[i] = i; continue; }
        /* Also check exact-case form for languages with capitalized nouns (e.g. German). */
        hit = lp_idmap_lookup(word_to_kin, &e->words[i].id);
        if (hit) { kin_at[i] = *hit; kin_end[i] = i; continue; }
        /* Queue unmatched non-function, non-verb, non-adj tokens for plural/inflected
         * UD lemma expansion (including mid-sentence capitalized plurals like "Grandsons"). */
        if (!tag(e, i, LP_UPOS_SLOT_VERB) && !tag(e, i, LP_UPOS_SLOT_ADJ))
            lp_idmap_put(unmatched_nouns, &lid, NULL);
    }

    if (!missing(e->schema[FB_LEMMA]) && lp_idmap_count(unmatched_nouns) > 0 && room(e)) {
        Strands klms = {0};
        collect(e, unmatched_nouns, &e->schema[FB_LEMMA], &klms);
        for (int i = 0; i < qstart; i++) {
            if (kin_at[i] >= 0 || missing(tok_low[i])) continue;
            double best_lc = -1.0; int best_k = -1;
            for (size_t k = 0; k < klms.n; k++) {
                if (!eq(klms.v[k].a, tok_low[i])) continue;
                int *hit = lp_idmap_lookup(word_to_kin, &klms.v[k].b);
                if (hit && klms.v[k].confidence > best_lc) {
                    best_lc = klms.v[k].confidence;
                    best_k = *hit;
                }
            }
            if (best_k >= 0) { kin_at[i] = best_k; kin_end[i] = i; }
        }
        lp_vec_free(&klms);
    }
    lp_idmap_free(unmatched_nouns);
    lp_idmap_free(word_to_kin);
    lp_free(tok_low);

    int any_kin = 0;
    for (int i = 0; i < qstart; i++) if (kin_at[i] >= 0) { any_kin = 1; break; }
    if (!any_kin) { lp_free(kin_at); lp_free(kin_end); return 0; }

    /* 2. Batch-probe pronoun UD features: Poss=Yes, Gender=Masc, Gender=Fem, PronType=Art. */
    uint8_t *is_poss = lp_zalloc((size_t)qstart);
    uint8_t *pron_g = lp_zalloc((size_t)qstart);
    lp_id f_poss = fw->possessive_feature_id;
    lp_id f_art  = fw->article_feature_id;
    lp_id f_masc = {{0}}, f_fem = {{0}};
    for (int i = 0; i + 1 < fw->nagreement; i += 2) {
        if (!strcmp(fw->agreement[i], "Gender") && !strcmp(fw->agreement[i + 1], "Masc"))
            f_masc = pair_id(fw->agreement_ids[i], fw->agreement_ids[i + 1]);
        else if (!strcmp(fw->agreement[i], "Gender") && !strcmp(fw->agreement[i + 1], "Fem"))
            f_fem = pair_id(fw->agreement_ids[i], fw->agreement_ids[i + 1]);
    }
    {
        lp_idmap *pwords = lp_idmap_new();
        for (int i = 0; i < qstart; i++) {
            if (!e->words[i].composed) continue;
            if (possible(e, i, LP_UPOS_SLOT_PRON) || possible(e, i, LP_UPOS_SLOT_DET))
                lp_idmap_put(pwords, &e->words[i].id, NULL);
        }
        size_t npw = lp_idmap_count(pwords);
        if (npw > 0 && room(e)) {
            lp_id *tests = lp_alloc(npw * 4 * sizeof *tests);
            double *confs = lp_zalloc(npw * 4 * sizeof *confs);
            const lp_id *pkeys = lp_idmap_keys(pwords);
            for (size_t i = 0; i < npw; i++) {
                tests[4 * i + 0] = !missing(f_poss) ? pair_id(pkeys[i], f_poss) : (lp_id){{0}};
                tests[4 * i + 1] = !missing(f_masc) ? pair_id(pkeys[i], f_masc) : (lp_id){{0}};
                tests[4 * i + 2] = !missing(f_fem)  ? pair_id(pkeys[i], f_fem)  : (lp_id){{0}};
                tests[4 * i + 3] = !missing(f_art)  ? pair_id(pkeys[i], f_art)  : (lp_id){{0}};
            }
            for (size_t s = 0; s < npw * 4 && room(e); ) {
                size_t len = npw * 4 - s; if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
                probe_conf(e, tests + s, (int)len, confs + s);
                s += len;
            }
            for (int i = 0; i < qstart; i++) {
                if (!e->words[i].composed) continue;
                int64_t pi = lp_idmap_find(pwords, &e->words[i].id);
                if (pi < 0) continue;
                double cp = confs[4 * pi + 0], cm = confs[4 * pi + 1], cf = confs[4 * pi + 2], ca = confs[4 * pi + 3];
                /* Require Poss=Yes to beat PronType=Art so articles ("a", "an", "the")
                 * carrying cross-lingual possessive homograph attestations never fire as possessives. */
                if (cp > 0.0 && cp > ca && (possible(e, i, LP_UPOS_SLOT_PRON) || possible(e, i, LP_UPOS_SLOT_DET)) &&
                    !tag(e, i, LP_UPOS_SLOT_NOUN) && !tag(e, i, LP_UPOS_SLOT_PROPN) && !tag(e, i, LP_UPOS_SLOT_VERB))
                    is_poss[i] = 1;
                if (cm > cf + 1e-6 && cm > 0.0) pron_g[i] = 1;
                else if (cf > cm + 1e-6 && cf > 0.0) pron_g[i] = 2;
            }
            lp_free(confs); lp_free(tests);
        }
        lp_idmap_free(pwords);
    }

    /* 3. Identify all named participants across the passage. Always seed Q_A, Q_B. */
    KinPerson ppl[128]; int nppl = 0;
    int qa_id = find_or_add_person(ppl, &nppl, 128, qa_b, qa_n, qa_occ);
    int qb_id = find_or_add_person(ppl, &nppl, 128, qb_b, qb_n, qb_occ);

    /* First pass: collect mid-sentence capitalized non-kinship proper names. */
    int *person_at = lp_alloc((size_t)qstart * sizeof *person_at);
    uint8_t *person_gen = lp_zalloc((size_t)qstart);
    int *person_end = lp_alloc((size_t)qstart * sizeof *person_end);
    for (int i = 0; i < qstart; i++) { person_at[i] = -1; person_end[i] = i; }

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < qstart; i++) {
            if (!e->words[i].composed || kin_at[i] >= 0) continue;
            if (!word_is_capitalized(&e->words[i])) continue;
            const uint8_t *cb; size_t cn; int cg, ce;
            clean_genitive(e, i, qstart, &cb, &cn, &cg, &ce);
            if (!cn || cn < 2) continue;
            int known = 0;
            for (int p = 0; p < nppl && !known; p++)
                if (ppl[p].bytes && bytes_ci_eq(ppl[p].bytes, ppl[p].len, cb, cn)) known = 1;
            if (!known && is_function_word_tag(e, i)) continue;
            int sent_start = (i == 0 || e->words[i].sentence != e->words[i - 1].sentence);
            /* Also check if previous tokens in same sentence were only punctuation/space. */
            if (!sent_start) {
                int any_prev = 0;
                for (int j = i - 1; j >= 0 && e->words[j].sentence == e->words[i].sentence; j--)
                    if (e->words[j].composed) { any_prev = 1; break; }
                if (!any_prev) sent_start = 1;
            }
            if (pass == 0 && sent_start) continue;
            if (pass == 1 && !sent_start) continue;
            if (pass == 1) {
                /* Sentence-initial word: accept if already known as a name, attested PROPN
                 * (not VERB/ADJ), genitive-marked ("Belva's"), or unattested exact-form OOV
                 * capitalized proper name (missing role/mask, or exact_df == 0 even if its
                 * lowercased spelling collides with a foreign common noun like Italian "belva"). */
                int exact_oov = (e->st && e->st->df_ready && e->st->df_exact &&
                                 i < e->st->nocc && e->st->df_exact[i] == 0);
                int oov_name = exact_oov || (missing(e->words[i].role) && !(e->words[i].mask & lp_mask_field(e->upos)));
                if (!known && !cg && !oov_name &&
                    !(possible(e, i, LP_UPOS_SLOT_PROPN) && !tag(e, i, LP_UPOS_SLOT_VERB) && !tag(e, i, LP_UPOS_SLOT_ADJ)))
                    continue;
            }
            int pid = find_or_add_person(ppl, &nppl, 128, cb, cn, i);
            if (pid >= 0) {
                person_at[i] = pid;
                person_gen[i] = (uint8_t)cg;
                person_end[i] = ce;
            }
        }
    }

    /* 4. Extract directed kinship edges sentence by sentence. */
    KinEdge edges[256]; int nedges = 0;
    /* Track pending unnamed kinship mention from previous sentence for "Her/His name is Y". */
    int prev_sent_ppl[16], prev_sent_is_obj[16], nprev_ppl = 0;
    int pending_owner = -1, pending_kin = -1, pending_sent = -1;

    for (int s_lo = 0; s_lo < qstart; ) {
        size_t cur_sent = e->words[s_lo].sentence;
        int s_hi = s_lo;
        while (s_hi < qstart && e->words[s_hi].sentence == cur_sent) s_hi++;

        /* Split fused missing-period sentences inside [s_lo..s_hi-1]: when a
         * capitalized person (not preceded by comma/CCONJ/SCONJ/ADP/VERB/AUX/DET/POSS)
         * immediately follows a lowercase non-kinship noun or a genitive-owned
         * capitalized place noun ("mall Michael", "House Harold's", "class Harold"),
         * break the clause right before that person. */
        for (int split = s_lo + 2; split < s_hi; split++) {
            if (person_at[split] < 0) continue;
            int prev_c = -1, has_comma = 0;
            for (int j = split - 1; j >= s_lo; j--) {
                if (token_is_comma(&e->words[j])) { has_comma = 1; break; }
                if (e->words[j].composed) { prev_c = j; break; }
            }
            if (has_comma || prev_c < s_lo) continue;
            /* Also split exact consecutive repeated person name ("Tony Tony", "Nicolas Nicolas"). */
            if (person_at[prev_c] == person_at[split]) {
                s_hi = split;
                break;
            }
            if (kin_at[prev_c] >= 0 || person_at[prev_c] >= 0 || is_poss[prev_c] ||
                is_function_word_tag(e, prev_c) || tag(e, prev_c, LP_UPOS_SLOT_VERB)) continue;
            if (!word_is_capitalized(&e->words[prev_c]) || person_gen[split]) {
                s_hi = split;
                break;
            }
        }

        /* Check if this sentence is a naming continuation for a pending kinship
         * mention in the previous sentence: "[POSS/DET/K] [NOUN] cop Y"
         * (e.g. "Her name is Emily.", "The Grandsons name is Tony"). */
        if (pending_owner >= 0 && pending_kin >= 0 && (int)cur_sent <= pending_sent + 1) {
            int cop = -1, named_p = -1, has_poss_or_k = 0, poss_g = 0;
            for (int i = s_lo; i < s_hi; i++) {
                if (!e->words[i].composed) continue;
                if (cop < 0 && possible(e, i, LP_UPOS_SLOT_AUX)) { cop = i; continue; }
                if (cop < 0) {
                    if (is_poss[i]) { has_poss_or_k = 1; poss_g = pron_g[i]; }
                    else if (kin_at[i] >= 0 && !strcmp(fw->kinship[kin_at[i]].word, fw->kinship[pending_kin].word)) has_poss_or_k = 1;
                } else if (person_at[i] >= 0 && named_p < 0) {
                    named_p = person_at[i];
                }
            }
            if (cop >= 0 && named_p >= 0 && has_poss_or_k) {
                int kg = fw->kinship[pending_kin].gender;
                if (kg == 0 || poss_g == 0 || kg == poss_g) {
                    add_kin_edge(edges, &nedges, 256, pending_owner, named_p, fw->kinship[pending_kin].word);
                    set_gender(&ppl[named_p], kg ? kg : poss_g, 1);
                    pending_owner = -1; pending_kin = -1;
                }
            }
        }

        int cur_ppl[16], cur_ppl_is_obj[16], ncur_ppl = 0;
        int last_poss_owner = -1, last_poss_g = 0;
        int last_gen_owner = -1;
        /* Track per-kinship owner in this sentence for chained genitives ("his son's daughter"). */
        int kin_anon_target[64], kin_tok_pos[64], nkin_seen = 0;

        /* Pre-scan reciprocal plural sibling pattern: "P1 CCONJ P2 cop siblings" or
         * "P1 CCONJ P2 ... their mother/father" (shared parent => siblings). */
        {
            int p1 = -1, p2 = -1, saw_cc = 0;
            for (int i = s_lo; i < s_hi; i++) {
                if (!e->words[i].composed) continue;
                if (person_at[i] >= 0) {
                    if (p1 < 0) p1 = person_at[i];
                    else if (saw_cc && p2 < 0) { p2 = person_at[i]; break; }
                    else break;
                } else if (p1 >= 0 && !saw_cc && tag(e, i, LP_UPOS_SLOT_CCONJ)) saw_cc = 1;
                else if (p1 >= 0) break;
            }
            if (p1 >= 0 && p2 >= 0 && p1 != p2) {
                for (int i = s_lo; i < s_hi; i++) {
                    if (kin_at[i] < 0) continue;
                    const char *kw = fw->kinship[kin_at[i]].word;
                    if (!strcmp(kw, "UD") && fw->kinship[kin_at[i]].gender == 0) {
                        add_kin_edge(edges, &nedges, 256, p1, p2, "UD");
                    } else if (!strcmp(kw, "U")) {
                        /* Check if preceded by neutral possessive ("their mother/parents"). */
                        for (int j = i - 1; j >= s_lo && j >= i - 4; j--) {
                            if (is_poss[j] && pron_g[j] == 0) {
                                add_kin_edge(edges, &nedges, 256, p1, p2, "UD");
                                break;
                            }
                        }
                    }
                }
            }
        }

        for (int i = s_lo; i < s_hi; i++) {
            if (person_at[i] >= 0) {
                int pid = person_at[i];
                if (ncur_ppl < 16) {
                    /* Mark whether this person was introduced as a genitive modifier
                     * ("Clarence's granddaughter, Emily") or as a kinship appositive object
                     * ("his father Robert") rather than a primary clause subject. */
                    int is_obj = person_gen[i] ? 1 : 0;
                    if (!is_obj) {
                        for (int j = i - 1; j >= s_lo && j >= i - 3; j--) {
                            if (token_is_comma(&e->words[j]) || !e->words[j].composed) continue;
                            if (kin_at[j] >= 0) {
                                /* If preceded by a possessive ("his father Robert"), Robert is an object;
                                 * if preceded by a genitive ("Clarence's granddaughter, Emily"), Emily is the subject! */
                                for (int t = j - 1; t >= s_lo && t >= j - 3; t--) {
                                    if (is_poss[t]) { is_obj = 1; break; }
                                    if (person_at[t] >= 0) break;
                                }
                            }
                            break;
                        }
                    }
                    cur_ppl[ncur_ppl] = pid;
                    cur_ppl_is_obj[ncur_ppl] = is_obj;
                    ncur_ppl++;
                }
            }
            if (kin_at[i] < 0) continue;
            /* Skip if another kinship noun immediately follows as head (e.g. "Baby brother"). */
            {
                int next_c = -1;
                for (int j = kin_end[i] + 1; j < s_hi; j++) {
                    if (e->words[j].composed) { next_c = j; break; }
                    if (token_is_comma(&e->words[j])) break;
                }
                if (next_c >= 0 && kin_at[next_c] >= 0 && !person_gen[i]) continue;
            }

            int kidx = kin_at[i];
            int kend = kin_end[i];
            const char *kword = fw->kinship[kidx].word;
            int kgender = fw->kinship[kidx].gender;

            /* Check if this kinship noun itself carries genitive ('s) before another kinship noun
             * (e.g. "his son's daughter", "her mother's husband"). */
            const uint8_t *kb; size_t kn; int k_has_gen, k_gen_end;
            clean_genitive(e, kend, s_hi, &kb, &kn, &k_has_gen, &k_gen_end);
            int chained_to_next_kin = 0;
            if (k_has_gen) {
                for (int j = k_gen_end + 1; j < s_hi && j <= k_gen_end + 4; j++) {
                    if (e->words[j].composed) {
                        if (kin_at[j] >= 0) chained_to_next_kin = 1;
                        break;
                    }
                }
            }

            /* --- A. Locate owner(s) to the left of kinship word i --- */
            int owners[2] = { -1, -1 }, nowners = 0;
            int left_phrase_start = i;
            int owner_from_poss = 0;
            int skipped_mods = 0;
            for (int j = i - 1; j >= s_lo && skipped_mods <= 4; j--) {
                if (token_is_apos(&e->words[j]) || token_is_single_s(&e->words[j]) || !e->words[j].composed) {
                    if (token_is_comma(&e->words[j])) break;
                    continue;
                }
                /* Case A1a: Chained previous kinship genitive ("son's daughter"). */
                if (kin_at[j] >= 0) {
                    for (int ks = nkin_seen - 1; ks >= 0; ks--) {
                        if (kin_tok_pos[ks] == j && kin_anon_target[ks] >= 0) {
                            owners[nowners++] = kin_anon_target[ks];
                            left_phrase_start = j;
                            break;
                        }
                    }
                    if (nowners) break;
                }
                /* Case A1b: Person genitive ("Clarence's granddaughter", "Joshua 'son"). */
                if (person_at[j] >= 0) {
                    int has_apos_between = person_gen[j];
                    for (int t = j + 1; t < i && !has_apos_between; t++)
                        if (token_is_apos(&e->words[t])) has_apos_between = 1;
                    /* Also allow bare appositive "Y, X brother" (no verb between X and K). */
                    if (has_apos_between || (skipped_mods == 0 && j > s_lo)) {
                        owners[nowners++] = person_at[j];
                        left_phrase_start = j;
                        break;
                    }
                }
                /* Case A2: Possessive pronoun ("his son", "her brother", "their son"). */
                if (is_poss[j]) {
                    int pg = pron_g[j];
                    left_phrase_start = j;
                    owner_from_poss = 1;
                    if (pg == 0) {
                        /* Plural neutral possessive ("their"): attach to up to 2 most recent people in sentence. */
                        for (int p = ncur_ppl - 1; p >= 0 && nowners < 2; p--) {
                            int dup = 0;
                            for (int q = 0; q < nowners; q++) if (owners[q] == cur_ppl[p]) dup = 1;
                            if (!dup) owners[nowners++] = cur_ppl[p];
                        }
                    } else {
                        /* Gendered possessive ("his"/"her"):
                         * 1. If immediately coordinated after a prior same-gender possessive
                         *    ("Ronald invited his father Robert and his brother James"),
                         *    keep the same clause owner.
                         * 2. Otherwise prefer a non-object clause subject in this sentence
                         *    whose gender matches (or is unknown), then any matching person
                         *    in this sentence, then the previous sentence. */
                        int chosen = -1;
                        if (last_poss_owner >= 0 && last_poss_g == pg) {
                            /* Check if CCONJ appears between previous person and j without a new main verb. */
                            int saw_cc = 0, saw_v = 0;
                            for (int t = j - 1; t >= s_lo && t >= j - 6; t--) {
                                if (!e->words[t].composed) continue;
                                if (tag(e, t, LP_UPOS_SLOT_CCONJ)) { saw_cc = 1; break; }
                                if (tag(e, t, LP_UPOS_SLOT_VERB)) { saw_v = 1; break; }
                            }
                            if (saw_cc && !saw_v) chosen = last_poss_owner;
                        }
                        if (chosen < 0) {
                            int subj_match = -1, subj_unk = -1, any_match = -1, any_unk = -1;
                            for (int p = ncur_ppl - 1; p >= 0; p--) {
                                int pid = cur_ppl[p];
                                if (ppl[pid].gender == pg) {
                                    if (any_match < 0) any_match = pid;
                                    if (!cur_ppl_is_obj[p] && subj_match < 0) subj_match = pid;
                                } else if (ppl[pid].gender == 0) {
                                    if (any_unk < 0) any_unk = pid;
                                    if (!cur_ppl_is_obj[p] && subj_unk < 0) subj_unk = pid;
                                }
                            }
                            if (subj_match >= 0) chosen = subj_match;
                            else if (any_match >= 0) chosen = any_match;
                            else if (subj_unk >= 0) chosen = subj_unk;
                            else chosen = any_unk;
                        }
                        if (chosen < 0) {
                            /* Across a sentence boundary (Centering Theory):
                             * - If an earlier non-possessive subject pronoun of matching
                             *   gender opened this sentence ("So he asked his daughter..."),
                             *   the possessive continues the previous sentence's SUBJECT.
                             * - If the possessive opens the sentence directly ("Her brother
                             *   Wallace..."), it binds the most recently introduced matching
                             *   referent from the previous sentence. */
                            int has_subj_pron = 0;
                            for (int t = s_lo; t < j && !has_subj_pron; t++) {
                                if (e->words[t].composed && pron_g[t] == pg &&
                                    possible(e, t, LP_UPOS_SLOT_PRON)) {
                                    for (int v = t + 1; v < j; v++) {
                                        if (e->words[v].composed &&
                                            (tag(e, v, LP_UPOS_SLOT_VERB) || tag(e, v, LP_UPOS_SLOT_AUX))) {
                                            has_subj_pron = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (has_subj_pron) {
                                int subj_match = -1, any_match = -1, subj_unk = -1, any_unk = -1;
                                for (int p = nprev_ppl - 1; p >= 0; p--) {
                                    int pid = prev_sent_ppl[p];
                                    if (ppl[pid].gender == pg) {
                                        if (any_match < 0) any_match = pid;
                                        if (!prev_sent_is_obj[p] && subj_match < 0) subj_match = pid;
                                    } else if (ppl[pid].gender == 0) {
                                        if (any_unk < 0) any_unk = pid;
                                        if (!prev_sent_is_obj[p] && subj_unk < 0) subj_unk = pid;
                                    }
                                }
                                if (subj_match >= 0) chosen = subj_match;
                                else if (any_match >= 0) chosen = any_match;
                                else if (subj_unk >= 0) chosen = subj_unk;
                                else chosen = any_unk;
                            } else {
                                for (int p = nprev_ppl - 1; p >= 0; p--) {
                                    int pid = prev_sent_ppl[p];
                                    if (ppl[pid].gender == pg) { chosen = pid; break; }
                                    if (ppl[pid].gender == 0 && chosen < 0) chosen = pid;
                                }
                            }
                        }
                        if (chosen >= 0) {
                            owners[nowners++] = chosen;
                            set_gender(&ppl[chosen], pg, 0);
                            last_poss_owner = chosen;
                            last_poss_g = pg;
                        }
                    }
                    break;
                }
                /* Coordinated genitive/possessive head ("Bernardo's father, Antonio,
                 * and grandfather, Harold"): inherit the active clause's prior genitive owner. */
                if (tag(e, j, LP_UPOS_SLOT_CCONJ) && last_gen_owner >= 0 && skipped_mods <= 2) {
                    owners[nowners++] = last_gen_owner;
                    left_phrase_start = j;
                    break;
                }
                /* Stop at verbs, prepositions, or conjunctions; skip adjectives/modifiers. */
                if (tag(e, j, LP_UPOS_SLOT_VERB) || tag(e, j, LP_UPOS_SLOT_AUX) ||
                    tag(e, j, LP_UPOS_SLOT_ADP) || tag(e, j, LP_UPOS_SLOT_CCONJ) ||
                    tag(e, j, LP_UPOS_SLOT_SCONJ)) break;
                skipped_mods++;
            }
            if (nowners == 1 && !owner_from_poss) last_gen_owner = owners[0];

            /* Case A3: Prepositional "Y cop [DET] K of X". */
            int target = -1;
            if (!nowners) {
                int saw_adp = -1;
                for (int j = kend + 1; j < s_hi && j <= kend + 4; j++) {
                    if (!e->words[j].composed) continue;
                    if (saw_adp < 0 && possible(e, j, LP_UPOS_SLOT_ADP) && !tag(e, j, LP_UPOS_SLOT_NOUN)) {
                        saw_adp = j; continue;
                    }
                    if (saw_adp >= 0 && person_at[j] >= 0) {
                        owners[nowners++] = person_at[j];
                        break;
                    }
                    if (saw_adp >= 0) break;
                }
            }

            /* --- B. Locate target Y --- */
            if (chained_to_next_kin) {
                target = add_anon_node(ppl, &nppl, 128);
                if (target >= 0 && nkin_seen < 64) {
                    kin_tok_pos[nkin_seen] = i;
                    kin_anon_target[nkin_seen++] = target;
                }
            }
            /* B1: Immediately following person ("granddaughter, Emily", "brother Glen's",
             *     "son, Joshua", or naming participle "daughter named Earline"). */
            int target_from_named = 0;
            if (target < 0) {
                int commas = 0, words_after = 0;
                for (int j = (k_has_gen ? k_gen_end : kend) + 1; j < s_hi && words_after <= 2; j++) {
                    if (token_is_comma(&e->words[j])) { if (++commas > 1) break; continue; }
                    if (!e->words[j].composed) continue;
                    if (person_at[j] >= 0) { target = person_at[j]; break; }
                    /* Allow "was/is Y", one participle ("named/called Y"), or a single intervening lowercase noun if genitive. */
                    if (possible(e, j, LP_UPOS_SLOT_AUX)) { words_after++; continue; }
                    if (!k_has_gen && words_after == 0 && possible(e, j, LP_UPOS_SLOT_VERB) && !word_is_capitalized(&e->words[j])) {
                        words_after++; target_from_named = 1; continue;
                    }
                    if (k_has_gen && words_after == 0 && tag(e, j, LP_UPOS_SLOT_NOUN) && !word_is_capitalized(&e->words[j])) { words_after++; continue; }
                    break;
                }
            }
            /* Case A4: Possession-of-kin with explicit named target ("Alice had a daughter named Earline"). */
            if (!nowners && target >= 0 && target_from_named && ncur_ppl > 0) {
                int subj = -1;
                for (int p = ncur_ppl - 1; p >= 0; p--) {
                    if (cur_ppl[p] == target) continue;
                    if (!cur_ppl_is_obj[p]) { subj = cur_ppl[p]; break; }
                    if (subj < 0) subj = cur_ppl[p];
                }
                if (subj >= 0) owners[nowners++] = subj;
            }
            /* B2: Preceding "Y cop [owner's/poss] [mod*] K" or "Y , owner's K"
             *     ("Glen is Emily's brand new Baby brother", "Natasha, Francisco's daughter"). */
            if (target < 0) {
                int saw_cop_or_comma = 0;
                for (int j = left_phrase_start - 1; j >= s_lo && j >= left_phrase_start - 8; j--) {
                    if (token_is_comma(&e->words[j])) { saw_cop_or_comma = 1; continue; }
                    if (!e->words[j].composed) continue;
                    if (possible(e, j, LP_UPOS_SLOT_AUX) || tag(e, j, LP_UPOS_SLOT_DET)) {
                        if (possible(e, j, LP_UPOS_SLOT_AUX)) saw_cop_or_comma = 1;
                        continue;
                    }
                    if (person_at[j] >= 0 && saw_cop_or_comma) {
                        int cand = person_at[j];
                        int is_owner = 0;
                        for (int o = 0; o < nowners; o++) if (owners[o] == cand) is_owner = 1;
                        if (!is_owner) target = cand;
                    }
                    break;
                }
            }

            if (nowners > 0 && target >= 0) {
                for (int o = 0; o < nowners; o++)
                    add_kin_edge(edges, &nedges, 256, owners[o], target, kword);
                set_gender(&ppl[target], kgender, 1);
            } else if (nowners == 1 && target < 0) {
                /* Save for next-sentence naming ("Her name is Emily."). */
                pending_owner = owners[0];
                pending_kin = kidx;
                pending_sent = (int)cur_sent;
            } else if (nowners == 0 && target < 0 && ncur_ppl == 1 && !owner_from_poss) {
                /* E.g. "Clarence has 3 children, and one grandson. The Grandsons name is Tony" */
                pending_owner = cur_ppl[0];
                pending_kin = kidx;
                pending_sent = (int)cur_sent;
            }
        }

        if (ncur_ppl > 0) {
            nprev_ppl = ncur_ppl;
            memcpy(prev_sent_ppl, cur_ppl, (size_t)ncur_ppl * sizeof(int));
            memcpy(prev_sent_is_obj, cur_ppl_is_obj, (size_t)ncur_ppl * sizeof(int));
        }
        s_lo = s_hi;
    }

    lp_free(person_end); lp_free(person_gen); lp_free(person_at);
    lp_free(pron_g); lp_free(is_poss);
    lp_free(kin_end); lp_free(kin_at);

    if (nedges == 0) return 0;

    /* 5. BFS from Q_A to Q_B over the kinship graph to collect shortest simple
     *    path(s), reduce via {U, D, S} monoid rules, and verify uniqueness. */
    typedef struct { int node, prev_node, depth; char last_edge[12]; char word[64]; uint64_t vis_lo, vis_hi; } BfsNode;
    BfsNode *q = lp_alloc(1024 * sizeof *q);
    int qh = 0, qt = 0;
    BfsNode start = { .node = qa_id, .prev_node = -1, .depth = 0, .last_edge = "", .word = "", .vis_lo = 0, .vis_hi = 0 };
    if (qa_id < 64) start.vis_lo |= (1ull << qa_id); else start.vis_hi |= (1ull << (qa_id - 64));
    q[qt++] = start;

    int best_depth = 999;
    char best_word[32] = "";
    int found = 0, conflict = 0;

    while (qh < qt && !conflict) {
        BfsNode cur = q[qh++];
        if (cur.depth > best_depth || cur.depth >= 10) continue;
        if (cur.node == qb_id && cur.depth > 0) {
            char red[64];
            strncpy(red, cur.word, sizeof(red) - 1); red[sizeof(red) - 1] = 0;
            monoid_reduce(red);
            if (!*red) strcpy(red, "S"); /* DU -> spouse between distinct people */
            if (!found) {
                found = 1; best_depth = cur.depth;
                strncpy(best_word, red, sizeof(best_word) - 1);
                best_word[sizeof(best_word) - 1] = 0;
            } else if (strcmp(best_word, red) != 0) {
                conflict = 1;
            }
            continue;
        }
        for (int i = 0; i < nedges; i++) {
            if (edges[i].u != cur.node) continue;
            int nxt = edges[i].v;
            int seen = (nxt < 64) ? ((cur.vis_lo >> nxt) & 1) : ((cur.vis_hi >> (nxt - 64)) & 1);
            if (seen) continue;
            /* Contradiction guard on inferred single-hop co-parent step
             * (u --["D"]--> child --["U"]--> v): block if u and v share an attested
             * binary gender, OR if u already has an explicit spouse or another
             * distinct co-parent (monogamous kinship contradiction). */
            if (cur.prev_node >= 0 && !strcmp(cur.last_edge, "D") && !strcmp(edges[i].word, "U")) {
                int u = cur.prev_node;
                if (ppl[u].gender != 0 && ppl[nxt].gender != 0 && ppl[u].gender == ppl[nxt].gender)
                    continue;
                int has_other_partner = 0;
                for (int j = 0; j < nedges && !has_other_partner; j++) {
                    if (edges[j].u == u && !strcmp(edges[j].word, "S") && edges[j].v != nxt)
                        has_other_partner = 1;
                    else if (edges[j].u == u && !strcmp(edges[j].word, "D")) {
                        int child_j = edges[j].v;
                        for (int k = 0; k < nedges; k++) {
                            if (edges[k].u == child_j && !strcmp(edges[k].word, "U") &&
                                edges[k].v != u && edges[k].v != nxt) {
                                has_other_partner = 1;
                                break;
                            }
                        }
                    }
                }
                if (has_other_partner) continue;
            }
            if (qt >= 1024) break;
            BfsNode nb = cur;
            nb.prev_node = cur.node;
            nb.node = nxt;
            nb.depth = cur.depth + 1;
            size_t el = strlen(edges[i].word);
            strncpy(nb.last_edge, edges[i].word, sizeof(nb.last_edge) - 1);
            nb.last_edge[sizeof(nb.last_edge) - 1] = 0;
            if (nxt < 64) nb.vis_lo |= (1ull << nxt); else nb.vis_hi |= (1ull << (nxt - 64));
            size_t cl = strlen(nb.word);
            if (cl + el + 1 >= sizeof nb.word) continue;
            memcpy(nb.word + cl, edges[i].word, el + 1);
            monoid_reduce(nb.word);
            q[qt++] = nb;
        }
    }
    lp_free(q);

    if (e->st->trace_out) {
        fprintf(e->st->trace_out, "KINSHIP    %d people, %d directed edges, Q(%.*s -> %.*s) found=%d conflict=%d word=%s tgt_g=%d\n",
                nppl, nedges, (int)qa_n, (const char *)qa_b, (int)qb_n, (const char *)qb_b,
                found, conflict, best_word, ppl[qb_id].gender);
        for (int i = 0; i < nedges; i += 2) {
            const char *un = ppl[edges[i].u].bytes ? (const char *)ppl[edges[i].u].bytes : "_anon";
            int ul = ppl[edges[i].u].bytes ? (int)ppl[edges[i].u].len : 5;
            const char *vn = ppl[edges[i].v].bytes ? (const char *)ppl[edges[i].v].bytes : "_anon";
            int vl = ppl[edges[i].v].bytes ? (int)ppl[edges[i].v].len : 5;
            fprintf(e->st->trace_out, "           edge: %.*s --[%s]--> %.*s\n", ul, un, edges[i].word, vl, vn);
        }
    }

    if (conflict) { *out_ambig = 1; return 0; }
    if (!found) return 0;

    /* 6. Map reduced monoid word + target Q_B's gender to canonical firmware CILI concept.
     *    If target Q_B's gender was never stated in-story, check attested UD Gender=Masc/Fem
     *    on Q_B's name as a secondary fallback (never overriding in-story evidence). */
    int target_g = ppl[qb_id].gender;
    if (target_g == 0 && (!missing(f_masc) || !missing(f_fem)) && room(e)) {
        lp_id qbid = lp_text_decompose(e->st->c, qb_b, qb_n, NULL, NULL).id;
        lp_id gtests[2] = {
            !missing(f_masc) ? pair_id(qbid, f_masc) : (lp_id){{0}},
            !missing(f_fem)  ? pair_id(qbid, f_fem)  : (lp_id){{0}}
        };
        double gconf[2] = { 0.0, 0.0 };
        probe_conf(e, gtests, 2, gconf);
        if (gconf[0] > gconf[1] + 1e-6 && gconf[0] > 0.0) target_g = 1;
        else if (gconf[1] > gconf[0] + 1e-6 && gconf[1] > 0.0) target_g = 2;
    }
    int match_k = -1;
    for (int j = 0; j < fw->nkinship; j++) {
        if (!fw->kinship[j].canonical) continue;
        if (strcmp(fw->kinship[j].word, best_word) != 0) continue;
        if (fw->kinship[j].gender == target_g) { match_k = j; break; }
    }
    if (match_k < 0 && target_g != 0) {
        /* Gender-neutral relations like "cousin" (UUDD U) match any target gender. */
        for (int j = 0; j < fw->nkinship; j++) {
            if (!fw->kinship[j].canonical) continue;
            if (strcmp(fw->kinship[j].word, best_word) == 0 && fw->kinship[j].gender == 0) {
                match_k = j; break;
            }
        }
    }
    if (match_k < 0) return 0;

    /* 7. Lexicalize the CILI concept into the prompt's language via substrate standings. */
    return lexicalize_cili_concept(e, fw->kinship[match_k].concept_id, out_word_id, out_conf);
}
