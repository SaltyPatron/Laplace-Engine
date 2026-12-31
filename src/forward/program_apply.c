/* APPLY accepts only a complete closed expression (either bare or as the
 * trailing closed numeric expression of a single interrogative/imperative clause
 * with zero prior content nouns/proper nouns). Bind each instruction to its
 * witnessed spelling and definition before executing any of them.
 * The input supplies the literals, never testimony about the result. */
#include "internal_firmware.h"
#include "math/operation.h"
#include "db/handle_path.h"
#include <unicode/uchar.h>

static int try_embedded_math_slice(const State *st, const LpForwardRequest *req, MathProgram *p){
    if (!st || !req || !req->prompt_text || st->nocc < 3) return 0;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos = hw ? lp_highway_bank(hw, "upos") : NULL;
    unsigned s0 = st->sentence[0];
    int first_m = -1, last_m = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (st->sentence[i] != s0) return 0; /* single sentence only */
        size_t off = st->occ_off[i], len = st->occ_len[i];
        if (!len || off + len > req->prompt_len) continue;
        unsigned char c0 = req->prompt_text[off];
        int is_num = (c0 >= '0' && c0 <= '9');
        int is_lpar = (len == 1 && c0 == '(');
        int is_rpar = (len == 1 && c0 == ')');
        if (first_m < 0) {
            if (is_num || is_lpar) {
                first_m = i;
                last_m = i;
            } else if (st->composed[i]) {
                /* Reject if any content NOUN/PROPN precedes the expression
                 * (e.g. "Alice has 5 apples..." or "flux capacitor in 1842"). */
                if (upos && upos->list && !lp_id_eq(&st->role_read[i], &(lp_id){{0}})) {
                    int64_t sl = lp_highway_slot(hw, upos->list, &st->role_read[i]);
                    if (sl == (int64_t)LP_UPOS_SLOT_NOUN || sl == (int64_t)LP_UPOS_SLOT_PROPN) return 0;
                } else if (st->has_occ_mask[i] &&
                           (((st->occ_mask[i] >> (8u + LP_UPOS_SLOT_PROPN)) & 1ull) ||
                            (((st->occ_mask[i] >> (8u + LP_UPOS_SLOT_NOUN)) & 1ull) &&
                             !((st->occ_mask[i] >> (8u + LP_UPOS_SLOT_PRON)) & 1ull) &&
                             !((st->occ_mask[i] >> (8u + LP_UPOS_SLOT_AUX)) & 1ull) &&
                             !((st->occ_mask[i] >> (8u + LP_UPOS_SLOT_VERB)) & 1ull)))) {
                    return 0;
                }
            }
        } else {
            if (is_num || is_rpar) last_m = i;
            else {
                /* Any alphabetic word after the expression begins disqualifies bare framing;
                 * mathematical operators (+, -, *, /, ^, Unicode Sm) stay allowed. */
                for (size_t k = off; k < off + len; ) {
                    uint32_t cp = 0;
                    if (!lp_utf8_next(req->prompt_text, req->prompt_len, &k, &cp)) return 0;
                    if (u_isalpha((UChar32)cp)) return 0;
                }
            }
        }
    }
    if (first_m < 0 || last_m <= first_m) return 0;
    size_t start = st->occ_off[first_m];
    size_t end = st->occ_off[last_m] + st->occ_len[last_m];
    if (end <= start || end > req->prompt_len || (end - start) > MATH_INPUT) return 0;
    /* Ensure only whitespace or sentence-final punctuation follows end. */
    for (size_t k = end; k < req->prompt_len; ) {
        uint32_t cp = 0;
        if (!lp_utf8_next(req->prompt_text, req->prompt_len, &k, &cp)) return 0;
        if (!u_isUWhiteSpace((UChar32)cp) && !u_ispunct((UChar32)cp)) return 0;
    }
    char *slice = lp_alloc((end - start) + 1);
    memcpy(slice, req->prompt_text + start, end - start);
    slice[end - start] = 0;
    memset(p, 0, sizeof *p);
    int ok = math_compile_expression(p, slice);
    lp_free(slice);
    return ok && p->count >= 2 && p->nodes[p->result].notation != NULL;
}

static int occ_is_number(const State *st, const LpForwardRequest *req, int i, char *buf, size_t cap){
    size_t off = st->occ_off[i], len = st->occ_len[i];
    if (!len || off + len > req->prompt_len || len >= cap) return 0;
    size_t out = 0;
    int digits = 0, dots = 0;
    for (size_t k = 0; k < len; k++) {
        unsigned char ch = req->prompt_text[off + k];
        if (ch >= '0' && ch <= '9') {
            if (out + 1 >= cap) return 0;
            buf[out++] = (char)ch;
            digits++;
        } else if (ch == ',' && digits > 0 && k + 1 < len &&
                   req->prompt_text[off + k + 1] >= '0' && req->prompt_text[off + k + 1] <= '9') {
            continue;
        } else if (ch == '.' && !dots) {
            if (out + 1 >= cap) return 0;
            buf[out++] = '.';
            dots = 1;
        } else {
            return 0;
        }
    }
    if (!digits) return 0;
    buf[out] = 0;
    return 1;
}

static int occ_is_ws(const State *st, const LpForwardRequest *req, int i){
    if (i < 0 || i >= st->nocc) return 0;
    size_t off = st->occ_off[i], len = st->occ_len[i];
    if (!len || off + len > req->prompt_len) return 0;
    for (size_t k = off; k < off + len; ) {
        uint32_t cp = 0;
        if (!lp_utf8_next(req->prompt_text, req->prompt_len, &k, &cp)) return 0;
        if (!u_isUWhiteSpace((UChar32)cp)) return 0;
    }
    return 1;
}

static int occ_is_char(const State *st, const LpForwardRequest *req, int i, unsigned char c){
    if (i < 0 || i >= st->nocc) return 0;
    return st->occ_len[i] == 1 && st->occ_off[i] < req->prompt_len && req->prompt_text[st->occ_off[i]] == c;
}

static int occ_is_currency_sym(const State *st, const LpForwardRequest *req, int i){
    if (i < 0 || i >= st->nocc) return 0;
    size_t off = st->occ_off[i], len = st->occ_len[i];
    if (!len || off + len > req->prompt_len) return 0;
    size_t k = off;
    uint32_t cp = 0;
    if (!lp_utf8_next(req->prompt_text, req->prompt_len, &k, &cp)) return 0;
    return k == off + len && u_charType((UChar32)cp) == U_CURRENCY_SYMBOL;
}

static int apply_has_upos(const State *st, int i, uint32_t slot){
    if (i < 0 || i >= st->nocc || !st->has_occ_mask[i]) return 0;
    return ((st->occ_mask[i] >> (8u + slot)) & 1ull) != 0;
}

static int apply_dom_upos(const State *st, const lp_highway *hw, int i, uint32_t slot){
    if (!hw || i < 0 || i >= st->nocc || lp_id_eq(&st->role_read[i], &(lp_id){{0}})) return 0;
    const lp_bank *upos = lp_highway_bank(hw, "upos");
    if (!upos || !upos->list) return 0;
    return lp_highway_slot(hw, upos->list, &st->role_read[i]) == (int64_t)slot;
}

static int apply_is_rate_marker(const State *st, const lp_highway *hw, int i){
    if (i < 0 || i >= st->nocc) return 0;
    if (apply_dom_upos(st, hw, i, LP_UPOS_SLOT_DET) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADP)) return 1;
    if (apply_dom_upos(st, hw, i, LP_UPOS_SLOT_PRON) && apply_has_upos(st, i, LP_UPOS_SLOT_DET)) return 1;
    return 0;
}

static int apply_is_unit_noun(const State *st, const lp_highway *hw, int i){
    if (i < 0 || i >= st->nocc || !st->composed[i]) return 0;
    if (apply_is_rate_marker(st, hw, i)) return 0;
    if (apply_dom_upos(st, hw, i, LP_UPOS_SLOT_CCONJ) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_SCONJ) ||
        apply_dom_upos(st, hw, i, LP_UPOS_SLOT_AUX) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_PRON) ||
        apply_dom_upos(st, hw, i, LP_UPOS_SLOT_VERB) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_PUNCT) ||
        apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADJ) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADV) ||
        apply_dom_upos(st, hw, i, LP_UPOS_SLOT_PART)) return 0;
    return apply_has_upos(st, i, LP_UPOS_SLOT_NOUN) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_PROPN);
}

static int apply_is_clause_stop(const State *st, const LpForwardRequest *req, int i){
    if (i < 0 || i >= st->nocc) return 1;
    if (occ_is_char(st, req, i, ',') || occ_is_char(st, req, i, ';') ||
        occ_is_char(st, req, i, '.') || occ_is_char(st, req, i, '!') || occ_is_char(st, req, i, '?')) return 1;
    return 0;
}

