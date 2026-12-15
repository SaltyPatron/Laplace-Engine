/* Forward pass proposal weighing, STEER/SELECT election, Gram-Schmidt novelty orthogonalization, and Unicode REALIZE helpers. */
#include "program_internal.h"
#include <unicode/uchar.h>

static _Thread_local const Firmware *ELECT;
static _Thread_local double ELECT_HORIZON;

void lp_program_set_elect_ctx(const Firmware *fw, double horizon){
    ELECT = fw;
    ELECT_HORIZON = horizon;
}

double lp_program_get_elect_horizon(void){
    return ELECT_HORIZON;
}

static int cell_matches_prompt_lang(const State *st, const Field *fd, const Cell *x){
    if (!st || !x || st->nlang <= 0 || !st->rd || st->lexical.np <= 0) return 0;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return 0;
    const Cell *via_c = (fd && !lp_id_eq(&x->via, &(lp_id){{0}})) ? cell_find(fd, &x->via) : NULL;
    const lp_id *probe[2] = { x->bridge ? &x->id : NULL, (via_c && via_c->bridge) ? &x->via : NULL };
    lp_id parts[16];
    for (int p = 0; p < 2; p++) {
        if (!probe[p]) continue;
        size_t np = reader_parts(st->rd, probe[p], parts, 16);
        if ((int)np == lx->np) {
            for (int y = 0; y < st->nlang; y++) {
                if (lp_id_eq(&parts[lx->lang], &st->lang[y])) return 1;
            }
        }
    }
    return 0;
}

