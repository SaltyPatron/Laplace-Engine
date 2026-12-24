/* Forward stage RESOLVE: salience, UPOS mask roles, polarity, multi-tier spans, and language resolution. */
#include "program_endpoints.h"
#include <unicode/uchar.h>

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

/* Neighbouring anchors may enclose any number of UAX segments.
 * Keep every separator and intervening word in the content identity. */
static void collect_spans(State *st, Bits anchors, lp_idmap *seen){
    int previous = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&anchors, i)) continue;
        if (previous >= 0 && st->sentence[previous] == st->sentence[i]) {
            lp_id span;
            lp_id_compose(st->occ + previous, (size_t)(i - previous + 1), &span);
            if (!lp_id_eq(&span, &st->prompt)) {
                bool fresh;
                lp_idmap_put(seen,&span,&fresh);
                if (fresh) add_span(st,span,previous,i);
            }
        }
        previous = i;
    }
}

/* Preserve the exact neighbouring word trajectories independently of
 * role confidence. Salient and grammatical anchors can additionally
 * nominate longer spans. Hash each ordered composition once per pass
 * and share one membership index across the three nomination sets. */
void lp_program_collect_spans(State *st){
    st->nspans=0;
    if (!st->fw->multi_tier) return;
    lp_idmap *seen=lp_idmap_new();
    Bits salient={0}, roles={0}, words={0};
    const double floor=st->fw->salience_floor*st->max_salience;
    const double mean=lp_mean_composed_role(st);
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i]) continue;
        bit_set(st->pool,&words,i);
        if (st->salience[i]>0.0 && st->salience[i]>=floor)
            bit_set(st->pool,&salient,i);
        if (lp_is_anchor_occ(st,i,mean)) bit_set(st->pool,&roles,i);
    }
    collect_spans(st,salient,seen);
    collect_spans(st,roles,seen);
    collect_spans(st,words,seen);
    for (size_t j=0;j<st->parents.n;j++){
        const PromptParent *parent=st->parents.v+j;
        bool fresh;
        size_t slot=lp_idmap_put(seen,&parent->id,&fresh);
        if (fresh) {
            add_span(st,parent->id,parent->begin,parent->end-1);
            st->spans[slot].flat=0;
        }
        if (st->spans[slot].length!=parent->end-parent->begin) {
            st->path_error=1;
            continue;
        }
        bit_set(st->pool,&st->spans[slot].native_starts,parent->begin);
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
    LpSalienceRow *rows = salience_with_variants_of(st->pg, st->occ, st->nocc,
        st->witness_scoped ? st->witness_scope : NULL,
        st->witness_scoped ? st->nwitness_scope : 0,
        keys + nexact, nvariants, frequencies + nexact, &nsal);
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
    /* A shared lexical union includes evidence outside a restricted view.
     * In that view only the scoped standing probes can resolve a role. */
    if (!st->witness_scoped) {
        posting_stats_of(st->pg, keys, nkeys, masks, masked, NULL);
        st->trips++; st->work.db_probes++;
        st->work.rows_scanned+=(uint64_t)nkeys;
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
        /* A case variant can supply a route for the original position.
         * Its frequency does not replace the exact position's score. */
        if (alt >= 0 && frequencies[alt] > 0 &&
            (row->df == 0 || (initial && frequencies[alt] > row->df))) {
            st->occ_lower[i] = keys[alt];
            st->has_occ_lower[i] = 1;
            st->df[i] = frequencies[alt];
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
     * strictly monotone on [0, 1] (0 -> 0, 1 -> 1), keeping low-prior
     * function words (DET/PRON/AUX/CCONJ) far below salience_floor while
     * protecting content nouns (including ISO-639 homographs whose total
     * df includes structural lexicalization tuples) from erasure beside
     * rarer framing verbs. */
    double info_floor = (st->substrate_total > 1 && st->df[i] > 0) ? lp_clamp01(f * sqrt(f)) : 0.0;
    double rel = 0.0;
    if (max_weighted > 0.0) {
        double ws = prior_role * st->salience[i] * occ_case_factor(st, i);
        /* Anchor prompt-relative peak to the occurrence's substrate-intrinsic
         * self-information fraction f so common function words (DET/PRON) cannot
         * reach sn = 1.0 when paired with common content nouns or ISO-639 homographs. */
        rel = lp_clamp01(ws / max_weighted) * f;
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
            double role_floor = lp_cond_series(st->role_lower[i], sqrt(f));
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
    const lp_bank *upos_bank = resolve_role_bank(hw, fw);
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
    /* On witness-scoped turns, FORWARD_HOLDERS (kinds=4, claims unbounded)
     * immediately fetches every [word, UPOS] claim in scope with its standing,
     * and lp_program_roles_fallback resolves them without a separate round trip. */
    if (!st->witness_scoped && nrcands > 0 && st->pg && require_probes(st,1)) {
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
    lp_vec_free(&st->span_readings);
    lp_vec_free(&st->disc);
    lp_vec_free(&st->traj);
    lp_vec_free(&st->pass);
    lp_vec_free(&st->emitted);
    lp_vec_free(&st->emitted_claims);
    lp_vec_free(&st->binding_claims);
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
