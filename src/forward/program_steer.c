/* Forward pass proposal weighing, STEER/SELECT election, Gram-Schmidt novelty orthogonalization, and Unicode REALIZE helpers. */
#include "program_internal.h"
#include <unicode/uchar.h>

static _Thread_local const Firmware *ELECT;

void lp_program_set_elect_ctx(const Firmware *fw){
    ELECT = fw;
}

/* Language is an election input. Fetch the eligible proposal paths and
 * their lexical bridges together, after joint and continuation checks. */
void lp_program_prefetch_proposals(const State *st, const Field *fd, Prop *pp, size_t n, lp_id *ids){
    const Lexicalization *lx = &st->lexical;
    int languages=st->nlang>0 && lx->lang>=0 && lx->lang<lx->np;
    typedef struct { size_t proposal; lp_id id; } Probe;
    lp_vec(Probe) probes={0};
    for (size_t z=0;z<n;z++){
        ids[z]=pp[z].id;
        if (!languages || pp[z].inlang) continue;
        const Cell *x=cell_find(fd,&ids[z]);
        if (!x) continue;
        if (x->bridge) lp_push(&probes,((Probe){z,x->id}));
        const Cell *via=lp_id_eq(&x->via,&(lp_id){{0}}) ? NULL : cell_find(fd,&x->via);
        if (via && via->bridge){
            reader_want(st->rd,&via->id);
            lp_push(&probes,((Probe){z,via->id}));
        }
    }
    reader_prefetch_direct(st->rd,ids,n);
    for (size_t i=0;i<probes.n;i++){
        Prop *p=pp+probes.v[i].proposal;
        lp_id language;
        if (!p->inlang && reader_field(st->rd,&probes.v[i].id,(size_t)lx->np,(size_t)lx->lang,&language))
            for (int y=0;y<st->nlang;y++) if (lp_id_eq(&language,&st->lang[y])) { p->inlang=1; break; }
    }
    lp_vec_free(&probes);
}

void lp_program_weigh_prop(const State *st, const Field *fd, const lp_highway *hw, const Bits *content_mask, int multi_anc_prompt, Prop *p){
    (void)hw;
    const Cell *x = cell_find(fd, &p->id);
    memset(p->by, 0, sizeof p->by); p->cooc = p->walk = 0; p->heads = x ? x->nheads : 0;
    p->force = x ? x->force : 0.0;
    p->inlang = x && x->inlang;
    int atom = !lp_is_uax29_word_atom_id(&p->id);
    int is_neg_word = 0;
    for (int ni = 0; ni < st->fw->nnegate && !is_neg_word; ni++) is_neg_word = lp_id_eq(&p->id, &st->fw->id.negate[ni]);
    Bits contra; memset(&contra, 0, sizeof contra);
    for (int j = 0; j < st->npos; j++) {
        if (lp_id_eq(&st->occ[j], &p->id)) continue;
        int is_content_j = (j >= st->nocc) || !content_mask || bit_test(content_mask, j);
        int v = is_content_j ? visits(st, &p->id, j) : 0;
        int b = (is_content_j && (multi_anc_prompt || !x || !x->has_r)) ? beside(st, j, &p->id) : 0;
        if (v >= 2) p->walk += v;
        p->cooc += b;
        if (atom || j >= st->nocc || !bit_test(&st->open, j)) continue;
        int is_neg_occ = st->polarity[j] < 0;
        int has_strand_route = x && (x->has_r || x->routes[R_CLAIM] > 0 || x->routes[R_LAYER] > 0 || x->routes[R_SCAN] > 0 || x->routes[R_DISCOURSE] > 0);
        int has_pos_strand = has_strand_route && bit_test(&x->support, j);
        int has_neg_strand = has_strand_route && bit_test(&x->neg_support, j);
        if (has_pos_strand) bit_set(st->pool, &p->by[CH_STRAND], j);
        if (has_neg_strand) bit_set(st->pool, &contra, j);
        if (is_content_j && v >= 2 && !(x && x->lateral_hop)) {
            if (is_neg_occ && !has_pos_strand && !is_neg_word) bit_set(st->pool, &contra, j);
            else if (!has_neg_strand) bit_set(st->pool, &p->by[CH_WALK], j);
        }
        if (is_content_j && beside_grounds(st, j, &p->id)) {
            if (is_neg_occ && !has_pos_strand && !is_neg_word) bit_set(st->pool, &contra, j);
            else if (!has_neg_strand && (multi_anc_prompt || !x || !x->has_r)) bit_set(st->pool, &p->by[CH_BESIDE], j);
        }
    }
    if (x && x->traj_votes >= 2) {
        p->cooc += x->traj_votes;
        for (int w=0; w<position_words(st); w++)
            bit_write(st->pool, &p->by[CH_BESIDE], w, bit_word(&p->by[CH_BESIDE], w) | (bit_word(&x->direct_support, w) & bit_word(&st->open, w) & (content_mask ? bit_word(content_mask, w) : ~0ull)));
    }
    Bits u; memset(&u, 0, sizeof u); p->agree = 0;
    for (int c = 0; c < 3; c++) {
        /* The firmware scores walk visits separately. A walk through a
         * strand already counted at that occurrence adds no new support. */
        int contributes = 0;
        for (int w=0; w<position_words(st); w++) {
            contributes |= (bit_word(&p->by[c], w) & ~bit_word(&u, w)) != 0;
        }
        bit_union(st->pool, &u, &p->by[c]);
        p->agree += contributes;
    }
    int pos_g = 0;
    int use_cmask = content_mask && bit_count_and(content_mask, content_mask) > 0;
    if (lp_verified_follow(p)) {
        /* The ordered match is its own evidence. When the contiguous matched
         * trajectory already covers every required content anchor, credit all
         * open prompt positions it matches in exact order (so an exact inline
         * phrase continuation like "the cat in the" -> "hat" carries more
         * grounded obligation mass than a single-word dictionary gloss, #195). */
        Bits coverage=lp_follow_positions(st,st->ntraj,p->cont);
        if (use_cmask && bit_count_and(&coverage, content_mask) < bit_count_and(content_mask, content_mask))
            bit_intersect(st->pool,&coverage,content_mask);
        pos_g=lp_owed(st,&coverage,&st->open);
    } else if (x) {
        double gsum = 0.0;
        int covers_required = !use_cmask ||
            (bit_count_and(&x->evidence_support, content_mask) == bit_count_and(content_mask, content_mask));
        for (int w=0; w<position_words(st); w++) {
            uint64_t anchor_m = bit_word(&u, w) & bit_word(&st->open, w) & (use_cmask ? bit_word(content_mask, w) : ~0ull);
            uint64_t m = anchor_m;
            /* Once required anchors are satisfied, directly attested claim and
             * predicate support (e.g. a prompt word matching an attested
             * tuple's relation) grounds its own open obligation only when its
             * role weight meets the firmware's salience floor—preventing
             * sub-salience glue words ("a", "the") inside phrase claims from
             * overriding lexical definitions or stronger standings. */
            if (covers_required && x->evidence_conf > 0.0 && !x->lateral_hop) {
                int has_reading_op = !lp_id_eq(&x->reading_claim, &(lp_id){{0}});
                int has_lexical_span = !lp_id_eq(&x->lexical_source, &(lp_id){{0}});
                uint64_t extra = bit_word(&p->by[CH_STRAND], w) & bit_word(&st->open, w)
                               & bit_word(&x->evidence_support, w) & bit_word(&x->direct_support, w)
                               & ~anchor_m;
                while (extra) {
                    int b = __builtin_ctzll(extra), idx = w * 64 + b;
                    double rw = (idx < st->nocc && st->role[idx] > 0.0) ? st->role[idx] : 0.0;
                    if (has_reading_op || has_lexical_span || x->evidence_predicate || rw >= st->fw->salience_floor) m |= (1ull << b);
                    extra &= extra - 1;
                }
            }
            while (m) {
                int b = __builtin_ctzll(m), idx = w * 64 + b;
                double rw = (idx < st->nocc && st->role[idx] > 0.0) ? st->role[idx] : 1.0;
                int direct = !x->lateral_hop && (((bit_word(&x->direct_support, w) >> b) & 1) != 0);
                gsum += direct ? rw : lp_cond_series(rw, st->fw->lambda);
                m &= m - 1;
            }
        }
        double hop_decay = 1.0;
        int eff_layer = x->layer;
        if (!x->lateral_hop && x->has_r && eff_layer == 2) {
            const Cell *via_c = fd ? cell_find(fd, &x->via) : NULL;
            if (via_c && via_c->bridge) eff_layer = 1;
        }
        if (eff_layer > 1 && st->fw->lambda > 0.0) {
            hop_decay = pow(lp_clamp01(1.0 - st->fw->lambda), (double)(eff_layer - 1));
        }
        double basin_align = (x->lateral_hop || !bit_count_and(&x->direct_support, &st->open))
                           ? lp_spectral_basin_align(&st->spectral, &x->id)
                           : 1.0;
        pos_g = (int)(gsum * hop_decay * basin_align * 1000.0 + 0.5);
    } else {
        Bits eff_open = st->open;
        if (use_cmask) bit_intersect(st->pool, &eff_open, content_mask);
        pos_g = lp_owed(st, &u, &eff_open);
    }
    int neg_g = lp_owed(st, &contra, &st->open);
    p->grounds = pos_g > neg_g ? pos_g - neg_g : 0;
}

