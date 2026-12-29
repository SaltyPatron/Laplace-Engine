/* Forward stage RESOLVE: salience, UPOS mask roles, polarity, multi-tier spans, and language resolution. */
#include "program_endpoints.h"
#include "laplace/os.h"
#include <unicode/uchar.h>

static double occ_info_fraction(const State *st, int i);

typedef struct { lp_id witness, lang; } WitnessLangPair;
typedef lp_vec(WitnessLangPair) WitnessLangVec;
static pthread_mutex_t lp_wit_lang_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int ready;
    lp_id digest;
    WitnessLangPair *pairs;
    size_t n;
} lp_wit_lang_cache;

/* One ordered registry read per turn serves both language and testimony.
 * Reuse across turns would require a matching registry generation. */
const lp_idmap *lp_program_witnesses(State *st){
    if (st->registered_sources) return st->registered_sources;
    if (!require_probes(st,1)) return NULL;
    Args args={0};
    PGresult *q=call_st(st,LP_SQL_WITNESS_TRUST_ID_ORDERED,&args);
    args_free(&args);
    if (!q) { st->path_error=1; return NULL; }
    st->registered_sources=lp_idmap_new();
    int n=PQntuples(q);
    for (int i=0;i<n;i++) lp_idmap_put(st->registered_sources,col_id(q,i,0),NULL);
    PQclear(q);
    return st->registered_sources;
}

static void refresh_witness_lang_cache(State *st, WitnessLangVec *out){
    if (!st || !st->pg) return;
    const lp_idmap *wr=lp_program_witnesses(st);
    if (!wr) return;
    int nw=(int)lp_idmap_count(wr);
    const lp_id *wids=lp_idmap_keys(wr);
    blake3_hasher bh; blake3_hasher_init(&bh);
    int64_t nw64 = nw; blake3_hasher_update(&bh, &nw64, sizeof nw64);
    for (int i = 0; i < nw; i++) {
        blake3_hasher_update(&bh, wids[i].b, sizeof(lp_id));
    }
    lp_id digest = {{0}};
    blake3_hasher_finalize(&bh, digest.b, sizeof digest.b);

    pthread_mutex_lock(&lp_wit_lang_mu);
    if (lp_wit_lang_cache.ready && lp_id_eq(&lp_wit_lang_cache.digest, &digest)) {
        for (size_t i = 0; i < lp_wit_lang_cache.n; i++) lp_push(out, lp_wit_lang_cache.pairs[i]);
        pthread_mutex_unlock(&lp_wit_lang_mu);
        return;
    }
    pthread_mutex_unlock(&lp_wit_lang_mu);

    WitnessLangVec fresh = {0};
    if (nw > 0) {
        lp_id lang_rel = lp_text_decompose(st->c, (const uint8_t *)"language", 8, NULL, NULL).id;
        Args args = {0};
        int16_t claim = LP_KIND_CLAIM;
        arg_ids(&args, wids, (size_t)nw);
        arg_null(&args);
        arg_i16_array(&args, &claim, 1);
        arg_ids(&args, NULL, 0);
        arg_i16(&args, 1);
        arg_ids(&args, &lang_rel, 1);
        arg_i64(&args, 0);
        arg_null(&args);
        PGresult *lr = db_call(st->pg, LP_SQL_CLAIMS_EACH_FULL, &args);
        args_free(&args);
        if (lr) {
            int nr = PQntuples(lr);
            for (int r = 0; r < nr; r++) {
                int64_t ord = col_i64(lr, r, 0);
                if (ord < 1 || ord > nw) continue;
                lp_path p = col_path(lr, r, 2);
                if (p.n != 3) continue;
                lp_id p0 = lp_path_id(p, 0), p1 = lp_path_id(p, 1), p2 = lp_path_id(p, 2);
                if (!lp_id_eq(&p0, &wids[ord - 1]) || !lp_id_eq(&p1, &lang_rel)) continue;
                lp_push(&fresh, ((WitnessLangPair){ p0, p2 }));
            }
            PQclear(lr);
        }
    }

    pthread_mutex_lock(&lp_wit_lang_mu);
    free(lp_wit_lang_cache.pairs);
    lp_wit_lang_cache.n = fresh.n;
    lp_wit_lang_cache.pairs = fresh.n ? malloc(fresh.n * sizeof *lp_wit_lang_cache.pairs) : NULL;
    if (lp_wit_lang_cache.pairs) memcpy(lp_wit_lang_cache.pairs, fresh.v, fresh.n * sizeof *fresh.v);
    lp_wit_lang_cache.digest = digest;
    lp_wit_lang_cache.ready = 1;
    pthread_mutex_unlock(&lp_wit_lang_mu);

    for (size_t i = 0; i < fresh.n; i++) lp_push(out, fresh.v[i]);
    lp_vec_free(&fresh);
}

/* When registered witnesses carry attested language links ([W, "language", L],
 * e.g. per-treebank UD witnesses), detect the prompt's language(s) from
 * self-information-weighted lexical senses and collect matching witnesses so
 * UPOS, mask bits, lemmas, and morphological features never suffer cross-lingual
 * homograph collisions. Zero overhead when no language-tagged witnesses exist. */
void lp_program_resolve_lang_witnesses(State *st, bool need_lexical){
    if (!st || !st->pg || !st->rd || !st->fw || !st->fw->lexical[0][0] ||
        (st->witness_scoped && !st->nwitness_scope)) return;
    lp_free(st->lang_witnesses);
    st->lang_witnesses = NULL;
    st->nlang_witnesses = 0;
    WitnessLangVec pairs = {0};
    if (!st->witness_scoped) refresh_witness_lang_cache(st, &pairs);
    if (!pairs.n && !need_lexical) { lp_vec_free(&pairs); return; }

    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) {
        lp_vec_free(&pairs);
        return;
    }
    const Lexicalization *lx = &st->lexical;
    if (lx->np <= 0 || lx->lang < 0 || lx->lang >= lx->np) { lp_vec_free(&pairs); return; }

    typedef struct { double w; int slot; } LangWordW;
    lp_idmap *wmap = lp_idmap_sized(sizeof(LangWordW));
    int n_prompt_comp = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        n_prompt_comp++;
        double f = occ_info_fraction(st, i);
        double w = f * f;
        bool fresh = false;
        LangWordW *wp = lp_idmap_get(wmap, &st->occ[i], &fresh);
        if (fresh || w > wp->w) { wp->w = w; wp->slot = i; }
        if (st->has_occ_lower[i]) {
            LangWordW *lp = lp_idmap_get(wmap, &st->occ_lower[i], &fresh);
            if (fresh || w > lp->w) { lp->w = w; lp->slot = i; }
        }
    }
    /* On short follow-up turns (< 4 composed words) inside an active session,
     * include prior discourse words so language detection reflects the session
     * rather than a single homograph (e.g. "Where is Alice?" -> Italian "alice"). */
    int n_disc_added = 0;
    if (n_prompt_comp < 4 && st->disc.n > 0) {
        for (size_t d = 0; d < st->disc.n && n_disc_added < 64; d++) {
            if (!lp_program_content_id(&st->disc.v[d])) continue;
            bool fresh = false;
            LangWordW *dp = lp_idmap_get(wmap, &st->disc.v[d], &fresh);
            if (fresh) {
                dp->w = 0.25;
                dp->slot = st->nocc + n_disc_added;
                n_disc_added++;
            }
        }
    }
    int total_slots = n_prompt_comp + n_disc_added;
    int nk = (int)lp_idmap_count(wmap);
    if (!nk || !require_probes(st, 1)) { lp_idmap_free(wmap); lp_vec_free(&pairs); return; }

    Args args = {0};
    int16_t claim = LP_KIND_CLAIM;
    arg_ids(&args, lp_idmap_keys(wmap), (size_t)nk);
    arg_null(&args);
    arg_i16_array(&args, &claim, 1);
    arg_ids(&args, NULL, 0);
    arg_i16(&args, 1);
    arg_ids(&args, &lx->sense, 1);
    arg_i64(&args, 0);
    arg_null(&args);
    if (st->witness_scoped) arg_ids(&args, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *rows = call_st(st, st->witness_scoped ? LP_SQL_CLAIMS_EACH_SCOPED : LP_SQL_CLAIMS_EACH_FULL, &args);
    args_free(&args);
    if (!rows) { lp_idmap_free(wmap); lp_vec_free(&pairs); return; }
    int count = PQntuples(rows);
    lp_id *senses = count > 0 ? lp_alloc((size_t)count * sizeof *senses) : NULL;
    int *origins = count > 0 ? lp_alloc((size_t)count * sizeof *origins) : NULL;
    int used = 0;
    for (int i = 0; i < count; i++) {
        int64_t ord = col_i64(rows, i, 0);
        lp_path path = col_path(rows, i, 2);
        if (ord < 1 || ord > nk || !path.n) continue;
        origins[used] = (int)ord - 1;
        senses[used++] = lp_path_id(path, path.n - 1);
    }
    PQclear(rows);
    if (used > 0) reader_prefetch_direct(st->rd, senses, (size_t)used);

    typedef struct { double score; int slots; } LangScore;
    lp_idmap *lscores = lp_idmap_sized(sizeof(LangScore));
    lp_strmap *seen_wl = lp_strmap_sized(1);
    for (int i = 0; i < used; i++) {
        lp_id lang;
        if (!reader_field(st->rd, &senses[i], (size_t)lx->np, (size_t)lx->lang, &lang)) continue;
        const LangWordW *lw = (const LangWordW *)lp_idmap_at(wmap, (size_t)origins[i]);
        uint8_t wlkey[20];
        memcpy(wlkey, &lw->slot, 4);
        memcpy(wlkey + 4, lang.b, 16);
        bool fresh_wl = false;
        lp_strmap_put(seen_wl, wlkey, sizeof wlkey, &fresh_wl);
        if (!fresh_wl) continue;
        bool fresh_l = false;
        LangScore *ls = lp_idmap_get(lscores, &lang, &fresh_l);
        if (fresh_l) { ls->score = 0.0; ls->slots = 0; }
        ls->score += lw->w;
        ls->slots++;
    }
    lp_strmap_free(seen_wl);
    lp_free(origins);
    lp_free(senses);
    lp_idmap_free(wmap);

    double best = 0.0;
    int best_slots = 0;
    for (size_t i = 0; i < lp_idmap_count(lscores); i++) {
        const LangScore *ls = (const LangScore *)lp_idmap_at(lscores, i);
        if (ls->score > best || (ls->score == best && ls->slots > best_slots)) {
            best = ls->score;
            best_slots = ls->slots;
        }
    }
    Ids langs = {0};
    /* Never hard-scope UPOS treebanks from a single-word WordNet collision on a
     * multi-word prompt (e.g. "Where is Alice?" where only "alice" hits Italian
     * WordNet for "anchovy", wiping English ADV on "Where"). Require >= 2 distinct
     * occurrences voting for the winning language before restricting UD scope. */
    if (best > 0.0 && (total_slots < 2 || best_slots >= 2)) {
        for (size_t i = 0; i < lp_idmap_count(lscores); i++) {
            const LangScore *ls = (const LangScore *)lp_idmap_at(lscores, i);
            if (ls->score >= best - 1e-9 && (total_slots < 2 || ls->slots >= 2))
                lp_push(&langs, *lp_idmap_key(lscores, i));
        }
    }
    lp_idmap_free(lscores);

    if (langs.n > 0 && lx->neq > 0) {
        int nlang=(int)langs.n;
        expand_lang_equivalences(st,&langs.v,&langs.cap,&nlang);
        langs.n=(size_t)nlang;
    }

    if (langs.n > 0) {
        /* BIND precedes ATTEND. Keep the supported language handles for
         * lexical projections during BIND. ATTEND refines them with the field. */
        lp_reserve((void **)&st->lang, &st->lang_cap, langs.n, sizeof *st->lang);
        memcpy(st->lang, langs.v, langs.n * sizeof *st->lang);
        st->nlang = (int)langs.n;
        lp_idmap *matched = lp_idmap_new();
        for (size_t i = 0; i < pairs.n; i++) {
            for (size_t y = 0; y < langs.n; y++) {
                if (lp_id_eq(&pairs.v[i].lang, &langs.v[y])) {
                    lp_idmap_put(matched, &pairs.v[i].witness, NULL);
                    break;
                }
            }
        }
        size_t nm = lp_idmap_count(matched);
        if (nm > 0) {
            st->lang_witnesses = lp_alloc(nm * sizeof *st->lang_witnesses);
            memcpy(st->lang_witnesses, lp_idmap_keys(matched), nm * sizeof *st->lang_witnesses);
            st->nlang_witnesses = (int)nm;
        }
        lp_idmap_free(matched);
    }
    lp_vec_free(&langs);
    lp_vec_free(&pairs);
}