static int apply_shares_lemma(const State *st, const lp_id *forms, const int *f_occ, int nf, int a, int b){
    if (a < 0 || b < 0 || a >= st->nocc || b >= st->nocc) return 0;
    if (lp_id_eq(&st->occ[a], &st->occ[b])) return 1;
    lp_id la = st->has_occ_lower[a] ? st->occ_lower[a] : st->occ[a];
    lp_id lb = st->has_occ_lower[b] ? st->occ_lower[b] : st->occ[b];
    if (lp_id_eq(&la, &lb)) return 1;
    for (int i = 0; i < nf; i++) {
        if (f_occ[i] != a) continue;
        if (lp_id_eq(&forms[i], &st->occ[b]) || lp_id_eq(&forms[i], &lb)) return 1;
        for (int j = 0; j < nf; j++) {
            if (f_occ[j] == b && lp_id_eq(&forms[i], &forms[j])) return 1;
        }
    }
    for (int j = 0; j < nf; j++) {
        if (f_occ[j] == b && (lp_id_eq(&forms[j], &st->occ[a]) || lp_id_eq(&forms[j], &la))) return 1;
    }
    return 0;
}

static int apply_np_intersects(const State *st, const lp_id *forms, const int *f_occ, int nf,
                               const int *a, int na, const int *b, int nb){
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++)
            if (apply_shares_lemma(st, forms, f_occ, nf, a[i], b[j])) return 1;
    return 0;
}

static int apply_np_in_question(const State *st, const lp_id *forms, const int *f_occ, int nf,
                                const int *np, int nnp, int q_start){
    for (int k = 0; k < nnp; k++) {
        for (int i = q_start; i < st->nocc; i++) {
            if (st->composed[i] && apply_shares_lemma(st, forms, f_occ, nf, np[k], i)) return 1;
        }
    }
    return 0;
}

typedef struct { uint8_t d[15], n; } Cardinal;

static int same_cardinal(Cardinal a, Cardinal b){
    return a.n == b.n && !memcmp(a.d, b.d, a.n);
}

static void record_cardinal(Cardinal *value, int *ambiguous, Cardinal incoming){
    if (!value->n) *value = incoming;
    else if (!same_cardinal(*value, incoming)) *ambiguous = 1;
}

/* CILI-grounded multi-step narrative arithmetic projection (zero hardcoded
 * English words in C):
 *  - Extracts numeric literals (integers, decimals, comma-grouped numbers,
 *    Unicode currency symbols via ICU U_CURRENCY_SYMBOL, clock times H:MM) and
 *    resolves written cardinal numerals in any attested OMW language via
 *    UD UPOS=NUM + CILI synset digit-peer equivalence.
 *  - Fails closed on percentages, unmodeled fractions/ratios, non-clock numbers
 *    introduced inside the question sentence, negated arithmetic verbs, or
 *    unmodeled relative ratio concepts (firmware arith_ratio).
 *  - Projects ONLY strictly sound, completely accounted-for structures:
 *      Law D: Clock-interval rate  (rate * (t_end - t_start))
 *      Law C: Paired line-item sum ((c0 * p0) + (c1 * p1) + ...)
 *      Law B: Dimensional-cancellation rate/container chain (q0 * q1 * ...)
 *      Law A: Multi-step state ledger ((q0 +/- q1 +/- ...) [* unit_price])
 *  - Every emitted expression is evaluated through witnessed APPLY operations. */