static int key_cmp(const Prop *x, const Prop *y, int k){
    switch (k) {
    case FW_E_GROUNDS:    return x->grounds != y->grounds ? (x->grounds > y->grounds ? -1 : 1) : 0;
    case FW_E_CONTINUITY:
        if (x->cont != y->cont) return x->cont > y->cont ? -1 : 1;
        if (x->times != y->times) return x->times > y->times ? -1 : 1;
        return 0;
    case FW_E_AGREE:      return x->agree != y->agree ? (x->agree > y->agree ? -1 : 1) : 0;
    case FW_E_COOCCUR:    return x->cooc != y->cooc ? (x->cooc > y->cooc ? -1 : 1) : 0;
    case FW_E_WALKS:      return x->walk != y->walk ? (x->walk > y->walk ? -1 : 1) : 0;
    case FW_E_SHAPE:      return x->shape != y->shape ? (x->shape < y->shape ? -1 : 1) : 0;
    case FW_E_LEXICAL:    return y->lexical - x->lexical;
    case FW_E_BINDINGS:   return (x->bindings < y->bindings) - (x->bindings > y->bindings);
    case FW_E_HEADS:      return x->heads != y->heads ? (x->heads > y->heads ? -1 : 1) : 0;
    case FW_E_CONFIDENCE: return x->conf != y->conf ? (x->conf > y->conf ? -1 : 1) : 0;
    case FW_E_SHARED:
        /* A direct proposal meets at its own identity. Two null concept
         * handles never establish that two unrelated objects are synonyms. */
        if (x->meeting_df != y->meeting_df)
            return (x->meeting_df > y->meeting_df) - (x->meeting_df < y->meeting_df);
        if (!lp_id_eq(&x->lexical_concept, &(lp_id){{0}}) &&
            lp_id_eq(&x->lexical_concept, &y->lexical_concept) &&
            x->target_df != y->target_df)
            return (x->target_df < y->target_df) - (x->target_df > y->target_df);
        return 0;
    }
    return 0;
}

int lp_program_elect(const void *a, const void *b){
    const Prop *x = a, *y = b;
    for (int i = 0; i < ELECT->nelect; i++) {
        int c = key_cmp(x, y, ELECT->elect[i]);
        if (c) return c;
        if (ELECT->elect[i] == FW_E_GROUNDS && x->grounds > 0 && y->grounds > 0 && x->inlang != y->inlang)
            return x->inlang > y->inlang ? -1 : 1;
    }
    if (x->inlang != y->inlang) return x->inlang > y->inlang ? -1 : 1;
    if (x->source_uses != y->source_uses) return x->source_uses > y->source_uses ? -1 : 1;
    if (ELECT->order_witness && x->best_pos != y->best_pos) {
        if (x->best_pos && y->best_pos) return x->best_pos < y->best_pos ? -1 : 1;
        return x->best_pos ? -1 : 1;
    }
    int fx = isfinite(x->path_cost), fy = isfinite(y->path_cost);
    if (fx != fy) return fx ? -1 : 1;
    if (fx && x->path_cost != y->path_cost) return x->path_cost < y->path_cost ? -1 : 1;
    if (x->force != y->force) return x->force > y->force ? -1 : 1;
    return memcmp(&x->id, &y->id, 16);
}