void lp_program_weigh_prop(const State *st, const Field *fd, const lp_highway *hw, const Bits *content_mask, int multi_anc_prompt, Prop *p){
    (void)hw;
    const Cell *x = cell_find(fd, &p->id);
    memset(p->by, 0, sizeof p->by); p->cooc = p->walk = 0; p->heads = x ? x->nheads : 0;
    p->tier = x ? x->tier : 0;
    p->force = x ? x->force : 0.0;
    p->inlang = (x && x->inlang) ? 1 : cell_matches_prompt_lang(st, fd, x);
    int atom = lp_tier0_codepoint(T0, &p->id) >= 0;
    int is_neg_word = 0;
    for (int ni = 0; ni < st->fw->nnegate && !is_neg_word; ni++) is_neg_word = lp_id_eq(&p->id, &st->fw->id.negate[ni]);
    Bits contra; memset(&contra, 0, sizeof contra);
    for (int j = 0; j < st->npos; j++) {
        if (lp_id_eq(&st->occ[j], &p->id)) continue;
        int is_content_j = (j >= st->nocc) || !content_mask || ((content_mask->w[j >> 6] >> (j & 63)) & 1);
        int v = is_content_j ? visits(st, &p->id, j) : 0;
        int b = (is_content_j && (multi_anc_prompt || !x || !x->has_r)) ? beside(st, j, &p->id) : 0;
        if (v >= 2) p->walk += v;
        p->cooc += b;
        if (atom || j >= st->nocc || !((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
        int is_neg_occ = st->polarity[j] < 0;
        int has_strand_route = x && (x->has_r || x->routes[R_CLAIM] > 0 || x->routes[R_LAYER] > 0 || x->routes[R_SCAN] > 0 || x->routes[R_DISCOURSE] > 0);
        int has_pos_strand = has_strand_route && ((x->support.w[j >> 6] >> (j & 63)) & 1);
        int has_neg_strand = has_strand_route && ((x->neg_support.w[j >> 6] >> (j & 63)) & 1);
        if (has_pos_strand) bit_set(&p->by[CH_STRAND], j);
        if (has_neg_strand) bit_set(&contra, j);
        if (is_content_j && v >= 2 && !(x && x->lateral_hop)) {
            if (is_neg_occ && !has_pos_strand && !is_neg_word) bit_set(&contra, j);
            else if (!has_neg_strand) bit_set(&p->by[CH_WALK], j);
        }
        if (is_content_j && beside_grounds(st, j, &p->id)) {
            if (is_neg_occ && !has_pos_strand && !is_neg_word) bit_set(&contra, j);
            else if (!has_neg_strand && (multi_anc_prompt || !x || !x->has_r)) bit_set(&p->by[CH_BESIDE], j);
        }
    }
    if (x && x->traj_votes >= 2) {
        p->cooc += x->traj_votes;
        for (int w = 0; w < MAXOCC / 64; w++)
            p->by[CH_BESIDE].w[w] |= x->direct_support.w[w] & st->open.w[w] & (content_mask ? content_mask->w[w] : ~0ull);
    }
    Bits u; memset(&u, 0, sizeof u); p->agree = 0;
    for (int c = 0; c < 3; c++) {
        /* The firmware scores walk visits separately. A walk through a
         * strand already counted at that occurrence adds no new support. */
        int contributes = 0;
        for (int w = 0; w < MAXOCC / 64; w++) {
            contributes |= (p->by[c].w[w] & ~u.w[w]) != 0;
            u.w[w] |= p->by[c].w[w];
        }
        p->agree += contributes;
    }
    int pos_g = 0;
    int use_cmask = content_mask && bit_count_and(content_mask, content_mask) > 0;
    if (x) {
        double gsum = 0.0;
        for (int w = 0; w < MAXOCC / 64; w++) {
            uint64_t m = u.w[w] & st->open.w[w] & (use_cmask ? content_mask->w[w] : ~0ull);
            while (m) {
                int b = __builtin_ctzll(m), idx = w * 64 + b;
                double rw = (idx < MAXOCC && st->role[idx] > 0.0) ? st->role[idx] : 1.0;
                int direct = !x->lateral_hop && (((x->direct_support.w[w] >> b) & 1) != 0);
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
        if (use_cmask) for (int w = 0; w < MAXOCC / 64; w++) eff_open.w[w] &= content_mask->w[w];
        pos_g = lp_owed(st, &u, &eff_open);
    }
    int neg_g = lp_owed(st, &contra, &st->open);
    p->grounds = pos_g > neg_g ? pos_g - neg_g : 0;
}

static int key_cmp(const Prop *x, const Prop *y, int k){
    switch (k) {
    case FW_E_GROUNDS:    return x->grounds != y->grounds ? (x->grounds > y->grounds ? -1 : 1) : 0;
    case FW_E_CONTINUITY: return x->cont != y->cont ? (x->cont > y->cont ? -1 : 1) : 0;
    case FW_E_AGREE:      return x->agree != y->agree ? (x->agree > y->agree ? -1 : 1) : 0;
    case FW_E_COOCCUR:    return x->cooc != y->cooc ? (x->cooc > y->cooc ? -1 : 1) : 0;
    case FW_E_WALKS:      return x->walk != y->walk ? (x->walk > y->walk ? -1 : 1) : 0;
    case FW_E_SHAPE:      return x->shape != y->shape ? (x->shape < y->shape ? -1 : 1) : 0;
    case FW_E_LEXICAL:    return y->lexical - x->lexical;
    case FW_E_HEADS:      return x->heads != y->heads ? (x->heads > y->heads ? -1 : 1) : 0;
    case FW_E_CONFIDENCE: return x->conf != y->conf ? (x->conf > y->conf ? -1 : 1) : 0;
    case FW_E_SHARED: {
        int bx = 0, by = 0;
        double fan_cap = (ELECT && ELECT->fan > 0) ? (double)ELECT->fan : 1.0;
        if (x->info_bits > 0.0 && ELECT_HORIZON > 0.0) {
            if (x->info_bits < ELECT_HORIZON) bx = (int)ceil(ELECT_HORIZON - x->info_bits);
        } else if (x->hub > 0.0) {
            double ex = x->hub / (fan_cap * (1.0 + (double)x->cooc * (double)x->cooc));
            bx = ex > 1.0 ? (int)ceil(log2(ex)) : 0;
        }
        if (y->info_bits > 0.0 && ELECT_HORIZON > 0.0) {
            if (y->info_bits < ELECT_HORIZON) by = (int)ceil(ELECT_HORIZON - y->info_bits);
        } else if (y->hub > 0.0) {
            double ey = y->hub / (fan_cap * (1.0 + (double)y->cooc * (double)y->cooc));
            by = ey > 1.0 ? (int)ceil(log2(ey)) : 0;
        }
        return bx != by ? (bx < by ? -1 : 1) : 0;
    }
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
    if (x->force != y->force) return x->force > y->force ? -1 : 1;
    return memcmp(&x->id, &y->id, 16);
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
    if (!is_follow && *outn && *out) {
        UChar32 prev_cp = 0, next_cp = 0;
        int has_prev = utf8_last_cp(*out, *outn, &prev_cp);
        int has_next = utf8_first_cp(tx, tl, &next_cp);
        if (has_prev && has_next) {
            int prev_ws = u_isUWhiteSpace(prev_cp) || prev_cp == '\n' || prev_cp == '\r';
            int next_ws = u_isUWhiteSpace(next_cp) || next_cp == '\n' || next_cp == '\r';
            int prev_term = u_hasBinaryProperty(prev_cp, UCHAR_TERMINAL_PUNCTUATION) || prev_cp == '\n';
            int next_punct = u_ispunct(next_cp);
            int both_unspaced = is_unspaced_uax14_cp(prev_cp) && is_unspaced_uax14_cp(next_cp);
            if (combine_clauses && !prev_term && !prev_ws && !next_punct && !both_unspaced)
                need_dot = 1;
            if (!prev_ws && !next_ws && !next_punct && !both_unspaced)
                need_space = 1;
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

int lp_program_is_prompt_echo(const uint8_t *prompt_text, size_t prompt_len, const char *tx, size_t tl, int is_follow){
    if (!prompt_text || !prompt_len || !tx || !tl || prompt_len >= 1024 || tl >= 1024) return 0;
    UChar32 pcp[512], tcp[512];
    size_t pl = utf8_decode_folded_trimmed(prompt_text, prompt_len, pcp, 512);
    size_t ctl = utf8_decode_folded_trimmed((const uint8_t *)tx, tl, tcp, 512);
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

int lp_program_should_stop_enough(int sel_is_follow, int combine_clauses, int rem, int owed0, double enough, int open_anchors){
    if (sel_is_follow) return 0;
    if (combine_clauses && open_anchors > 0) return 0;
    return rem <= (int)(enough * owed0 + 0.5);
}

int lp_program_format_claim_clause(const char *via_tx, const char *rel_tx, const char *val_tx, char *buf, size_t cap){
    if (!via_tx || !*via_tx || !rel_tx || !*rel_tx || !val_tx || !*val_tx || !buf || cap < 8) return 0;
    size_t vl = strlen(val_tx), sl = strlen(via_tx), rl = strlen(rel_tx);
    if (vl > 64 || sl > 64 || rl > 64) return 0;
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
    return st->composed[i] && ((st->open.w[i >> 6] >> (i & 63)) & 1);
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
        if (eff_sup->w[i >> 6] & (1ull << (i & 63)))
            covered = 1;
    }
    return !required || covered;
}

/* Check the whole proposal set before language projection, salience
 * prefetch or election. A suffix ends at the active trajectory's tail.
 * Trajectory votes rank eligible endpoints. Shared containers, including
 * overlapping subtrees of the same observation, do not prove a relation. */
int lp_program_joint_proposals(const State *st, const Field *fd, Prop *pp, int np, Bits anchors){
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
                if (!operator_word) bit_set(&negated,i);
            }
            anchors.w[i >> 6] &= ~(1ull << (i & 63));
            continue;
        }
        if (first < 0 && ((anchors.w[i >> 6] >> (i & 63)) & 1)) first = i;
        if (!open_word(st, i)) continue;
        if (first_open < 0) first_open = i;
        else if (st->sentence[i] != st->sentence[first_open]) multiple = 1;
    }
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
            const Prop *p = &pp[z];
            if (p->kind == P_CHAIN && lp_id_eq(&p->chain_claim, &(lp_id){{0}})) {
                const Cell *x = fd->m ? cell_find(fd, &p->id) : NULL;
                if (!x || !(x->evidence_conf > 0.0) || lp_id_eq(&x->evidence, &(lp_id){{0}}) ||
                    (need && !bit_count_and(&x->evidence_support, &anchors))) continue;
            }
            pp[kept++] = *p;
        }
        return kept;
    }
    if (multiple && (first < 0 || st->sentence[first] != st->sentence[first_open])) first = first_open;
    if (st->rd) {
        lp_id pre_ids[64];
        size_t npre = 0;
        for (int z = 0; z < np && npre < 64; z++) {
            if (pp[z].grounds <= 0 || pp[z].kind != P_CHAIN || pp[z].occ >= 0) continue;
            const Cell *x = cell_find(fd, &pp[z].id);
            if (!x || x->lateral_hop || !(x->evidence_conf > 0.0) ||
                lp_id_eq(&x->evidence, &(lp_id){{0}})) continue;
            if (is_gloss_rel(st, &x->rel) ||
                !lp_id_eq(&x->lexical_source, &(lp_id){{0}}) ||
                !lp_id_eq(&x->lexical_to, &(lp_id){{0}})) continue;
            int es = bit_count_and(&x->evidence_support, &anchors);
            int ds = bit_count_and(&x->direct_support, &anchors);
            if (es >= 1 && ds >= 1 && (es < need || ds < need))
                pre_ids[npre++] = x->id;
        }
        if (npre > 0) reader_prefetch_direct(st->rd, pre_ids, npre);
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
        Bits eff_sup;
        for (int w = 0; w < MAXOCC / 64; w++)
            eff_sup.w[w] = x->evidence_support.w[w] & x->direct_support.w[w];
        int used_phrase_cov = 0;
        if (p.kind == P_CHAIN && x->evidence_conf > 0.0 &&
            bit_count_and(&eff_sup, &anchors) >= 1 &&
            bit_count_and(&eff_sup, &anchors) < need &&
            st->rd && !lp_id_eq(&x->evidence, &(lp_id){{0}}) &&
            !is_gloss_rel(st, &x->rel) &&
            lp_id_eq(&x->lexical_source, &(lp_id){{0}}) &&
            lp_id_eq(&x->lexical_to, &(lp_id){{0}})) {
            lp_id parts[64];
            size_t nparts = reader_parts(st->rd, &x->id, parts, 64);
            if (nparts >= 2) {
                int has_neg_part = 0, has_novel_word = 0;
                Bits phrase_cov = { 0 };
                for (size_t k = 0; k < nparts && !has_neg_part; k++) {
                    for (int ni = 0; st->fw && ni < st->fw->nnegate; ni++) {
                        if (lp_id_eq(&parts[k], &st->fw->id.negate[ni])) { has_neg_part = 1; break; }
                    }
                    if (has_neg_part) break;
                    if (lp_tier0_codepoint(T0, &parts[k]) < 0 && lp_is_uax29_word_atom_id(&parts[k])) {
                        int matches_any_prompt = 0;
                        for (int j = 0; j < st->nocc; j++) {
                            if (st->composed[j] && lp_program_form_match(st, j, &parts[k])) {
                                matches_any_prompt = 1;
                                if ((anchors.w[j >> 6] >> (j & 63)) & 1) bit_set(&phrase_cov, j);
                            }
                        }
                        if (!matches_any_prompt) has_novel_word = 1;
                    }
                }
                if (!has_neg_part && has_novel_word && bit_count_and(&phrase_cov, &anchors) > 0) {
                    for (int w = 0; w < MAXOCC / 64; w++) eff_sup.w[w] |= phrase_cov.w[w];
                    used_phrase_cov = 1;
                }
            }
        }
        if (p.kind == P_CHAIN && x->evidence_conf > 0.0 &&
            bit_count_and(&eff_sup, &anchors) == need &&
            (!multiple || covers_open_sentences(st, &eff_sup))) {
            p.conf = x->evidence_conf;
            p.lexical = !lp_id_eq(&x->lexical_to, &(lp_id){{0}});
            if (used_phrase_cov) {
                for (int w = 0; w < MAXOCC / 64; w++) p.by[CH_STRAND].w[w] |= eff_sup.w[w];
                Bits all_by = { 0 };
                for (int c_ = 0; c_ < 3; c_++)
                    for (int w = 0; w < MAXOCC / 64; w++) all_by.w[w] |= p.by[c_].w[w];
                int ng = lp_owed(st, &all_by, &st->open);
                if (ng > p.grounds) p.grounds = ng;
            }
        } else continue;
        pp[kept++] = p;
    }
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
    for (int k = first_anc + 1; k < last_anc; k++)
        if (st->composed[k] && lp_id_eq(&st->role_read[k], &join->id) &&
            !lp_id_eq(&st->role_claim[k], &(lp_id){{0}})) return 1;
    return 0;
}

int lp_program_anchors_coordinated(const State *st, const void *hw_ptr){
    if (!st) return 0;
    double mr = lp_mean_composed_role(st);
    int first_anc = -1, last_anc = -1, cnt = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->polarity[i] < 0) continue;
        if (!((st->open.w[i >> 6] >> (i & 63)) & 1)) continue;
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

int lp_program_is_realizable_id(const State *st, const lp_highway *hw, const lp_id *id){
    if (!st || !id) return 0;
    if (lp_id_eq(id, &st->prompt) || lp_id_eq(id, &st->handle)) return 0;
    if (hw && lp_highway_bank_of(hw, id, NULL)) return 0;
    int list; uint32_t slot;
    if (hw && lp_reading_of(hw, id, &list, &slot)) return 0;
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
    for (int i = 0; i < st->nocc; i++) if (lp_id_eq(&st->occ[i], &x->id)) return "prompt_occurrence";
    for (int k = 0; k < st->nspans; k++) if (lp_id_eq(&st->spans[k], &x->id)) return "prompt_span";
    return lp_program_is_realizable_id(st, hw, &x->id) ? NULL : "unrenderable_identifier";
}

int lp_program_is_realizable_answer_cell(const State *st, const lp_highway *hw, const Cell *x){
    return lp_program_answer_exclusion(st, hw, x) == NULL;
}

int lp_program_is_lexical_tuple_id(const State *st, const lp_highway *hw, const lp_id *id){
    if (!st || !st->rd || !id) return 0;
    if (reader_is_tuple(st->rd, id)) return 1;
    lp_id parts[16];
    size_t np = reader_parts(st->rd, id, parts, 16);
    if (np < 2) return 0;
    if (np == 2 && (lp_id_eq(&parts[0], &st->prompt) || lp_id_eq(&parts[1], &st->prompt) ||
                    lp_id_eq(&parts[0], &st->handle) || lp_id_eq(&parts[1], &st->handle))) return 1;
    if (st->lexical.np > 0 && np == (size_t)st->lexical.np) {
        if (!hw) return 1;
        int list; uint32_t slot;
        if (st->lexical.concept >= 0 && (size_t)st->lexical.concept < np && lp_reading_of(hw, &parts[st->lexical.concept], &list, &slot)) return 1;
        if (st->lexical.lang >= 0 && (size_t)st->lexical.lang < np && lp_highway_bank_of(hw, &parts[st->lexical.lang], NULL)) return 1;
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
        int sup = (x && ((x->support.w[j >> 6] >> (j & 63)) & 1)) ||
                  ((p->by[0].w[j >> 6] >> (j & 63)) & 1) ||
                  ((p->by[1].w[j >> 6] >> (j & 63)) & 1) ||
                  ((p->by[2].w[j >> 6] >> (j & 63)) & 1);
        if (sup) out[j % 24] += st->role[j] > 0.0 ? st->role[j] : 1.0;
    }

    fold_id_feature(out, 24, 24, &p->id, 1.0);
    if (st->rd) {
        lp_id parts[64];
        size_t np = reader_parts(st->rd, &p->id, parts, 64);
        int lex_parts = 0;
        for (size_t k = 0; k < np; k++) {
            if (lp_tier0_codepoint(T0, &parts[k]) < 0 && lp_is_uax29_word_atom_id(&parts[k])) lex_parts++;
        }
        if (lex_parts > 0) {
            double pw = 1.0 / sqrt((double)lex_parts);
            for (size_t k = 0; k < np; k++) {
                if (lp_tier0_codepoint(T0, &parts[k]) < 0 && lp_is_uax29_word_atom_id(&parts[k]))
                    fold_id_feature(out, 24, 24, &parts[k], pw);
            }
        }
    }

    if (x) {
        if (!lp_id_eq(&x->via, &(lp_id){{0}})) fold_id_feature(out, 48, 8, &x->via, 0.5);
        if (!lp_id_eq(&x->rel, &(lp_id){{0}})) fold_id_feature(out, 48, 8, &x->rel, 0.5);
        for (int h = 0; h < x->nheads && h < CELL_HEADS; h++)
            fold_id_feature(out, 48, 8, &x->heads[h], 0.25);
    }

    if (st->spectral.ready && st->spectral.idx_of) {
        int64_t ix = lp_idmap_find(st->spectral.idx_of, &p->id);
        if (ix >= 0 && ix < st->spectral.n) {
            for (int m = 0; m < st->spectral.k && m < 4; m++)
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
