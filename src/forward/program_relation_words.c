/* Firmware-directed lexical neighborhoods for ordered trajectory evidence. */
#include "program_endpoints.h"
#include <limits.h>
#include <math.h>

static void nbr_put_max(lp_idmap *m, const lp_id *id, double w){
    if (!m || !id || !(w > 0.0)) return;
    bool fresh = false;
    double *slot = lp_idmap_at(m, lp_idmap_put(m, id, &fresh));
    if (fresh || w > *slot) *slot = w;
}

/* Reuse the resolver's standing election. A mask alone only nominates
 * possible readings. A secondary sense with weaker grammatical evidence
 * cannot turn a matching spelling into an occurrence of the requested role. */
static void qualify_roles(State *st,const lp_highway *hw,int occ,lp_idmap *words,
                          const lp_mask *masks){
    const Firmware *fw=st->fw;
    const lp_bank *bank=lp_role_bank(hw,fw);
    const lp_id *tag=st->role_read+occ;
    if (!bank || !fw->nrole || lp_id_eq(tag,&(lp_id){{0}})) return;
    int64_t slot=lp_highway_slot(hw,bank->list,tag);
    if (slot<0) return;
    size_t n=lp_idmap_count(words);
    int64_t *slots=lp_alloc((size_t)fw->nrole*sizeof *slots);
    for (int r=0;r<fw->nrole;r++) slots[r]=lp_highway_slot(hw,bank->list,fw->id.role+r);
    Ids claims={0};
    lp_vec(int) roles={0};
    size_t *ends=lp_zalloc((n+1)*sizeof *ends);
    for (size_t i=0;i<n;i++) {
        int ambiguous=0;
        for (int r=0;r<fw->nrole;r++)
            if (slots[r]>=0 && slots[r]!=slot && lp_mask_has(masks[i],bank,(uint32_t)slots[r]))
                ambiguous=1;
        if (ambiguous && !lp_mask_has(masks[i],bank,(uint32_t)slot))
            *(double *)lp_idmap_at(words,i)=0.0;
        else if (ambiguous) for (int r=0;r<fw->nrole;r++) {
            if (slots[r]<0 || !lp_mask_has(masks[i],bank,(uint32_t)slots[r])) continue;
            lp_id pair[]={*lp_idmap_key(words,i),fw->id.role[r]},claim;
            lp_id_compose(pair,2,&claim);
            lp_push(&claims,claim); lp_push(&roles,r);
        }
        ends[i+1]=claims.n;
    }
    if (claims.n>INT_MAX) st->path_error=1;
    else if (claims.n && require_probes(st,1+(claims.n-1)/DB_ID_WINDOW)) {
        lp_rating *ratings=lp_alloc(claims.n*sizeof *ratings);
        uint8_t *has=lp_alloc(claims.n);
        standings_ids_of(st->pg,claims.v,(int)claims.n,ratings,NULL,has);
        size_t trips=1+(claims.n-1)/DB_ID_WINDOW;
        st->trips+=trips; st->work.db_probes+=trips;
        for (size_t i=0;i<n;i++) if (ends[i+1]>ends[i]) {
            lp_id winner={{0}},proof={{0}};
            double best=0.0,lower=0.0;
            for (size_t j=ends[i];j<ends[i+1];j++) if (has[j]) {
                st->work.rows_scanned++;
                lp_program_role_vote(fw,roles.v[j],claims.v[j],ratings+j,
                                     &winner,&proof,&best,&lower,NULL);
            }
            if (!lp_id_eq(&winner,tag)) *(double *)lp_idmap_at(words,i)=0.0;
        }
        lp_free(has); lp_free(ratings);
    }
    lp_free(ends); lp_vec_free(&roles); lp_vec_free(&claims); lp_free(slots);
}

/* Unwrap each frontier once. Only a compatible lexical form actually
 * found on the pivot's testified paths can open a further specialization.
 * Keep the direction and the originating sense for each next wave. */