int lp_program_tied_before(const Prop *x, const Prop *y, const Firmware *fw, int stop_key){
    double temp = fw->top_within;
    for (int i = 0; i < fw->nelect; i++) {
        int k = fw->elect[i];
        if (k == stop_key) return 1;
        if (k == FW_E_WALKS) {
            if (fabs((double)x->walk - (double)y->walk) > fw->sure * sqrt((double)x->walk + (double)y->walk)) return 0;
            continue;
        }
        if (k == FW_E_CONFIDENCE) {
            if (fabs(x->conf - y->conf) > temp) return 0;
            continue;
        }
        if (key_cmp(x, y, k)) return 0;
        if (k == FW_E_GROUNDS && x->grounds > 0 && y->grounds > 0 && x->inlang != y->inlang)
            return 0;
    }
    return 0;
}

int lp_program_cannot_tell(const Prop *x, const Prop *y, const Firmware *fw){
    double temp = fw->top_within;
    for (int i = 0; i < fw->nelect; i++) {
        int k = fw->elect[i];
        if (k == FW_E_WALKS) { if (fabs((double)x->walk - (double)y->walk) > fw->sure * sqrt((double)x->walk + (double)y->walk)) return 0; continue; }
        if (k == FW_E_CONFIDENCE) { if (fabs(x->conf - y->conf) > temp) return 0; continue; }
        if (key_cmp(x, y, k)) return 0;
    }
    return 1;
}

/* Pure Unicode UAX #14 Line_Break + East_Asian_Width test for unspaced scripts/punctuation (zero UCHAR_IDEOGRAPHIC or uscript lists). */
static int is_unspaced_uax14_cp(UChar32 cp){
    int lb = u_getIntPropertyValue(cp, UCHAR_LINE_BREAK);
    if (lb == U_LB_IDEOGRAPHIC || lb == U_LB_COMPLEX_CONTEXT) return 1;
    int eaw = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
    if (u_ispunct(cp) && (eaw == U_EA_WIDE || eaw == U_EA_FULLWIDTH)) return 1;
    return 0;
}

static int utf8_last_cp(const char *s, size_t n, UChar32 *out){
    size_t pos = 0;
    uint32_t last = 0;
    int any = 0;
    while (pos < n) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)s, n, &pos, &cp)) break;
        last = cp;
        any = 1;
    }
    if (any && out) *out = (UChar32)last;
    return any;
}

static int utf8_first_cp(const char *s, size_t n, UChar32 *out){
    size_t pos = 0;
    uint32_t cp = 0;
    if (!n || !lp_utf8_next((const uint8_t *)s, n, &pos, &cp)) return 0;
    if (out) *out = (UChar32)cp;
    return 1;
}

void lp_program_append_out(char **out, size_t *outn, const char *tx, int is_follow, int combine_clauses){
    size_t tl = tx ? strlen(tx) : 0;
    if (!tl) return;
    int need_dot = 0, need_space = 0;
    if (*outn && *out) {
        UChar32 prev_cp = 0, next_cp = 0;
        int has_prev = utf8_last_cp(*out, *outn, &prev_cp);
        int has_next = utf8_first_cp(tx, tl, &next_cp);
        if (has_prev && has_next) {
            int prev_ws = u_isUWhiteSpace(prev_cp) || prev_cp == '\n' || prev_cp == '\r';
            int next_ws = u_isUWhiteSpace(next_cp) || next_cp == '\n' || next_cp == '\r';
            int prev_term = u_hasBinaryProperty(prev_cp, UCHAR_TERMINAL_PUNCTUATION) || prev_cp == '\n';
            int next_punct = u_ispunct(next_cp);
            int both_unspaced = is_unspaced_uax14_cp(prev_cp) && is_unspaced_uax14_cp(next_cp);
            if (!is_follow) {
                if (combine_clauses && !prev_term && !prev_ws && !next_punct && !both_unspaced)
                    need_dot = 1;
                if (!prev_ws && !next_ws && !next_punct && !both_unspaced)
                    need_space = 1;
            } else if (u_isalnum(prev_cp) && u_isalnum(next_cp) && !both_unspaced) {
                need_space = 1;
            }
        }
    }
    *out = xrealloc(*out, *outn + tl + (size_t)need_dot + (size_t)need_space + 1);
    if (need_dot) (*out)[(*outn)++] = '.';
    if (need_space) (*out)[(*outn)++] = ' ';
    memcpy(*out + *outn, tx, tl);
    *outn += tl;
    (*out)[*outn] = 0;
}

static size_t utf8_decode_folded_trimmed(const uint8_t *s, size_t n, UChar32 *buf, size_t cap){
    size_t pos = 0, len = 0;
    while (pos < n && len < cap) {
        uint32_t cp = 0;
        if (!lp_utf8_next(s, n, &pos, &cp)) break;
        buf[len++] = u_foldCase((UChar32)cp, U_FOLD_CASE_DEFAULT);
    }
    while (len > 0 && (u_ispunct(buf[len - 1]) || u_isUWhiteSpace(buf[len - 1]))) len--;
    return len;
}