static int try_narrative_math(State *st, const LpForwardRequest *req, MathProgram *p){
    const Firmware *fw = st ? st->fw : NULL;
    if (!st || !fw || !req || !req->prompt_text || st->witness_scoped || !st->pg || !st->rd) return 0;
    if (!st->lexical.np || lp_id_eq(&st->lexical.sense, &(lp_id){{0}})) return 0;
    if (!fw->narith_sub && !fw->narith_add && !fw->narith_mul) return 0;
    if (st->nocc < 6 || envelope_hit(st)) return 0;

    unsigned max_sent = 0;
    for (int i = 0; i < st->nocc; i++) if (st->sentence[i] > max_sent) max_sent = st->sentence[i];
    if (max_sent == 0) return 0;

    const lp_highway *hw = lp_highway_map(NULL);
    int q_start = -1, q_has_int = 0, q_comp_seen = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->sentence[i] != max_sent || !st->composed[i]) continue;
        if (q_start < 0) q_start = i;
        if (apply_has_upos(st, i, LP_UPOS_SLOT_ADV) || apply_has_upos(st, i, LP_UPOS_SLOT_PRON)) {
            q_has_int = 1;
            break;
        }
        if (++q_comp_seen > 6) break;
    }
    if (!q_has_int || q_start < 0) return 0;

    typedef struct {
        int occ;
        unsigned sent;
        char num[32];
        int is_currency;
        int is_written;
        int unit_occs[4];
        int n_unit;
        int denom_occs[4];
        int n_denom;
        int bare_each;
        int verb_kind;
        int verb_occ;
        int mul_subj_occ;
    } ArithQty;
    typedef struct {
        int occ;
        unsigned sent;
        int hour, min;
        lp_id meridiem;
        int has_meridiem;
    } ArithClock;

    ArithQty qtys[16]; int n_qty = 0;
    ArithClock clocks[4]; int n_clocks = 0;
    int cand_written[16]; int n_cand_written = 0;
    lp_id digit_unit_ids[16]; int n_digit_units = 0;

    for (int i = 0; i < st->nocc; i++) {
        if (occ_is_char(st, req, i, '%')) return 0; /* Unmodeled percentages fail closed */
        if (occ_is_char(st, req, i, '/') && i > 0 && i + 1 < st->nocc) {
            char b1[32], b2[32];
            if (occ_is_number(st, req, i - 1, b1, sizeof b1) && occ_is_number(st, req, i + 1, b2, sizeof b2))
                return 0; /* Unmodeled fractions fail closed */
        }
        char nb[32];
        int is_num = occ_is_number(st, req, i, nb, sizeof nb);
        /* Leading decimal ".5" where '.' immediately precedes digits with no space */
        if (!is_num && occ_is_char(st, req, i, '.') && i + 1 < st->nocc &&
            st->occ_off[i] + 1 == st->occ_off[i + 1] && occ_is_number(st, req, i + 1, nb, sizeof nb) &&
            !strchr(nb, '.')) {
            char db[32];
            if (snprintf(db, sizeof db, "0.%s", nb) < (int)sizeof db) {
                strcpy(nb, db);
                i++;
                is_num = 1;
            }
        }
        if (is_num) {
            /* Clock time H:MM (no intervening whitespace) vs ratio a:b */
            if (i + 2 < st->nocc && occ_is_char(st, req, i + 1, ':') &&
                st->occ_off[i] + st->occ_len[i] == st->occ_off[i + 1] &&
                st->occ_off[i + 1] + 1 == st->occ_off[i + 2]) {
                char mb[32];
                if (!strchr(nb, '.') && occ_is_number(st, req, i + 2, mb, sizeof mb) &&
                    !strchr(mb, '.') && strlen(mb) == 2) {
                    int hh = atoi(nb), mm = atoi(mb);
                    if (hh >= 0 && hh <= 24 && mm >= 0 && mm < 60 && n_clocks < 4) {
                        ArithClock cl = { .occ = i, .sent = st->sentence[i], .hour = hh, .min = mm };
                        int nxt = i + 3;
                        while (nxt < st->nocc && st->sentence[nxt] == st->sentence[i] && occ_is_ws(st, req, nxt)) nxt++;
                        if (nxt < st->nocc && st->sentence[nxt] == st->sentence[i] &&
                            st->composed[nxt] && st->occ_len[nxt] == 2) {
                            cl.meridiem = st->has_occ_lower[nxt] ? st->occ_lower[nxt] : st->occ[nxt];
                            cl.has_meridiem = 1;
                        }
                        clocks[n_clocks++] = cl;
                        i += 2;
                        continue;
                    }
                }
                return 0; /* Unmodeled ratio a:b fails closed */
            }
            if (st->sentence[i] == max_sent) return 0; /* Extra numeric constraint in question fails closed */
            if (n_qty >= 16) return 0;
            int prev = i - 1;
            while (prev >= 0 && st->sentence[prev] == st->sentence[i] && occ_is_ws(st, req, prev)) prev--;
            ArithQty q = { .occ = i, .sent = st->sentence[i], .is_currency = occ_is_currency_sym(st, req, prev),
                           .verb_occ = -1, .mul_subj_occ = -1 };
            strcpy(q.num, nb);
            qtys[n_qty++] = q;
            continue;
        }
        if (st->composed[i] && st->occ_len[i] >= 2 && apply_dom_upos(st, hw, i, LP_UPOS_SLOT_NUM)) {
            /* Compound hyphenated numeral ("two-thirds", "twenty-five") fails closed */
            if ((i > 0 && occ_is_char(st, req, i - 1, '-')) ||
                (i + 1 < st->nocc && occ_is_char(st, req, i + 1, '-'))) return 0;
            /* A NUM token immediately following a digit ("3 dozen") is a unit noun, not a separate quantity.
             * Record its ID so later rate phrases ("per dozen") keep it as a unit rather than a numeral. */
            int prev = i - 1;
            while (prev >= 0 && st->sentence[prev] == st->sentence[i] && occ_is_ws(st, req, prev)) prev--;
            lp_id wid_lo = st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i];
            if (prev >= 0 && n_qty > 0 && qtys[n_qty - 1].occ == prev) {
                if (n_digit_units < 16) digit_unit_ids[n_digit_units++] = wid_lo;
                continue;
            }
            int reused_unit = 0;
            for (int du = 0; du < n_digit_units && !reused_unit; du++)
                if (lp_id_eq(&digit_unit_ids[du], &wid_lo)) reused_unit = 1;
            if (reused_unit && prev >= 0 && apply_is_rate_marker(st, hw, prev)) continue;
            if (st->sentence[i] == max_sent) return 0; /* Written number inside question ("in the two days") fails closed */
            /* Adjacent written numerals ("twenty five") fail closed */
            if (n_cand_written > 0 && prev == cand_written[n_cand_written - 1]) return 0;
            if (n_cand_written >= 16) return 0;
            cand_written[n_cand_written++] = i;
        }
    }

    if (n_qty == 0 && n_cand_written == 0) return 0;
    if (n_qty + n_cand_written < 2 && n_clocks != 2) return 0;

    /* Collect premise verbs, unit/denom/question nouns, written-number candidates,
     * and ratio candidates for ONE batched UD lemma + CILI sense resolution. */
    lp_id vkeys[160]; int vocc[160]; int nv = 0;
    for (int i = 0; i < st->nocc && nv + 2 <= 160; i++) {
        if (!st->composed[i]) continue;
        int keep = 0;
        if (i < q_start) {
            if (!apply_dom_upos(st, hw, i, LP_UPOS_SLOT_AUX) &&
                (apply_has_upos(st, i, LP_UPOS_SLOT_VERB) || apply_has_upos(st, i, LP_UPOS_SLOT_NOUN) ||
                 apply_has_upos(st, i, LP_UPOS_SLOT_NUM) || apply_has_upos(st, i, LP_UPOS_SLOT_ADV) ||
                 apply_has_upos(st, i, LP_UPOS_SLOT_ADJ)))
                keep = 1;
        } else {
            if (apply_has_upos(st, i, LP_UPOS_SLOT_NOUN) || apply_has_upos(st, i, LP_UPOS_SLOT_VERB) ||
                apply_has_upos(st, i, LP_UPOS_SLOT_PROPN))
                keep = 1;
        }
        if (!keep) continue;
        vkeys[nv] = st->occ[i]; vocc[nv++] = i;
        if (st->has_occ_lower[i] && !lp_id_eq(&st->occ_lower[i], &st->occ[i])) {
            vkeys[nv] = st->occ_lower[i]; vocc[nv++] = i;
        }
    }
    if (!nv || !require_probes(st, 1)) return 0;

    lp_id all_forms[384]; int all_occ[384]; int nf = 0;
    for (int i = 0; i < nv && nf < 384; i++) { all_forms[nf] = vkeys[i]; all_occ[nf++] = vocc[i]; }
    if (fw->nframe >= FB_LEMMA + 1 && !lp_id_eq(&fw->id.frame[FB_LEMMA], &(lp_id){{0}})) {
        int nl = 0;
        const lp_id *wscope = NULL; int nwscope = 0, is_scoped = 0;
        lp_morph_scope(st, &wscope, &nwscope, &is_scoped);
        Hold *lh = holds_relations_scoped(st->pg, vkeys, nv, &fw->id.frame[FB_LEMMA],
                                          wscope, nwscope, is_scoped, &nl);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nl;
        for (int r = 0; r < nl && nf < 384; r++) {
            int s = lh[r].src;
            if (s < 0 || s >= nv || !lh[r].claim || !lh[r].stood || !(lh[r].r.rating > LP_GLICKO_RATING)) continue;
            lp_path lp = lp_path_of(lh[r].path, (size_t)lh[r].path_len);
            if (lp.n != 3) continue;
            lp_id p0 = lp_path_id(lp, 0), p1 = lp_path_id(lp, 1), p2 = lp_path_id(lp, 2);
            if (!lp_id_eq(&p0, &vkeys[s]) || !lp_id_eq(&p1, &fw->id.frame[FB_LEMMA])) continue;
            int dup = 0;
            for (int k = 0; k < nf && !dup; k++) dup = (all_occ[k] == vocc[s] && lp_id_eq(&all_forms[k], &p2));
            if (!dup) { all_forms[nf] = p2; all_occ[nf++] = vocc[s]; }
        }
        holds_free(lh, nl);
    }

    if (!require_probes(st, 1)) return 0;
    enum { AR_NONE = 0, AR_SUB = 1, AR_ADD = 2, AR_MUL = 3 };
    uint8_t *verb_bits = lp_zalloc((size_t)st->nocc);
    uint8_t *verb_cls = lp_zalloc((size_t)st->nocc);
    uint8_t *is_curr_w = lp_zalloc((size_t)st->nocc);
    uint8_t *is_freq_w = lp_zalloc((size_t)st->nocc);
    uint8_t *is_hour_w = lp_zalloc((size_t)st->nocc);
    int has_ratio_op = 0, has_neg_arith = 0;

    lp_id num_cids[64]; lp_id num_c_lang[64]; int num_c_occ[64]; int n_num_c = 0;
    lp_id lang_ids[32]; int lang_cnt[32]; int n_langs = 0;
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
            lp_id p0 = lp_path_id(sp, 0), p1 = lp_path_id(sp, 1);
            if (!lp_id_eq(&p0, &all_forms[s]) || !lp_id_eq(&p1, &st->lexical.sense)) continue;
            senses[ns] = lp_path_id(sp, 2); s_occ[ns++] = all_occ[s];
        }
        if (ns > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, senses, (size_t)ns);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
            lp_id *sparts = lp_alloc((size_t)st->lexical.np * sizeof *sparts);
            for (int i = 0; i < ns; i++) {
                if (reader_parts(st->rd, &senses[i], sparts, (size_t)st->lexical.np) != (size_t)st->lexical.np) continue;
                lp_id lid = sparts[st->lexical.lang];
                lp_id cid = sparts[st->lexical.concept];
                int o = s_occ[i];
                int li = -1;
                for (int j = 0; j < n_langs && li < 0; j++) if (lp_id_eq(&lang_ids[j], &lid)) li = j;
                if (li < 0 && n_langs < 32) { li = n_langs; lang_ids[n_langs] = lid; lang_cnt[n_langs++] = 0; }
                if (li >= 0) lang_cnt[li]++;
                if (o < q_start && !apply_dom_upos(st, hw, o, LP_UPOS_SLOT_AUX) && apply_has_upos(st, o, LP_UPOS_SLOT_VERB)) {
                    uint8_t mb = 0;
                    for (int j = 0; j < fw->narith_sub; j++) if (lp_id_eq(&cid, &fw->arith_sub_id[j])) { mb |= 1u; break; }
                    for (int j = 0; j < fw->narith_add; j++) if (lp_id_eq(&cid, &fw->arith_add_id[j])) { mb |= 2u; break; }
                    for (int j = 0; j < fw->narith_mul; j++) if (lp_id_eq(&cid, &fw->arith_mul_id[j])) { mb |= 4u; break; }
                    if (mb) {
                        if (st->polarity[o] < 0) has_neg_arith = 1;
                        else verb_bits[o] |= mb;
                    }
                }
                for (int j = 0; j < fw->narith_currency; j++)
                    if (lp_id_eq(&cid, &fw->arith_currency_id[j])) is_curr_w[o] = 1;
                for (int j = 0; j < fw->narith_freq; j++)
                    if (lp_id_eq(&cid, &fw->arith_freq_id[j])) is_freq_w[o] = 1;
                for (int j = 0; j < fw->narith_hour; j++)
                    if (lp_id_eq(&cid, &fw->arith_hour_id[j])) is_hour_w[o] = 1;
                /* Scope the ratio veto to the occurrence's reading. A written
                 * NUM may also name a multiplicative adverb. It is usable only
                 * if the cardinal peer check below proves a unique value. */
                int cardinal = 0;
                for (int w = 0; w < n_cand_written; w++)
                    if (cand_written[w] == o) { cardinal = 1; break; }
                if (o < q_start && !cardinal) {
                    for (int j = 0; j < fw->narith_ratio; j++)
                        if (lp_id_eq(&cid, &fw->arith_ratio_id[j])) has_ratio_op = 1;
                }
                if (cardinal && n_num_c < 64) {
                    int dup = 0;
                    for (int c = 0; c < n_num_c && !dup; c++)
                        dup = (num_c_occ[c] == o && lp_id_eq(&num_cids[c], &cid) && lp_id_eq(&num_c_lang[c], &lid));
                    if (!dup) { num_cids[n_num_c] = cid; num_c_lang[n_num_c] = lid; num_c_occ[n_num_c++] = o; }
                }
            }
            lp_free(sparts);
        }
        lp_free(s_occ); lp_free(senses);
    }
    holds_free(hs, nhs);

    lp_id dom_lang = {{0}};
    {
        int best_lc = 0;
        for (int j = 0; j < n_langs; j++) {
            if (lang_cnt[j] > best_lc) { best_lc = lang_cnt[j]; dom_lang = lang_ids[j]; }
        }
    }

    /* A verb whose CILI synsets attest BOTH addition and subtraction (e.g.
     * stative "have" sharing both "eat/have" and "get/have") is sign-ambiguous
     * and stays neutral (AR_NONE) rather than forcing a transfer sign. */
    for (int i = 0; i < q_start; i++) {
        uint8_t b = verb_bits[i];
        if (b & 4u) verb_cls[i] = AR_MUL;
        else if ((b & 3u) == 1u) verb_cls[i] = AR_SUB;
        else if ((b & 3u) == 2u) verb_cls[i] = AR_ADD;
    }
    lp_free(verb_bits);

    if (has_ratio_op || has_neg_arith) {
        if (st->trace_out) fprintf(st->trace_out,"QUANTITY   ratio=%d negated=%d\n",has_ratio_op,has_neg_arith);
        lp_free(verb_cls); lp_free(is_curr_w); lp_free(is_freq_w); lp_free(is_hour_w);
        return 0;
    }

    /* Resolve written cardinal numerals via language-scoped CILI synset digit-peer
     * equivalence (1 batched probe). Filter peers to the prompt's detected language
     * (so cross-lingual OMW homographs like French "four"=oven or foreign numeral
     * noise never collide with cardinal peers), with a strict fail-closed gate if
     * any NUM-tagged premise word fails to resolve uniquely. */
    if (n_cand_written > 0) {
        if (n_num_c == 0 || !require_probes(st, 1)) {
            lp_free(verb_cls); lp_free(is_curr_w); lp_free(is_freq_w); lp_free(is_hour_w);
            return 0;
        }
        lp_id u_cids[64]; int nu = 0;
        for (int i = 0; i < n_num_c; i++) {
            if (!lp_id_eq(&dom_lang, &(lp_id){{0}}) && !lp_id_eq(&num_c_lang[i], &dom_lang)) continue;
            int dup = 0;
            for (int j = 0; j < nu && !dup; j++) dup = lp_id_eq(&u_cids[j], &num_cids[i]);
            if (!dup) u_cids[nu++] = num_cids[i];
        }
        if (nu == 0) {
            for (int i = 0; i < n_num_c; i++) {
                int dup = 0;
                for (int j = 0; j < nu && !dup; j++) dup = lp_id_eq(&u_cids[j], &num_cids[i]);
                if (!dup) u_cids[nu++] = num_cids[i];
            }
        }
        int nhc = 0;
        Hold *hc = holds_any(st->pg, u_cids, nu, &nhc);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nhc;
        Cardinal u_digit[64]; int u_ambig[64];
        memset(u_digit, 0, sizeof u_digit);
        memset(u_ambig, 0, sizeof u_ambig);
        /* Also keep language-agnostic vote fallback in case a target language lacks digit lemmas. */
        Cardinal u_fb_digit[64]; int u_fb_votes[64]; int u_fb_tie[64];
        memset(u_fb_digit, 0, sizeof u_fb_digit);
        memset(u_fb_votes, 0, sizeof u_fb_votes);
        memset(u_fb_tie, 0, sizeof u_fb_tie);
        lp_id *peer_ids = nhc > 0 ? lp_alloc((size_t)nhc * sizeof *peer_ids) : NULL;
        int *peer_ci = nhc > 0 ? lp_alloc((size_t)nhc * sizeof *peer_ci) : NULL;
        int np_ids = 0;
        for (int r = 0; r < nhc; r++) {
            lp_path hp = lp_path_of(hc[r].path, (size_t)hc[r].path_len);
            if ((int)hp.n != st->lexical.np) continue;
            lp_id c_id = lp_path_id(hp, (size_t)st->lexical.concept);
            int ci = -1;
            for (int j = 0; j < nu && ci < 0; j++) if (lp_id_eq(&u_cids[j], &c_id)) ci = j;
            if (ci < 0) continue;
            lp_id p_lang = lp_path_id(hp, (size_t)st->lexical.lang);
            int in_lang = !lp_id_eq(&dom_lang, &(lp_id){{0}}) && lp_id_eq(&p_lang, &dom_lang);
            lp_id w_id = lp_path_id(hp, 0);
            int32_t cp = lp_tier0_codepoint(T0, &w_id);
            if (cp >= 0) {
                int digit = lp_handle_digit(&w_id);
                if (digit >= 0) {
                    Cardinal value = { .d = { (uint8_t)digit }, .n = 1 };
                    if (in_lang) record_cardinal(&u_digit[ci], &u_ambig[ci], value);
                    if (!u_fb_digit[ci].n || same_cardinal(u_fb_digit[ci], value)) {
                        u_fb_digit[ci] = value; u_fb_votes[ci]++;
                    } else if (u_fb_votes[ci] == 1) {
                        u_fb_tie[ci] = 1;
                    }
                }
                continue;
            }
            if (!in_lang) continue;
            int dup = 0;
            for (int k = 0; k < np_ids && !dup; k++) dup = (peer_ci[k] == ci && lp_id_eq(&peer_ids[k], &w_id));
            if (!dup && np_ids < nhc) { peer_ids[np_ids] = w_id; peer_ci[np_ids++] = ci; }
        }
        holds_free(hc, nhc);
        if (np_ids > 0) {
            uint64_t r0 = reader_trips(st->rd);
            lp_handle_prefetch(st->rd, peer_ids, (size_t)np_ids);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
            Ids scalars = {0};
            for (int k = 0; k < np_ids; k++) {
                int ci = peer_ci[k];
                Cardinal value = {0};
                if (!lp_handle_scalars(st->rd, &peer_ids[k], sizeof value.d, &scalars)) continue;
                for (size_t j = 0; j < scalars.n; j++) {
                    int digit = lp_handle_digit(&scalars.v[j]);
                    if (digit < 0) break;
                    value.d[value.n++] = (uint8_t)digit;
                }
                if (value.n == scalars.n) record_cardinal(&u_digit[ci], &u_ambig[ci], value);
            }
            lp_vec_free(&scalars);
        }
        lp_free(peer_ci); lp_free(peer_ids);
        for (int ci = 0; ci < nu; ci++) {
            if (!u_digit[ci].n && u_fb_digit[ci].n && !u_fb_tie[ci]) u_digit[ci] = u_fb_digit[ci];
        }
        for (int w = 0; w < n_cand_written; w++) {
            int o = cand_written[w];
            Cardinal val = {0}; int amb = 0;
            for (int i = 0; i < n_num_c; i++) {
                if (num_c_occ[i] != o) continue;
                if (!lp_id_eq(&dom_lang, &(lp_id){{0}}) && !lp_id_eq(&num_c_lang[i], &dom_lang)) continue;
                int ci = -1;
                for (int j = 0; j < nu && ci < 0; j++) if (lp_id_eq(&u_cids[j], &num_cids[i])) ci = j;
                if (ci < 0 || !u_digit[ci].n) continue;
                if (u_ambig[ci]) { amb = 1; break; }
                record_cardinal(&val, &amb, u_digit[ci]);
                if (amb) break;
            }
            if (!val.n || amb || n_qty >= 16) {
                if (st->trace_out) fprintf(st->trace_out,
                    "CARDINAL   occurrence=%d digits=%zu ambiguous=%d quantities=%d\n", o, (size_t)val.n, amb, n_qty);
                lp_free(verb_cls); lp_free(is_curr_w); lp_free(is_freq_w); lp_free(is_hour_w);
                return 0;
            }
            ArithQty q = { .occ = o, .sent = st->sentence[o], .is_written = 1, .verb_occ = -1, .mul_subj_occ = -1 };
            for (size_t j = 0; j < val.n; j++) q.num[j] = (char)('0' + val.d[j]);
            qtys[n_qty++] = q;
        }
    }

    /* Sort merged quantities by token order. */
    for (int a = 1; a < n_qty; a++) {
        ArithQty tmp = qtys[a]; int b = a - 1;
        while (b >= 0 && qtys[b].occ > tmp.occ) { qtys[b + 1] = qtys[b]; b--; }
        qtys[b + 1] = tmp;
    }

    if (n_qty < 1 || (n_qty < 2 && n_clocks != 2)) {
        lp_free(verb_cls); lp_free(is_curr_w); lp_free(is_freq_w); lp_free(is_hour_w);
        return 0;
    }

    /* Parse unit NPs, rate denominators, and governing verbs for each quantity. */
    for (int k = 0; k < n_qty; k++) {
        int lim = (k + 1 < n_qty && qtys[k + 1].sent == qtys[k].sent) ? qtys[k + 1].occ : q_start;
        int i = qtys[k].occ + 1;
        if (!qtys[k].is_currency) {
            while (i < lim && st->sentence[i] == qtys[k].sent) {
                if (occ_is_ws(st, req, i)) { i++; continue; }
                if (apply_is_clause_stop(st, req, i) || apply_is_rate_marker(st, hw, i)) break;
                if (apply_is_unit_noun(st, hw, i)) {
                    if (qtys[k].n_unit < 4) qtys[k].unit_occs[qtys[k].n_unit++] = i;
                    i++;
                    continue;
                }
                if (qtys[k].n_unit == 0 && (apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADJ) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADV))) {
                    i++; continue;
                }
                break;
            }
        }
        /* Skip whitespace to check for rate marker (DET/ADP) immediately following unit NP (or currency literal). */
        while (i < lim && st->sentence[i] == qtys[k].sent && occ_is_ws(st, req, i)) i++;
        if (i < lim && st->sentence[i] == qtys[k].sent && apply_is_rate_marker(st, hw, i)) {
            int marker_is_det = apply_dom_upos(st, hw, i, LP_UPOS_SLOT_DET) || apply_has_upos(st, i, LP_UPOS_SLOT_DET);
            i++;
            while (i < lim && st->sentence[i] == qtys[k].sent) {
                if (occ_is_ws(st, req, i)) { i++; continue; }
                if (apply_is_clause_stop(st, req, i)) break;
                if (apply_is_unit_noun(st, hw, i)) {
                    if (qtys[k].n_denom < 4) qtys[k].denom_occs[qtys[k].n_denom++] = i;
                    i++;
                    continue;
                }
                if (qtys[k].n_denom == 0 && (apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADJ) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_ADV))) {
                    i++; continue;
                }
                break;
            }
            if (qtys[k].n_denom == 0 && qtys[k].is_currency && marker_is_det) qtys[k].bare_each = 1;
        }
        /* Find nearest governing arithmetic verb in the same sentence after the previous quantity. */
        int floor_occ = (k > 0 && qtys[k - 1].sent == qtys[k].sent) ? qtys[k - 1].occ + 1 : 0;
        for (int v = qtys[k].occ - 1; v >= floor_occ && st->sentence[v] == qtys[k].sent; v--) {
            if (verb_cls[v] != AR_NONE) {
                qtys[k].verb_kind = verb_cls[v];
                qtys[k].verb_occ = v;
                break;
            }
        }
        if (qtys[k].verb_kind == AR_MUL && qtys[k].verb_occ > 0) {
            for (int s = qtys[k].verb_occ - 1; s >= 0 && st->sentence[s] == qtys[k].sent; s--) {
                if (apply_is_unit_noun(st, hw, s)) { qtys[k].mul_subj_occ = s; break; }
            }
        }
    }

    int q_asks_currency = 0;
    for (int i = q_start; i < st->nocc; i++) {
        if (is_curr_w[i] || occ_is_currency_sym(st, req, i)) { q_asks_currency = 1; break; }
    }

    char expr[512] = "";

    if (st->trace_out) for (int j = 0; j < n_qty; j++)
        fprintf(st->trace_out,"QUANTITY   occurrence=%d unit_count=%d verb=%d kind=%d currency=%d\n",
                qtys[j].occ, qtys[j].n_unit, qtys[j].verb_occ, qtys[j].verb_kind, qtys[j].is_currency);
    /* Law D: Clock-interval rate (1 hourly premise rate + 2 same-meridiem question clocks). */
    if (!expr[0] && n_qty == 1 && n_clocks == 2 && !qtys[0].is_currency && qtys[0].n_unit > 0 &&
        clocks[0].sent == max_sent && clocks[1].sent == max_sent &&
        clocks[0].has_meridiem == clocks[1].has_meridiem &&
        (!clocks[0].has_meridiem || lp_id_eq(&clocks[0].meridiem, &clocks[1].meridiem))) {
        int has_hr = 0;
        for (int d = 0; d < qtys[0].n_denom && !has_hr; d++) if (is_hour_w[qtys[0].denom_occs[d]]) has_hr = 1;
        int t0 = clocks[0].hour * 60 + clocks[0].min;
        int t1 = clocks[1].hour * 60 + clocks[1].min;
        if (has_hr && t1 > t0 && apply_np_in_question(st, all_forms, all_occ, nf, qtys[0].unit_occs, qtys[0].n_unit, q_start)) {
            int dm = t1 - t0;
            if (dm % 60 == 0) snprintf(expr, sizeof expr, "%s * (%d - %d)", qtys[0].num, clocks[1].hour, clocks[0].hour);
            else snprintf(expr, sizeof expr, "%s * (%d / 60)", qtys[0].num, dm);
        }
    }

    /* Law C: Paired line-item purchase sum ((c0 * p0) + (c1 * p1) + ...). */
    if (!expr[0] && n_clocks == 0 && n_qty >= 4 && (n_qty % 2) == 0 && q_asks_currency) {
        int all_paired = 1;
        for (int j = 0; j < n_qty && all_paired; j += 2) {
            const ArithQty *cq = &qtys[j], *pq = &qtys[j + 1];
            if (cq->is_currency || cq->n_unit == 0 || !pq->is_currency) { all_paired = 0; break; }
            int unit_ok = pq->bare_each ||
                          (pq->n_denom > 0 && apply_np_intersects(st, all_forms, all_occ, nf,
                                                                  cq->unit_occs, cq->n_unit,
                                                                  pq->denom_occs, pq->n_denom));
            if (!unit_ok) all_paired = 0;
        }
        if (all_paired) {
            size_t pos = 0;
            for (int j = 0; j < n_qty; j += 2) {
                pos += (size_t)snprintf(expr + pos, sizeof expr - pos, "%s(%s * %s)",
                                        j ? " + " : "", qtys[j].num, qtys[j + 1].num);
                if (pos + 24 >= sizeof expr) { expr[0] = 0; break; }
            }
        }
    }

    /* Law B: Dimensional-cancellation multiplicative rate / container chain (q0 * q1 * ...). */
    if (!expr[0] && n_clocks == 0 && n_qty >= 2 && !q_asks_currency) {
        int clean_mul = 1;
        int num_idx[16], n_num = 0;
        int den_occ[16][4], den_cnt[16], n_den = 0;
        for (int k = 0; k < n_qty && clean_mul; k++) {
            if (qtys[k].is_currency || qtys[k].verb_kind == AR_SUB) {
                clean_mul = 0; break;
            }
            int dimless = 0;
            for (int u = 0; u < qtys[k].n_unit && !dimless; u++) if (is_freq_w[qtys[k].unit_occs[u]]) dimless = 1;
            if (!dimless) {
                if (qtys[k].n_unit == 0) { clean_mul = 0; break; }
                num_idx[n_num++] = k;
            }
            if (qtys[k].n_denom > 0) {
                for (int d = 0; d < qtys[k].n_denom; d++) den_occ[n_den][d] = qtys[k].denom_occs[d];
                den_cnt[n_den++] = qtys[k].n_denom;
            } else if (qtys[k].verb_kind == AR_MUL && qtys[k].mul_subj_occ >= 0) {
                den_occ[n_den][0] = qtys[k].mul_subj_occ;
                den_cnt[n_den++] = 1;
            }
        }
        if (clean_mul && n_den > 0 && n_num > 0) {
            uint8_t num_used[16] = {0}, den_used[16] = {0};
            int canceled = 0;
            for (int a = 0; a < n_num; a++) {
                int k = num_idx[a];
                for (int b = 0; b < n_den; b++) {
                    if (den_used[b]) continue;
                    if (apply_np_intersects(st, all_forms, all_occ, nf,
                                            qtys[k].unit_occs, qtys[k].n_unit, den_occ[b], den_cnt[b])) {
                        num_used[a] = 1; den_used[b] = 1; canceled++;
                        break;
                    }
                }
            }
            int rem_num = -1, rem_num_cnt = 0;
            for (int a = 0; a < n_num; a++) if (!num_used[a]) { rem_num = num_idx[a]; rem_num_cnt++; }
            int rem_den_ok = 1;
            for (int b = 0; b < n_den && rem_den_ok; b++) {
                if (!den_used[b] && !apply_np_in_question(st, all_forms, all_occ, nf, den_occ[b], den_cnt[b], q_start))
                    rem_den_ok = 0;
            }
            if (canceled > 0 && rem_num_cnt == 1 && rem_den_ok &&
                apply_np_in_question(st, all_forms, all_occ, nf, qtys[rem_num].unit_occs, qtys[rem_num].n_unit, q_start)) {
                size_t pos = 0;
                for (int k = 0; k < n_qty; k++) {
                    pos += (size_t)snprintf(expr + pos, sizeof expr - pos, "%s%s", k ? " * " : "", qtys[k].num);
                    if (pos + 16 >= sizeof expr) { expr[0] = 0; break; }
                }
            }
        }
    }

    /* Law A: Multi-step state ledger ((q0 +/- q1 +/- ...) [* terminal_unit_price]). */
    if (!expr[0] && n_clocks == 0 && n_qty >= 2) {
        int has_tail_price = 0;
        if (n_qty >= 3 && q_asks_currency && qtys[n_qty - 1].is_currency && !qtys[0].is_currency &&
            qtys[n_qty - 1].verb_kind != AR_NONE) {
            const ArithQty *tp = &qtys[n_qty - 1];
            if (tp->bare_each ||
                (tp->n_denom > 0 && qtys[0].n_unit > 0 &&
                 apply_np_intersects(st, all_forms, all_occ, nf, qtys[0].unit_occs, qtys[0].n_unit,
                                     tp->denom_occs, tp->n_denom)))
                has_tail_price = 1;
        }
        int n_ledger = has_tail_price ? n_qty - 1 : n_qty;
        int ledger_ok = (n_ledger >= 2);
        if (qtys[0].verb_kind == AR_SUB) ledger_ok = 0;
        if (!has_tail_price && q_asks_currency && !qtys[0].is_currency) ledger_ok = 0;
        for (int j = 1; j < n_ledger && ledger_ok; j++) {
            if (qtys[j].is_currency != qtys[0].is_currency) { ledger_ok = 0; break; }
            if (qtys[j].verb_kind != AR_SUB && qtys[j].verb_kind != AR_ADD) { ledger_ok = 0; break; }
            if (qtys[j].n_unit > 0 && qtys[0].n_unit > 0 &&
                !apply_np_intersects(st, all_forms, all_occ, nf, qtys[0].unit_occs, qtys[0].n_unit,
                                     qtys[j].unit_occs, qtys[j].n_unit)) {
                ledger_ok = 0; break;
            }
        }
        if (ledger_ok && !has_tail_price) {
            int target_ok = 0;
            if (qtys[0].n_unit > 0 && apply_np_in_question(st, all_forms, all_occ, nf, qtys[0].unit_occs, qtys[0].n_unit, q_start))
                target_ok = 1;
            if (!target_ok) {
                int subj_occ = -1;
                for (int i = 0; i < qtys[0].occ; i++) {
                    if (st->composed[i] && (apply_has_upos(st, i, LP_UPOS_SLOT_PROPN) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_NOUN))) {
                        subj_occ = i; break;
                    }
                }
                if (subj_occ >= 0) {
                    for (int i = q_start; i < st->nocc && !target_ok; i++)
                        if (st->composed[i] && apply_shares_lemma(st, all_forms, all_occ, nf, subj_occ, i)) target_ok = 1;
                }
            }
            if (!target_ok) ledger_ok = 0;
        }
        if (ledger_ok) {
            size_t pos = 0;
            if (has_tail_price) expr[pos++] = '(';
            pos += (size_t)snprintf(expr + pos, sizeof expr - pos, "%s", qtys[0].num);
            for (int j = 1; j < n_ledger; j++) {
                pos += (size_t)snprintf(expr + pos, sizeof expr - pos, " %c %s",
                                        qtys[j].verb_kind == AR_SUB ? '-' : '+', qtys[j].num);
                if (pos + 24 >= sizeof expr) { expr[0] = 0; break; }
            }
            if (expr[0] && has_tail_price)
                snprintf(expr + pos, sizeof expr - pos, ") * %s", qtys[n_qty - 1].num);
        }
    }

    lp_free(verb_cls); lp_free(is_curr_w); lp_free(is_freq_w); lp_free(is_hour_w);
    if (!expr[0]) return 0;

    memset(p, 0, sizeof *p);
    int ok = math_compile_expression(p, expr);
    return ok && p->count >= 2 && p->nodes[p->result].notation != NULL;
}

