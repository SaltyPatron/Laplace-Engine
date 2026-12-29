/* Forward stage RESOLVE: language detection and prompt language binding. */
#include "program_endpoints.h"

void word_languages(State *st, const lp_id *w, int n, WordLanguage *out){
    const Firmware *fw = st->fw;
    if (!n || !fw->lexical[0][0]) return;
    if (!st->lexical.np && !lexicalization_of(st->c, fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->np<=0 || lx->lang<0 || lx->lang>=lx->np ||
        (st->witness_scoped && !st->nwitness_scope) || !require_probes(st,1)) return;
    /* A word is known if any authorized sense has the recipe's arity.
     * Constrain direction and predicate in the index. A ranked prefix
     * cannot decide whether a different language occurs later. */
    Args args={0};
    int16_t claim=LP_KIND_CLAIM;
    arg_ids(&args,w,(size_t)n);
    arg_null(&args);
    arg_i16_array(&args,&claim,1);
    arg_ids(&args,NULL,0);
    arg_i16(&args,1);
    arg_ids(&args,&lx->sense,1);
    arg_i64(&args,0);
    arg_null(&args);
    if (st->witness_scoped) arg_ids(&args,st->witness_scope,(size_t)st->nwitness_scope);
    PGresult *rows=call_st(st,st->witness_scoped?LP_SQL_CLAIMS_EACH_SCOPED:LP_SQL_CLAIMS_EACH_FULL,&args);
    args_free(&args);
    if (!rows) return;
    int count=PQntuples(rows);
    lp_id *senses=lp_alloc((size_t)count*sizeof *senses);
    int *origins=lp_alloc((size_t)count*sizeof *origins);
    int used=0;
    for (int i=0;i<count;i++){
        int64_t ordinal=col_i64(rows,i,0);
        lp_path path=col_path(rows,i,2);
        if (ordinal<1 || ordinal>n || !path.n) { st->path_error=1; break; }
        origins[used]=(int)ordinal-1;
        senses[used++]=lp_path_id(path,path.n-1);
    }
    PQclear(rows);
    reader_prefetch_direct(st->rd,senses,(size_t)used);
    for (int i=0;i<used;i++){
        WordLanguage *result=out+origins[i];
        lp_id language;
        if (result->matches || !reader_field(st->rd,&senses[i],(size_t)lx->np,(size_t)lx->lang,&language)) continue;
        result->known=true;
        for (int y=0;y<st->nlang && !result->matches;y++)
            result->matches=lp_id_eq(&language,&st->lang[y]);
    }
    lp_free(origins); lp_free(senses);
}

typedef struct {
    lp_id cid; Bits occ, nocc, docc; double force, cc;
    lp_rating r; int has_r; uint64_t pos; int64_t uses;
} ResolvedSense;

void expand_lang_equivalences(State *st, lp_id **langs, size_t *cap, int *nlang){
    const Lexicalization *lx = &st->lexical;
    if (*nlang <= 0 || lx->neq <= 0) return;
    if (!st->witness_scoped && lx->aliases) {
        lp_idmap *codes=lp_idmap_new();
        for (int i=0;i<*nlang;i++) lp_idmap_put(codes,*langs+i,NULL);
        size_t before=lp_idmap_count(codes);
        lp_code_aliases(lx,codes);
        size_t added=lp_idmap_count(codes)-before;
        lp_reserve((void **)langs,cap,(size_t)*nlang+added,sizeof **langs);
        if (added) memcpy(*langs+*nlang,lp_idmap_keys(codes)+before,added*sizeof **langs);
        *nlang+=(int)added;
        lp_idmap_free(codes);
        return;
    }
    if (!st->pg) return;
    int base_nl = *nlang;
    /* A firmware equivalence is an interior predicate on a witnessed
     * claim. Intersect all the declared heads with the original language
     * endpoints once. Retain declaration order when appending aliases. */
    EndpointRows aliases = read_equivalences(st, *langs, base_nl);
    Hold *eh = aliases.rows;
    if (!st->fw->fan && aliases.n > 1) lp_sort(eh, (size_t)aliases.n, sizeof *eh, hold_order);
    Ids eq_pts = { 0 };
    for (int k = 0; k < lx->neq; k++) {
        for (int r = 0; r < aliases.n; r++) {
            int s_ = eh[r].src;
            lp_path path = endpoint_path(eh + r);
            if (!lp_path_middle_any(path, lx->eq + k, 1)) continue;
            path_into(&eq_pts, path);
            int o = lp_tuple_other(eq_pts.v, eq_pts.n, &(*langs)[s_]);
            if (o < 0) continue;
            int dup = 0;
            for (int y = 0; y < *nlang && !dup; y++) dup = lp_id_eq(&(*langs)[y], &eq_pts.v[o]);
            if (!dup) {
                lp_reserve((void **)langs, cap, (size_t)(*nlang) + 1, sizeof **langs);
                (*langs)[(*nlang)++] = eq_pts.v[o];
            }
        }
    }
    lp_vec_free(&eq_pts);
    release_endpoint_rows(&aliases);
}

static void promote_sense_concept(State *st, Field *fd, const Lexicalization *lx,
                                  const lp_id *sense_id, const ResolvedSense *s,
                                  const lp_id *parts, size_t np){
    Cell *scx = cell_find(fd, sense_id);
    if (scx) { scx->inlang = 1; scx->lateral_hop = 0; }
    if (lx->concept < 0 || lx->concept >= lx->np) return;
    /* Verify the incoming sense edge before the concept is
     * promoted. Allocating the concept may relocate the field. */
    lp_id origin[3] = {parts[0], lx->sense, *sense_id}, joined;
    lp_id_compose(origin, 3, &joined);
    Bits coverage = {0};
    double confidence = 0.0;
    if (scx && lp_id_eq(&scx->evidence, &joined) &&
        bit_count_and(&scx->evidence_support, &st->open) > 0) {
        coverage = scx->evidence_support;
        confidence = s->cc > 0.0
            ? lp_cond_series(scx->evidence_conf, s->cc)
            : scx->evidence_conf;
    }
    Cell *cx = cell(fd, &parts[lx->concept]);
    int covered = bit_count_and(&coverage, &st->open);
    int prior = bit_count_and(&cx->lexical_support, &st->open);
    if (confidence > 0.0 && (covered > prior || (covered == prior &&
        (confidence > cx->lexical_conf || (confidence == cx->lexical_conf &&
         memcmp(joined.b, cx->origin_claim.b, sizeof joined.b) < 0))))) {
        cx->origin_claim = joined;
        cx->taxon_origin = 0;
        cx->origin_sense = *sense_id;
        cx->lexical_support = coverage;
        cx->lexical_conf = confidence;
    }
    if (confidence > 0.0 && covered > 0) {
        int prior_spec = bit_count_and(&cx->spec_support, &st->open);
        bit_union(st->pool, &cx->spec_support, &coverage);
        if (bit_count_and(&cx->spec_support, &st->open) > prior_spec) {
            cx->spec_trace = taxon_append(st, cx->spec_trace, 0, joined, *sense_id, 0);
            cx->gen_trace = cx->spec_trace;
        }
        cx->spec_conf = cx->spec_conf > 0.0 ? lp_cond_parallel(cx->spec_conf, confidence) : confidence;
        if (lp_id_eq(&cx->spec_claim, &(lp_id){{0}})) cx->spec_claim = joined;
        bit_union(st->pool, &cx->gen_support, &coverage);
        cx->gen_conf = cx->gen_conf > 0.0 ? lp_cond_parallel(cx->gen_conf, confidence) : confidence;
        if (lp_id_eq(&cx->gen_claim, &(lp_id){{0}})) cx->gen_claim = joined;
    }
    cx->layer = 0;
    cx->lateral_hop = 0;
    cx->onward = ROUTE_OPEN;
    cx->inlang = 1;
    cx->force = lp_cond_parallel(cx->force, s->force);
    if (s->uses > cx->best_uses) cx->best_uses = s->uses;
    if (s->pos > 0 && (!cx->best_pos || s->pos < cx->best_pos)) cx->best_pos = s->pos;
    cx->routes[R_CLAIM]++;
    bit_union(st->pool, &cx->support, &s->occ);
    bit_union(st->pool, &cx->neg_support, &s->nocc);
    bit_union(st->pool, &cx->direct_support, &s->docc);
    bit_union(st->pool, &cx->lexical_occs, &s->docc);
    if (s->has_r && (!cx->has_r || s->cc > cx->chain_conf)) {
        cx->r = s->r;
        cx->has_r = 1;
        cx->via = *sense_id;
        cx->rel = lx->sense;
        cx->claim_id = s->cid;
    }
    if (s->cc > cx->chain_conf) cx->chain_conf = s->cc;
    if (st->fw->walks > 0 && st->fw->steps > 0) {
        if (!st->walk_am) st->walk_am = lp_idmap_new();
        bool f_s = false;
        size_t sl_s = lp_idmap_put(st->walk_am, sense_id, &f_s);
        if (f_s) {
            lp_reserve((void **)&st->walk_adj, &st->walk_acap, (size_t)st->walk_nadj + 1, sizeof(Adj));
            memset(&st->walk_adj[st->walk_nadj], 0, sizeof(Adj));
            sl_s = (size_t)st->walk_nadj++;
        }
        Adj *ax = &st->walk_adj[sl_s];
        int dup_h = 0;
        for (int hk = 0; hk < ax->n && !dup_h; hk++) dup_h = lp_id_eq(&ax->h[hk].to, &parts[lx->concept]);
        if (!dup_h) {
            double hw_w = s->cc > 0.0 ? s->cc : 1.0;
            lp_reserve((void **)&ax->h, &ax->cap, (size_t)ax->n + 1, sizeof(Hop_));
            ax->h[ax->n++] = (Hop_){ .to=parts[lx->concept], .entity=*sense_id,
                .relation=lx->sense, .arity=(uint32_t)np, .position=(uint32_t)lx->concept, .w=hw_w };
            if (ax->complete) lp_program_walk_index(ax);
        }
    }
}

static int bits_share_sentence_with(const State *st, const Bits *a, const Bits *b, int *last_occ_out){
    int sent = -1, last = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(a, i)) continue;
        if (st->polarity[i] < 0) return 0;
        if (sent < 0) sent = (int)st->sentence[i];
        else if ((int)st->sentence[i] != sent) return 0;
        last = i;
    }
    if (sent < 0) return 0;
    int matched = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(b, i)) continue;
        if (st->polarity[i] >= 0 && (int)st->sentence[i] == sent) { matched = 1; break; }
    }
    if (!matched) return 0;
    if (last_occ_out) *last_occ_out = last;
    return 1;
}