static int prompt_echo(const UChar32 *pcp, size_t pl, const UChar32 *tcp, size_t ctl, int is_follow){
    if (!pl || !ctl) return 0;

    if (ctl >= pl) {
        int prefix_eq = 1;
        for (size_t k = 0; k < pl; k++) {
            if (tcp[k] != pcp[k]) { prefix_eq = 0; break; }
        }
        if (prefix_eq && (ctl == pl || u_isUWhiteSpace(tcp[pl]) || u_ispunct(tcp[pl]) || is_unspaced_uax14_cp(tcp[pl])))
            return 1;
    }

    if (!is_follow && ctl < pl && (ctl >= 3 || (ctl >= 1 && is_unspaced_uax14_cp(tcp[0])))) {
        for (size_t pos = 0; pos + ctl <= pl; pos++) {
            int sub_eq = 1;
            for (size_t k = 0; k < ctl; k++) {
                if (tcp[k] != pcp[pos + k]) { sub_eq = 0; break; }
            }
            if (!sub_eq) continue;
            int prev_alnum = (pos > 0 && !is_unspaced_uax14_cp(pcp[pos - 1]) && u_isalnum(pcp[pos - 1]));
            int next_alnum = (pos + ctl < pl && !is_unspaced_uax14_cp(pcp[pos + ctl]) && u_isalnum(pcp[pos + ctl]));
            if (!prev_alnum && !next_alnum) return 1;
        }
    }
    return 0;
}

int lp_program_is_prompt_echo(const uint8_t *prompt_text, size_t prompt_len, const char *tx, size_t tl, int is_follow){
    if (!prompt_text || !prompt_len || !tx || !tl) return 0;
    /* Every decoded scalar consumes at least one byte. Longer inputs must
     * compare their suffixes too, even when the prefixes are equal. */
    UChar32 *pcp=xrealloc(NULL,prompt_len*sizeof *pcp);
    UChar32 *tcp=xrealloc(NULL,tl*sizeof *tcp);
    size_t pl=utf8_decode_folded_trimmed(prompt_text,prompt_len,pcp,prompt_len);
    size_t ctl=utf8_decode_folded_trimmed((const uint8_t *)tx,tl,tcp,tl);
    int echo=prompt_echo(pcp,pl,tcp,ctl,is_follow);
    free(tcp); free(pcp);
    return echo;
}

int lp_program_should_stop_enough(int sel_is_follow, int require_anchors, double rem, double owed0, double enough, int open_anchors){
    if (sel_is_follow) return 0;
    if (require_anchors && open_anchors > 0) return 0;
    /* Completion compares the fraction itself. Rounding the allowance
     * up would accept 53/105 for a policy allowing at most half. */
    return rem == 0.0 || (owed0 > 0.0 && rem / owed0 <= enough);
}

static int prop_lexical_tier(const Cell *x){
    if (!x) return 0;
    /* 2: named lexical realization (translation, antonym surface, activity/spec
     *    convergence).
     * 1: attested lexical gloss (firmware lexicalization + gloss_predicate)
     *    or explicit prompt-predicate claim.
     * 0: unasked incidental non-definitional relation. */
    if (!lp_id_eq(&x->lexical_to, &(lp_id){{0}})) {
        /* An alternate name of a direct sense is a lexical reading on
         * the same footing as its gloss. Its standing and the remaining
         * firmware keys decide. Only a separately bound reading, activity
         * convergent proof or independently witnessed ordered continuation
         * warrants the distinct naming priority. */
        if (!x->activity_evidence && !x->taxon_evidence && !lp_ordered_evidence(x,x->trajectory[0]) &&
            !lp_id_eq(&x->lexical_from,&(lp_id){{0}}) &&
            lp_id_eq(&x->reading_claim,&(lp_id){{0}})) return 1;
        return 2;
    }
    if (!lp_id_eq(&x->lexical_source, &(lp_id){{0}}) || x->evidence_predicate) return 1;
    return 0;
}

/* Preserve firmware election order among grounded continuations. A walk
 * or a geometric nomination alone cannot close another clause. */
int lp_program_continue_proposals(const State *st, const Field *fd, Prop *pp, int np, Bits focus, int follow_only){
    int kept = 0;
    for (int z = 0; z < np; z++) {
        Prop p = pp[z];
        if (p.grounds <= 0 && bit_any(&st->open)) continue;
        if (p.kind == P_FOLLOW) {
            if (p.cont <= 0) continue;
        } else {
            if (follow_only) continue;
            const Cell *x = fd->m ? cell_find(fd, &p.id) : NULL;
            if (p.kind != P_CHAIN || !x || x->lateral_hop || !(x->evidence_conf > 0.0) ||
                lp_id_eq(&x->evidence, &(lp_id){{0}})) continue;
            Bits support = x->evidence_support;
            bit_intersect(st->pool, &support, &x->direct_support);
            if (!bit_count_and(&support, &focus)) continue;
            p.conf = x->evidence_conf;
            p.lexical = prop_lexical_tier(x);
        }
        pp[kept++] = p;
    }
    return kept;
}

int lp_program_format_claim_clause(const char *via_tx, const char *rel_tx, const char *val_tx, char *buf, size_t cap){
    if (!via_tx || !*via_tx || !rel_tx || !*rel_tx || !val_tx || !*val_tx || !buf || !cap) return 0;
    size_t vl = strlen(val_tx);
    if (strstr(val_tx, via_tx) != NULL) return 0;
    UChar32 last_cp = 0;
    if (utf8_last_cp(val_tx, vl, &last_cp) && u_hasBinaryProperty(last_cp, UCHAR_TERMINAL_PUNCTUATION)) return 0;
    int n = snprintf(buf, cap, "%s (%s): %s", via_tx, rel_tx, val_tx);
    return (n > 0 && (size_t)n < cap) ? 1 : 0;
}

/* Ranking can leave a whole sentence below the global anchor threshold.
 * It still carries obligations. Keep this check occurrence-based so a
 * repeated handle cannot discharge a different sentence by itself. */
static int open_word(const State *st, int i){
    return st->composed[i] && bit_test(&st->open, i);
}

static int covers_open_sentences(const State *st, const Bits *eff_sup){
    int required = 0, covered = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (i && st->sentence[i] != st->sentence[i-1]) {
            if (required && !covered) return 0;
            required = covered = 0;
        }
        if (!open_word(st, i) || st->polarity[i] < 0) continue;
        required = 1;
        if (bit_word(eff_sup, i >> 6) & (1ull << (i & 63)))
            covered = 1;
    }
    return !required || covered;
}