static void project_forms(State *st,const lp_highway *hw,int occ,lp_idmap *syn_w,
                          size_t first,const lp_idmap *observed,lp_idmap *out,lp_idmap *next){
    Ids active={0};
    for (size_t i=first;i<lp_idmap_count(syn_w);i++)
        if (*(double *)lp_idmap_at(syn_w,i)>0.0) lp_push(&active,*lp_idmap_key(syn_w,i));
    if (!active.n || envelope_hit(st)) { lp_vec_free(&active); return; }
    LexicalRows lr=read_lexical_rows_langs(st,active.v,(int)active.n,st->lang,st->nlang);
    lp_idmap *words=lp_idmap_sized(sizeof(double));
    for (int i=0;i<lr.n;i++) {
        const LexicalRow *r=lr.rows+i;
        if (!lp_is_uax29_word_atom_id(&r->word)) continue;
        const double *w=lp_idmap_lookup(syn_w,active.v+r->src);
        nbr_put_max(words,&r->word,*w);
    }
    size_t n=lp_idmap_count(words);
    if (n && require_probes(st,1)) {
        LpPostingStats *stats=lp_zalloc(n*sizeof *stats);
        lp_mask *masks=lp_zalloc(n*sizeof *masks);
        posting_stats_of(st->pg,lp_idmap_keys(words),(int)n,masks,NULL,stats);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=n;
        qualify_roles(st,hw,occ,words,masks);
        for (size_t i=0;i<n;i++) {
            double *w=lp_idmap_at(words,i);
            if (!(stats[i].df>0 && stats[i].total>0)) { *w=0.0; continue; }
            double info=lp_clamp01(stats[i].info_bits/log2((double)stats[i].total+1.0));
            nbr_put_max(out,lp_idmap_key(words,i),*w*info);
        }
        lp_free(masks); lp_free(stats);
    }
    for (int i=0;next && i<lr.n;i++) {
        const LexicalRow *r=lr.rows+i;
        const double *w=lp_idmap_lookup(words,&r->word);
        if (w && *w>0.0 && lp_idmap_find(observed,&r->word)>=0)
            lp_idmap_put(next,active.v+r->src,NULL);
    }
    lp_idmap_free(words); lp_free(lr.rows); lp_vec_free(&active);
}

