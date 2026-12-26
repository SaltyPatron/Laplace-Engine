/* APPLY accepts only a complete closed expression (either bare or as the
 * trailing closed numeric expression of a single interrogative/imperative clause
 * with zero prior content nouns/proper nouns). Bind each instruction to its
 * witnessed spelling and definition before executing any of them.
 * The input supplies the literals, never testimony about the result. */
#include "internal_firmware.h"
#include "math/operation.h"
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

static int occ_is_uint(const State *st, const LpForwardRequest *req, int i, char *buf, size_t cap){
    size_t off = st->occ_off[i], len = st->occ_len[i];
    if (!len || off + len > req->prompt_len || len >= cap) return 0;
    for (size_t k = 0; k < len; k++) {
        unsigned char ch = req->prompt_text[off + k];
        if (ch < '0' || ch > '9') return 0;
    }
    memcpy(buf, req->prompt_text + off, len);
    buf[len] = 0;
    return 1;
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

/* CILI-grounded narrative arithmetic projection (zero hardcoded English verb
 * lists in C): activates ONLY on unscoped multi-sentence quantity questions
 * containing EXACTLY two explicit numeric quantities in the premises (so
 * underspecified controls like "Alice has some apples and gives 2" abstain at
 * zero DB cost), resolves premise action verbs via UD lemma + CILI synset
 * against firmware arith_sub / arith_add / arith_mul declarations, and emits
 * an exact rational expression verified through witnessed APPLY operations. */
static int try_narrative_math(State *st, const LpForwardRequest *req, MathProgram *p){
    const Firmware *fw = st ? st->fw : NULL;
    if (!st || !fw || !req || !req->prompt_text || st->witness_scoped || !st->pg || !st->rd) return 0;
    if (!st->lexical.np || lp_id_eq(&st->lexical.sense, &(lp_id){{0}})) return 0;
    if (!fw->narith_sub && !fw->narith_add && !fw->narith_mul) return 0;
    if (st->nocc < 6 || envelope_hit(st)) return 0;

    unsigned max_sent = 0;
    for (int i = 0; i < st->nocc; i++) if (st->sentence[i] > max_sent) max_sent = st->sentence[i];
    if (max_sent == 0) return 0; /* Require premise sentence(s) + final question sentence */

    /* Extract explicit numeric literals in premise sentences (strictly < max_sent). */
    int num_occ[8]; char num_str[8][32]; int n_nums = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->sentence[i] == max_sent) break;
        if (!st->composed[i]) continue;
        char nb[32];
        if (occ_is_uint(st, req, i, nb, sizeof nb)) {
            if (n_nums >= 8) return 0;
            num_occ[n_nums] = i;
            strcpy(num_str[n_nums], nb);
            n_nums++;
        }
    }
    if (n_nums != 2) return 0; /* Reject underspecified (0 or 1) or ambiguous (>2) quantities */

    /* Question sentence must contain an interrogative ADV/PRON near its start. */
    const lp_highway *hw = lp_highway_map(NULL);
    int q_start = -1, q_has_int = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->sentence[i] != max_sent || !st->composed[i]) continue;
        if (q_start < 0) q_start = i;
        if (apply_has_upos(st, i, LP_UPOS_SLOT_ADV) || apply_has_upos(st, i, LP_UPOS_SLOT_PRON)) {
            q_has_int = 1;
            break;
        }
        if (i - q_start > 4) break;
    }
    if (!q_has_int || q_start < 0) return 0;

    /* Collect premise verbs and container nouns adjacent to quantities for one batched lemma + sense probe. */
    lp_id vkeys[64]; int vocc[64]; int nv = 0;
    for (int i = 0; i < q_start && nv + 2 <= 64; i++) {
        if (!st->composed[i]) continue;
        if (!apply_dom_upos(st, hw, i, LP_UPOS_SLOT_AUX) &&
            (apply_has_upos(st, i, LP_UPOS_SLOT_VERB) || apply_has_upos(st, i, LP_UPOS_SLOT_NOUN))) {
            vkeys[nv] = st->occ[i]; vocc[nv++] = i;
            if (st->has_occ_lower[i] && !lp_id_eq(&st->occ_lower[i], &st->occ[i])) {
                vkeys[nv] = st->occ_lower[i]; vocc[nv++] = i;
            }
        }
    }
    if (!nv || !require_probes(st, 1)) return 0;

    /* Expand UD lemmas once for both verbs ("gives" -> "give", "holds" -> "hold") and nouns ("boxes" -> "box"). */
    lp_id all_forms[192]; int all_occ[192]; int nf = 0;
    for (int i = 0; i < nv && nf < 192; i++) { all_forms[nf] = vkeys[i]; all_occ[nf++] = vocc[i]; }
    if (fw->nframe >= FB_LEMMA + 1 && !lp_id_eq(&fw->id.frame[FB_LEMMA], &(lp_id){{0}})) {
        int nl = 0;
        const lp_id *wscope = NULL; int nwscope = 0, is_scoped = 0;
        lp_morph_scope(st, &wscope, &nwscope, &is_scoped);
        Hold *lh = holds_relations_scoped(st->pg, vkeys, nv, &fw->id.frame[FB_LEMMA],
                                          wscope, nwscope, is_scoped, &nl);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nl;
        for (int r = 0; r < nl && nf < 192; r++) {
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

    /* Resolve CILI senses for verbal occurrences only. */
    lp_id vf[128]; int vo[128]; int nvf = 0;
    for (int i = 0; i < nf && nvf < 128; i++) {
        int o = all_occ[i];
        if (!apply_has_upos(st, o, LP_UPOS_SLOT_AUX) && apply_has_upos(st, o, LP_UPOS_SLOT_VERB)) {
            vf[nvf] = all_forms[i]; vo[nvf++] = o;
        }
    }
    if (!nvf || !require_probes(st, 1)) return 0;

    enum { AR_NONE = 0, AR_SUB = 1, AR_ADD = 2, AR_MUL = 3 };
    int op_kind = AR_NONE, op_occ = -1;
    int nhs = 0;
    Hold *hs = holds_relations_scoped(st->pg, vf, nvf, &st->lexical.sense,
                                      st->witness_scope, st->nwitness_scope, st->witness_scoped, &nhs);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nhs;
    if (nhs > 0) {
        lp_id *senses = lp_alloc((size_t)nhs * sizeof *senses);
        int *s_occ = lp_alloc((size_t)nhs * sizeof *s_occ);
        int ns = 0;
        for (int r = 0; r < nhs; r++) {
            int s = hs[r].src;
            if (s < 0 || s >= nvf || !hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
            lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
            if (sp.n != 3) continue;
            lp_id p0 = lp_path_id(sp, 0), p1 = lp_path_id(sp, 1);
            if (!lp_id_eq(&p0, &vf[s]) || !lp_id_eq(&p1, &st->lexical.sense)) continue;
            senses[ns] = lp_path_id(sp, 2); s_occ[ns++] = vo[s];
        }
        if (ns > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, senses, (size_t)ns);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
            lp_id *sparts = lp_alloc((size_t)st->lexical.np * sizeof *sparts);
            for (int i = 0; i < ns; i++) {
                if (reader_parts(st->rd, &senses[i], sparts, (size_t)st->lexical.np) != (size_t)st->lexical.np) continue;
                lp_id cid = sparts[st->lexical.concept];
                int k = AR_NONE;
                for (int j = 0; j < fw->narith_sub && !k; j++) if (lp_id_eq(&cid, &fw->arith_sub_id[j])) k = AR_SUB;
                for (int j = 0; j < fw->narith_add && !k; j++) if (lp_id_eq(&cid, &fw->arith_add_id[j])) k = AR_ADD;
                for (int j = 0; j < fw->narith_mul && !k; j++) if (lp_id_eq(&cid, &fw->arith_mul_id[j])) k = AR_MUL;
                if (k != AR_NONE) {
                    /* Prefer transfer verb between num_occ[0] and num_occ[1], or mul verb before num_occ[0]. */
                    if (k == AR_MUL && s_occ[i] < num_occ[0] && op_kind == AR_NONE) { op_kind = AR_MUL; op_occ = s_occ[i]; }
                    else if ((k == AR_SUB || k == AR_ADD) && s_occ[i] > num_occ[0] && s_occ[i] < num_occ[1] && op_kind == AR_NONE) { op_kind = k; op_occ = s_occ[i]; }
                }
            }
            lp_free(sparts);
        }
        lp_free(s_occ); lp_free(senses);
    }
    holds_free(hs, nhs);

    if (op_kind == AR_NONE || op_occ < 0) return 0;

    char expr[96] = "";
    if (op_kind == AR_MUL) {
        /* Container multiplication: "<container> <mul_verb> <n0> <item>. ... <n1> <containers>. ... <item>?" */
        int cont_occ = -1, item_occ = -1, mult_occ = -1;
        for (int i = op_occ - 1; i >= 0 && st->sentence[i] == st->sentence[op_occ]; i--) {
            if (st->composed[i] && apply_has_upos(st, i, LP_UPOS_SLOT_NOUN)) { cont_occ = i; break; }
        }
        for (int i = num_occ[0] + 1; i < q_start && st->sentence[i] == st->sentence[num_occ[0]]; i++) {
            if (st->composed[i] && apply_has_upos(st, i, LP_UPOS_SLOT_NOUN)) { item_occ = i; break; }
        }
        for (int i = num_occ[1] + 1; i < q_start && st->sentence[i] == st->sentence[num_occ[1]]; i++) {
            if (st->composed[i] && apply_has_upos(st, i, LP_UPOS_SLOT_NOUN)) { mult_occ = i; break; }
        }
        if (cont_occ < 0 || item_occ < 0 || mult_occ < 0) return 0;
        /* Verify mult_occ shares an identity or UD lemma with cont_occ, and item_occ appears in question. */
        int cont_match = lp_id_eq(&st->occ[cont_occ], &st->occ[mult_occ]);
        for (int a = 0; a < nf && !cont_match; a++) {
            if (all_occ[a] != cont_occ) continue;
            for (int b = 0; b < nf && !cont_match; b++) {
                if (all_occ[b] == mult_occ && lp_id_eq(&all_forms[a], &all_forms[b])) cont_match = 1;
            }
        }
        int item_in_q = 0;
        for (int i = q_start; i < st->nocc && !item_in_q; i++) {
            if (!st->composed[i]) continue;
            if (lp_id_eq(&st->occ[i], &st->occ[item_occ])) item_in_q = 1;
        }
        if (!cont_match || !item_in_q) return 0;
        snprintf(expr, sizeof expr, "%s * %s", num_str[0], num_str[1]);
    } else {
        /* Transfer subtraction/addition: "<S> ... <n0> <item> ... <sub/add_verb> <n1> ... . How many <item> ... <S>?" */
        int subj_occ = -1;
        for (int i = 0; i < num_occ[0]; i++) {
            if (st->composed[i] && (apply_has_upos(st, i, LP_UPOS_SLOT_PROPN) || apply_dom_upos(st, hw, i, LP_UPOS_SLOT_NOUN))) {
                subj_occ = i; break;
            }
        }
        if (subj_occ < 0) return 0;
        int subj_in_q = 0;
        for (int i = q_start; i < st->nocc && !subj_in_q; i++) {
            if (st->composed[i] && lp_id_eq(&st->occ[i], &st->occ[subj_occ])) subj_in_q = 1;
        }
        if (!subj_in_q) return 0;
        snprintf(expr, sizeof expr, "%s %c %s", num_str[0], op_kind == AR_SUB ? '-' : '+', num_str[1]);
    }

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

static int parse_clean_numeric_value(const char *s, char *num_out, size_t ncap, char *unit_out, size_t ucap){
    if (!s || !*s || !num_out || ncap < 4) return 0;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = 0;
    int digits = 0, dots = 0;
    if (*s == '-' || *s == '+') { num_out[n++] = *s++; }
    while (*s && n + 1 < ncap) {
        if (*s >= '0' && *s <= '9') { num_out[n++] = *s++; digits++; }
        else if (*s == ',' && digits > 0 && s[1] >= '0' && s[1] <= '9') { s++; }
        else if (*s == '.' && !dots) { num_out[n++] = *s++; dots = 1; }
        else break;
    }
    if (!digits) return 0;
    num_out[n] = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (unit_out && ucap > 0) {
        size_t u = 0;
        while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' && u + 1 < ucap)
            unit_out[u++] = *s++;
        unit_out[u] = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (*s != 0) return 0; /* Reject prose sentences that merely start with a digit */
    }
    return 1;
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
    typedef struct { const Cell *c; char num[64]; char unit[32]; } NumVal;
    NumVal best_a = {0}, best_b = {0};
    lp_id matched_rel = {{0}};
    double best_pair_conf = 0.0;
    for (int i = 0; i < fd->n; i++) {
        const Cell *ca = &fd->c[i];
        if (!ca->has_r || ca->lateral_hop || lp_id_eq(&ca->rel, &(lp_id){{0}})) continue;
        if (!bit_test(&ca->direct_support, a_occ) || bit_test(&ca->direct_support, b_occ)) continue;
        if (!ca->evidence_predicate) continue;
        for (int j = 0; j < fd->n; j++) {
            const Cell *cb = &fd->c[j];
            if (j == i || !cb->has_r || cb->lateral_hop || !lp_id_eq(&cb->rel, &ca->rel)) continue;
            if (!bit_test(&cb->direct_support, b_occ) || bit_test(&cb->direct_support, a_occ)) continue;
            if (!cb->evidence_predicate) continue;
            double pc = lp_cond_series(ca->evidence_conf, cb->evidence_conf);
            if (!(pc > best_pair_conf)) continue;
            char *ta = reader_text(st->rd, &ca->id, 64);
            char *tb = reader_text(st->rd, &cb->id, 64);
            char na[64], nb[64], ua[32], ub[32];
            int ok_num = ta && tb &&
                         parse_clean_numeric_value(ta, na, sizeof na, ua, sizeof ua) &&
                         parse_clean_numeric_value(tb, nb, sizeof nb, ub, sizeof ub) &&
                         strcasecmp(ua, ub) == 0;
            free(ta); free(tb);
            if (!ok_num) continue;
            best_pair_conf = pc;
            matched_rel = ca->rel;
            best_a.c = ca; strcpy(best_a.num, na); strcpy(best_a.unit, ua);
            best_b.c = cb; strcpy(best_b.num, nb); strcpy(best_b.unit, ub);
        }
    }
    if (!best_a.c || !best_b.c) return out;

    /* Evaluate exact rational difference via witnessed APPLY arithmetic! */
    char expr[160];
    snprintf(expr, sizeof expr, "(%s) - (%s)", best_a.num, best_b.num);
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
    out.active = 1;
    out.ordinal = 0;
    out.prior_length = (size_t)alen;
    out.prior_answer = strdup(ans);
    out.proposal = (Prop){
        .id = st->occ[win_occ], .chain_claim = best_a.c->claim_id,
        .kind = P_COMPUTED, .occ = win_occ, .agree = 1, .shape = INFINITY,
        .conf = final_conf > 0.0 ? final_conf : 0.5, .force = final_conf > 0.0 ? final_conf : 0.5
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
