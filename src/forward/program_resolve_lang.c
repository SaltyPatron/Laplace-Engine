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

void resolve_prompt_langs(State *st, Field *fd){
    if (!st || !fd || !st->rd || !st->fw->lexical[0][0]) return;
    st->nlang = 0;
    if (!st->lexical.np && !lexicalization_of(st->c, st->fw, &st->lexical)) return;
    const Lexicalization *lx = &st->lexical;
    if (lx->lang < 0 || lx->lang >= lx->np) return;

    /* Bridges belong to the field. Their count is independent of the
     * prompt's occurrence bitset. Keep every supported bridge in order. */
    typedef struct {
        lp_id cid; Bits occ, nocc, docc; double force, cc;
        lp_rating r; int has_r; uint64_t pos; int64_t uses;
    } Sense;
    size_t bridges=0;
    for (int z=0;z<fd->n;z++) bridges+=fd->c[z].bridge!=0;
    if (!bridges) return;
    lp_id *sense_ids=lp_alloc(bridges*sizeof *sense_ids);
    Sense *sense=lp_alloc(bridges*sizeof *sense);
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

    typedef struct { Bits b; double force; int64_t uses; double max_cc; } LangVote;
    lp_idmap *votes = lp_idmap_sized(sizeof(LangVote));
    for (int i = 0; i < ns; i++) {
        size_t np = reader_parts(st->rd, &sense_ids[i], NULL, 0);
        if (np != (size_t)lx->np || reader_parts(st->rd, &sense_ids[i], parts, np)!=np) continue;
        const lp_id *lid = &parts[lx->lang];
        bool fresh = false;
        LangVote *lv = lp_idmap_at(votes, lp_idmap_put(votes, lid, &fresh));
        if (fresh) memset(lv, 0, sizeof *lv);
        bit_union(st->pool, &lv->b, &sense[i].occ);
        bit_union(st->pool, &lv->b, &sense[i].nocc);
        if (sense[i].uses > 0) lv->uses += sense[i].uses;
        if (sense[i].cc > lv->max_cc) lv->max_cc = sense[i].cc;
        lv->force = lp_cond_parallel(lv->force, sense[i].force);
    }

    int best_cnt = 0; int64_t best_uses = -1; double best_cc = -1.0, best_force = -1.0;
    size_t nv = lp_idmap_count(votes);
    for (size_t i = 0; i < nv; i++) {
        const LangVote *lv = lp_idmap_at(votes, i);
        int cnt = bit_count_and(&lv->b, &lv->b);
        if (cnt > best_cnt ||
            (cnt == best_cnt && lv->uses > best_uses) ||
            (cnt == best_cnt && lv->uses == best_uses && lv->max_cc > best_cc + 1e-6) ||
            (cnt == best_cnt && lv->uses == best_uses && fabs(lv->max_cc - best_cc) <= 1e-6 && lv->force > best_force)) {
            best_cnt = cnt; best_uses = lv->uses; best_cc = lv->max_cc; best_force = lv->force;
        }
    }
    if (best_cnt > 0) {
        for (size_t i = 0; i < nv; i++) {
            const LangVote *lv = lp_idmap_at(votes, i);
            if (bit_count_and(&lv->b, &lv->b) == best_cnt && lv->uses == best_uses &&
                lv->max_cc >= best_cc - 1e-6 && lv->force >= best_force - 1e-6) {
                lp_reserve((void **)&st->lang,&st->lang_cap,(size_t)st->nlang+1,sizeof *st->lang);
                st->lang[st->nlang++] = *lp_idmap_key(votes, i);
            }
        }
    }
    lp_idmap_free(votes);

    if (st->nlang > 0 && lx->neq > 0 && st->pg) {
        int base_nl = st->nlang;
        /* A firmware equivalence is an interior predicate on a witnessed
         * claim. Intersect all the declared heads with the original language
         * endpoints once. Retain declaration order when appending aliases. */
        EndpointRows aliases=read_equivalences(st,st->lang,base_nl);
        Hold *eh=aliases.rows;
        if (!st->fw->fan && aliases.n>1) lp_sort(eh,(size_t)aliases.n,sizeof *eh,hold_order);
        Ids eq_pts = { 0 };
        for (int k = 0; k < lx->neq; k++) {
            for (int r = 0; r < aliases.n; r++) {
                int s_ = eh[r].src;
                lp_path path=endpoint_path(eh+r);
                if (!lp_path_middle_any(path,lx->eq+k,1)) continue;
                path_into(&eq_pts,path);
                int o = lp_tuple_other(eq_pts.v, eq_pts.n, &st->lang[s_]);
                if (o < 0) continue;
                int dup = 0;
                for (int y = 0; y < st->nlang && !dup; y++) dup = lp_id_eq(&st->lang[y], &eq_pts.v[o]);
                if (!dup) {
                    lp_reserve((void **)&st->lang,&st->lang_cap,(size_t)st->nlang+1,sizeof *st->lang);
                    st->lang[st->nlang++] = eq_pts.v[o];
                }
            }
        }
        lp_vec_free(&eq_pts);
        release_endpoint_rows(&aliases);
    }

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
        if (scx) scx->inlang = 1;
        if (lx->concept >= 0 && lx->concept < lx->np) {
            /* Verify the incoming sense edge before the concept is
             * promoted. Allocating the concept may relocate the field. */
            lp_id origin[3] = {parts[0], lx->sense, sense_ids[i]}, joined;
            lp_id_compose(origin, 3, &joined);
            Bits coverage = {0};
            double confidence = 0.0;
            if (scx && lp_id_eq(&scx->evidence, &joined) &&
                bit_count_and(&scx->evidence_support, &st->open) > 0) {
                coverage = scx->evidence_support;
                confidence = sense[i].cc > 0.0
                    ? lp_cond_series(scx->evidence_conf, sense[i].cc)
                    : scx->evidence_conf;
            }
            Cell *cx = cell(fd, &parts[lx->concept]);
            int covered = bit_count_and(&coverage, &st->open);
            int prior = bit_count_and(&cx->lexical_support, &st->open);
            if (confidence > 0.0 && (covered > prior || (covered == prior &&
                (confidence > cx->lexical_conf || (confidence == cx->lexical_conf &&
                 memcmp(joined.b, cx->origin_claim.b, sizeof joined.b) < 0))))) {
                cx->origin_claim = joined;
                cx->origin_sense = sense_ids[i];
                cx->lexical_support = coverage;
                cx->lexical_conf = confidence;
            }
            if (confidence > 0.0 && covered > 0) {
                bit_union(st->pool, &cx->spec_support, &coverage);
                cx->spec_conf = cx->spec_conf > 0.0 ? lp_cond_parallel(cx->spec_conf, confidence) : confidence;
                if (lp_id_eq(&cx->spec_claim, &(lp_id){{0}})) cx->spec_claim = joined;
            }
            cx->layer = 0;
            cx->lateral_hop = 0;
            cx->onward = ROUTE_OPEN;
            cx->inlang = 1;
            cx->force = lp_cond_parallel(cx->force, sense[i].force);
            if (sense[i].uses > cx->best_uses) cx->best_uses = sense[i].uses;
            if (sense[i].pos > 0 && (!cx->best_pos || sense[i].pos < cx->best_pos)) cx->best_pos = sense[i].pos;
            cx->routes[R_CLAIM]++;
            bit_union(st->pool, &cx->support, &sense[i].occ);
            bit_union(st->pool, &cx->neg_support, &sense[i].nocc);
            bit_union(st->pool, &cx->direct_support, &sense[i].docc);
            if (sense[i].has_r && (!cx->has_r || sense[i].cc > cx->chain_conf)) {
                cx->r = sense[i].r;
                cx->has_r = 1;
                cx->via = sense_ids[i];
                cx->rel = lx->sense;
                cx->claim_id = sense[i].cid;
            }
            if (sense[i].cc > cx->chain_conf) cx->chain_conf = sense[i].cc;
            if (st->fw->walks > 0 && st->fw->steps > 0) {
                if (!st->walk_am) st->walk_am = lp_idmap_new();
                bool f_s = false;
                size_t sl_s = lp_idmap_put(st->walk_am, &sense_ids[i], &f_s);
                if (f_s) {
                    lp_reserve((void **)&st->walk_adj, &st->walk_acap, (size_t)st->walk_nadj + 1, sizeof(Adj));
                    memset(&st->walk_adj[st->walk_nadj], 0, sizeof(Adj));
                    sl_s = (size_t)st->walk_nadj++;
                }
                Adj *ax = &st->walk_adj[sl_s];
                int dup_h = 0;
                for (int hk = 0; hk < ax->n && !dup_h; hk++) dup_h = lp_id_eq(&ax->h[hk].to, &parts[lx->concept]);
                if (!dup_h) {
                    double hw_w = sense[i].cc > 0.0 ? sense[i].cc : 1.0;
                    lp_reserve((void **)&ax->h, &ax->cap, (size_t)ax->n + 1, sizeof(Hop_));
                    ax->h[ax->n++] = (Hop_){ .to=parts[lx->concept], .entity=sense_ids[i],
                        .relation=lx->sense, .arity=(uint32_t)np, .position=(uint32_t)lx->concept, .w=hw_w };
                    if (ax->complete) lp_program_walk_index(ax);
                }
            }
        }
    }
    lp_free(parts); lp_free(sense_ids); lp_free(sense);
}