static void resolve_target_lang(State *st, Field *fd, const Bits *inlang_occ, Bits *tr_occ_out){
    st->nsource_lang = 0;
    memset(&st->source_lang_support, 0, sizeof st->source_lang_support);
    st->source_lang_claim = (lp_id){{0}};
    st->source_lang_conf = 0.0;
    st->ntarget_lang = 0;
    memset(&st->target_lang_support, 0, sizeof st->target_lang_support);
    st->target_lang_claim = (lp_id){{0}};
    st->target_lang_conf = 0.0;
    Bits tr_occ = {0};
    if (tr_occ_out) *tr_occ_out = tr_occ;
    for (int j = 0; j < st->fw->ntranslate_reading; j++) {
        const Cell *tr = cell_find(fd, &st->fw->translate_reading_id[j]);
        if (!tr || !tr->inlang || tr->activity_origin || !(tr->lexical_conf > 0.0)) continue;
        if (bit_count_and(&tr->lexical_support, &st->open) > 0)
            bit_union(st->pool, &tr_occ, &tr->lexical_support);
    }

    const lp_highway *hw = lp_highway_map(NULL);
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    if (!lang_list) return;

    int adp_framed = 0;
    Bits adp_for_occ[64];
    memset(adp_for_occ, 0, sizeof adp_for_occ);
    if (!bit_any(&tr_occ)) {
        /* Structural ADP + Foreign Language target detection (Plane 2 UPOS:ADP +
         * Plane 4 ISO-639 `property language <pred>`, zero hardcoded words):
         * handles cross-lingual lexicalization constructions without an explicit
         * "translate" verb (e.g. "How do you say dog in Japanese?"). */
        const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
        const lp_tier0_record *r_adp = (upos_bk && hw) ? lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_ADP) : NULL;
        const lp_tier0_record *r_det = (upos_bk && hw) ? lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_DET) : NULL;
        const lp_tier0_record *r_verb = (upos_bk && hw) ? lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_VERB) : NULL;
        double fl = st->fw->salience_floor > 0.0 ? st->fw->salience_floor : 0.0;
        if (upos_bk && r_adp) {
            for (int i = 0; i < st->nocc && i < 64; i++) {
                if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0) continue;
                int p = i - 1;
                while (p >= 0 && st->sentence[p] == st->sentence[i]) {
                    if (!st->composed[p]) { p--; continue; }
                    if (r_det && lp_id_eq(&st->role_read[p], &r_det->id)) { p--; continue; }
                    break;
                }
                if (p < 0 || st->sentence[p] != st->sentence[i]) continue;
                int is_adp = lp_id_eq(&st->role_read[p], &r_adp->id) ||
                             (lp_id_eq(&st->role_read[p], &(lp_id){{0}}) &&
                              st->has_occ_mask[p] && lp_mask_has(st->occ_mask[p], upos_bk, LP_UPOS_SLOT_ADP));
                if (!is_adp) continue;
                int has_other_operand = 0;
                int framing_verb = -1;
                for (int k = 0; k < st->nocc; k++) {
                    if (k == i || k == p || !st->composed[k] || !bit_test(&st->open, k) ||
                        st->polarity[k] < 0 || st->sentence[k] != st->sentence[i]) continue;
                    if (k < p && framing_verb < 0 && r_verb && lp_id_eq(&st->role_read[k], &r_verb->id) &&
                        st->fw->fan > 0 && st->df_exact[k] > (int64_t)st->fw->fan) {
                        framing_verb = k;
                        continue;
                    }
                    if (st->role[k] >= fl) has_other_operand = 1;
                }
                if (!has_other_operand) continue;
                bit_set(st->pool, &tr_occ, p);
                bit_set(st->pool, &adp_for_occ[i], p);
                if (framing_verb >= 0) bit_set(st->pool, &adp_for_occ[i], framing_verb);
                adp_framed = 1;
            }
        }
    }
    if (tr_occ_out) *tr_occ_out = tr_occ;
    if (!bit_any(&tr_occ)) return;

    typedef struct {
        int qual, last, direct;
        double conf;
        lp_id code, claim;
        Bits sup;
    } LangRef;
    lp_vec(LangRef) refs = {0};

    double floor_w = st->fw->salience_floor > 0.0 ? st->fw->salience_floor : 0.0;

    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0) continue;
        if (bit_test(&tr_occ, i)) continue;
        if (adp_framed) continue;
        if (lp_highway_slot(hw, lang_list, &st->occ[i]) < 0) continue;
        Bits lsup = {0};
        bit_set(st->pool, &lsup, i);
        int last = -1;
        if (!bits_share_sentence_with(st, &lsup, &tr_occ, &last)) continue;
        double sup_w = st->role[i];
        int bare_word = (inlang_occ && bit_test(inlang_occ, i)) ? 1 : 0;
        /* Prefer salient non-word ISO codes (e.g. "ja") over coincidental
         * in-language word collisions ("cat", "hat") and sub-floor function
         * words ("en"). Uses only firmware salience_floor and substrate senses. */
        int qual = (sup_w >= floor_w) ? (bare_word ? 1 : 3) : 0;
        lp_push(&refs, ((LangRef){ qual, last, 2, 1.0, st->occ[i], st->occ[i], lsup }));
    }

    /* Recover ISO-639 language naming claims ([code, name, Surface]) for any
     * open prompt occurrences whose full postings were hub-deferred at scale
     * (e.g. "French" at df=65K when "Translate" has df=597). Uses strictly the
     * firmware-declared `property language <pred>` selectors in 1 batched GIN probe. */
    if (st->pg && !st->witness_scoped && st->fw->nproperty > 0 && require_probes(st, 1)) {
        lp_idmap *lpreds = lp_idmap_new();
        for (int p = 0; p < st->fw->nproperty / 2; p++) {
            if (!st->fw->slot[p].any_subject && !st->fw->slot[p].binary && !st->fw->slot[p].position &&
                st->fw->slot[p].subjects == lang_list)
                lp_idmap_put(lpreds, &st->fw->slot[p].predicate, NULL);
        }
        lp_idmap *lkeys = lp_idmap_sized(sizeof(int));
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0) continue;
            if (bit_test(&tr_occ, i)) continue;
            Bits lsup = {0}; bit_set(st->pool, &lsup, i);
            if (!bits_share_sentence_with(st, &lsup, &tr_occ, NULL)) continue;
            bool fresh = false;
            int *slot = lp_idmap_get(lkeys, &st->occ[i], &fresh);
            if (fresh) *slot = i;
        }
        int nlp = (int)lp_idmap_count(lpreds), nlk = (int)lp_idmap_count(lkeys);
        if (nlp > 0 && nlk > 0) {
            EndpointRows lr = read_filtered_endpoints(st, lp_idmap_keys(lkeys), nlk,
                                                      lp_idmap_keys(lpreds), nlp);
            Ids pts = {0};
            for (int r = 0; r < lr.n; r++) {
                int s = lr.rows[r].src;
                if (s < 0 || s >= nlk || !lr.rows[r].claim || !lr.rows[r].stood ||
                    !(lr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                path_into(&pts, endpoint_path(&lr.rows[r]));
                if (pts.n != 3 || lp_highway_slot(hw, lang_list, &pts.v[0]) < 0) continue;
                if (!lp_id_eq(&pts.v[2], lp_idmap_key(lkeys, (size_t)s))) continue;
                int occ_i = *(const int *)lp_idmap_at(lkeys, (size_t)s);
                if (adp_framed && (occ_i >= 64 || !bit_any(&adp_for_occ[occ_i]))) continue;
                if (adp_framed) {
                    int same_prompt_lang = 0;
                    for (int y = 0; y < st->nlang && !same_prompt_lang; y++)
                        same_prompt_lang = lp_id_eq(&pts.v[0], &st->lang[y]);
                    if (same_prompt_lang) continue;
                }
                Bits lsup = {0}; bit_set(st->pool, &lsup, occ_i);
                int last = -1;
                if (!bits_share_sentence_with(st, &lsup, &tr_occ, &last)) continue;
                if (adp_framed && occ_i < 64) bit_union(st->pool, &lsup, &adp_for_occ[occ_i]);
                double conf = lp_confidence(&lr.rows[r].r, st->fw->k);
                if (!(conf > 0.0)) continue;
                double sup_w = st->role[occ_i];
                int bare_word = (lp_highway_slot(hw, lang_list, &st->occ[occ_i]) >= 0 &&
                                 inlang_occ && bit_test(inlang_occ, occ_i)) ? 1 : 0;
                int qual = (sup_w >= floor_w) ? (bare_word ? 1 : 3) : 0;
                lp_push(&refs, ((LangRef){ qual, last, 1, conf, pts.v[0], lr.rows[r].entity, lsup }));
            }
            lp_vec_free(&pts);
            release_endpoint_rows(&lr);
        }
        lp_idmap_free(lkeys);
        lp_idmap_free(lpreds);
    }

    /* Batch-prefetch indirect language-code naming claims once so structure
     * verification never issues 1-by-1 path round-trips. */
    if (st->rd && fd->n > 0) {
        Ids lclaims = {0};
        for (int z = 0; z < fd->n; z++) {
            const Cell *lc = &fd->c[z];
            if (lp_highway_slot(hw, lang_list, &lc->id) < 0) continue;
            if (!lc->has_r || !(lc->r.rating > LP_GLICKO_RATING)) continue;
            lp_id cl = !lp_id_eq(&lc->evidence, &(lp_id){{0}}) ? lc->evidence : lc->claim_id;
            if (!lp_id_eq(&cl, &(lp_id){{0}})) lp_push(&lclaims, cl);
        }
        if (lclaims.n > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lclaims.v, lclaims.n);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_vec_free(&lclaims);
    }

    for (int z = 0; !adp_framed && z < fd->n; z++) {
        const Cell *lc = &fd->c[z];
        if (lp_highway_slot(hw, lang_list, &lc->id) < 0) continue;
        if (!lc->has_r || !(lc->r.rating > LP_GLICKO_RATING)) continue;
        Bits lsup = bit_any(&lc->evidence_support) ? lc->evidence_support : lc->support;
        bit_intersect(st->pool, &lsup, &st->open);
        if (!bit_any(&lsup) || bit_count_and(&lsup, &tr_occ) > 0) continue;
        int last = -1;
        if (!bits_share_sentence_with(st, &lsup, &tr_occ, &last)) continue;
        lp_id claim = !lp_id_eq(&lc->evidence, &(lp_id){{0}}) ? lc->evidence : lc->claim_id;
        /* A language naming claim (ISO 639 / IANA) holds the language code as
         * its subject [code, ..., Name] with the prompt occurrence as object.
         * Inspect the claim's own parts rather than cell-wide lc->rel/onward
         * (which an unrelated edge like [from, lemma, fra] or [pain, language, fra]
         * can overwrite on the same code cell). */
        if (lp_id_eq(&claim, &(lp_id){{0}})) continue;
        if (st->rd) {
            lp_id cparts[4];
            size_t cnp = reader_parts(st->rd, &claim, cparts, 4);
            if (cnp < 2 || cnp > 3 || !lp_id_eq(&cparts[0], &lc->id)) continue;
            if (cnp == 3 && (is_language_rel(st, &cparts[1]) || internal_head(st, &cparts[1]) ||
                             is_activity_rel(st, &cparts[1]) || is_lateral_hop_rel(st, &cparts[1]))) continue;
            int obj_in_lsup = 0;
            for (int i = 0; i < st->nocc && !obj_in_lsup; i++) {
                if (bit_test(&lsup, i) && lp_id_eq(&st->occ[i], &cparts[cnp - 1]))
                    obj_in_lsup = 1;
            }
            if (!obj_in_lsup) continue;
        } else if (lc->onward == ROUTE_PROPERTY || is_language_rel(st, &lc->rel) ||
                   internal_head(st, &lc->rel) || is_activity_rel(st, &lc->rel) ||
                   is_lateral_hop_rel(st, &lc->rel)) {
            continue;
        }
        double sup_w = 0.0;
        int bare_word = 0;
        for (int i = 0; i < st->nocc; i++) {
            if (!bit_test(&lsup, i)) continue;
            if (st->role[i] > 0.0) sup_w += st->role[i];
            if (lp_highway_slot(hw, lang_list, &st->occ[i]) >= 0 &&
                inlang_occ && bit_test(inlang_occ, i))
                bare_word = 1;
        }
        int qual = (sup_w >= floor_w) ? (bare_word ? 1 : (lc->lateral_hop ? 2 : 3)) : 0;
        int direct = (lc->evidence_conf > 0.0) ? 1 : 0;
        double conf = lc->evidence_conf > 0.0 ? lc->evidence_conf
                    : (lc->chain_conf > 0.0 ? lc->chain_conf : lp_confidence(&lc->r, st->fw->k));
        if (!(conf > 0.0)) continue;
        lp_push(&refs, ((LangRef){ qual, last, direct, conf, lc->id, claim, lsup }));
    }

    int ti = -1;
    for (size_t k = 0; k < refs.n; k++) {
        const LangRef *c = &refs.v[k];
        if (ti < 0) { ti = (int)k; continue; }
        const LangRef *b = &refs.v[ti];
        if (c->qual > b->qual ||
            (c->qual == b->qual && (c->last > b->last ||
             (c->last == b->last && (c->direct > b->direct ||
              (c->direct == b->direct && (c->conf > b->conf ||
               (c->conf == b->conf && memcmp(c->code.b, b->code.b, sizeof c->code.b) < 0))))))))
            ti = (int)k;
    }
    if (ti < 0) {
        if (adp_framed && tr_occ_out) memset(tr_occ_out, 0, sizeof *tr_occ_out);
        lp_vec_free(&refs);
        return;
    }

    LangRef tgt = refs.v[ti];
    if (adp_framed && tr_occ_out) *tr_occ_out = tgt.sup;
    lp_reserve((void **)&st->target_lang, &st->target_lang_cap, 1, sizeof *st->target_lang);
    st->target_lang[0] = tgt.code;
    st->ntarget_lang = 1;
    expand_lang_equivalences(st, &st->target_lang, &st->target_lang_cap, &st->ntarget_lang);
    st->target_lang_support = tgt.sup;
    st->target_lang_claim = tgt.claim;
    st->target_lang_conf = tgt.conf;

    /* If the sentence also names an explicit source language before the target
     * (e.g. "Translate chat from French into English"), bind it to constrain
     * source-word sense disambiguation and discharge its anchor obligation. */
    int si = -1;
    for (size_t k = 0; k < refs.n; k++) {
        const LangRef *c = &refs.v[k];
        if (c->qual < 2 || c->last >= tgt.last) continue;
        if (bit_count_and(&c->sup, &tgt.sup) > 0) continue;
        int same_as_tgt = 0;
        for (int y = 0; y < st->ntarget_lang && !same_as_tgt; y++)
            same_as_tgt = lp_id_eq(&c->code, &st->target_lang[y]);
        if (same_as_tgt) continue;
        /* Conservation of the source operand: binding a source language must
         * leave at least one open content occurrence to translate. */
        int has_operand = 0;
        for (int i = 0; i < st->nocc && !has_operand; i++) {
            if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0) continue;
            if (bit_test(&tr_occ, i) || bit_test(&tgt.sup, i) || bit_test(&c->sup, i)) continue;
            if (st->role[i] >= floor_w) has_operand = 1;
        }
        if (!has_operand) continue;
        if (si < 0) { si = (int)k; continue; }
        const LangRef *b = &refs.v[si];
        if (c->qual > b->qual ||
            (c->qual == b->qual && (c->last > b->last ||
             (c->last == b->last && (c->direct > b->direct ||
              (c->direct == b->direct && (c->conf > b->conf ||
               (c->conf == b->conf && memcmp(c->code.b, b->code.b, sizeof c->code.b) < 0))))))))
            si = (int)k;
    }
    if (si >= 0) {
        LangRef src = refs.v[si];
        lp_reserve((void **)&st->source_lang, &st->source_lang_cap, 1, sizeof *st->source_lang);
        st->source_lang[0] = src.code;
        st->nsource_lang = 1;
        expand_lang_equivalences(st, &st->source_lang, &st->source_lang_cap, &st->nsource_lang);
        st->source_lang_support = src.sup;
        st->source_lang_claim = src.claim;
        st->source_lang_conf = src.conf;
    }
    lp_vec_free(&refs);
}