static void init_content_positions(State *st){
    for (int i = 0; i < st->nocc; i++) {
        st->composed[i] = lp_program_content_id(&st->occ[i]);
    }
}

static void add_span(State *st,lp_id id,int start,int end){
    int k=st->nspans;
    lp_reserve((void **)&st->spans,&st->span_cap,(size_t)k+1,sizeof *st->spans);
    st->spans[k].support=(Bits){0};
    st->spans[k].native_starts=(Bits){0};
    st->spans[k].flat=1;
    st->spans[k].start=start;
    st->spans[k].length=end-start+1;
    st->spans[st->nspans++].id=id;
}

/* Nomination identifies the bytes once. Resolve every exact occurrence
 * against the same index for both locally composed and packed phrases.
 * Navigation sees all positions. Evidence retains each interval separately. */
void lp_index_span_readings(State *st, lp_idmap *map, int slot){
    const int start=st->spans[slot].start, length=st->spans[slot].length;
    const lp_id *pattern=st->occ+start;
    const Bits *native=&st->spans[slot].native_starts;
    const Bits *starts=st->spans[slot].flat ? lp_idmap_lookup(st->occurrence_keys,pattern) : NULL;
    WitnessPositions *entry=position_entry(map,&st->spans[slot].id);
    entry->first=st->span_readings.n;
    for (int w=0;w<position_words(st);w++){
        uint64_t candidates=bit_word(native,w) | (starts ? bit_word(starts,w) : 0);
        for (uint64_t live=candidates;live;live&=live-1){
            int a=64*w+__builtin_ctzll(live);
            if (a>st->nocc-length) break;
            int b=a+length-1;
            if (!bit_test(native,a) && (!st->composed[b] || st->sentence[a]!=st->sentence[b] ||
                (a!=start && memcmp(pattern,st->occ+a,(size_t)length*sizeof *pattern)))) continue;
            Bits reading={0};
            for (int i=a;i<=b;i++) if (st->composed[i]){
                bit_set(st->pool,&entry->span,i);
                if (st->polarity[i]>=0) bit_set(st->pool,&reading,i);
            }
            if (bit_any(&reading)) lp_push(&st->span_readings,reading);
        }
    }
    entry->count=st->span_readings.n-entry->first;
    st->spans[slot].support=entry->span;
}

/* Prompt-local sliding-window candidate (read-time addressing only; never stored). */
typedef struct {
    lp_id id;
    int   start, end;
    int   flat;
} SpanCand;

static void push_span_cand(lp_idmap *seen, SpanCand **cands, size_t *nc, size_t *cap,
                           const State *st, lp_id id, int start, int end, int flat){
    if (lp_id_eq(&id, &st->prompt)) return;
    bool fresh = false;
    lp_idmap_put(seen, &id, &fresh);
    if (!fresh) return;
    lp_reserve((void **)cands, cap, *nc + 1, sizeof **cands);
    (*cands)[(*nc)++] = (SpanCand){ .id = id, .start = start, .end = end, .flat = flat };
}

/* Neighbouring anchors may enclose any number of UAX segments.
 * Keep every separator and intervening word in the content identity. */
static void collect_anchor_spans(const State *st, Bits anchors, lp_idmap *seen,
                                 SpanCand **cands, size_t *nc, size_t *cap){
    int previous = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&anchors, i)) continue;
        if (previous >= 0 && st->sentence[previous] == st->sentence[i]) {
            lp_id span;
            lp_id_compose(st->occ + previous, (size_t)(i - previous + 1), &span);
            push_span_cand(seen, cands, nc, cap, st, span, previous, i, 1);
        }
        previous = i;
    }
}

/* Prompt-local sliding-window lattice (widths 2..4 composed tokens within each
 * sentence, exact + lowercase-initial variant), batch-verified against entity PK
 * via recorded() in a single <5 ms probe so only compositions that actually
 * exist in the substrate enter st->spans and downstream GIN probes. */
void lp_program_collect_spans(State *st){
    st->nspans = 0;
    if (!st->fw->multi_tier) return;
    lp_idmap *cand_seen = lp_idmap_new();
    SpanCand *cands = NULL;
    size_t nc = 0, ccap = 0;

    Bits salient = {0}, roles = {0}, words = {0};
    const double floor = st->fw->salience_floor * st->max_salience;
    const double mean = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        bit_set(st->pool, &words, i);
        if (st->salience[i] > 0.0 && st->salience[i] >= floor)
            bit_set(st->pool, &salient, i);
        if (lp_is_anchor_occ(st, i, mean)) bit_set(st->pool, &roles, i);
    }
    collect_anchor_spans(st, salient, cand_seen, &cands, &nc, &ccap);
    collect_anchor_spans(st, roles, cand_seen, &cands, &nc, &ccap);
    collect_anchor_spans(st, words, cand_seen, &cands, &nc, &ccap);

    /* When connected to the unscoped substrate, expand a prompt-local sliding-window
     * lattice (widths 2..4 composed tokens per sentence, exact + lowercase-initial),
     * filtered against st->span_present (populated during resolve_salience's single
     * posting_stats_of probe at zero extra DB round trips). Offline (st->pg == NULL)
     * and witness-scoped turns keep only adjacent spans. */
    if (st->pg && !st->witness_scoped) {
        int max_win = (st->fw && st->fw->window >= 2 && st->fw->window <= 8) ? st->fw->window : 5;
        int *widx = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *widx);
        lp_id *tmp_ids = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *tmp_ids);
        for (int i = 0; i < st->nocc; ) {
            unsigned sent = st->sentence[i];
            int nw = 0;
            while (i < st->nocc && st->sentence[i] == sent) {
                if (st->composed[i]) widx[nw++] = i;
                i++;
            }
            int lim = nw > 64 ? 64 : nw;
            for (int w = 2; w <= max_win && w <= lim; w++) {
                for (int a = 0; a + w <= lim; a++) {
                    int s = widx[a], e = widx[a + w - 1];
                    size_t len = (size_t)(e - s + 1);
                    lp_id wid;
                    lp_id_compose(st->occ + s, len, &wid);
                    push_span_cand(cand_seen, &cands, &nc, &ccap, st, wid, s, e, 1);
                    if (st->has_occ_lower[s]) {
                        memcpy(tmp_ids, st->occ + s, len * sizeof *tmp_ids);
                        tmp_ids[0] = st->occ_lower[s];
                        lp_id lwid;
                        lp_id_compose(tmp_ids, len, &lwid);
                        push_span_cand(cand_seen, &cands, &nc, &ccap, st, lwid, s, e, 0);
                    }
                }
            }
        }
        lp_free(tmp_ids);
        lp_free(widx);
    }

    lp_idmap *seen = lp_idmap_new();
    for (size_t k = 0; k < nc; k++) {
        if (st->span_present && lp_idmap_find(st->span_present, &cands[k].id) < 0) continue;
        bool fresh = false;
        size_t slot = lp_idmap_put(seen, &cands[k].id, &fresh);
        if (fresh) {
            add_span(st, cands[k].id, cands[k].start, cands[k].end);
            st->spans[slot].flat = cands[k].flat;
            if (!cands[k].flat) bit_set(st->pool, &st->spans[slot].native_starts, cands[k].start);
        }
    }
    lp_free(cands);
    lp_idmap_free(cand_seen);

    for (size_t j = 0; j < st->parents.n; j++) {
        const PromptParent *parent = st->parents.v + j;
        bool fresh;
        size_t slot = lp_idmap_put(seen, &parent->id, &fresh);
        if (fresh) {
            add_span(st, parent->id, parent->begin, parent->end - 1);
            st->spans[slot].flat = 0;
        }
        if (st->spans[slot].length != parent->end - parent->begin) {
            st->path_error = 1;
            continue;
        }
        bit_set(st->pool, &st->spans[slot].native_starts, parent->begin);
    }
    lp_idmap_free(seen);
}

