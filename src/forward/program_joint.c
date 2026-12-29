#include "program_joint.h"

/* Count scope occurrences deferred by query-conditioned hub deferral (hub==2).
 * Missing keys or DB-truncated postings (hub==1) yield INT_MAX because an
 * arbitrary claim could have been dropped. When only a strict subset of scope
 * anchors were query-deferred (hub==2), at least one anchor has a complete
 * claim posting list, so any claim touching only deferred anchors covers at
 * most `deferred_count` anchors. */
static int incomplete_scope_count(const State *st,const lp_idmap *keys,const int *hub,const Bits *scope,int need){
    if (!st->witness_positions || !keys || !hub) return INT_MAX;
    int check_scope = scope && bit_any(scope);
    Bits deferred = {0};
    for (size_t k=0;k<lp_idmap_count(st->witness_positions);k++){
        const WitnessPositions *w=lp_idmap_at(st->witness_positions,k);
        if (!bit_any(&w->positions) && !bit_any(&w->span)) continue;
        if (check_scope && !bit_count_and(&w->positions,scope) && !bit_count_and(&w->span,scope)) continue;
        int64_t i=lp_idmap_find(keys,lp_idmap_key(st->witness_positions,k));
        if (i<0 || hub[2*i]==1) return INT_MAX;
        if (hub[2*i]==2) {
            bit_union(st->pool, &deferred, &w->positions);
            bit_union(st->pool, &deferred, &w->span);
        }
    }
    if (!bit_any(&deferred)) return 0;
    int dcnt = check_scope ? bit_count_and(&deferred, scope) : bit_count_and(&deferred, &st->open);
    if (need <= 0 || dcnt >= need) return INT_MAX;
    return dcnt;
}

/* A predicate hit need not be linked via an endpoint. For claims with
 * interior arguments, overestimate by counting every possible reading
 * of every vertex, including mutually exclusive readings. */
int lp_joint_claim_bound(const State *st,const lp_idmap *keys,const int *hub,
                         const Hold *rows,int nrows,Bits anchors){
    int need=bit_count_and(&anchors,&anchors);
    int inc=incomplete_scope_count(st,keys,hub,&anchors,need);
    if (inc==INT_MAX) return INT_MAX;
    int words=position_words(st), best=inc;
    uint64_t *seen=lp_alloc((size_t)words*sizeof *seen);
    for (int r=0;r<nrows && best<need;r++){
        if (!rows[r].claim) continue;
        lp_path path=lp_path_of(rows[r].path,(size_t)rows[r].path_len);
        if (!path.n || rows[r].src<0 || (size_t)rows[r].src>=lp_idmap_count(keys)){
            best=INT_MAX;
            break;
        }
        /* In a binary or ternary claim only the endpoints can be
         * returned. Neither can testify to its own occurrence. Match
         * both choices with the same run consumption as admission. */
        if (path.n<=3 && lp_path_len(path)<=3){
            lp_id ends[]={lp_path_id(path,0),lp_path_id(path,path.n-1)};
            for (int e=0;e<2;e++){
                Bits covered;
                tuple_support_runs(st,&ends[e],&ends[1-e],tuple_packed(path),&covered);
                int count=bit_count_and(&covered,&anchors);
                if (count>best) best=count;
            }
            continue;
        }
        memset(seen,0,(size_t)words*sizeof *seen);
        for (size_t v=0;v<path.n;v++){
            lp_id key=lp_path_id(path,v);
            const WitnessPositions *w=lp_idmap_lookup(st->witness_positions,&key);
            if (!w) continue;
            for (int j=0;j<words;j++)
                seen[j]|=bit_word(&w->positions,j)|bit_word(&w->span,j);
        }
        int count=0;
        for (int j=0;j<words;j++) count+=__builtin_popcountll(seen[j]&bit_word(&anchors,j));
        if (count>best) best=count;
    }
    lp_free(seen);
    return best;
}

/* Joint admission requires either one covering evidence record or the
 * complete ordered suffix. JOIN can already have produced a composite
 * proof. A description and its independent operator can add support in
 * one sentence, so defer close cases until ATTEND binds their senses. */