int lp_program_apply_eval_expr(const InternalFirmware *image, State *st, const LpForwardRequest *req,
                               const char *expr, char *result_out, size_t result_cap,
                               double *conf_out, Ids *op_claims_out, const char **reason_out){
    if (reason_out) *reason_out = NULL;
    if (conf_out) *conf_out = 0.0;
    if (!image || !st || !req || !expr || !*expr || !result_out || result_cap < 2) return 0;
    MathProgram *p = lp_alloc(sizeof *p);
    int parsed = math_compile_expression(p, expr);
    if (!parsed || p->count < 2 || !p->nodes[p->result].notation) {
        lp_free(p);
        return 0;
    }
    int ok = 0;
    const char *reason = NULL;
    lp_id spelling, definition;
    char err[512];
    lp_idmap *claims = lp_idmap_new();
    const char *not_rel = st->fw->operation_notation[0] ? st->fw->operation_notation : image->notation;
    const char *def_rel = st->fw->operation_definition[0] ? st->fw->operation_definition : image->definition;
    if (!not_rel[0] || !def_rel[0] ||
        firmware_relation_id(st->c, st->fw->path, not_rel, &spelling, err, sizeof err) ||
        firmware_relation_id(st->c, st->fw->path, def_rel, &definition, err, sizeof err)) {
        reason = "abstained: operation binding unavailable in loaded recipes";
        if (st->trace_out) fputs(err, st->trace_out);
        goto done;
    }
    for (int i = 0; i < p->count; i++) {
        const MathNode *node = p->nodes + i;
        if (!node->notation) continue;
        MathBinding b = math_binding(st->c, node, spelling, definition);
        lp_id a[] = { b.symbol, spelling, b.token }, d[] = { b.symbol, definition, b.label };
        if (!head_read(st->fw, a, 3) || !head_read(st->fw, d, 3)) {
            reason = "abstained: operation outside permitted evidence"; goto done;
        }
        lp_idmap_put(claims, &b.spelling, NULL);
        lp_idmap_put(claims, &b.name, NULL);
        if (req->receipt_out) {
            char op[33], token[33], name[33];
            lp_id_hex(&b.symbol, op); lp_id_hex(&b.spelling, token); lp_id_hex(&b.name, name);
            fprintf(req->receipt_out, "{\"event\":\"operation\",\"ordinal\":%d,\"symbol\":\"%s\",\"spelling\":\"%s\",\"definition\":\"%s\",\"a\":%d,\"b\":%d}\n",
                i, op, token, name, node->a, node->b);
        }
    }
    size_t count = lp_idmap_count(claims);
    const lp_id *ids = lp_idmap_keys(claims);
    double confidence = 1.0;
    for (size_t start = 0; start < count;) {
        size_t len = count - start;
        if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
        if (!require_probes(st, 1)) { reason = "truncated: operation evidence incomplete"; goto done; }
        lp_rating *ratings = lp_alloc(len * sizeof *ratings);
        uint8_t *has = lp_alloc(len);
        standings_of_ids(st->pg, ids + start, (int)len, st->witness_scope, st->nwitness_scope, st->witness_scoped, ratings, NULL, has);
        st->trips++; st->work.db_probes++;
        for (size_t j = 0; j < len; j++) {
            if (has[j]) st->work.rows_scanned++;
            if (!has[j] || !(ratings[j].rating > LP_GLICKO_RATING))
                reason = "abstained: operation lacks affirmative testimony in scope";
            else confidence = lp_cond_series(confidence, lp_confidence(ratings + j, st->fw->k));
        }
        lp_free(ratings); lp_free(has);
        if (reason) goto done;
        start += len;
    }
    char result[MATH_RESULT] = {0};
    if (!(confidence > 0) || !math_run(p, 0, NULL, result)) {
        reason = "abstained: exact operation has no supported result";
        if (req->receipt_out && p->error) {
            fputs("{\"event\":\"operation_error\",\"reason\":", req->receipt_out);
            lp_fput_json(req->receipt_out, p->error); fputs("}\n", req->receipt_out);
        }
        goto done;
    }
    if (strlen(result) + 1 > result_cap) {
        reason = "abstained: computed value exceeds result buffer";
        goto done;
    }
    strcpy(result_out, result);
    if (conf_out) *conf_out = confidence;
    if (op_claims_out) for (size_t j = 0; j < count; j++) lp_push(op_claims_out, ids[j]);
    ok = 1;
done:
    if (reason_out) *reason_out = reason;
    lp_idmap_free(claims);
    lp_free(p);
    return ok;
}