/* Match a complete returned composition to contiguous prompt IDs, never
 * to a bag of its words. Check ordered identity including runs and gaps. */
int lp_program_packed_spans(State *st,lp_idmap *keys,const Hold *h,int n){
    if (!st->fw->multi_tier || !n || st->nocc<2) return 0;
    typedef struct { int begin,end; } SpanMatch;
    SpanMatch *matches=lp_zalloc((size_t)n*sizeof *matches);
    #pragma omp parallel for schedule(static)
    for (int r=0;r<n;r++){
        if (!h[r].path || h[r].path_len<=0) continue;
        lp_path path=lp_path_of(h[r].path,(size_t)h[r].path_len);
        if (!path.n || path.n>(size_t)st->nocc) continue;
        lp_id first=lp_path_id(path,0);
        const Bits *starts=lp_idmap_lookup(st->occurrence_keys,&first);
        if (!starts || !bit_any(starts)) continue;
        lp_id last=lp_path_id(path,path.n-1);
        if (lp_idmap_find(st->occurrence_keys,&last)<0) continue;
        size_t len=lp_path_len(path);
        if (len<2 || len>(size_t)st->nocc) continue;
        for (int w=0;w<position_words(st) && !matches[r].end;w++){
            for (uint64_t live=bit_word(starts,w);live;live&=live-1){
                int a=64*w+__builtin_ctzll(live);
                if (a>st->nocc-(int)len) break;
                int b=a+((int)len-1);
                if (!st->composed[b] || st->sentence[a]!=st->sentence[b] ||
                    !lp_id_eq(&first,&st->occ[a]) || !lp_id_eq(&last,&st->occ[b])) continue;
                lp_id id;
                lp_id_compose(st->occ+a,len,&id);
                if (lp_id_eq(&id,&h[r].entity)) {
                    matches[r]=(SpanMatch){a,b};
                    break;
                }
            }
        }
    }
    /* One posting lookup per new identity in the next batch. */
    int start=st->nspans;
    for (int r=0;r<n;r++) if (matches[r].end){
        if (st->nspans==start) {
            if (lp_idmap_find(keys,&h[r].entity)>=0) continue;
            if (!require_probes(st,1)) break;
        }
        bool fresh;
        lp_idmap_put(keys,&h[r].entity,&fresh);
        if (!fresh) continue;
        if (lp_idmap_count(keys)>INT_MAX/2 || st->nspans>=INT_MAX-3-st->nocc) {
            lp_free(matches); return -1;
        }
        add_span(st,h[r].entity,matches[r].begin,matches[r].end);
        lp_index_span_readings(st,st->witness_positions,st->nspans-1);
    }
    lp_free(matches);
    return st->nspans-start;
}

/* A distinct lookup key only. Neither the occurrence nor its frequency,
 * offsets or identity is rewritten. Use the same ICU scalar mapping for
 * salience and for nominations of attested labels. */
int lp_program_case_key(State *st, int i, int title, lp_id *key){
    if (!st->prompt_text || st->occ_off[i] >= st->prompt_len || !st->occ_len[i] ||
        st->occ_len[i] > st->prompt_len - st->occ_off[i]) return 0;
    const uint8_t *seg = st->prompt_text + st->occ_off[i];
    size_t len = st->occ_len[i], n = 0;
    if (len > SIZE_MAX / 4) { st->path_error=1; return 0; }
    uint8_t *buf = NULL;
    for (size_t p=0; p<len;) {
        size_t before=p;
        uint32_t cp;
        if (!lp_utf8_next(seg,len,&p,&cp)) { st->path_error=1; lp_free(buf); return 0; }
        UChar32 mapped = title ? u_totitle((UChar32)cp) : u_tolower((UChar32)cp);
        if (u_hasBinaryProperty((UChar32)cp,UCHAR_CASED)) title=0;
        if (!buf) {
            if (cp==(uint32_t)mapped) continue;
            buf=lp_alloc(len*4);
            memcpy(buf,seg,before);
            n=before;
        }
        n+=lp_utf8_put((uint32_t)mapped,buf+n);
    }
    if (!buf) return 0;
    *key=lp_text_decompose(st->c,buf,n,NULL,NULL).id;
    lp_free(buf);
    return !lp_id_eq(key,&st->occ[i]);
}

/* Exact masks are immutable for this turn. Keep them separate from the
 * occurrence mask, which can select a variant or a language-specific vote. */
typedef struct { lp_mask mask; uint8_t present; } EntityMask;
void lp_program_entity_masks(State *st,const lp_id *ids,size_t count,lp_mask *masks,uint8_t *has){
    if (!count) return;
    memset(masks,0,count*sizeof *masks);
    memset(has,0,count);
    if (st->witness_scoped) {
        /* The global lexical union cannot qualify a scoped reading. */
        if (count>INT_MAX || (st->fw->nrole>0 && count>(size_t)(INT_MAX/st->fw->nrole))) { st->path_error=1; return; }
        if (lp_program_candidate_roles(st,lp_highway_map(NULL),ids,(int)count,masks))
            for (size_t i=0;i<count;i++) has[i]=masks[i]!=0;
        return;
    }
    if (!st->entity_masks) st->entity_masks=lp_idmap_sized(sizeof(EntityMask));
    lp_idmap *missing=lp_idmap_new();
    for (size_t i=0;i<count;i++)
        if (lp_idmap_find(st->entity_masks,ids+i)<0) lp_idmap_put(missing,ids+i,NULL);
    for (size_t start=0;start<lp_idmap_count(missing) && require_probes(st,1);) {
        size_t n=lp_idmap_count(missing)-start;
        if (n>DB_ID_WINDOW) n=DB_ID_WINDOW;
        const lp_id *batch=lp_idmap_keys(missing)+start;
        posting_stats_of(st->pg,batch,(int)n,masks,has,NULL);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=n;
        for (size_t j=0;j<n;j++)
            *(EntityMask *)lp_idmap_get(st->entity_masks,batch+j,NULL)=(EntityMask){masks[j],has[j]};
        start+=n;
    }
    lp_idmap_free(missing);
    for (size_t i=0;i<count;i++) {
        const EntityMask *v=lp_idmap_lookup(st->entity_masks,ids+i);
        masks[i]=v?v->mask:0;
        has[i]=v?v->present:0;
    }
}

/* Each lookup set shares exact keys. The salience input retains every
 * position and sentence boundary, including repeated IDs. */