void lp_joint_finish(State *st,const Field *fd,JointPlan *p,int attended){
    if (!p->required || p->first>=0 || p->bound>=p->required || envelope_hit(st)) return;
    for (int i=0;i<fd->n;i++){
        const Cell *x=fd->c+i;
        if (!(x->evidence_conf>0.0)) continue;
        int n=bit_count_and(&x->evidence_support,&p->anchors);
        if (n>p->bound) p->bound=n;
    }
    if (p->bound>=p->required) return;
    int first=lp_program_joint_first(st,p->anchors,NULL,NULL,NULL);
    if (first<0 || first>=st->ntraj-1) return;
    int lex_defer = (st->fw->ngloss_reading && p->bound>=p->required-p->bound) ||
                    (st->fw->ntranslate_reading && p->bound>=1);
    if (lex_defer){
        int same=1;
        for (int i=0;i<st->nocc;i++)
            if (bit_test(&p->anchors,i) && st->sentence[i]!=st->sentence[first]) same=0;
        if (same && (!attended || lp_program_lexical_coverage(st,fd,p->anchors)>=p->required)) return;
    }
    p->first=first;
    p->count=follows(st,&p->next,first);
    /* lp_joint_claim_bound only checks 1-hop initial claim postings. When
     * multi-hop evidence layers are enabled and at least one anchor carries
     * attested claims/concepts to expand, a 1-hop bound below required cannot
     * prove multi-hop impossibility. */
    int can_multihop = st->fw->evidence_layers && st->fw->rounds > 1 && p->bound >= 1;
    p->impossible=!p->count && !can_multihop && !envelope_hit(st);
}

void lp_joint_plan(State *st,const Field *fd,const lp_idmap *keys,const int *hub,
                   const Hold *rows,int nrows,JointPlan *p){
    if (st->ntraj!=st->nocc || st->fw->tie==FW_TIE_ASK || envelope_hit(st)) return;
    Bits anchors={0};
    double mean=lp_mean_composed_role(st);
    for (int i=0;i<st->nocc;i++){
        if (st->polarity[i]<0 || st->oov_occ[i]) return;
        if (!lp_is_anchor_occ(st,i,mean)) continue;
        /* Contextual lift cannot promote a below-floor occurrence. */
        if (!bit_test(&st->open,i)) return;
        bit_set(st->pool,&anchors,i);
    }
    int need=bit_count_and(&anchors,&anchors);
    if (need<2) return;
    const lp_highway *hw=lp_highway_map(NULL);
    if (lp_program_anchors_coordinated(st,hw) || lp_program_activity_possible(st,hw,anchors)) return;
    p->anchors=anchors;
    p->required=need;
    p->bound=lp_joint_claim_bound(st,keys,hub,rows,nrows,anchors);
    lp_joint_finish(st,fd,p,0);
}

/* An unresolved position can still be part of a witnessed ordered
 * continuation in the active scope. Check its actual ordinal, including
 * any repeated ID. Preserve the entire open set for normal admission. */
void lp_joint_unknown_suffix(State *st,JointPlan *p,Bits *unknown){
    if (!bit_any(unknown) || st->ntraj!=st->nocc || envelope_hit(st)) return;
    Bits anchors={0};
    double mean=lp_mean_composed_role(st);
    for (int i=0;i<st->nocc;i++){
        if (st->polarity[i]<0) return;
        if (bit_test(&st->open,i) && lp_is_anchor_occ(st,i,mean)) bit_set(st->pool,&anchors,i);
    }
    if (lp_program_anchors_coordinated(st,lp_highway_map(NULL))) return;
    int first;
    if (!lp_program_suffix_plan(st,anchors,&first) || first<0 || first>=st->ntraj-1) return;
    if (p->first<0){
        p->first=first;
        p->count=follows(st,&p->next,first);
    }
    if (envelope_hit(st) || p->first!=first) return;
    for (int j=0;j<p->count;j++){
        const Next *next=p->next+j;
        if (!next->times || lp_id_eq(&next->path,&(lp_id){{0}})) continue;
        Bits covered=lp_follow_positions(st,st->ntraj,next->len);
        if (bit_count_and(&covered,unknown)==bit_count_and(unknown,unknown)){
            *unknown=(Bits){0};
            return;
        }
    }
}

/* A SCAN edge can supply new evidence only through tuple_support_runs.
 * That call requires its source to be an indexed witness position, and
 * takes coverage from one claim, never a union across hops. The complete
 * initial holder posting for such a source contains every incident claim.
 * Count both directions before firmware refusals, polarity, confidence or
 * realizability can reduce coverage. A missing or saturated claim posting
 * gives no bound. Observation saturation is unrelated to this proof. */