void lp_program_relation_words(State *st,const Field *fd,const lp_highway *hw,int occ,
                               int is_propn_occ,const lp_idmap *observed,lp_idmap *rel_nbr){
    const Firmware *fw = st->fw;
    double hop_keep = lp_clamp01(1.0 - fw->lambda);

    nbr_put_max(rel_nbr, &st->occ[occ], 1.0);
    if (st->has_occ_lower[occ]) nbr_put_max(rel_nbr, &st->occ_lower[occ], 0.98);

    /* Proper-noun individuals (e.g. "Paris") match only themselves, never taxonomy parents. */
    if (is_propn_occ) return;
    if (!hw || !st->nlang || !st->lexical.np || envelope_hit(st)) return;

    Bits occ_mask = {0};
    bit_set(st->pool, &occ_mask, occ);
    lp_idmap *syn_w = lp_idmap_sized(sizeof(double));

    /* 1. Harvest CILI synsets already resolved for this anchor in Field. */
    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (!(x->lexical_conf > 0.0) || !bit_count_and(&x->lexical_support, &occ_mask)) continue;
        lp_id sid = !lp_id_eq(&x->lexical_concept, &(lp_id){{0}}) ? x->lexical_concept : x->id;
        if (hw && lp_highway_contains(hw, &sid)) nbr_put_max(syn_w, &sid, hop_keep);
    }

    /* 2. If claim-saturated in initial holders, resolve its in-language senses directly. */
    if (lp_idmap_count(syn_w) == 0 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) && require_probes(st, 1)) {
        Ids okeys = {0};
        lp_push(&okeys, st->occ[occ]);
        if (st->has_occ_lower[occ]) lp_push(&okeys, st->occ_lower[occ]);
        EndpointRows sr = read_filtered_endpoints(st, okeys.v, (int)okeys.n, &st->lexical.sense, 1);
        lp_vec_free(&okeys);
        lp_idmap *tuples = lp_idmap_new();
        for (int r = 0; r < sr.n; r++) {
            if (!(sr.rows[r].r.rating>LP_GLICKO_RATING) || !sr.rows[r].claim || !sr.rows[r].stood || !sr.rows[r].path || sr.rows[r].path_len <= 0) continue;
            lp_path pp = lp_path_of(sr.rows[r].path, (size_t)sr.rows[r].path_len);
            if (pp.n == 3) {
                lp_id tup = lp_path_id(pp, 2);
                lp_idmap_put(tuples, &tup, NULL);
            }
        }
        release_endpoint_rows(&sr);
        size_t nt = lp_idmap_count(tuples);
        if (nt > 0 && !envelope_hit(st)) {
            uint64_t rt0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lp_idmap_keys(tuples), nt);
            uint64_t rdt = reader_trips(st->rd) - rt0;
            st->trips += rdt; st->work.db_probes += rdt;
            lp_id parts[4];
            for (size_t i = 0; i < nt; i++) {
                const lp_id *tid = lp_idmap_key(tuples, i);
                if (reader_parts(st->rd, tid, parts, 4) != (size_t)st->lexical.np) continue;
                int lang_ok = 0;
                for (int y = 0; y < st->nlang && !lang_ok; y++)
                    lang_ok = lp_id_eq(&parts[st->lexical.lang], &st->lang[y]);
                if (!lang_ok) continue;
                const lp_id *cid = &parts[st->lexical.concept];
                if (!hw || lp_highway_contains(hw, cid)) nbr_put_max(syn_w, cid, hop_keep);
            }
        }
        lp_idmap_free(tuples);
    }

    size_t n_base = lp_idmap_count(syn_w);
    if (n_base == 0 || envelope_hit(st)) { lp_idmap_free(syn_w); return; }

    /* Match every resolved sense by grammatical role before following taxonomy edges. */
    Ids gen_rels = {0}, spec_rels = {0}, both_rels = {0};
    for (int i = 0; i < fw->ngeneralize_relation; i++) {
        lp_push(&gen_rels, fw->id.generalize[i]);
        lp_push(&both_rels, fw->id.generalize[i]);
    }
    for (int i = 0; i < fw->nspecialize_relation; i++) {
        lp_push(&spec_rels, fw->id.specialize[i]);
        lp_push(&both_rels, fw->id.specialize[i]);
    }

    Ids base_wave = {0};
    {
        const lp_id *bk = lp_idmap_keys(syn_w);
        size_t chk_n = n_base;
        lp_mask *bmasks = lp_zalloc(chk_n * sizeof *bmasks);
        LpPostingStats *bs = lp_zalloc(chk_n * sizeof *bs);
        const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
        int64_t occ_upos_slot = (upos_bk && !lp_id_eq(&st->role_read[occ], &(lp_id){{0}}))
            ? lp_highway_slot(hw, upos_bk->list, &st->role_read[occ]) : -1;
        if (require_probes(st, 1)) {
            posting_stats_of(st->pg, bk, (int)chk_n, bmasks, NULL, bs);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)chk_n;
            /* Filter base synsets to match the prompt anchor's resolved UPOS (e.g. capital[NOUN]
             * excludes capital[ADJ]="principal/major" cross-POS sense drift). */
            for (size_t i = 0; i < chk_n; i++) {
                if (bs[i].df <= 0) continue;
                if (upos_bk && occ_upos_slot >= 0 && occ_upos_slot < 17) {
                    int any_upos = 0;
                    for (int s = 0; s < 17 && !any_upos; s++)
                        any_upos = lp_mask_has(bmasks[i], upos_bk, s);
                    if (any_upos && !lp_mask_has(bmasks[i], upos_bk, (int)occ_upos_slot)) {
                        *(double *)lp_idmap_at(syn_w, i) = 0.0;
                        continue;
                    }
                }
                lp_push(&base_wave, bk[i]);
            }
        }
        lp_free(bs);
        lp_free(bmasks);
    }

    /* The first edge can go either way. After an upward edge, move
     * strictly downwards. Re-enter only through witnessed lexical forms.
     * The firmware bounds both layer rounds and graph distance. */
    lp_idmap *wave=lp_idmap_new();
    for (size_t k=0;k<base_wave.n;k++) lp_idmap_put(wave,base_wave.v+k,NULL);
    int depth=fw->rounds<fw->hops ? fw->rounds : fw->hops;
    size_t projected=0;
    for (int hop=1;hop<=depth && lp_idmap_count(wave) && both_rels.n && !envelope_hit(st);hop++) {
        const lp_id *ids=lp_idmap_keys(wave);
        EndpointRows edges=read_filtered_endpoints(st,ids,(int)lp_idmap_count(wave),
                                                   both_rels.v,(int)both_rels.n);
        lp_idmap *next=lp_idmap_new();
        for (int i=0;i<edges.n;i++) {
            const Hold *h=edges.rows+i;
            if (!h->stood || !(h->r.rating>LP_GLICKO_RATING)) continue;
            lp_path path=lp_path_of(h->path,(size_t)h->path_len);
            if (path.n!=3 || lp_path_len(path)!=3) continue;
            lp_id src=ids[h->src],a=lp_path_id(path,0),rel=lp_path_id(path,1),b=lp_path_id(path,2);
            bool forward=lp_id_eq(&src,&a);
            if (!forward && !lp_id_eq(&src,&b)) continue;
            lp_id other=forward ? b : a;
            bool up=false,down=false;
            for (size_t j=0;j<gen_rels.n;j++) if (lp_id_eq(&rel,gen_rels.v+j)) {
                up|=forward; down|=!forward;
            }
            for (size_t j=0;j<spec_rels.n;j++) if (lp_id_eq(&rel,spec_rels.v+j)) {
                up|=!forward; down|=forward;
            }
            if ((!down && !(hop==1 && up)) || !lp_highway_contains(hw,&other)) continue;
            const double *w=lp_idmap_lookup(syn_w,&src);
            if (!w || !(*w>0.0)) continue;
            if (hop==1 && up) lp_idmap_put(next,&other,NULL);
            nbr_put_max(syn_w,&other,*w*hop_keep);
        }
        release_endpoint_rows(&edges);
        lp_idmap_free(wave);
        wave=next;
        if (hop>1) {
            project_forms(st,hw,occ,syn_w,projected,observed,rel_nbr,hop<depth ? wave : NULL);
            projected=lp_idmap_count(syn_w);
        }
    }
    if (projected<lp_idmap_count(syn_w))
        project_forms(st,hw,occ,syn_w,projected,observed,rel_nbr,NULL);
    lp_idmap_free(wave);
    lp_vec_free(&base_wave);
    lp_vec_free(&both_rels);
    lp_vec_free(&spec_rels);
    lp_vec_free(&gen_rels);
    lp_idmap_free(syn_w);
}