int resolve_salience(State *st){
    free(st->salience_rows); st->salience_rows = NULL; st->nsalience = 0;
    st->max_salience = 0.0; st->max_info_bits = 0.0; st->substrate_total = 0; st->nspans = 0;
    st->df_ready = 0; st->df_max = 0;
    memset(st->salience, 0, (size_t)st->nocc * sizeof *st->salience);
    memset(st->info_bits, 0, (size_t)st->nocc * sizeof *st->info_bits);
    memset(st->df, 0, (size_t)st->nocc * sizeof *st->df);
    memset(st->df_exact, 0, (size_t)st->nocc * sizeof *st->df_exact);
    memset(st->has_occ_lower, 0, (size_t)st->nocc * sizeof *st->has_occ_lower);
    memset(st->occ_mask, 0, (size_t)st->nocc * sizeof *st->occ_mask);
    memset(st->has_occ_mask, 0, (size_t)st->nocc * sizeof *st->has_occ_mask);
    memset(st->oov_occ, 0, (size_t)st->nocc * sizeof *st->oov_occ);
    if (!st->pg || st->nocc <= 0) return 0;

    init_content_positions(st);

    lp_idmap *forms = lp_idmap_new();
    int *exact = lp_alloc((size_t)st->nocc * sizeof *exact);
    int *lower = lp_alloc((size_t)st->nocc * sizeof *lower);
    for (int i = 0; i < st->nocc; i++) {
        exact[i] = st->composed[i] ? (int)lp_idmap_put(forms, &st->occ[i], NULL) : -1;
        lower[i] = -1;
    }
    int nexact = (int)lp_idmap_count(forms);

    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        lp_id lid;
        if (lp_program_case_key(st,i,0,&lid)) lower[i]=(int)lp_idmap_put(forms,&lid,NULL);
    }
    size_t unique = lp_idmap_count(forms);
    if (!unique || unique > INT_MAX) {
        lp_idmap_free(forms); lp_free(exact); lp_free(lower);
        return unique ? -1 : 0;
    }
    const lp_id *keys = lp_idmap_keys(forms);
    int nkeys = (int)unique;
    int nsal = 0, nvariants = nkeys - nexact;
    int64_t *frequencies = lp_zalloc(unique * sizeof *frequencies);
    /* The server already shares posting lists by ID. It needs every
     * occurrence, in order, to form neighboring pairs and normalize once. */
    lp_idmap *exclude = NULL;
    const Firmware *policy = st->fw;
    if (policy && (policy->loss_exclude_refused || policy->loss_exclude_internal)) {
        exclude = lp_idmap_new();
        if (policy->loss_exclude_refused)
            for (int i=0; i<policy->nrefuse_predicate; i++)
                lp_idmap_put(exclude,policy->id.refuse+i,NULL);
        if (policy->loss_exclude_internal && policy->ninternal_bank &&
            !firmware_collect_internal(policy,lp_highway_map(NULL),exclude)) {
            lp_idmap_free(exclude);
            lp_idmap_free(forms); lp_free(exact); lp_free(lower); lp_free(frequencies);
            return -1;
        }
    }
    LpSalienceRow *rows = salience_with_variants_of(st->pg, st->occ, st->nocc,
        st->witness_scope, st->nwitness_scope, st->witness_scoped,
        keys + nexact, nvariants, frequencies + nexact, exclude, policy && policy->loss_claim_endpoints, &nsal);
    lp_idmap_free(exclude);
    st->trips++; st->work.db_probes++;
    if (!rows || nsal != st->nocc) {
        lp_idmap_free(forms); lp_free(exact); lp_free(lower); lp_free(frequencies);
        free(rows); return -1;
    }
    st->work.rows_scanned += (uint64_t)(nsal + nvariants);
    st->salience_rows = rows;
    st->nsalience = nsal;
    st->df_ready = 1;
    for (int i = 0; i < nsal; i++) {
        if (rows[i].total > st->substrate_total) st->substrate_total = rows[i].total;
        if (exact[i] >= 0) frequencies[exact[i]] = rows[i].df;
    }

    uint64_t *masks = lp_zalloc(unique * sizeof *masks);
    uint8_t *masked = lp_zalloc(unique * sizeof *masked);
    lp_idmap_free(st->span_present);
    st->span_present = NULL;
    /* A shared lexical union includes evidence outside a restricted view.
     * In that view only the scoped standing probes can resolve a role.
     * Batch prompt-local 2..4-word sliding-window presence into this exact
     * same posting_stats_of probe so verified spans cost zero extra DB trips. */
    if (!st->witness_scoped) {
        lp_idmap *win_map = lp_idmap_new();
        if (st->fw && st->fw->multi_tier) {
            int max_win = (st->fw->window >= 2 && st->fw->window <= 8) ? st->fw->window : 5;
            int *widx = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *widx);
            lp_id *tmp_ids = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *tmp_ids);
            for (int i = 0; i < st->nocc; ) {
                unsigned sent = st->sentence[i];
                int nw = 0;
                while (i < st->nocc && st->sentence[i] == sent) {
                    if (st->composed[i]) widx[nw++] = i;
                    i++;
                }
                int lim = nw > 64 ? 64 : nw;
                for (int w = 2; w <= max_win && w <= lim; w++) {
                    for (int a = 0; a + w <= lim; a++) {
                        int s = widx[a], e = widx[a + w - 1];
                        size_t len = (size_t)(e - s + 1);
                        lp_id wid;
                        lp_id_compose(st->occ + s, len, &wid);
                        if (!lp_id_eq(&wid, &st->prompt)) lp_idmap_put(win_map, &wid, NULL);
                        if (lower[s] >= 0) {
                            memcpy(tmp_ids, st->occ + s, len * sizeof *tmp_ids);
                            tmp_ids[0] = keys[lower[s]];
                            lp_id lwid;
                            lp_id_compose(tmp_ids, len, &lwid);
                            if (!lp_id_eq(&lwid, &st->prompt)) lp_idmap_put(win_map, &lwid, NULL);
                        }
                    }
                }
            }
            lp_free(tmp_ids);
            lp_free(widx);
        }
        size_t nwin = lp_idmap_count(win_map);
        if (nwin > 0 && nwin <= (size_t)(INT_MAX - nkeys)) {
            int total_k = nkeys + (int)nwin;
            lp_id *all_k = lp_alloc((size_t)total_k * sizeof *all_k);
            uint64_t *all_m = lp_zalloc((size_t)total_k * sizeof *all_m);
            uint8_t *all_h = lp_zalloc((size_t)total_k);
            memcpy(all_k, keys, (size_t)nkeys * sizeof *all_k);
            memcpy(all_k + nkeys, lp_idmap_keys(win_map), nwin * sizeof *all_k);
            lp_program_entity_masks(st,all_k,(size_t)total_k,all_m,all_h);
            memcpy(masks, all_m, (size_t)nkeys * sizeof *masks);
            memcpy(masked, all_h, (size_t)nkeys);
            st->span_present = lp_idmap_new();
            for (size_t w = 0; w < nwin; w++) {
                if (all_h[nkeys + (int)w]) lp_idmap_put(st->span_present, &all_k[nkeys + (int)w], NULL);
            }
            lp_free(all_h); lp_free(all_m); lp_free(all_k);
        } else {
            lp_program_entity_masks(st,keys,(size_t)nkeys,masks,masked);
        }
        lp_idmap_free(win_map);
    }
    int previous=-1;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        int initial=previous<0 || st->sentence[previous]!=st->sentence[i];
        previous=i;
        int k = exact[i], alt = lower[i];
        if ((!masked[k] || !masks[k]) && alt >= 0 && masked[alt]) k = alt;
        if (masked[k]) {
            st->occ_mask[i] = masks[k];
            st->has_occ_mask[i] = 1;
        }
        const LpSalienceRow *row = &rows[i];
        st->df_exact[i] = st->df[i] = row->df;
        st->salience[i] = row->salience;
        st->info_bits[i] = row->info_bits;
        /* A case variant can supply a route for the original position (e.g.
         * sentence-initial "Hello" -> lowercase "hello" in lexical resources,
         * even when conversational corpora capitalize it more often).
         * Its frequency never shrinks the exact position's count or score. */
        if (alt >= 0 && frequencies[alt] > 0 && (row->df == 0 || initial)) {
            st->occ_lower[i] = keys[alt];
            st->has_occ_lower[i] = 1;
            if (frequencies[alt] > st->df[i]) st->df[i] = frequencies[alt];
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

    lp_free(masks); lp_free(masked); lp_free(frequencies);
    lp_free(exact); lp_free(lower); lp_idmap_free(forms);
    return 0;
}

/* An initial capital can make an ordinary reading appear rare in both
 * 1/sqrt(df) and local span_lift. Adjust its salience by df_exact/df_lower
 * so capitalized framing words cannot crush content operands or ISO-639
 * homographs, while preserving exact score, span, loss evidence and unknowns. */
static double occ_case_factor(const State *st, int i){
    if (st->has_occ_lower[i] && st->df_exact[i] > 0 && st->df[i] > st->df_exact[i]) {
        return ((double)st->df_exact[i] + 1.0) / ((double)st->df[i] + 1.0);
    }
    return 1.0;
}

static double occ_info_fraction(const State *st, int i){
    if (st->substrate_total > 1 && st->df[i] > 0) {
        double max_bits = log2((double)st->substrate_total + 1.0);
        double eff_bits = -log2(((double)st->df[i] + 1.0) / ((double)st->substrate_total + 1.0));
        if (max_bits > 0.0 && eff_bits > 0.0)
            return lp_clamp01(eff_bits / max_bits);
    }
    return 1.0;
}

static double effective_max_salience(const State *st){
    double m = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->oov_occ[i]) continue;
        if (st->df_ready && st->df[i] <= 0) continue;
        double es = st->salience[i] * occ_case_factor(st, i);
        if (es > m) m = es;
    }
    return m > 0.0 ? m : st->max_salience;
}