static int horizontal_space(int32_t cp){
    return cp == ' ' || cp == '\t';
}

/* Only the math compiler consumes ASCII syntax. Keep Unicode decimal values
 * and the exact, case-sensitive sequence of unit handles separate. */
int lp_apply_number(const Ids *path, char *num, size_t cap, lp_id *unit){
    size_t i = 0, n = 0;
    bool digits = false, dot = false;
    *unit = (lp_id){{0}};
    while (i < path->n && horizontal_space(lp_tier0_codepoint(T0, &path->v[i]))) i++;
    for (; i < path->n; i++) {
        int32_t cp = lp_tier0_codepoint(T0, &path->v[i]);
        int digit = lp_handle_digit(&path->v[i]);
        if (digit >= 0) { cp = '0' + digit; digits = true; }
        else if (cp == ',' && digits && i + 1 < path->n && lp_handle_digit(&path->v[i+1]) >= 0) continue;
        else if (cp == '.' && !dot) dot = true;
        else if (n || (cp != '+' && cp != '-')) break;
        if (n + 1 >= cap) return 0;
        num[n++] = (char)cp;
    }
    if (!digits) return 0;
    num[n] = 0;
    while (i < path->n && horizontal_space(lp_tier0_codepoint(T0, &path->v[i]))) i++;
    size_t begin = i;
    for (; i < path->n; i++) {
        int32_t cp = lp_tier0_codepoint(T0, &path->v[i]);
        if (horizontal_space(cp)) break;
        if (cp <= 0 || u_isUWhiteSpace(cp)) return 0;
    }
    if (i != begin) lp_id_compose(&path->v[begin], i - begin, unit);
    while (i < path->n && horizontal_space(lp_tier0_codepoint(T0, &path->v[i]))) i++;
    return i == path->n;
}