void resolve_prompt_langs(State *st, Field *fd){
    if (!st || !fd || !st->rd || !st->fw->lexical[0][0]) return;
    st->nlang = 0;
    st->ntarget_lang = 0;
    memset(&st->target_lang_support, 0, sizeof st->target_lang_support);
    st->target_lang_claim = (lp_id){{0}};
    st->target_lang_conf = 0.0;
    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return;

    /* Bridges belong to the field. Their count is independent of the
     * prompt's occurrence bitset. Keep every supported bridge in order. */
    size_t bridges=0;
    for (int z=0;z<fd->n;z++) bridges+=fd->c[z].bridge!=0;
    if (!bridges) return;
    lp_id *sense_ids=lp_alloc(bridges*sizeof *sense_ids);
    ResolvedSense *sense=lp_alloc(bridges*sizeof *sense);
    int ns = 0;
    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (!x->bridge) continue;
        if (!bit_count_and(&x->support, &x->support) && !bit_count_and(&x->neg_support, &x->neg_support)) continue;
        sense_ids[ns] = x->id;
        sense[ns].cid = x->claim_id;
        sense[ns].occ = x->support;
        sense[ns].nocc = x->neg_support;
        sense[ns].docc = x->direct_support;
        sense[ns].force = x->force;
        sense[ns].cc = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r ? lp_confidence(&x->r, st->fw->k) : 0.0);
        sense[ns].r = x->r;
        sense[ns].has_r = x->has_r;
        sense[ns].pos = x->best_pos;
        sense[ns].uses = x->best_uses;
        ns++;
    }
    if (!ns) { lp_free(sense_ids); lp_free(sense); return; }

    lp_id *parts=lp_alloc((size_t)lx->np*sizeof *parts);

    if (ns > 0 && st->pg && require_probes(st,1)) {
        lp_rating *lex_r = calloc((size_t)ns, sizeof(lp_rating));
        int64_t *lex_m = calloc((size_t)ns, sizeof(int64_t));
        uint8_t *lex_has = calloc((size_t)ns, 1);
        standings_into_reader(st->pg, st->rd, sense_ids, ns,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, lex_r, lex_m, lex_has);
        st->trips++; st->work.db_probes++;
        for (int i = 0; i < ns; i++) {
            if (!lex_has[i]) continue;
            /* The standing already sums games for this exact selection. */
            if (lx->has_usage && lex_m[i] > sense[i].uses) sense[i].uses = lex_m[i];
            double lc = lp_confidence(&lex_r[i], st->fw->k);
            sense[i].cc = sense[i].cc > 0.0 ? lp_cond_parallel(sense[i].cc, lc) : lc;
            if (!sense[i].has_r || lc > lp_confidence(&sense[i].r, st->fw->k)) {
                sense[i].r = lex_r[i];
                sense[i].has_r = 1;
                sense[i].cid = sense_ids[i];
            }
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx) {
                scx->force = lp_cond_parallel(scx->force, lp_cond_series(sense[i].force, lc));
                if (!scx->has_r || lc > lp_confidence(&scx->r, st->fw->k)) {
                    scx->r = lex_r[i]; scx->has_r = 1; scx->claim_id = sense_ids[i];
                }
                if (sense[i].cc > scx->chain_conf) scx->chain_conf = sense[i].cc;
                sense[i].force = scx->force;
            }
        }
        free(lex_r); free(lex_m); free(lex_has);
    }
    /* Resolve ROM entries locally and group any missing paths in one read. */
    reader_prefetch_direct(st->rd, sense_ids, (size_t)ns);
    if (lx->has_usage && ns > 0 && st->pg) {
        typedef struct { double tot; int cnt; } LemmaUsage;
        lp_idmap *lu = lp_idmap_sized(sizeof(LemmaUsage));
        for (int i = 0; i < ns; i++) {
            size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
            if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
            bool fresh = false;
            LemmaUsage *m = lp_idmap_at(lu, lp_idmap_put(lu, &parts[0], &fresh));
            if (fresh) memset(m, 0, sizeof *m);
            m->cnt++;
            if (sense[i].uses > 0) m->tot += (double)sense[i].uses;
        }
        for (int i = 0; i < ns; i++) {
            Cell *scx = cell_find(fd, &sense_ids[i]);
            if (scx && sense[i].uses > scx->best_uses) scx->best_uses = sense[i].uses;
            size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
            if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
            int64_t sl = lp_idmap_find(lu, &parts[0]);
            if (sl < 0) continue;
            const LemmaUsage *m = lp_idmap_at(lu, (size_t)sl);
            if (m->tot > 0.0 && m->cnt > 1) {
                double share = ((double)(sense[i].uses > 0 ? sense[i].uses : 0) + 1.0) / (m->tot + (double)m->cnt);
                sense[i].force = lp_cond_series(sense[i].force, share);
                sense[i].cc = lp_cond_parallel(sense[i].cc, share);
                if (scx) scx->force = sense[i].force;
            }
        }
        lp_idmap_free(lu);
    }

    typedef struct { Bits b; double force; int64_t uses; double max_cc; double *occ_cc; double score; int has_content; } LangVote;
    lp_idmap *votes = lp_idmap_sized(sizeof(LangVote));
    int nocc_lang = st->nocc > 0 ? st->nocc : 1;
    int any_role = 0;
    for (int j = 0; j < st->nocc && !any_role; j++)
        if (st->composed[j] && st->role[j] > 0.0) any_role = 1;
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
        if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
        const lp_id *lid = &parts[lx->lang];
        bool fresh = false;
        LangVote *lv = lp_idmap_at(votes, lp_idmap_put(votes, lid, &fresh));
        if (fresh) {
            memset(lv, 0, sizeof *lv);
            lv->occ_cc = lp_zalloc((size_t)nocc_lang * sizeof *lv->occ_cc);
        }
        Bits cover = sense[i].occ;
        bit_union(st->pool, &cover, &sense[i].nocc);
        bit_union(st->pool, &lv->b, &cover);
        for (int w = 0; w < position_words(st); w++) {
            for (uint64_t m = bit_word(&cover, w); m; m &= m - 1) {
                int j = w * 64 + __builtin_ctzll(m);
                if (j >= 0 && j < st->nocc && sense[i].cc > lv->occ_cc[j])
                    lv->occ_cc[j] = sense[i].cc;
            }
        }
        if (sense[i].uses > 0) lv->uses += sense[i].uses;
        if (sense[i].cc > lv->max_cc) lv->max_cc = sense[i].cc;
        lv->force = lp_cond_parallel(lv->force, sense[i].force);
    }

    /* Weight each language's prompt coverage continuously by a Hill-saturated
     * anchor weight w^6 / (w^6 + theta^6) (theta = firmware salience_floor)
     * times sqrt(sense_conf) so:
     *   - sub-floor function words ("is", "a") contribute near-zero weight and
     *     cannot let a 1-match foreign lemma hijack an English prompt;
     *   - multiple content anchors saturate toward 1 each so a single rare
     *     foreign word ("Translate chien into English") cannot outvote two
     *     English anchors, while a multi-word foreign prompt ("Wat is een boom?",
     *     "Qu'est-ce qu'un chat?") still beats a single English cognate. */
    double theta = (st->fw && st->fw->salience_floor > 0.0) ? st->fw->salience_floor : 0.0;
    double t2 = theta * theta, t6 = t2 * t2 * t2;
    double best_score = 0.0; int64_t best_uses = -1; double best_cc = -1.0, best_force = -1.0;
    size_t nv = lp_idmap_count(votes);
    for (size_t i = 0; i < nv; i++) {
        LangVote *lv = lp_idmap_at(votes, i);
        double sc = 0.0;
        for (int w = 0; w < position_words(st); w++) {
            for (uint64_t m = bit_word(&lv->b, w); m; m &= m - 1) {
                int j = w * 64 + __builtin_ctzll(m);
                if (j < 0 || j >= st->nocc) continue;
                double wj = 1.0;
                if (any_role) {
                    double r = st->role[j] > 0.0 ? st->role[j] : 0.0;
                    if (!theta || r >= theta) lv->has_content = 1;
                    if (t6 > 0.0) {
                        double r2 = r * r, r6 = r2 * r2 * r2;
                        wj = r6 / (r6 + t6);
                    } else {
                        wj = r;
                    }
                } else {
                    lv->has_content = 1;
                }
                double cs = lv->occ_cc[j] > 0.0 ? sqrt(lp_clamp01(lv->occ_cc[j])) : 0.1;
                sc += wj * cs;
            }
        }
        lv->score = sc;
        if (!lv->has_content) continue;
        if (sc > best_score + 1e-9 ||
            (fabs(sc - best_score) <= 1e-9 && lv->uses > best_uses) ||
            (fabs(sc - best_score) <= 1e-9 && lv->uses == best_uses && lv->max_cc > best_cc + 1e-6) ||
            (fabs(sc - best_score) <= 1e-9 && lv->uses == best_uses && fabs(lv->max_cc - best_cc) <= 1e-6 && lv->force > best_force)) {
            best_score = sc; best_uses = lv->uses; best_cc = lv->max_cc; best_force = lv->force;
        }
    }
    /* Require at least one anchor/content word above firmware salience_floor
     * to have voted before locking prompt language from OMW, so a single
     * sub-floor function word homograph (e.g. English "is" = Norwegian "ice")
     * never locks a foreign language on code/identifier prompts. */
    if (best_score > 0.0) {
        for (size_t i = 0; i < nv; i++) {
            const LangVote *lv = lp_idmap_at(votes, i);
            if (!lv->has_content) continue;
            if (lv->score >= best_score - 1e-9 && lv->uses == best_uses &&
                lv->max_cc >= best_cc - 1e-6 && lv->force >= best_force - 1e-6) {
                lp_reserve((void **)&st->lang,&st->lang_cap,(size_t)st->nlang+1,sizeof *st->lang);
                st->lang[st->nlang++] = *lp_idmap_key(votes, i);
            }
        }
    }
    for (size_t i = 0; i < nv; i++) lp_free(((LangVote *)lp_idmap_at(votes, i))->occ_cc);
    lp_idmap_free(votes);

    expand_lang_equivalences(st, &st->lang, &st->lang_cap, &st->nlang);

    /* Mask-guided POS-filtered sense disambiguation (Plane 2 + Plane 4):
     * Batch-fetch entity.mask for candidate CILI concepts once (~1 ms PK lookup),
     * cache the masks on the promoted cells, and continuously attenuate cross-POS
     * homonym senses (e.g. knife:VERB when the prompt resolved knife:NOUN, or
     * fly:NOUN when the prompt resolved fly:VERB) by st->fw->lambda. */
    const lp_highway *shw = lp_highway_map(NULL);
    const lp_bank *upos_bk = shw ? lp_highway_bank(shw, "upos") : NULL;
    lp_idmap *c_mask_map = NULL;
    if (!st->witness_scoped && st->pg && upos_bk && lx->concept >= 0 && lx->concept < lx->np &&
        ns > 0 && require_probes(st, 1)) {
        c_mask_map = lp_idmap_sized(sizeof(uint64_t));
        for (int i = 0; i < ns; i++) {
            size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
            if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np) != np) continue;
            lp_idmap_put(c_mask_map, &parts[lx->concept], NULL);
        }
        size_t ncm = lp_idmap_count(c_mask_map);
        if (ncm > 0) {
            lp_mask *cm = lp_zalloc(ncm * sizeof *cm);
            uint8_t *ch = lp_zalloc(ncm);
            posting_stats_of(st->pg, lp_idmap_keys(c_mask_map), (int)ncm, cm, ch, NULL);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ncm;
            for (size_t k = 0; k < ncm; k++)
                *(uint64_t *)lp_idmap_at(c_mask_map, k) = ch[k] ? cm[k] : 0u;
            lp_free(ch); lp_free(cm);
        }
    }

    Bits inlang_occ = {0};
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
        if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
        int lang_ok = (st->nlang == 0);
        for (int y = 0; y < st->nlang && !lang_ok; y++) {
            if (lp_id_eq(&parts[lx->lang], &st->lang[y])) lang_ok = 1;
        }
        Cell *scx = cell_find(fd, &sense_ids[i]);
        if (!lang_ok) {
            if (scx) scx->lateral_hop = 1;
            continue;
        }
        if (c_mask_map && upos_bk) {
            const uint64_t *cmp = lp_idmap_lookup(c_mask_map, &parts[lx->concept]);
            uint64_t cmask = cmp ? *cmp : 0u;
            uint64_t cupos = cmask & lp_mask_field(upos_bk);
            if (cupos != 0u) {
                int any_resolved = 0, any_match = 0;
                for (int j = 0; j < st->nocc && !any_match; j++) {
                    if (!bit_test(&sense[i].occ, j) && !bit_test(&sense[i].nocc, j)) continue;
                    if (lp_id_eq(&st->role_read[j], &(lp_id){{0}})) { any_match = 1; break; }
                    any_resolved = 1;
                    int64_t slot = lp_highway_slot(shw, upos_bk->list, &st->role_read[j]);
                    if (slot >= 0 && lp_mask_has(cmask, upos_bk, (uint32_t)slot)) any_match = 1;
                }
                if (any_resolved && !any_match) {
                    sense[i].force = lp_cond_series(sense[i].force, st->fw->lambda);
                    sense[i].cc = lp_cond_series(sense[i].cc, st->fw->lambda);
                    if (scx) scx->force = lp_cond_series(scx->force, st->fw->lambda);
                }
            }
        }
        bit_union(st->pool, &inlang_occ, &sense[i].occ);
        promote_sense_concept(st, fd, lx, &sense_ids[i], &sense[i], parts, np);
        if (c_mask_map) {
            const uint64_t *cmp = lp_idmap_lookup(c_mask_map, &parts[lx->concept]);
            Cell *cx = cell_find(fd, &parts[lx->concept]);
            if (cx && cmp && *cmp) { cx->mask = *cmp; cx->has_mask = 1; }
        }
    }
    lp_idmap_free(c_mask_map);

    /* Firmware label_reading framing operator (e.g. "What is the name/title of X?"
     * in any attested OMW language via CILI label_reading + UD ADP): when the
     * leading open anchor of a sentence carries an attested in-language
     * label_reading concept, is followed immediately by an attested ADP, and
     * additional open anchors follow in the same sentence, it asks for the
     * realization of the target rather than a separate graph relation. Attenuate
     * its obligation weight by firmware lambda so downstream Wikidata, lexical,
     * and Merkle DAG stages solve the underlying anchors uniformly. */
    if (st->fw && st->fw->nlabel_reading > 0 && upos_bk && shw) {
        const lp_tier0_record *r_adp = lp_highway_at(shw, upos_bk->list, LP_UPOS_SLOT_ADP);
        if (r_adp) {
            double mean_lr = lp_mean_composed_role(st);
            for (int j = 0; j < st->fw->nlabel_reading; j++) {
                Cell *op = cell_find(fd, &st->fw->label_reading_id[j]);
                if (!op || !op->inlang || op->activity_origin || !(op->lexical_conf > 0.0)) continue;
                for (int o = 0; o < st->nocc; o++) {
                    if (!bit_test(&op->lexical_support, o) || !bit_test(&st->open, o) ||
                        st->polarity[o] < 0 || !lp_is_anchor_occ(st, o, mean_lr)) continue;
                    unsigned sent = st->sentence[o];
                    int prev_anc = 0;
                    for (int p = 0; p < o; p++) {
                        if (st->sentence[p] == sent && bit_test(&st->open, p) &&
                            lp_is_anchor_occ(st, p, mean_lr)) { prev_anc = 1; break; }
                    }
                    if (prev_anc) continue;
                    int next_comp = -1;
                    for (int k = o + 1; k < st->nocc && st->sentence[k] == sent; k++) {
                        if (st->composed[k]) { next_comp = k; break; }
                    }
                    if (next_comp < 0 || !lp_id_eq(&st->role_read[next_comp], &r_adp->id)) continue;
                    int after_anc = 0;
                    for (int k = next_comp + 1; k < st->nocc && st->sentence[k] == sent; k++) {
                        if (bit_test(&st->open, k) && lp_is_anchor_occ(st, k, mean_lr)) { after_anc = 1; break; }
                    }
                    if (!after_anc) continue;
                    st->role[o] = lp_cond_series(st->role[o], st->fw->lambda);
                    Bits clr = {0};
                    bit_set(st->pool, &clr, o);
                    bit_clear(st->pool, &op->lexical_support, &clr);
                    if (!bit_any(&op->lexical_support)) op->lexical_conf = 0.0;
                }
            }
        }
    }

    Bits tr_occ = {0};
    resolve_target_lang(st, fd, &inlang_occ, &tr_occ);
    /* Under an active firmware translation operator:
     * 1) If an explicit source language was named (e.g. "Translate chat from
     *    French into English"), promote senses in that source language for
     *    source occurrences even if the surface also exists in the prompt
     *    language ("chat" in English vs French), superseding wrong-language
     *    senses on those source concepts.
     * 2) Otherwise promote foreign-language senses for uncovered source words
     *    ("Translate chien into English"). */
    if (st->ntarget_lang > 0 && bit_any(&tr_occ)) {
        if (st->nsource_lang > 0) {
            Bits framed = tr_occ;
            bit_union(st->pool, &framed, &st->target_lang_support);
            bit_union(st->pool, &framed, &st->source_lang_support);
            /* Clear wrong-language senses previously promoted for source-word
             * occurrences so an explicit source language ("from French") wins
             * cleanly over homographs in the prompt language ("chat"). */
            for (int z = 0; z < fd->n; z++) {
                Cell *cx = &fd->c[z];
                if (!(cx->lexical_conf > 0.0) || lp_id_eq(&cx->origin_sense, &(lp_id){{0}})) continue;
                if (bit_count_and(&cx->lexical_support, &framed) > 0) continue;
                lp_id olang = {{0}};
                int in_src = 0;
                if (reader_field(st->rd, &cx->origin_sense, (size_t)lx->np, (size_t)lx->lang, &olang)) {
                    for (int y = 0; y < st->nsource_lang && !in_src; y++)
                        in_src = lp_id_eq(&olang, &st->source_lang[y]);
                }
                if (!in_src) {
                    cx->lexical_conf = 0.0;
                    memset(&cx->lexical_support, 0, sizeof cx->lexical_support);
                    memset(&cx->lexical_occs, 0, sizeof cx->lexical_occs);
                    cx->origin_claim = cx->origin_sense = (lp_id){{0}};
                }
            }
            for (int i = 0; i < ns; i++) {
                Bits rem = sense[i].occ;
                bit_intersect(st->pool, &rem, &st->open);
                bit_clear(st->pool, &rem, &framed);
                if (!bit_any(&rem)) continue;
                size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
                if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np) != np) continue;
                int in_src = 0;
                for (int y = 0; y < st->nsource_lang && !in_src; y++)
                    in_src = lp_id_eq(&parts[lx->lang], &st->source_lang[y]);
                if (!in_src) continue;
                promote_sense_concept(st, fd, lx, &sense_ids[i], &sense[i], parts, np);
            }
        }
        Bits skip_occ = inlang_occ;
        bit_union(st->pool, &skip_occ, &tr_occ);
        bit_union(st->pool, &skip_occ, &st->target_lang_support);
        if (st->nsource_lang > 0) bit_union(st->pool, &skip_occ, &st->source_lang_support);
        for (int pass = 0; pass < 2; pass++) {
            Bits promoted_pass = {0};
            for (int i = 0; i < ns; i++) {
                Bits rem = sense[i].occ;
                bit_intersect(st->pool, &rem, &st->open);
                bit_clear(st->pool, &rem, &skip_occ);
                if (!bit_any(&rem)) continue;
                size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
                if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np) != np) continue;
                int in_target = 0;
                for (int y = 0; y < st->ntarget_lang && !in_target; y++)
                    in_target = lp_id_eq(&parts[lx->lang], &st->target_lang[y]);
                if (pass == 0 && in_target) continue;
                promote_sense_concept(st, fd, lx, &sense_ids[i], &sense[i], parts, np);
                bit_union(st->pool, &promoted_pass, &rem);
            }
            bit_union(st->pool, &skip_occ, &promoted_pass);
        }
    }
    lp_free(parts); lp_free(sense_ids); lp_free(sense);
}