/* Check the whole proposal set before language projection, salience
 * prefetch or election. A suffix ends at the active trajectory's tail.
 * Trajectory votes rank eligible endpoints. Shared containers, including
 * overlapping subtrees of the same observation, do not prove a relation. */
/* The necessary extent of a continuation is known before reading paths.
 * Use the same signed, sentence-aware obligation set in planning and proof. */
static int required_suffix(const State *st, Bits anchors, Bits *positive, Bits *negative, int *spans){
    int first = -1, first_open = -1, multiple = 0;
    Bits negated = {0};
    double mean = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (st->polarity[i] < 0) {
            /* Removing a negative operand from the positive anchor set
             * must not turn the question into a different, unary one. */
            if (open_word(st,i) && lp_is_anchor_occ(st,i,mean)) {
                int operator_word=0;
                for (int k=0; st->fw && k<st->fw->nnegate; k++)
                    operator_word |= lp_id_eq(&st->occ[i],&st->fw->id.negate[k]);
                if (!operator_word) bit_set(st->pool, &negated,i);
            }
            bit_write(st->pool, &anchors, i >> 6, bit_word(&anchors, i >> 6) & (~(1ull << (i & 63))));
            continue;
        }
        if (first < 0 && bit_test(&anchors, i)) first = i;
        if (!open_word(st, i)) continue;
        if (first_open < 0) first_open = i;
        else if (st->sentence[i] != st->sentence[first_open]) multiple = 1;
    }
    if (multiple && (first < 0 || st->sentence[first] != st->sentence[first_open])) first = first_open;
    /* A final anchor alone would send the unconditioned tail to the
     * suffix reader. Use its shortest ordered prompt window, including
     * all separators. The window may itself be the prompt root (omitted
     * from the list of additional span keys). Longer suffixes still vote
     * through lp_program_suffix_counts. Never bridge a sentence boundary. */
    if (st->fw && st->fw->standalone_readings && st->fw->multi_tier && st->fw->window>=2 &&
        !multiple && first>0 && first==st->nocc-1 && st->ntraj==st->nocc) {
        for (int k=first-1;k>=0 && st->sentence[k]==st->sentence[first];k--) {
            if (!st->composed[k]) continue;
            if (st->polarity[k]>=0) first=k;
            break;
        }
    }
    if (positive) *positive=anchors;
    if (negative) *negative=negated;
    if (spans) *spans=multiple;
    return first;
}

/* Joint SCAN planning requires several anchors. An ordered continuation
 * must reach even a single required anchor. Shorter suffixes cannot
 * discharge it and must not compete with an attested terminal claim. */
int lp_program_joint_first(const State *st, Bits anchors, Bits *positive, Bits *negative, int *spans){
    int multiple;
    int first=required_suffix(st,anchors,&anchors,negative,&multiple);
    if (positive) *positive=anchors;
    if (spans) *spans=multiple;
    return multiple || bit_count_and(&anchors,&anchors)>=2 ? first : -1;
}

/* An unsigned continuation cannot settle a unary signed obligation.
 * Decide before a suffix with no positive start turns into a global
 * punctuation probe or hides the signed chain for the same endpoint.
 * Joint evidence still admits an ordered path with separate signed proof. */
static bool admits_suffix(const State *st,int positive,int negative,int multiple){
    if (st->fw->standalone_readings && st->ntraj==1) return false;
    return !negative || positive>=2 || multiple;
}

bool lp_program_suffix_plan(const State *st, Bits anchors, int *first){
    Bits positive,negative;
    int multiple;
    *first=required_suffix(st,anchors,&positive,&negative,&multiple);
    return admits_suffix(st,bit_count_and(&positive,&positive),bit_any(&negative),multiple);
}

int lp_program_joint_proposals(const State *st, const Field *fd, Prop *pp, int np, Bits anchors){
    Bits negated;
    int multiple;
    int first=required_suffix(st,anchors,&anchors,&negated,&multiple);
    int required = bit_count_and(&negated,&negated);
    if (required) {
        /* Only a signed strand that flipped polarity can support the
         * negated occurrence. An ordinary positive edge opposes it. */
        int kept=0;
        for (int z=0; z<np; z++) {
            const Cell *x=fd->m ? cell_find(fd,&pp[z].id) : NULL;
            if (!x || bit_count_and(&x->support,&negated)!=required ||
                bit_count_and(&x->direct_support,&negated)!=required ||
                bit_count_and(&x->neg_support,&negated)) continue;
            pp[kept++]=pp[z];
        }
        np=kept;
    }
    int need = bit_count_and(&anchors, &anchors);
    if (need < 2 && !multiple) {
        /* A single anchor still needs answer evidence. Walks, geometry
         * and a navigation rating cannot stand in for the terminal claim. */
        int kept = 0;
        for (int z = 0; z < np; z++) {
            Prop p = pp[z];
            if (p.kind == P_FOLLOW && (!admits_suffix(st,need,required,multiple) ||
                                       (first>=0 && p.cont<st->ntraj-first))) continue;
            if (p.kind == P_CHAIN && lp_id_eq(&p.chain_claim, &(lp_id){{0}})) {
                const Cell *x = fd->m ? cell_find(fd, &p.id) : NULL;
                if (!x || !(x->evidence_conf > 0.0) ||
                    lp_id_eq(&x->evidence, &(lp_id){{0}}) ||
                    (need && !bit_count_and(&x->evidence_support, &anchors))) continue;
                p.conf = x->evidence_conf;
                p.lexical = prop_lexical_tier(x);
            }
            pp[kept++] = p;
        }
        return kept;
    }
    int kept = 0;
    for (int z = 0; z < np; z++) {
        Prop p = pp[z];
        if (p.grounds <= 0) continue;
        if (p.kind == P_FOLLOW && p.cont >= st->ntraj - first) {
            pp[kept++] = p;
            continue;
        }
        const Cell *x = cell_find(fd, &p.id);
        if (!x || x->lateral_hop || p.occ >= 0) continue;
        /* Anchor coverage comes from the claim's evidence and its direct
         * strands only. Words of the candidate's own surface that repeat a
         * prompt word are not evidence for that prompt word: [lightning,
         * ObjectUse, cause fire] does not answer "what causes lightning". */
        Bits eff_sup = x->evidence_support;
        bit_intersect(st->pool, &eff_sup, &x->direct_support);
        if (p.kind == P_CHAIN && x->evidence_conf > 0.0 &&
            bit_count_and(&eff_sup, &anchors) == need &&
            (!multiple || covers_open_sentences(st, &eff_sup))) {
            p.conf = x->evidence_conf;
            p.lexical = prop_lexical_tier(x);
        } else continue;
        pp[kept++] = p;
    }
    /* An unmet constraint remains open even if every proposal missed it. */
    return kept;
}