int lp_scan_claim_coverage(const State *st, const lp_idmap *keys, const int *hub,
                           const Hold *rows, int nrows){
    Bits anchors={0};
    double mean=lp_mean_composed_role(st);
    for (int i=0;i<st->nocc;i++){
        if (st->composed[i] && bit_test(&st->open,i) && st->polarity[i]>=0 && lp_is_anchor_occ(st,i,mean))
            bit_set(st->pool,&anchors,i);
    }
    int use_anc=bit_any(&anchors);
    int need_anc=use_anc ? bit_count_and(&anchors,&anchors) : bit_count_and(&st->open,&st->open);
    int inc=incomplete_scope_count(st,keys,hub,use_anc ? &anchors : NULL,need_anc);
    if (inc==INT_MAX) return INT_MAX;
    int best=inc;
    int words=position_words(st);
    uint64_t *seen=use_anc ? lp_alloc((size_t)words*sizeof *seen) : NULL;
    for (int i=0;i<nrows;i++){
        if (!rows[i].claim) continue;
        if (rows[i].src<0 || (size_t)rows[i].src>=lp_idmap_count(keys)) { best=INT_MAX; break; }
        lp_path path=lp_path_of(rows[i].path,(size_t)rows[i].path_len);
        if (!path.n) { best=INT_MAX; break; }
        const lp_id *via=lp_idmap_key(keys,(size_t)rows[i].src);
        lp_id a=lp_path_id(path,0), b=lp_path_id(path,path.n-1);
        int left=lp_id_eq(via,&a), right=lp_id_eq(via,&b);
        if (left!=right) {
            Bits covered;
            if (tuple_support_runs(st,left?&b:&a,via,tuple_packed(path),&covered)){
                int count=use_anc ? bit_count_and(&covered,&anchors) : bit_count_and(&covered,&covered);
                if (count>best) best=count;
            }
        } else if (use_anc && path.n>=4) {
            memset(seen,0,(size_t)words*sizeof *seen);
            for (size_t v=0;v<path.n;v++){
                lp_id key=lp_path_id(path,v);
                const WitnessPositions *w=lp_idmap_lookup(st->witness_positions,&key);
                if (!w) continue;
                for (int j=0;j<words;j++)
                    seen[j]|=bit_word(&w->positions,j)|bit_word(&w->span,j);
            }
            int count=0;
            for (int j=0;j<words;j++) count+=__builtin_popcountll(seen[j]&bit_word(&anchors,j));
            if (count>best) best=count;
        }
    }
    lp_free(seen);
    return best;
}

static int rank_order(const void *a, const void *b){
    int i=*(const int *)a, j=*(const int *)b;
    return (i>j)-(i<j);
}
static int slice_order(const void *a, const void *b){
    const JointSlice *x=a,*y=b;
    if (x->pivot!=y->pivot) return x->pivot<y->pivot ? -1 : 1;
    return memcmp(x->path->entity.b,y->path->entity.b,sizeof(lp_id));
}

static void index_paths(JointPaths *out, lp_idmap *anchors, lp_idmap *seen,
                        const Hold *rows, int nrows){
    for (int i=0;i<nrows;i++){
        const Hold *row=rows+i;
        bool fresh;
        lp_idmap_put(seen,&row->entity,&fresh);
        if (!fresh) continue;
        size_t begin=out->ranks.n;
        lp_path path=lp_path_of(row->path,(size_t)row->path_len);
        for (size_t v=0;v<path.n;v++){
            lp_id child=lp_path_id(path,v);
            int64_t rank=lp_idmap_find(anchors,&child);
            if (rank<0) continue;
            /* One slice per anchor on this path. Runs and nonadjacent
             * repetitions stay in the original trajectory for scoring. */
            const Hold **last=lp_idmap_at(anchors,(size_t)rank);
            if (*last==row) continue;
            *last=row;
            lp_push(&out->ranks,(int)rank);
        }
        size_t n=out->ranks.n-begin;
        if (n<2){out->ranks.n=begin;continue;}
        lp_sort(out->ranks.v+begin,n,sizeof(int),rank_order);
        for (size_t j=begin;j+1<out->ranks.n;j++)
            lp_push(&out->slices,((JointSlice){row,out->ranks.v[j],j+1,out->ranks.n,0}));
    }
}