typedef struct { char num[64]; lp_id unit; int valid; } FieldNumber;

static unsigned number_side(const Cell *c, int a, int b){
    if (!c->has_r || c->lateral_hop || !c->evidence_predicate || lp_id_eq(&c->rel, &(lp_id){{0}})) return 0;
    int left = bit_test(&c->direct_support, a), right = bit_test(&c->direct_support, b);
    return left == right ? 0u : left ? 1u : 2u;
}

/* Resolve only paired relations. One batched closure, one parse per distinct
 * value even when multiple witnesses or opposing anchors reuse that value. */
static lp_idmap *field_numbers(State *st, const Field *fd, int a, int b){
    lp_idmap *sides = lp_idmap_sized(sizeof(unsigned));
    lp_idmap *numbers = lp_idmap_sized(sizeof(FieldNumber));
    for (int i = 0; i < fd->n; i++) {
        const Cell *c = fd->c + i;
        unsigned side = number_side(c, a, b);
        if (!side) continue;
        bool fresh;
        unsigned *mask = lp_idmap_get(sides, &c->rel, &fresh);
        *mask = fresh ? side : (*mask | side);
    }
    for (int i = 0; i < fd->n; i++) {
        const Cell *c = fd->c + i;
        if (!number_side(c, a, b)) continue;
        unsigned *mask = lp_idmap_lookup(sides, &c->rel);
        if (*mask == 3u) lp_idmap_put(numbers, &c->id, NULL);
    }
    lp_idmap_free(sides);
    size_t n = lp_idmap_count(numbers);
    if (!n) return numbers;
    const lp_id *keys = lp_idmap_keys(numbers);
    uint64_t r0 = reader_trips(st->rd);
    lp_handle_prefetch(st->rd, keys, n);
    uint64_t rt = reader_trips(st->rd) - r0;
    st->trips += rt; st->work.db_probes += rt;
    Ids path = {0};
    for (size_t i = 0; i < n; i++) {
        FieldNumber *value = lp_idmap_at(numbers, i);
        value->valid = lp_handle_scalars(st->rd, keys+i, SIZE_MAX, &path) &&
                       lp_apply_number(&path, value->num, sizeof value->num, &value->unit);
    }
    lp_vec_free(&path);
    return numbers;
}