static double role_salience_scored(const State *st, int i, double prior_role, double max_weighted){
    if (st->nsalience <= 0 || st->max_salience <= 0.0) return 0.0;
    double f = occ_info_fraction(st, i);
    /* Parameter-free substrate-intrinsic self-information floor f^(3/2):
     * strictly monotone on [0, 1]. Applied once against prior_role by the caller
     * (never squared), keeping low-prior function words (DET/PRON/AUX), high-df
     * wh-words, and light verbs below salience_floor while protecting content
     * nouns/numbers (e.g. years like 2010) and rare verbs/participles (e.g.
     * domesticated) from erasure beside rarer neighbours. Active only on
     * unscoped global statistics where df and substrate_total share one universe. */
    double info_floor = (!st->witness_scoped && st->substrate_total > 1 && st->df[i] > 0)
        ? lp_clamp01(f * sqrt(f)) : 0.0;
    double rel = 0.0;
    if (max_weighted > 0.0) {
        double ws = prior_role * st->salience[i] * occ_case_factor(st, i);
        /* Smooth continuous blend: preserves peak prompt anchor at rel = 1.0
         * (prior_role already separates DET/PRON/AUX from content nouns) while
         * dampening non-peak words by their substrate-intrinsic self-information
         * fraction f without any binary cutoff. */
        double ratio = lp_clamp01(ws / max_weighted);
        rel = ratio * (f + (1.0 - f) * ratio * ratio);
    }
    return lp_clamp01(rel > info_floor ? rel : info_floor);
}

static double role_salience(const State *st, int i){
    if (st->nsalience <= 0 || st->max_salience <= 0.0) return 0.0;
    double max_s = effective_max_salience(st);
    return role_salience_scored(st, i, 1.0, max_s);
}

static void apply_salience_roles(State *st, const double *best_upos_score){
    if (st->nsalience <= 0 || st->max_salience <= 0.0) return;
    double max_w = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->oov_occ[i]) continue;
        if (st->df_ready && st->df[i] <= 0) continue;
        double pr = st->role[i] > 0.0 ? st->role[i] : 0.0;
        double ws = pr * st->salience[i] * occ_case_factor(st, i);
        if (ws > max_w) max_w = ws;
    }
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (st->oov_occ[i]) {
            st->role[i] = 1.0;
            bit_set(st->pool, &st->open, i);
            continue;
        }
        if (st->df_ready && st->df[i] <= 0) {
            st->role[i] = 0.0;
            continue;
        }
        int has_upos = best_upos_score && best_upos_score[i] > 0.0;
        double sn = role_salience_scored(st, i, st->role[i], max_w);
        /* The server already combines posting frequency, neighbouring
         * spans and loss contrast in salience. Its information bits come
         * from the same postings, not an independent vote. Preserve the
         * firmware prior assigned by weight_roles for an unresolved tag,
         * and preserve the information-weighted minimum UPOS support shared
         * by all positively witnessed readings so content words cannot be
         * erased below anchor weight while high-frequency function words
         * stay below the floor. */
        st->role[i] = lp_cond_series(st->role[i], sn);
        if (has_upos && st->role_lower[i] > 0.0) {
            double f = occ_info_fraction(st, i);
            double role_floor = lp_cond_series(st->role_lower[i], pow(f, 0.75));
            if (role_floor > st->role[i]) st->role[i] = role_floor;
        }
        if (st->role[i] > 0.0) bit_set(st->pool, &st->open, i);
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

/* Trajectory candidates obey the same witness selection as the prompt.
 * Only unrestricted reads can use the persisted union. Scoped reads build
 * a transient role mask from the selected witnesses' positive claims. */
const lp_bank *lp_program_candidate_roles(State *st, const lp_highway *hw,
        const lp_id *ids, int n, lp_mask *masks){
    const Firmware *fw=st->fw;
    const lp_bank *bank=lp_role_bank(hw,fw);
    if (n<=0) return bank;
    if (!bank || fw->nrole<=0) return NULL;
    /* The unrestricted mask arrives with the posting statistics. */
    if (!st->witness_scoped) return bank;
    memset(masks,0,(size_t)n*sizeof *masks);
    if (st->nwitness_scope && !require_probes(st,1)) return NULL;
    {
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
                          lp_id *winner, lp_id *proof, double *best, double *lower, double *tied_role){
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
            if (tied_role && fw->role[role] < *tied_role) *tied_role = fw->role[role];
            return;
        }
        if (memcmp(claim.b, (*proof).b, sizeof claim.b) >= 0) return;
    }
    (*winner) = tag;
    (*proof) = claim;
    (*best) = confidence;
    if (tied_role) *tied_role = fw->role[role];
}
static void consider_role(State *st, int i, int role, lp_id claim, const lp_rating *rating){
    lp_program_role_vote(st->fw,role,claim,rating,&st->role_read[i],&st->role_claim[i],
                         &st->role_confidence[i],&st->role_lower[i],&st->role_tied[i]);
}