void lp_joint_paths(State *st, JointPaths *out, lp_idmap *anchors, lp_idmap *probed,
                    const int *hub, const Hold *rows, int nrows){
    lp_idmap *seen=lp_idmap_new();
    index_paths(out,anchors,seen,rows,nrows);
    /* Any complete posting list already contains every path joining that
     * anchor to any other. Only two incomplete lists of the SAME kind
     * can hide a joint path. Claim and observation saturation differ. */
    size_t na=lp_idmap_count(anchors);
    lp_id *missing=lp_alloc(na*sizeof *missing);
    for (int kind=0;kind<2;kind++){
        int n=0;
        /* The SQL reader intersects distinct keys on the packed path. A
         * complete posting covers its pairs already. Every other key must
         * participate, regardless of its rank or the caller's scope. */
        for (size_t j=0;j<na;j++){
            const lp_id *key=lp_idmap_key(anchors,j);
            int64_t k=lp_idmap_find(probed,key);
            if (k<0 || hub[2*k+kind]) missing[n++]=*key;
        }
        if (n<2 || (st->witness_scoped && !st->nwitness_scope)) continue;
        if (!require_probes(st,1)) break;
        double started=now();
        out->extra[kind]=joint_holders(st->pg,missing,n,1<<kind,st->witness_scope,
                                       st->nwitness_scope,st->witness_scoped,out->counts+kind,out->owner+kind);
        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] joint holders=%0.1fms kind=%d keys=%d rows=%d\n",
                    (now()-started)*1000.0,kind,n,out->counts[kind]);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)out->counts[kind];
        lp_index_internal_heads(st,out->extra[kind],out->counts[kind]);
        index_paths(out,anchors,seen,out->extra[kind],out->counts[kind]);
    }
    lp_free(missing);
    /* All heads, including the two intersection transfers, are now known.
     * A slice references a single packed trajectory. Decide its admissibility
     * once while its ranks are contiguous, before asking PostgreSQL to prove
     * inherited testimony. Neither prompt echoes nor metadata can cast votes. */
    Ids parts={0};
    size_t eligible=0;
    for (size_t i=0;i<out->slices.n;) {
        const Hold *path=out->slices.v[i].path;
        size_t start=i++;
        while (i<out->slices.n && out->slices.v[i].path==path) i++;
        if (lp_id_eq(&path->entity,&st->prompt) ||
            lp_is_internal_metadata_path(st->c,path->path,(size_t)path->path_len)) continue;
        int predicate=0;
        if (path->claim) {
            if (!path->stood) continue;
            path_into(&parts,lp_path_of(path->path,(size_t)path->path_len));
            if (parts.n<3 || !head_read(st->fw,parts.v,parts.n)) continue;
            predicate=lp_match_prompt_predicate_occ(st,parts.v,parts.n,NULL,NULL,NULL);
            if (!predicate && is_lateral_hop_rel(st,parts.v+1)) continue;
        }
        for (size_t j=start;j<i;j++) {
            JointSlice slice=out->slices.v[j];
            slice.predicate=predicate;
            out->slices.v[eligible++]=slice;
        }
    }
    lp_vec_free(&parts);
    size_t indexed=out->slices.n;
    out->slices.n=eligible;
    if (st->pg && st->fw->nobservation_witness && out->slices.n) {
        lp_idmap_clear(seen);
        for (size_t i=0;i<out->slices.n;i++)
            lp_idmap_put(seen,&out->slices.v[i].path->entity,NULL);
        lp_program_testimony_paths(st,seen);
        size_t kept=0;
        for (size_t i=0;i<out->slices.n;i++)
            if (lp_idmap_find(seen,&out->slices.v[i].path->entity)>=0)
                out->slices.v[kept++]=out->slices.v[i];
        out->slices.n=kept;
    }
    lp_idmap_free(seen);
    /* Preserve the original fold order by pivot, entity ID, then partner. */
    if (out->slices.n>1) lp_sort(out->slices.v,out->slices.n,sizeof(JointSlice),slice_order);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] joint anchors=%zu initial=%d additional=%d/%d indexed=%zu eligible=%zu slices=%zu\n",
                na,nrows,out->counts[0],out->counts[1],indexed,eligible,out->slices.n);
}
void lp_joint_free(JointPaths *out){
    for (int kind=0;kind<2;kind++){
        lp_free(out->extra[kind]);
        PQclear(out->owner[kind]);
    }
    lp_vec_free(&out->ranks);
    lp_vec_free(&out->slices);
}