/* Post-retrieval APPLY over grounded substrate numeric properties:
 * Fires ONLY after COUPLE/EXPAND when a prompt contains two coordinated choice
 * anchors (A, B), an attested comparative adjective ([w, [Degree, Cmp]] in UD),
 * and both anchors resolve attested numeric claims on the exact same prompt-matched
 * relation and matching unit. Evaluates (val_A - val_B) via witnessed APPLY
 * arithmetic (@latex-math-notation / @openmath-symbols) and returns the winning
 * anchor with full provenance over both retrieved claims and the APPLY operator. */
FrameProjection lp_program_apply_from_field(const InternalFirmware *image, State *st,
                                            const LpForwardRequest *req, const Field *fd){
    FrameProjection out = { .ordinal = -1 };
    if (!image || !st || !req || !fd || !st->pg || !st->rd || envelope_hit(st)) return out;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!hw || fd->n < 2) return out;

    /* Require >= 2 open coordinated anchors (e.g. "A or B"). */
    double mean_r = lp_mean_composed_role(st);
    int ancs[8], nanc = 0;
    for (int i = 0; i < st->nocc && nanc < 8; i++) {
        if (st->composed[i] && bit_test(&st->open, i) && lp_is_anchor_occ(st, i, mean_r))
            ancs[nanc++] = i;
    }
    if (nanc < 2) return out;
    int a_occ = -1, b_occ = -1;
    for (int i = 0; i < nanc && a_occ < 0; i++) {
        for (int j = i + 1; j < nanc && a_occ < 0; j++) {
            if (lp_program_prompt_anchors_coordinated(st, hw, ancs[i], ancs[j])) {
                a_occ = ancs[i]; b_occ = ancs[j];
            }
        }
    }
    if (a_occ < 0 || b_occ < 0) return out;

    /* Check if prompt carries an attested UD comparative [word, [Degree, Cmp]]. */
    lp_id cwords[32]; int cocc[32]; int ncw = 0;
    for (int i = 0; i < st->nocc && ncw < 32; i++) {
        if (!st->composed[i] || i == a_occ || i == b_occ) continue;
        cwords[ncw] = st->has_occ_lower[i] ? st->occ_lower[i] : st->occ[i];
        cocc[ncw++] = i;
    }
    if (!ncw || !require_probes(st, 1)) return out;
    lp_id deg = lp_text_decompose(st->c, (const uint8_t *)"Degree", 6, NULL, NULL).id;
    lp_id cmp = lp_text_decompose(st->c, (const uint8_t *)"Cmp", 3, NULL, NULL).id;
    lp_id feat_pair[2] = { deg, cmp }, feat;
    lp_id_compose(feat_pair, 2, &feat);
    lp_id ctests[32];
    for (int i = 0; i < ncw; i++) {
        lp_id p2[2] = { cwords[i], feat };
        lp_id_compose(p2, 2, &ctests[i]);
    }
    lp_rating cr[32]; uint8_t chas[32] = {0};
    const lp_id *rscope = NULL; int nrscope = 0, is_rscoped = 0;
    lp_morph_scope(st, &rscope, &nrscope, &is_rscoped);
    standings_of_ids(st->pg, ctests, ncw, rscope, nrscope, is_rscoped, cr, NULL, chas);
    st->trips++; st->work.db_probes++;
    int cmp_occ = -1;
    for (int i = 0; i < ncw && cmp_occ < 0; i++) {
        if (chas[i] && cr[i].rating > LP_GLICKO_RATING) cmp_occ = cocc[i];
    }
    if (cmp_occ < 0) return out;

    /* Scan field for direct-evidence value cells on a shared prompt-matched relation
     * for anchor A and anchor B separately. */
    lp_idmap *numbers = field_numbers(st, fd, a_occ, b_occ);
    typedef struct { const Cell *c; const FieldNumber *value; } NumVal;
    NumVal best_a = {0}, best_b = {0};
    lp_id matched_rel = {{0}};
    double best_pair_conf = 0.0;
    for (int i = 0; i < fd->n; i++) {
        const Cell *ca = &fd->c[i];
        if (number_side(ca, a_occ, b_occ) != 1u) continue;
        const FieldNumber *a = lp_idmap_lookup(numbers, &ca->id);
        if (!a || !a->valid) continue;
        for (int j = 0; j < fd->n; j++) {
            const Cell *cb = &fd->c[j];
            if (number_side(cb, a_occ, b_occ) != 2u || !lp_id_eq(&cb->rel, &ca->rel)) continue;
            double pc = lp_cond_series(ca->evidence_conf, cb->evidence_conf);
            if (!(pc > best_pair_conf)) continue;
            const FieldNumber *b = lp_idmap_lookup(numbers, &cb->id);
            if (!b || !b->valid || !lp_id_eq(&a->unit, &b->unit)) continue;
            best_pair_conf = pc;
            matched_rel = ca->rel;
            best_a = (NumVal){ca,a};
            best_b = (NumVal){cb,b};
        }
    }
    if (!best_a.c || !best_b.c) { lp_idmap_free(numbers); return out; }

    /* Evaluate exact rational difference via witnessed APPLY arithmetic! */
    char expr[160];
    snprintf(expr, sizeof expr, "(%s) - (%s)", best_a.value->num, best_b.value->num);
    lp_idmap_free(numbers);
    char diff_str[MATH_RESULT] = {0};
    double op_conf = 0.0;
    const char *eval_reason = NULL;
    Ids op_claims = {0};
    if (!lp_program_apply_eval_expr(image, st, req, expr, diff_str, sizeof diff_str,
                                    &op_conf, &op_claims, &eval_reason)) {
        lp_vec_free(&op_claims);
        return out;
    }
    /* Nonzero sign of (val_A - val_B) decides the winner (abstain on exact tie 0). */
    int is_zero = (strcmp(diff_str, "0") == 0);
    if (is_zero) { lp_vec_free(&op_claims); return out; }
    int a_greater = (diff_str[0] != '-');
    int want_greater = (st->polarity[cmp_occ] >= 0);
    int win_occ = (a_greater == want_greater) ? a_occ : b_occ;
    if (!st->prompt_text || st->occ_off[win_occ] + st->occ_len[win_occ] > st->prompt_len) {
        lp_vec_free(&op_claims); return out;
    }

    char ans[256];
    int alen = snprintf(ans, sizeof ans, "%.*s", (int)st->occ_len[win_occ],
                        (const char *)(st->prompt_text + st->occ_off[win_occ]));
    if (alen <= 0 || (size_t)alen >= sizeof ans) { lp_vec_free(&op_claims); return out; }

    double final_conf = lp_cond_series(best_pair_conf, op_conf);
    if (!(final_conf > 0.0)) { lp_vec_free(&op_claims); return out; }
    out.active = 1;
    out.ordinal = 0;
    out.prior_length = (size_t)alen;
    out.prior_answer = strdup(ans);
    out.proposal = (Prop){
        .id = st->occ[win_occ], .chain_claim = best_a.c->claim_id,
        .kind = P_COMPUTED, .occ = win_occ, .agree = 1, .shape = INFINITY,
        .conf = final_conf, .force = final_conf
    };
    bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
    out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
    for (size_t k = 0; k < op_claims.n; k++) lp_push(&out.operation_claims, op_claims.v[k]);
    if (!lp_id_eq(&best_a.c->claim_id, &(lp_id){{0}})) lp_push(&out.operation_claims, best_a.c->claim_id);
    if (!lp_id_eq(&best_b.c->claim_id, &(lp_id){{0}})) lp_push(&out.operation_claims, best_b.c->claim_id);
    lp_vec_free(&op_claims);
    if (req->receipt_out) {
        char rh[33]; lp_id_hex(&matched_rel, rh);
        fprintf(req->receipt_out,
                "{\"event\":\"apply_field\",\"relation\":\"%s\",\"expr\":\"%s\",\"diff\":\"%s\",\"winner\":\"%s\",\"confidence\":%.6f}\n",
                rh, expr, diff_str, ans, final_conf);
    }
    return out;
}