static void weight_roles(State *st, double *resolved){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = lp_role_bank(hw, fw);
    double neutral = fw->role_by[0] ? firmware_mean_role(fw) : 1.0;
    double max_fw_role = 0.0, min_fw_role = 1.0;
    for (int z = 0; z < fw->nrole; z++) {
        if (fw->role[z] > max_fw_role) max_fw_role = fw->role[z];
        if (fw->role[z] > 0.0 && fw->role[z] < min_fw_role) min_fw_role = fw->role[z];
    }
    double content_cutoff = max_fw_role > 0.0 ? 0.5 * max_fw_role : neutral;
    double intj_weight = fw->nrole > 0 ? min_fw_role : -1.0;
    double verb_weight = -1.0, aux_weight = -1.0;
    lp_id aux_id = {{0}}, det_id = {{0}}, adp_id = {{0}}, part_id = {{0}}, adj_id = {{0}}, verb_id = {{0}}, noun_id = {{0}}, propn_id = {{0}}, pron_id = {{0}};
    if (upos_bank && hw) {
        const lp_tier0_record *r;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_INTJ)))  for (int z = 0; z < fw->nrole; z++) if (lp_id_eq(&fw->id.role[z], &r->id)) { intj_weight = fw->role[z]; break; }
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_VERB)))  { verb_id = r->id; for (int z = 0; z < fw->nrole; z++) if (lp_id_eq(&fw->id.role[z], &r->id)) { verb_weight = fw->role[z]; break; } }
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_AUX)))   { aux_id = r->id; for (int z = 0; z < fw->nrole; z++) if (lp_id_eq(&fw->id.role[z], &r->id)) { aux_weight = fw->role[z]; break; } }
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_DET)))   det_id   = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_ADP)))   adp_id   = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PART)))  part_id  = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_ADJ)))   adj_id   = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_NOUN)))  noun_id  = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PROPN))) propn_id = r->id;
        if ((r = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PRON)))  pron_id  = r->id;
    }
    for (int i = 0; i < st->nocc; i++) {
        resolved[i] = 0.0;
        st->role[i] = st->composed[i] ? neutral : 0.0;
        if (!st->composed[i]) continue;
        if (lp_id_eq(&st->role_read[i], &(lp_id){{0}})) {
            /* Equal-confidence UPOS tie (e.g. NOUN=1.0 tied with ADJ=1.0 on "canine",
             * or DET=0.25 tied with PRON=0.25): keep the tag unresolved while using
             * the conservative minimum firmware role weight of the tied winners
             * instead of collapsing content nouns down to neutral or inflating
             * function words up to neutral. */
            if (st->role_confidence[i] > 0.0 && st->role_tied[i] > 0.0) {
                st->role[i] = st->role_tied[i];
                resolved[i] = 1.0;
            }
            continue;
        }
        /* A single declared flag can locate the firmware weight directly.
         * Keep the independently witnessed reading authoritative. */
        int selected=st->has_occ_mask[i] ? lp_mask_role(hw,upos_bank,fw,st->occ_mask[i]) : -1;
        if (selected>=0 && lp_id_eq(&fw->id.role[selected],&st->role_read[i])) {
            st->role[i]=fw->role[selected];
            resolved[i]=1.0;
            continue;
        }
        for (int z = 0; z < fw->nrole; z++) {
            if (!lp_id_eq(&fw->id.role[z], &st->role_read[i])) continue;
            st->role[i] = fw->role[z];
            resolved[i] = 1.0;
            break;
        }
    }
    /* Syntactic AUX + Subject + bare-VERB disambiguation (pure UPOS bank,
     * script/language-agnostic): in periphrastic auxiliary clauses ("does
     * lightning work", "can birds fly", "kann X arbeiten"), a trailing token
     * that unigram standing tagged NOUN/ADJ but carries UPOS:VERB in entity.mask
     * (and is NOT immediately preceded by DET or ADP, protecting copular
     * predicate nominals like "is a dog" / "is the capital") takes its attested
     * VERB role instead of its unigram NOUN reading. */
    if (verb_weight > 0.0 && upos_bank && !lp_id_eq(&aux_id, &(lp_id){{0}})) {
        for (int s0 = 0; s0 < st->nocc; ) {
            unsigned sent = st->sentence[s0];
            int s1 = s0;
            while (s1 < st->nocc && st->sentence[s1] == sent) s1++;
            int aux_at = -1, has_verb = 0;
            for (int i = s0; i < s1; i++) {
                if (!st->composed[i]) continue;
                if (aux_at < 0 && (lp_id_eq(&st->role_read[i], &aux_id) ||
                    (st->has_occ_mask[i] && lp_mask_has(st->occ_mask[i], upos_bank, LP_UPOS_SLOT_AUX) &&
                     !lp_id_eq(&st->role_read[i], &noun_id) && !lp_id_eq(&st->role_read[i], &propn_id) &&
                     !lp_id_eq(&st->role_read[i], &det_id) && !lp_id_eq(&st->role_read[i], &pron_id)))) {
                    aux_at = i; continue;
                }
                if (aux_at >= 0 && lp_id_eq(&st->role_read[i], &verb_id)) { has_verb = 1; break; }
            }
            if (aux_at >= 0 && !has_verb) {
                int subj_at = -1;
                int prev_comp = aux_at;
                for (int i = aux_at + 1; i < s1; i++) {
                    if (!st->composed[i]) continue;
                    int prev_punct_clitic = 0;
                    if (prev_comp > aux_at && prev_comp - 1 > aux_at && !st->composed[prev_comp - 1] &&
                        st->prompt_text && st->occ_len[prev_comp - 1] > 0 &&
                        st->occ_off[prev_comp - 1] + st->occ_len[prev_comp - 1] <= st->prompt_len) {
                        size_t poff = 0; uint32_t pcp = 0;
                        if (lp_utf8_next(st->prompt_text + st->occ_off[prev_comp - 1],
                                         st->occ_len[prev_comp - 1], &poff, &pcp) &&
                            u_ispunct((UChar32)pcp))
                            prev_punct_clitic = 1;
                    }
                    int prev_nom_mod = (prev_comp >= 0 &&
                        (lp_id_eq(&st->role_read[prev_comp], &det_id) ||
                         lp_id_eq(&st->role_read[prev_comp], &adp_id) ||
                         lp_id_eq(&st->role_read[prev_comp], &part_id) ||
                         lp_id_eq(&st->role_read[prev_comp], &adj_id) ||
                         (subj_at >= 0 && prev_comp != subj_at && lp_id_eq(&st->role_read[prev_comp], &pron_id)) ||
                         prev_punct_clitic));
                    if (subj_at >= 0 && !prev_nom_mod && st->role[i] > verb_weight &&
                        st->has_occ_mask[i] && lp_mask_has(st->occ_mask[i], upos_bank, LP_UPOS_SLOT_VERB)) {
                        st->role[i] = verb_weight;
                        st->role_read[i] = verb_id;
                        if (st->role_lower[i] > verb_weight) st->role_lower[i] = verb_weight;
                        if (aux_weight > 0.0 && st->role[aux_at] > aux_weight) {
                            st->role[aux_at] = aux_weight;
                            st->role_read[aux_at] = aux_id;
                            if (st->role_lower[aux_at] > aux_weight) st->role_lower[aux_at] = aux_weight;
                        }
                        break;
                    }
                    if (subj_at < 0 && !prev_punct_clitic &&
                        (lp_id_eq(&st->role_read[i], &noun_id) ||
                         lp_id_eq(&st->role_read[i], &propn_id) ||
                         lp_id_eq(&st->role_read[i], &pron_id))) subj_at = i;
                    prev_comp = i;
                }
            }
            s0 = s1;
        }
    }
    /* A clause-initial attested interjection (UPOS:INTJ in entity.mask) isolated
     * before a punctuation boundary and followed by further content words acts as
     * a discourse opener (e.g. "Hey, what is a dog?"), not a topical anchor.
     * Standalone greetings ("Hello") keep their full weight. */
    if (intj_weight > 0.0 && upos_bank) {
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !st->has_occ_mask[i] ||
                !lp_mask_has(st->occ_mask[i], upos_bank, LP_UPOS_SLOT_INTJ)) continue;
            /* Must be first composed token of its sentence. */
            int prev_w = 0;
            for (int p = i - 1; p >= 0 && st->sentence[p] == st->sentence[i]; p--) {
                if (st->composed[p]) { prev_w = 1; break; }
            }
            if (prev_w) continue;
            /* Immediately followed (before any other composed token) by a non-space
             * punctuation / scope_stop separator, then at least one top-half content
             * token (role strictly above 0.5 * max firmware role, e.g. NOUN/ADJ/PROPN)
             * so "Hey, what is a dog?" focuses on "dog" while "Hello, how are you?"
             * retains its greeting weight instead of expanding bare function words. */
            int saw_punct = 0, has_after = 0;
            for (int q = i + 1; q < st->nocc && st->sentence[q] == st->sentence[i]; q++) {
                if (st->composed[q]) {
                    if (!saw_punct) break;
                    if (st->role[q] > content_cutoff) { has_after = 1; break; }
                    continue;
                }
                for (int s = 0; s < fw->nscope_stop; s++) {
                    if (lp_id_eq(&st->occ[q], &fw->id.scope_stop[s])) { saw_punct = 1; break; }
                }
                if (!saw_punct && st->prompt_text && st->occ_len[q] > 0 &&
                    st->occ_off[q] + st->occ_len[q] <= st->prompt_len) {
                    size_t off = 0; uint32_t cp = 0;
                    if (lp_utf8_next(st->prompt_text + st->occ_off[q], st->occ_len[q], &off, &cp) &&
                        u_ispunct((UChar32)cp)) saw_punct = 1;
                }
            }
            if (saw_punct && has_after) {
                if (st->role[i] > intj_weight) st->role[i] = intj_weight;
                if (st->role_lower[i] > intj_weight) st->role_lower[i] = intj_weight;
            }
        }
    }
}

/* Reuse the same ordered [word, tag] claims when the direct probe was
 * unavailable. A frame containing the word is not an occurrence tag. */
void lp_program_roles_fallback(State *st, const Hold *h, int nh, const lp_id *keys, const int *key_to_occ, int nk){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = lp_role_bank(hw, fw);
    double *best_score=lp_alloc((size_t)st->nocc * sizeof *best_score);
    for (int r = 0; h && r < nh; r++) {
        int s = h[r].src;
        if (!h[r].claim || !h[r].stood || s < 0 || s >= nk) continue;
        int occ = key_to_occ[s];
        if (occ < 0 || occ >= st->nocc || !st->composed[occ]) continue;
        if (!upos_bank || !h[r].path || h[r].path_len <= 0) continue;
        if (!lp_id_eq(&keys[s], &st->occ[occ]) &&
            !(st->has_occ_lower[occ] && lp_id_eq(&keys[s], &st->occ_lower[occ]))) continue;
        lp_path path = lp_path_of(h[r].path, (size_t)h[r].path_len);
        if (path.n != 2) continue;
        lp_id word = lp_path_id(path, 0), tag = lp_path_id(path, 1);
        if (!lp_id_eq(&word, &keys[s]) || lp_highway_slot(hw, upos_bank->list, &tag) < 0) continue;
        for (int z = 0; z < fw->nrole; z++) {
            if (!lp_id_eq(&fw->id.role[z], &tag)) continue;
            /* The probe was deduplicated by handle. Restore every matching
             * position, preserving independent polarity and sentence scope. */
            const Bits *positions=lp_idmap_lookup(st->occurrence_keys,&word);
            if (!positions) consider_role(st,occ,z,h[r].entity,&h[r].r);
            else for (int w=0;w<position_words(st);w++){
                for (uint64_t live=bit_word(positions,w);live;live&=live-1){
                    int j=64*w+__builtin_ctzll(live);
                    consider_role(st,j,z,h[r].entity,&h[r].r);
                }
            }
            break;
        }
    }
    weight_roles(st, best_score);
    apply_salience_roles(st, best_score);
    /* Posting evidence is determined by RESOLVE. Neither an absent UPOS
     * nor a saturated neighbourhood invalidates a positive posting count. */
    double op_tax = fw->lambda > 0.0 ? fw->lambda : fw->salience_floor;
    double mean_r = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (is_active_negate_operator(st, i)) {
            if (st->role[i] > op_tax) st->role[i] = op_tax;
        } else if (st->polarity[i] < 0 && st->composed[i] &&
                   !(best_score[i] > 0.0 && st->role[i] < mean_r) &&
                   (best_score[i] > 0.0 || st->salience[i] > 0.0)) {
            st->role[i] = lp_cond_parallel(st->role[i], 1.0 - op_tax);
            bit_set(st->pool, &st->open, i);
        }
    }
    memset(&st->open, 0, sizeof st->open);
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && st->role[i] > 0.0) bit_set(st->pool, &st->open, i);
    }
    lp_free(best_score);
}