/* A sentence boundary can separate a premise from its question. Only
 * split operands joined by an in-scope coordination reading within the same
 * sentence. A possible dictionary tag is insufficient for this occurrence. */
int lp_program_prompt_anchors_coordinated(const State *st, const lp_highway *hw, int first_anc, int last_anc){
    if (!st || !hw || first_anc < 0 || last_anc <= first_anc || last_anc >= st->nocc ||
        st->sentence[first_anc] != st->sentence[last_anc]) return 0;
    /* A conjunction in the premise cannot split off a later question,
     * even if no word in that question ranked as a global anchor. */
    for (int i = 0; i < st->nocc; i++)
        if (open_word(st, i) && st->sentence[i] != st->sentence[first_anc]) return 0;
    const lp_bank *upos = lp_highway_bank(hw, "upos");
    const lp_tier0_record *join = upos && upos->list ? lp_highway_at(hw, upos->list, LP_UPOS_SLOT_CCONJ) : NULL;
    if (!join) return 0;
    const lp_tier0_record *verb = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_VERB);
    const lp_tier0_record *aux  = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_AUX);
    const lp_tier0_record *adp  = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_ADP);
    int cconj_at = -1;
    for (int k = first_anc + 1; k < last_anc; k++) {
        if (st->composed[k] && lp_id_eq(&st->role_read[k], &join->id) &&
            !lp_id_eq(&st->role_claim[k], &(lp_id){{0}})) {
            cconj_at = k;
            break;
        }
    }
    if (cconj_at < 0) return 0;
    /* A single-sentence event question containing an embedded conjunction
     * (e.g. "On what day, month, and year was X born?" or "What were the
     * date, month, and year of death of X?") has an attested non-copular VERB
     * inside [first_anc..last_anc], or an AUX/ADP relational attachment
     * strictly after the conjunction with none before it; it is one relational
     * question, never a multi-topic definition list. */
    if (verb) {
        for (int k = first_anc; k <= last_anc; k++) {
            if (!st->composed[k]) continue;
            if (lp_id_eq(&st->role_read[k], &verb->id) &&
                !lp_id_eq(&st->role_claim[k], &(lp_id){{0}}))
                return 0;
        }
    }
    if (aux) {
        int aux_before = 0, aux_after = 0;
        for (int k = 0; k < st->nocc; k++) {
            if (!st->composed[k] || st->sentence[k] != st->sentence[first_anc]) continue;
            if (!lp_id_eq(&st->role_read[k], &aux->id)) continue;
            if (k < cconj_at) aux_before = 1;
            else if (k > cconj_at && k <= last_anc) aux_after = 1;
        }
        if (aux_after && !aux_before) return 0;
    }
    if (adp) {
        int adp_before = 0, adp_after = 0;
        for (int k = first_anc; k <= last_anc; k++) {
            if (!st->composed[k]) continue;
            if (!lp_id_eq(&st->role_read[k], &adp->id) ||
                lp_id_eq(&st->role_claim[k], &(lp_id){{0}})) continue;
            if (k < cconj_at) adp_before = 1;
            else if (k > cconj_at) adp_after = 1;
        }
        if (adp_after && !adp_before) return 0;
    }
    return 1;
}

int lp_program_anchors_coordinated(const State *st, const void *hw_ptr){
    if (!st) return 0;
    double mr = lp_mean_composed_role(st);
    int first_anc = -1, last_anc = -1, cnt = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->polarity[i] < 0) continue;
        if (!bit_test(&st->open, i)) continue;
        if (!lp_is_anchor_occ(st, i, mr)) continue;
        if (first_anc < 0) first_anc = i;
        last_anc = i;
        cnt++;
    }
    if (cnt < 2) return 0;
    return lp_program_prompt_anchors_coordinated(st, (const lp_highway *)hw_ptr, first_anc, last_anc);
}

static int is_intermediate_chain_rel(const Firmware *fw, const lp_id *rel){
    for (int a = 0; a < fw->nalt; a++) {
        for (int j = 0; j + 1 < fw->nchain[a]; j++) {
            if (lp_id_eq(rel, &fw->id.chain[a][j])) return 1;
        }
    }
    return 0;
}

/* Non-bank, non-language highway identifier check (CILI/FrameNet/VerbNet/PropBank/Wikidata).
 * ISO-639-3 language codes collide with hundreds of everyday 3-letter words ("hot", "wet",
 * "cat", "sun", "ice", "man", "war", "bad", "old", "new"); treat them as unrenderable
 * identifiers only when reached on a language property edge, never by global identity ban. */
static int is_concept_highway_id(const lp_highway *hw, const lp_id *id){
    if (!hw || !lp_highway_contains(hw, id)) return 0;
    for (size_t l = 0; l < hw->nlists; l++) {
        if (!strcmp(hw->list[l].name, "language")) continue;
        int bank = 0;
        for (size_t k = 0; k < hw->nbanks; k++) bank |= hw->bank[k].list == &hw->list[l];
        if (bank) continue;
        if (lp_highway_slot(hw, &hw->list[l], id) >= 0) return 1;
    }
    return 0;
}