FrameProjection lp_program_apply(const InternalFirmware *image,State *st,const LpForwardRequest *req){
    FrameProjection out={.ordinal=-1};
    if (!req->prompt_len || req->prompt_len>MATH_INPUT || memchr(req->prompt_text,0,req->prompt_len)) return out;
    char *text=lp_alloc(req->prompt_len+1);
    memcpy(text,req->prompt_text,req->prompt_len);
    text[req->prompt_len]=0;
    MathProgram *p=lp_alloc(sizeof *p);
    int parsed=math_compile_expression(p,text);
    lp_free(text);
    if (!parsed || p->count<2 || !p->nodes[p->result].notation) {
        if (!try_embedded_math_slice(st, req, p) && !try_narrative_math(st, req, p)) {
            lp_free(p); return out;
        }
    }
    out.active=1;
    lp_id spelling,definition;
    char err[512];
    lp_idmap *claims=lp_idmap_new();
    const char *not_rel = st->fw->operation_notation[0] ? st->fw->operation_notation : image->notation;
    const char *def_rel = st->fw->operation_definition[0] ? st->fw->operation_definition : image->definition;
    if (!not_rel[0] || !def_rel[0] ||
        firmware_relation_id(st->c,st->fw->path,not_rel,&spelling,err,sizeof err) ||
        firmware_relation_id(st->c,st->fw->path,def_rel,&definition,err,sizeof err)) {
        out.reason="abstained: operation binding unavailable in loaded recipes";
        if (st->trace_out) fputs(err,st->trace_out);
        goto done;
    }
    for (int i=0;i<p->count;i++) {
        const MathNode *node=p->nodes+i;
        if (!node->notation) continue;
        MathBinding b=math_binding(st->c,node,spelling,definition);
        lp_id a[]={b.symbol,spelling,b.token}, d[]={b.symbol,definition,b.label};
        if (!head_read(st->fw,a,3) || !head_read(st->fw,d,3)) {
            out.reason="abstained: operation outside permitted evidence"; goto done;
        }
        lp_idmap_put(claims,&b.spelling,NULL);
        lp_idmap_put(claims,&b.name,NULL);
        if (req->receipt_out) {
            char op[33],token[33],name[33];
            lp_id_hex(&b.symbol,op); lp_id_hex(&b.spelling,token); lp_id_hex(&b.name,name);
            fprintf(req->receipt_out,"{\"event\":\"operation\",\"ordinal\":%d,\"symbol\":\"%s\",\"spelling\":\"%s\",\"definition\":\"%s\",\"a\":%d,\"b\":%d}\n",
                i,op,token,name,node->a,node->b);
        }
    }
    size_t count=lp_idmap_count(claims);
    const lp_id *ids=lp_idmap_keys(claims);
    double confidence=1.0;
    for (size_t start=0;start<count;) {
        size_t len=count-start;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        if (!require_probes(st,1)) { out.reason="truncated: operation evidence incomplete"; goto done; }
        lp_rating *ratings=lp_alloc(len*sizeof *ratings);
        uint8_t *has=lp_alloc(len);
        standings_of_ids(st->pg,ids+start,(int)len,st->witness_scope,st->nwitness_scope,st->witness_scoped,ratings,NULL,has);
        st->trips++; st->work.db_probes++;
        for (size_t j=0;j<len;j++) {
            if (has[j]) st->work.rows_scanned++;
            if (!has[j] || !(ratings[j].rating>LP_GLICKO_RATING))
                out.reason="abstained: operation lacks affirmative testimony in scope";
            else confidence=lp_cond_series(confidence,lp_confidence(ratings+j,st->fw->k));
        }
        lp_free(ratings); lp_free(has);
        if (out.reason) goto done;
        start+=len;
    }
    char result[MATH_RESULT]={0};
    if (!(confidence>0) || !math_run(p,0,NULL,result)) {
        out.reason="abstained: exact operation has no supported result";
        if (req->receipt_out && p->error) {
            fputs("{\"event\":\"operation_error\",\"reason\":",req->receipt_out);
            lp_fput_json(req->receipt_out,p->error); fputs("}\n",req->receipt_out);
        }
        goto done;
    }
    out.prior_length=strlen(result);
    out.proposal=(Prop){.kind=P_COMPUTED,.occ=-1,.agree=1,.conf=confidence};
    if (!lp_text_id(st->c,result,out.prior_length,&out.proposal.id) || !(out.prior_answer=strdup(result))) {
        out.reason="abstained: computed value could not be represented"; goto done;
    }
    bit_union(st->pool,&out.proposal.by[CH_STRAND],&st->open);
    for (size_t j=0;j<count;j++) lp_push(&out.operation_claims,ids[j]);
done:
    lp_idmap_free(claims);
    lp_free(p);
    return out;
}