void resolve_roles(State *st){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos_bank = lp_role_bank(hw, fw);
    if (!st->df_ready) init_content_positions(st);
    double *mask_score=lp_alloc((size_t)st->nocc * sizeof *mask_score);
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
        st->role_arc[i]=(lp_id){{0}};
        st->role_confidence[i] = 0.0;
        st->role_lower[i] = 0.0;
        st->role_tied[i] = 0.0;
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
    /* Verify role claims in the effective witness scope, independent of
     * whether COUPLE later elects the role among its ranked endpoints. */
    if (nrcands>0 && st->pg && (!st->witness_scoped || st->nwitness_scope>0) && require_probes(st,1)) {
        if (!st->witness_scoped) lp_program_resolve_lang_witnesses(st, false);
        const lp_id *rscope = NULL; int nrscope = 0, is_rscoped = 0;
        lp_morph_scope(st, &rscope, &nrscope, &is_rscoped);
        lp_rating *crats = malloc(sizeof(lp_rating) * (size_t)nrcands);
        uint8_t *chas = malloc((size_t)nrcands);
        standings_of_ids(st->pg, cids, nrcands, rscope, nrscope, is_rscoped, crats, NULL, chas);
        st->trips++; st->work.db_probes++;
        uint64_t *lang_upos_mask = (is_rscoped && upos_bank) ? lp_zalloc((size_t)st->nocc * sizeof *lang_upos_mask) : NULL;
        uint8_t *occ_has_lang = is_rscoped ? lp_zalloc((size_t)st->nocc) : NULL;
        for (int k = 0; k < nrcands; k++) {
            if (!chas[k]) continue;
            st->work.rows_scanned++;
            consider_role(st, rcands[k].occ, rcands[k].role_idx, cids[k], &crats[k]);
            if (is_rscoped && crats[k].rating > LP_GLICKO_RATING) {
                occ_has_lang[rcands[k].occ] = 1;
                if (upos_bank) {
                    int64_t slot = lp_highway_slot(hw, upos_bank->list, &fw->id.role[rcands[k].role_idx]);
                    if (slot >= 0) lp_mask_put(&lang_upos_mask[rcands[k].occ], upos_bank, (uint32_t)slot);
                }
            }
        }
        if (is_rscoped && upos_bank) {
            /* Replace only the UPOS bank bits of st->occ_mask[i] with the
             * language-scoped positive UPOS set so foreign treebanks cannot
             * leak spurious POS bits (e.g. VERB on English "the"). */
            lp_mask upos_field = lp_mask_field(upos_bank);
            for (int i = 0; i < st->nocc; i++) {
                if (!occ_has_lang[i]) continue;
                lp_mask_clear(&st->occ_mask[i], upos_bank);
                st->occ_mask[i] |= (lang_upos_mask[i] & upos_field);
                st->has_occ_mask[i] = 1;
            }
        }
        /* For any occurrence absent from the prompt language's treebanks (e.g.
         * rare proper nouns / loanwords), fall back strictly for that occurrence
         * to unscoped global standings so valid UPOS tags are never dropped. */
        if (!st->witness_scoped && is_rscoped && require_probes(st, 1)) {
            int nfb = 0;
            for (int k = 0; k < nrcands; k++) if (!occ_has_lang[rcands[k].occ]) nfb++;
            if (nfb > 0) {
                lp_id *fb_ids = lp_alloc((size_t)nfb * sizeof *fb_ids);
                int *fb_map = lp_alloc((size_t)nfb * sizeof *fb_map);
                int fi = 0;
                for (int k = 0; k < nrcands; k++) {
                    if (occ_has_lang[rcands[k].occ]) continue;
                    fb_ids[fi] = cids[k];
                    fb_map[fi++] = k;
                }
                lp_rating *fbr = malloc(sizeof(lp_rating) * (size_t)nfb);
                uint8_t *fbh = malloc((size_t)nfb);
                standings_of_ids(st->pg, fb_ids, nfb, NULL, 0, 0, fbr, NULL, fbh);
                st->trips++; st->work.db_probes++;
                for (int j = 0; j < nfb; j++) {
                    if (!fbh[j]) continue;
                    st->work.rows_scanned++;
                    int k = fb_map[j];
                    consider_role(st, rcands[k].occ, rcands[k].role_idx, cids[k], &fbr[j]);
                }
                free(fbr); free(fbh); lp_free(fb_map); lp_free(fb_ids);
            }
        }
        lp_free(lang_upos_mask);
        lp_free(occ_has_lang);
        free(crats); free(chas);
        st->roles_resolved = 1;

        /* Syntactic deprel + UPOS disambiguation for multi-POS homonyms using
         * attested UD dependency arcs (firmware FB_DET / FB_AUX / FB_PASSIVE_AUX):
         * e.g. [a, det, human] -> NOUN, [a, det, knife] -> NOUN, [can, aux, fly] -> VERB.
         * Fires only on ambiguous tokens carrying >= 2 UPOS bits in occ_mask. */
        if (upos_bank && hw && fw->nframe >= FB_PASSIVE_AUX + 1 && require_probes(st, 1)) {
            const lp_tier0_record *r_det = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_DET);
            const lp_tier0_record *r_aux = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_AUX);
            const lp_tier0_record *r_noun = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_NOUN);
            const lp_tier0_record *r_propn = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PROPN);
            const lp_tier0_record *r_pron = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PRON);
            const lp_tier0_record *r_verb = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_VERB);
            const lp_tier0_record *r_adp = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_ADP);
            const lp_tier0_record *r_part = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PART);
            const lp_tier0_record *r_cconj = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_CCONJ);
            const lp_tier0_record *r_sconj = lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_SCONJ);
            lp_id det_rel = fw->id.frame[FB_DET];
            lp_id aux_rel = fw->id.frame[FB_AUX];
            lp_id paux_rel = fw->id.frame[FB_PASSIVE_AUX];
            int has_det_rel = !lp_id_eq(&det_rel, &(lp_id){{0}});
            int has_aux_rel = !lp_id_eq(&aux_rel, &(lp_id){{0}});
            int has_paux_rel = !lp_id_eq(&paux_rel, &(lp_id){{0}});

            typedef struct { int occ; int dep_occ; lp_id target_pos; lp_id dep_pos; lp_id arc_id; } DepDisambig;
            DepDisambig *dc = NULL;
            size_t ndc = 0, dcap = 0;
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || !st->has_occ_mask[i]) continue;
                uint64_t ubits = (st->occ_mask[i] & lp_mask_field(upos_bank)) >> upos_bank->offset;
                if (__builtin_popcountll(ubits) < 2) continue;
                lp_id wi = st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i];
                /* Find immediate preceding composed word in same sentence. */
                int prev = -1;
                for (int p = i - 1; p >= 0 && st->sentence[p] == st->sentence[i]; p--) {
                    if (st->composed[p]) { prev = p; break; }
                }
                int prev_has_det = (prev >= 0 &&
                    ((r_det && lp_id_eq(&st->role_read[prev], &r_det->id)) ||
                     (st->has_occ_mask[prev] && lp_mask_has(st->occ_mask[prev], upos_bank, LP_UPOS_SLOT_DET))));
                if (prev_has_det && has_det_rel && r_noun &&
                    lp_mask_has(st->occ_mask[i], upos_bank, LP_UPOS_SLOT_NOUN) &&
                    !lp_id_eq(&st->role_read[i], &r_noun->id) &&
                    (!r_propn || !lp_id_eq(&st->role_read[i], &r_propn->id))) {
                    lp_id wp = st->has_occ_lower[prev] ? st->occ_lower[prev] : st->occ[prev];
                    lp_id t3[3] = { wp, det_rel, wi };
                    lp_id aid; lp_id_compose(t3, 3, &aid);
                    lp_reserve((void **)&dc, &dcap, ndc + 1, sizeof *dc);
                    dc[ndc++] = (DepDisambig){ i, prev, r_noun->id, r_det ? r_det->id : (lp_id){{0}}, aid };
                }
                if ((has_aux_rel || has_paux_rel) && r_verb &&
                    lp_mask_has(st->occ_mask[i], upos_bank, LP_UPOS_SLOT_VERB) &&
                    !lp_id_eq(&st->role_read[i], &r_verb->id) &&
                    (!r_pron || !lp_id_eq(&st->role_read[i], &r_pron->id)) &&
                    (!r_aux || !lp_id_eq(&st->role_read[i], &r_aux->id)) &&
                    (!r_adp || !lp_id_eq(&st->role_read[i], &r_adp->id)) &&
                    (!r_part || !lp_id_eq(&st->role_read[i], &r_part->id)) &&
                    (!r_det || !lp_id_eq(&st->role_read[i], &r_det->id)) &&
                    (!r_cconj || !lp_id_eq(&st->role_read[i], &r_cconj->id)) &&
                    (!r_sconj || !lp_id_eq(&st->role_read[i], &r_sconj->id))) {
                    /* Look back up to 3 composed words in the same sentence for an AUX
                     * (provided the immediate predecessor is not a bare DET). */
                    int prev_is_det = (prev_has_det &&
                        !(r_aux && lp_id_eq(&st->role_read[prev], &r_aux->id)) &&
                        !(st->has_occ_mask[prev] && lp_mask_has(st->occ_mask[prev], upos_bank, LP_UPOS_SLOT_AUX)));
                    int steps_back = 0;
                    for (int p = prev; !prev_is_det && p >= 0 && st->sentence[p] == st->sentence[i] && steps_back < 4; p--) {
                        if (!st->composed[p]) continue;
                        steps_back++;
                        int p_has_aux = ((r_aux && lp_id_eq(&st->role_read[p], &r_aux->id)) ||
                                         (st->has_occ_mask[p] && lp_mask_has(st->occ_mask[p], upos_bank, LP_UPOS_SLOT_AUX)));
                        if (p_has_aux) {
                            lp_id wp = st->has_occ_lower[p] ? st->occ_lower[p] : st->occ[p];
                            if (has_aux_rel) {
                                lp_id t3[3] = { wp, aux_rel, wi };
                                lp_id aid; lp_id_compose(t3, 3, &aid);
                                lp_reserve((void **)&dc, &dcap, ndc + 1, sizeof *dc);
                                dc[ndc++] = (DepDisambig){ i, p, r_verb->id, r_aux ? r_aux->id : (lp_id){{0}}, aid };
                            }
                            if (has_paux_rel) {
                                lp_id t3[3] = { wp, paux_rel, wi };
                                lp_id aid; lp_id_compose(t3, 3, &aid);
                                lp_reserve((void **)&dc, &dcap, ndc + 1, sizeof *dc);
                                dc[ndc++] = (DepDisambig){ i, p, r_verb->id, r_aux ? r_aux->id : (lp_id){{0}}, aid };
                            }
                            break;
                        }
                    }
                }
            }
            /* A dependency is evidence for a reading of this occurrence.
             * Require its role membership in the same witness scope. Do not
             * assign the confidence of an unrelated unigram to that reading. */
            if (fw->ncopula_arc && r_aux && r_verb) {
                for (int d=0; d<st->nocc; d++) {
                    if (!st->composed[d] || !st->has_occ_mask[d] ||
                        !lp_id_eq(&st->role_read[d], &r_verb->id) ||
                        !lp_mask_has(st->occ_mask[d],upos_bank,LP_UPOS_SLOT_AUX)) continue;
                    for (int h=0; h<st->nocc; h++) {
                        if (h==d || !st->composed[h] || st->sentence[h]!=st->sentence[d] ||
                            lp_id_eq(&st->role_claim[h], &(lp_id){{0}})) continue;
                        for (int j=0;j<fw->ncopula_arc;j++) {
                            lp_id triple[3]={st->has_occ_lower[d]?st->occ_lower[d]:st->occ[d],
                                            fw->copula_arc_id[j],st->occ[h]}, arc;
                            lp_id_compose(triple,3,&arc);
                            lp_reserve((void **)&dc,&dcap,ndc+1,sizeof *dc);
                            dc[ndc++]=(DepDisambig){d,-1,r_aux->id,{{0}},arc};
                        }
                    }
                }
            }
            if (ndc > 0 && ndc <= (size_t)INT_MAX / 3) {
                lp_idmap *ids=lp_idmap_new();
                typedef struct { int occurrence; size_t arc, membership; lp_id tag; } Reading;
                lp_vec(Reading) readings={0};
                for (size_t k=0;k<ndc;k++) {
                    lp_idmap_put(ids,&dc[k].arc_id,NULL);
                    size_t arc=(size_t)lp_idmap_find(ids,&dc[k].arc_id);
                    int positions[2]={dc[k].occ,dc[k].dep_occ};
                    lp_id tags[2]={dc[k].target_pos,dc[k].dep_pos};
                    for (int j=0;j<2;j++) {
                        int i=positions[j];
                        if (i<0 || lp_id_eq(tags+j,&(lp_id){{0}})) continue;
                        lp_id pair[2]={st->has_occ_lower[i]?st->occ_lower[i]:st->occ[i],tags[j]}, membership;
                        lp_id_compose(pair,2,&membership);
                        lp_idmap_put(ids,&membership,NULL);
                        lp_push(&readings,((Reading){i,arc,(size_t)lp_idmap_find(ids,&membership),tags[j]}));
                    }
                }
                int count=(int)lp_idmap_count(ids);
                lp_rating *ar=lp_alloc((size_t)count*sizeof *ar);
                uint8_t *ah=lp_zalloc((size_t)count);
                standings_of_ids(st->pg,lp_idmap_keys(ids),count,rscope,nrscope,is_rscoped,ar,NULL,ah);
                st->trips++; st->work.db_probes++;
                for (int i=0;i<count;i++) st->work.rows_scanned+=!!ah[i];
                double *best_dc=lp_zalloc((size_t)st->nocc*sizeof *best_dc);
                const lp_id *keys=lp_idmap_keys(ids);
                for (size_t k=0;k<readings.n;k++) {
                    Reading v=readings.v[k];
                    size_t a=v.arc, m=v.membership;
                    int i=v.occurrence;
                    if (!ah[a] || !(ar[a].rating>LP_GLICKO_RATING) ||
                        !ah[m] || !(ar[m].rating>LP_GLICKO_RATING)) continue;
                    double c=lp_cond_series(lp_confidence(&ar[a],fw->k),lp_confidence(&ar[m],fw->k));
                    if (c<best_dc[i] || !(c>0.0)) continue;
                    if (c==best_dc[i]) {
                        int order=memcmp(keys+m,st->role_claim+i,sizeof(lp_id));
                        if (order>0 || (!order && memcmp(keys+a,st->role_arc+i,sizeof(lp_id))>=0)) continue;
                    }
                    best_dc[i]=c;
                    st->role_read[i]=v.tag;
                    st->role_claim[i]=keys[m];
                    st->role_arc[i]=keys[a];
                    st->role_confidence[i]=c;
                }
                lp_vec_free(&readings);
                lp_free(best_dc); lp_free(ah); lp_free(ar); lp_idmap_free(ids);
            } else if (ndc) st->path_error=1;
            lp_free(dc);
        }
    }
    lp_free(cids);
    weight_roles(st, mask_score);
    free(rcands);
    memset(&st->open, 0, sizeof st->open);
    for (int i = 0; i < st->nocc; i++) if (st->composed[i] && st->role[i] > 0.0) bit_set(st->pool, &st->open, i);
    apply_salience_roles(st, mask_score);
    lp_free(mask_score);

    lp_program_collect_spans(st);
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
            bit_set(st->pool, &st->open, i);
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
        if (scoped > 0 && st->composed[i]) { st->role[i] = op_tax; bit_set(st->pool, &st->open, i); }
        if (best_k >= 0) {
            st->role[best_k] = lp_cond_parallel(st->role[best_k], 1.0 - op_tax);
            bit_set(st->pool, &st->open, best_k);
        }
    }
}