int lp_program_is_realizable_id(const State *st, const lp_highway *hw, const lp_id *id){
    if (!st || !id) return 0;
    if (lp_id_eq(id, &st->prompt) || lp_id_eq(id, &st->handle)) return 0;
    if (hw && lp_highway_bank_of(hw, id, NULL)) return 0;
    if (hw && is_concept_highway_id(hw, id)) return 0;
    return 1;
}

int lp_program_is_raw_uri_artifact(const char *tx, size_t tl, const uint8_t *prompt_text, size_t prompt_len){
    if (!tx || tl < 8) return 0;
    int is_uri = (!strncmp(tx, "http://", 7) || !strncmp(tx, "https://", 8) ||
                  !strncmp(tx, "ftp://", 6) || !strncmp(tx, "file://", 7));
    if (!is_uri) return 0;
    if (prompt_text && prompt_len >= 4) {
        for (size_t i = 0; i + 3 <= prompt_len; i++) {
            if (prompt_text[i] == ':' && prompt_text[i + 1] == '/' && prompt_text[i + 2] == '/') return 0;
        }
    }
    return 1;
}

const char *lp_program_answer_exclusion(const State *st, const lp_highway *hw, const Cell *x){
    if (!x) return "absent_from_field";
    if (x->segment && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN])
        return "segment_without_support";
    if (x->bridge || (x->has_r && is_intermediate_chain_rel(st->fw, &x->rel))) return "intermediate";
    if (x->has_r && internal_head(st, &x->rel) && lp_id_eq(&x->evidence, &(lp_id){{0}}))
        return "firmware_internal_bank";
    /* Schema-level properties and predicate-matched claims (v[1] matching a
     * prompt word, e.g. "What is a name?" hitting [nor, name, Norwegian]) require
     * at least two open prompt anchors (predicate + subject/object endpoint) to
     * ground a standalone answer; a single-anchor prompt asks about the word
     * itself (its gloss/definition), never an arbitrary triple carrying it as v[1]. */
    if (x->onward == ROUTE_PROPERTY || x->evidence_predicate) {
        if (x->onward == ROUTE_PROPERTY && !x->evidence_predicate) return "schema_property";
        if (bit_any(&x->evidence_support) && bit_any(&st->open)) {
            Bits psup = x->evidence_support;
            bit_intersect(st->pool, &psup, &x->direct_support);
            bit_intersect(st->pool, &psup, &st->open);
            if (bit_count_and(&psup, &psup) < 2)
                return x->onward == ROUTE_PROPERTY ? "schema_property" : "unanchored_predicate";
        }
    }
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    if (lang_list && lp_highway_slot(hw, lang_list, &x->id) >= 0 &&
        lp_id_eq(&x->lexical_to, &(lp_id){{0}})) {
        int via_lang_prop = (x->onward == ROUTE_PROPERTY) ||
                            (x->has_r && is_language_rel(st, &x->rel));
        if (!via_lang_prop && x->has_r && st->fw) {
            int nslots = st->fw->nproperty / 2;
            for (int pi = 0; pi < nslots && !via_lang_prop; pi++) {
                if (st->fw->slot[pi].subjects == lang_list &&
                    lp_id_eq(&x->rel, &st->fw->slot[pi].predicate))
                    via_lang_prop = 1;
            }
        }
        if (via_lang_prop) return "unrenderable_identifier";
    }
    /* An open adverbial interrogative (witnessed [w, PronType=Int] with UPOS ADV,
     * e.g. Why/When/Where/How in any attested language) asks for a causal, temporal,
     * locative, or manner proof — never a bare dictionary gloss or lexical alias
     * that ignores the interrogative obligation (#188 / #189). */
    if (lp_has_open_adv_interrogative(st, hw) && !x->evidence_predicate) {
        int is_bare_gloss = !lp_id_eq(&x->lexical_source, &(lp_id){{0}}) ||
                            (x->has_r && is_gloss_rel(st, &x->rel));
        int is_bare_alias = !lp_id_eq(&x->lexical_to, &(lp_id){{0}}) &&
                            !lp_ordered_evidence(x, x->trajectory[0]);
        if (is_bare_gloss || is_bare_alias) return "unanswered_interrogative_obligation";
    }
    const WitnessPositions *entry=lp_idmap_lookup(st->witness_positions,&x->id);
    if (entry && entry->first_exact) return "prompt_occurrence";
    if (entry && bit_any(&entry->span)) return "prompt_span";
    return lp_program_is_realizable_id(st, hw, &x->id) ? NULL : "unrenderable_identifier";
}

int lp_program_is_realizable_answer_cell(const State *st, const lp_highway *hw, const Cell *x){
    return lp_program_answer_exclusion(st, hw, x) == NULL;
}

int lp_program_is_lexical_tuple_id(const State *st, const lp_highway *hw, const lp_id *id){
    if (!st || !st->rd || !id) return 0;
    if (reader_is_tuple(st->rd, id)) return 1;
    size_t np=reader_parts(st->rd,id,NULL,0);
    if (np<2) return 0;
    /* The remaining binary and ternary structural tests consume complete
     * pairs and triples. Recipe fields can be at any ordinal. */
    lp_id parts[3];
    if (np<=3) {
        reader_parts(st->rd,id,parts,np);
        /* A Tier-1 word composed solely of Unicode scalar codepoints (e.g.
         * "hot", "dry", "wet", "red") is never a structured lexical tuple
         * [lemma, lang, concept] or highway-tagged pair. */
        int all_cp = 1;
        for (size_t k = 0; k < np && all_cp; k++)
            if (lp_tier0_codepoint(T0, &parts[k]) < 0) all_cp = 0;
        if (all_cp) return 0;
    }
    if (np == 2 && (lp_id_eq(&parts[0], &st->prompt) || lp_id_eq(&parts[1], &st->prompt) ||
                    lp_id_eq(&parts[0], &st->handle) || lp_id_eq(&parts[1], &st->handle))) return 1;
    if (st->lexical.np > 0 && np == (size_t)st->lexical.np) {
        if (!hw) return 1;
        int list; uint32_t slot;
        lp_id part;
        if (reader_field(st->rd,id,np,(size_t)st->lexical.concept,&part) && lp_reading_of(hw,&part,&list,&slot)) return 1;
        if (reader_field(st->rd,id,np,(size_t)st->lexical.lang,&part) && lp_highway_bank_of(hw,&part,NULL)) return 1;
    }
    if (hw && np <= 3) {
        for (size_t k = 0; k < np; k++) {
            int list; uint32_t slot;
            if (lp_highway_bank_of(hw, &parts[k], NULL)) return 1;
            if (lp_reading_of(hw, &parts[k], &list, &slot) && strcmp(hw->list[list].name, "language") != 0) return 1;
        }
    }
    return 0;
}