void contextual_salience_lift(State *st, const Field *fd){
    double mean_r = lp_mean_composed_role(st);
    double lift_floor = st->fw->salience_floor > 0.0 ? st->fw->salience_floor : st->fw->lambda;
    /* A shared container already entered the span calculation. Only
     * directly witnessed joint support supplies additional evidence. */
    Bits multi={0};
    for (int z=0;z<fd->n;z++){
        const Cell *x=fd->c+z;
        if (!(x->evidence_conf>0.0) || x->lateral_hop ||
            bit_count_and(&x->direct_support,&x->evidence_support)<2) continue;
        Bits joint=x->direct_support;
        bit_intersect(st->pool,&joint,&x->evidence_support);
        bit_union(st->pool,&multi,&joint);
    }
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->role[i] <= 0.0) continue;
        double sn = role_salience(st,i);
        /* The firmware floor applies to the resolved role, including
         * the neutral prior. A missing tag is no extra evidence. */
        if (st->role[i] < lift_floor) continue;
        if (st->nsalience > 0 && st->max_salience > 0.0 && sn < lift_floor) continue;
        /* Occurrence specificity is already measured monotonically in salience.
         * Lift only on directly witnessed multi-anchor claim support or active
         * negation — never on prompt-dependent observation-count ratios. */
        if (bit_test(&multi,i) || (st->polarity[i] < 0 && st->role[i] >= mean_r)) {
            double lifted = lp_cond_parallel(st->role[i], sn > 0.0 ? sn : st->fw->lambda);
            if (lifted > st->role[i]) { st->role[i] = lifted; bit_set(st->pool, &st->open, i); }
        }
    }
}


void state_free(State *st){
    if (!st) return;
    lp_free(st->lang);
    lp_free(st->source_lang);
    lp_free(st->target_lang);
    lp_free(st->spans);
    lp_idmap_free(st->span_present);
    lp_idmap_free(st->entity_masks);
    lp_vec_free(&st->span_readings);
    lp_vec_free(&st->disc);
    lp_free(st->stored_assistant);
    lp_vec_free(&st->traj);
    lp_vec_free(&st->pass);
    lp_vec_free(&st->emitted);
    lp_vec_free(&st->emitted_claims);
    lp_vec_free(&st->binding_claims);
    lp_vec_free(&st->emitted_parts);
    for (size_t i=0; i<st->activities.n; i++) free(st->activities.v[i]);
    lp_vec_free(&st->activities);
    lp_vec_free(&st->taxon);
    lp_idmap_free(st->occurrence_keys);
    lp_idmap_free(st->witness_positions);
    lp_idmap_free(st->forms);
    lp_idmap_free(st->internal_heads);
    lp_idmap_free(st->terminal_confidence);
    lp_idmap_free(st->catalog_dates);
    lp_vec_free(&st->boundaries);
    lp_vec_free(&st->years);
    lp_idmap_free(st->registered_sources);
    lp_idmap_free(st->testimony_scope);
    lp_idmap_free(st->pred_bridge);
    lp_vec_free(&st->ooda_rejected);
    for (size_t i = 0; i < st->ooda_rejected_text_n; i++) free(st->ooda_rejected_text[i]);
    free(st->ooda_rejected_text);
    free(st->salience_rows);
    free(st->owned_witness_scope);
    lp_free(st->lang_witnesses);
    lp_spectral_field_free(&st->spectral);
    for (size_t i=0; i<st->context_maps.n; i++) lp_idmap_free(st->context_maps.v[i]);
    lp_vec_free(&st->context_maps);
    lp_program_positions_free(st);
    lp_idmap_free(st->ctx_all);
    lp_idmap_free(st->ctx_obs);
    lp_idmap_free(st->heads);
    if (st->walk_visits) {
        for (int o=0; o<st->nocc; o++) lp_idmap_free(st->walk_visits[o]);
        lp_free(st->walk_visits);
    }
    lp_idmap_free(st->walk_am);
    for (int i = 0; i < st->walk_nadj; i++) free(st->walk_adj[i].h);
    free(st->walk_adj);
    free(st);
}