static void fold_id_feature(double *dst, int base, int span, const lp_id *id, double w){
    if (!dst || span <= 0 || !id || !(w > 0.0)) return;
    int s0 = base + (int)(id->b[0] % (unsigned)span);
    int s1 = base + (int)(id->b[1] % (unsigned)span);
    double sg0 = (id->b[2] & 1) ? 1.0 : -1.0;
    double sg1 = (id->b[3] & 1) ? 1.0 : -1.0;
    dst[s0] += sg0 * w;
    dst[s1] += sg1 * w;
}

int lp_program_build_prop_novelty_vec(const State *st, const Field *fd, const Prop *p, double out[LP_NOVELTY_DIM]){
    memset(out, 0, sizeof(double) * LP_NOVELTY_DIM);
    if (!st || !p) return 0;
    const Cell *x = fd ? cell_find(fd, &p->id) : NULL;

    for (int j = 0; j < st->nocc; j++) {
        int sup = (x && bit_test(&x->support, j)) ||
                  bit_test(&p->by[0], j) ||
                  bit_test(&p->by[1], j) ||
                  bit_test(&p->by[2], j);
        if (sup) out[j % 24] += st->role[j] > 0.0 ? st->role[j] : 1.0;
    }

    fold_id_feature(out, 24, 24, &p->id, 1.0);
    if (st->rd) {
        size_t nv=0,lex_parts=0;
        const lp_realize_child *v=reader_children(st->rd,&p->id,&nv,NULL);
        for (size_t k=0;k<nv;k++)
            if (reader_part_visible(v+k) && lp_tier0_codepoint(T0,&v[k].id)<0 && lp_is_uax29_word_atom_id(&v[k].id))
                lex_parts+=v[k].run;
        if (lex_parts) {
            double pw=1.0/sqrt((double)lex_parts);
            /* Preserve the per-occurrence floating-point addition order. */
            for (size_t k=0;k<nv;k++)
                if (reader_part_visible(v+k) && lp_tier0_codepoint(T0,&v[k].id)<0 && lp_is_uax29_word_atom_id(&v[k].id))
                    for (size_t j=0;j<v[k].run;j++) fold_id_feature(out,24,24,&v[k].id,pw);
        }
    }

    if (x) {
        if (!lp_id_eq(&x->via, &(lp_id){{0}})) fold_id_feature(out, 48, 8, &x->via, 0.5);
        if (!lp_id_eq(&x->rel, &(lp_id){{0}})) fold_id_feature(out, 48, 8, &x->rel, 0.5);
        for (size_t h = 0; h < x->nheads; h++)
            fold_id_feature(out, 48, 8, cell_head(x,h), 0.25);
    }

    if (st->spectral.ready && st->spectral.idx_of) {
        int64_t ix = lp_idmap_find(st->spectral.idx_of, &p->id);
        if (ix >= 0 && ix < st->spectral.n) {
            for (int m = 0; m < st->spectral.k; m++)
                out[56 + m] = st->spectral.Y[(size_t)ix * (size_t)st->spectral.k + (size_t)m];
        }
    }
    fold_id_feature(out, 60, 4, &p->id, 0.25);

    double n2 = 0.0;
    for (int d = 0; d < LP_NOVELTY_DIM; d++) n2 += out[d] * out[d];
    if (!(n2 > 1e-24)) return 0;
    double inv = 1.0 / sqrt(n2);
    for (int d = 0; d < LP_NOVELTY_DIM; d++) out[d] *= inv;
    return 1;
}

double lp_program_novelty_qr_residual(const double *basis_Q, int n_basis, const double v[LP_NOVELTY_DIM]){
    if (!basis_Q || n_basis <= 0) return 1.0;
    double r[LP_NOVELTY_DIM];
    memcpy(r, v, sizeof r);
    for (int b = 0; b < n_basis; b++) {
        const double *qb = basis_Q + (size_t)b * LP_NOVELTY_DIM;
        double dot = 0.0;
        for (int d = 0; d < LP_NOVELTY_DIM; d++) dot += qb[d] * r[d];
        for (int d = 0; d < LP_NOVELTY_DIM; d++) r[d] -= dot * qb[d];
    }
    double rn2 = 0.0;
    for (int d = 0; d < LP_NOVELTY_DIM; d++) rn2 += r[d] * r[d];
    return rn2 > 0.0 ? lp_clamp01(sqrt(rn2)) : 0.0;
}

void lp_program_novelty_qr_append(double *basis_raw, double *basis_Q, int *n_basis, const double v[LP_NOVELTY_DIM]){
    if (!basis_raw || !basis_Q || !n_basis || *n_basis >= LP_NOVELTY_DIM) return;
    int m = *n_basis + 1;
    double work[LP_NOVELTY_DIM * LP_NOVELTY_DIM];
    if (*n_basis > 0)
        memcpy(work, basis_raw, (size_t)(*n_basis) * LP_NOVELTY_DIM * sizeof(double));
    memcpy(work + (size_t)(*n_basis) * LP_NOVELTY_DIM, v, LP_NOVELTY_DIM * sizeof(double));
    if (lp_gram_schmidt(work, (size_t)m, LP_NOVELTY_DIM) == 0) {
        memcpy(basis_raw + (size_t)(*n_basis) * LP_NOVELTY_DIM, v, LP_NOVELTY_DIM * sizeof(double));
        memcpy(basis_Q, work, (size_t)m * LP_NOVELTY_DIM * sizeof(double));
        *n_basis = m;
    }
}
