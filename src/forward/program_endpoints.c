/* Immutable packed-path projection shared by LAYER, WALK and SCAN. */
#include "program_endpoints.h"
#include <omp.h>
#include <limits.h>

/* The old per-language reduction visited each language in firmware order
 * and the rows of each language in holder order. SQL plan order is free. */
static int lexical_order(const void *a,const void *b){
    const LexicalRow *x=a,*y=b;
    if (x->language!=y->language) return x->language<y->language ? -1 : 1;
    int c=memcmp(&x->entity,&y->entity,sizeof(lp_id));
    return c ? c : (x->src>y->src)-(x->src<y->src);
}

LexicalRows read_lexical_rows_langs(State *st,const lp_id *concepts,int count,const lp_id *langs,int nlang){
    LexicalRows result={0};
    if (!count || !nlang || !langs || (st->witness_scoped && !st->nwitness_scope) ||
        !require_probes(st,1)) return result;
    Args args={0};
    arg_ids(&args,concepts,(size_t)count);
    arg_ids(&args,langs,(size_t)nlang);
    if (st->witness_scoped) arg_ids(&args,st->witness_scope,(size_t)st->nwitness_scope);
    else arg_null(&args);
    arg_i64(&args,st->lexical.np);
    arg_i64(&args,(int64_t)st->lexical.concept+1);
    arg_i64(&args,(int64_t)st->lexical.lang+1);
    PGresult *q=db_call(st->pg,LP_SQL_LEXICAL_HOLDERS,&args);
    args_free(&args);
    int n=PQntuples(q),invalid=0;
    st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)n;
    if (!n) { PQclear(q); return result; }
    LexicalRow *rows=lp_alloc((size_t)n*sizeof *rows);
    #pragma omp parallel reduction(|:invalid) if(n>1)
    {
        Ids tuple={0};
        #pragma omp for schedule(static)
        for (int r=0;r<n;r++){
            rows[r].src=-1;
            int64_t y=col_i64(q,r,0),ci=col_i64(q,r,1);
            if (y<1 || y>nlang || ci<1 || ci>count || PQgetisnull(q,r,2) || PQgetisnull(q,r,3)){
                invalid=1; continue;
            }
            lp_path p=lp_path_of((const uint8_t *)PQgetvalue(q,r,3),(size_t)PQgetlength(q,r,3));
            if (lp_path_len(p)!=(size_t)st->lexical.np){ invalid=1; continue; }
            path_into(&tuple,p);
            if (!lp_id_eq(tuple.v+st->lexical.concept,concepts+ci-1) ||
                !lp_id_eq(tuple.v+st->lexical.lang,langs+y-1)) continue;
            rows[r]=(LexicalRow){.word=tuple.v[0],.entity=*col_id(q,r,2),
                .language=(int)y-1,.src=(int)ci-1,.claim=col_i16(q,r,4)};
        }
        lp_vec_free(&tuple);
    }
    PQclear(q);
    if (invalid){ lp_free(rows); st->path_error=1; return result; }
    for (int r=0;r<n;r++) if (rows[r].src>=0) rows[result.n++]=rows[r];
    if (result.n>1) lp_sort(rows,(size_t)result.n,sizeof *rows,lexical_order);
    result.rows=rows;
    return result;
}

LexicalRows read_lexical_rows(State *st,const lp_id *concepts,int count){
    return read_lexical_rows_langs(st,concepts,count,st->lang,st->nlang);
}

/* Resolve each language-qualified reading through its own sense claim.
 * A standing on a word/sense tuple ranks usage but cannot prove meaning. */
AttestedReadings read_attested_readings(State *st,const lp_id *concepts,int n){
    AttestedReadings result={0};
    if (!st->lexical.np || !st->nlang) return result;
    LexicalRows lx=read_lexical_rows(st,concepts,n);
    size_t count=2*(size_t)lx.n;
    if (!count) { lp_free(lx.rows); return result; }
    lp_id *ids=lp_alloc(count*sizeof *ids);
    lp_rating *rs=lp_zalloc(count*sizeof *rs);
    int64_t *uses=lp_zalloc(count*sizeof *uses);
    uint8_t *ok=lp_zalloc(count);
    for (int i=0;i<lx.n;i++){
        size_t a=(size_t)i*2;
        ids[a]=lx.rows[i].entity;
        ids[a+1]=lexical_sense_claim(st,lx.rows+i);
    }
    for (size_t at=0;at<count;){
        if (!require_probes(st,1)) goto done;
        size_t len=count-at;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        standings_of_ids(st->pg,ids+at,(int)len,st->witness_scope,st->nwitness_scope,
                         st->witness_scoped,rs+at,uses+at,ok+at);
        st->trips++; st->work.db_probes++;
        for (size_t j=at;j<at+len;j++) st->work.rows_scanned+=ok[j]!=0;
        at+=len;
    }
    for (int i=0;i<lx.n;i++){
        size_t a=(size_t)i*2;
        lp_id v[3]={lx.rows[i].word,st->lexical.sense,lx.rows[i].entity};
        if (!head_read(st->fw,v,3) || !(strand_weight(st->fw,st->fw->id.weigh,v,3)>0) ||
            !ok[a+1] || !(rs[a+1].rating>LP_GLICKO_RATING)) continue;
        double c=lp_confidence(rs+a+1,st->fw->k);
        if (!(c>0.0) || c<st->fw->confidence_floor) continue;
        AttestedReading r={.row=lx.rows[i],.proof=ids[a+1],.rating=rs[a+1],
            .usage=st->lexical.has_usage && ok[a] ? uses[a] : 0,.confidence=c};
        lp_push(&result,r);
    }
done:
    lp_free(ids); lp_free(rs); lp_free(uses); lp_free(ok); lp_free(lx.rows);
    return result;
}

/* Both ordered language assertions occur in the substrate. Resolve them
 * in bounded windows for terminal proposals and explanatory glosses. */
static void language_claims(State *st,const lp_id *ids,size_t count,uint8_t *matched,double *support){
    if (!count) return;
    if (matched) memset(matched,0,count);
    if (!st->pg || !st->nlang || !st->fw->language[0][0]) return;
    const lp_id relation=st->fw->id.language[0];
    size_t per=(size_t)st->nlang*2;
    size_t window=per*count;
    if (window>DB_ID_WINDOW) window=DB_ID_WINDOW;
    lp_id *claims=lp_alloc(window*sizeof *claims);
    lp_rating *ratings=lp_alloc(window*sizeof *ratings);
    uint8_t *present=lp_alloc(window);
    double strongest=0.0;
    for (size_t at=0;at<per*count && require_probes(st,1);){
        size_t n=per*count-at;
        if (n>window) n=window;
        for (size_t i=0;i<n;i++){
            size_t pos=at+i;
            lp_id text=ids[pos/per],lang=st->lang[(pos%per)/2];
            lp_id tuple[3]={relation,lang,text};
            if (pos%2){ tuple[0]=text; tuple[1]=relation; tuple[2]=lang; }
            lp_id_compose(tuple,3,claims+i);
        }
        standings_of_ids(st->pg,claims,(int)n,st->witness_scope,st->nwitness_scope,
                         st->witness_scoped,ratings,NULL,present);
        st->trips++; st->work.db_probes++;
        for (size_t i=0;i<n;i++){
            size_t pos=at+i;
            if (present[i]){
                st->work.rows_scanned++;
                if (ratings[i].rating>LP_GLICKO_RATING){
                    if (matched) matched[pos/per]=1;
                    if (support){
                        double conf=lp_confidence(ratings+i,st->fw->k);
                        if (conf>strongest) strongest=conf;
                    }
                }
            }
            /* Both encodings describe one word-language pair, including
             * when the two claims straddle the probe window. */
            if (support && pos%2){
                support[(pos%per)/2]+=strongest;
                strongest=0.0;
            }
        }
        at+=n;
    }
    lp_free(claims); lp_free(ratings); lp_free(present);
}

void lp_program_language_matches(State *st,const lp_id *ids,size_t count,uint8_t *matched){
    language_claims(st,ids,count,matched,NULL);
}

int lexicalize_concept(State *st,lp_id concept,AttestedReading *best){
    AttestedReadings names=read_attested_readings(st,&concept,1);
    if (names.n==0){ lp_vec_free(&names); return 0; }
    /* Distinct languages can support every content word equally. Consult
     * explicit language testimony on the original forms before breaking
     * such a tie by holder order. Repetitions cast a single vote. */
    double *support=lp_zalloc((size_t)st->nlang*sizeof *support);
    for (size_t i=1;i<names.n;i++){
        if (names.v[i].row.language==names.v[0].row.language) continue;
        lp_idmap *forms=lp_idmap_new();
        for (int k=0;k<st->nocc;k++)
            if (st->composed[k]) lp_idmap_put(forms,st->occ+k,NULL);
        language_claims(st,lp_idmap_keys(forms),lp_idmap_count(forms),NULL,support);
        lp_idmap_free(forms);
        break;
    }
    *best=names.v[0];
    for (size_t i=1;i<names.n;i++){
        AttestedReading *r=names.v+i;
        double a=support[r->row.language],b=support[best->row.language];
        if (a>b || (a==b && (r->usage>best->usage ||
            (r->usage==best->usage && r->confidence>best->confidence)))) *best=*r;
    }
    lp_free(support);
    lp_vec_free(&names);
    return 1;
}

/* Let the endpoint operator qualify the claim bit and requested end(s),
 * check packed roles, arity and tiers, then join the scoped standings.
 * SQL NULL fan requests the complete qualified set. An empty authorized
 * scope has no solutions. */
typedef enum { BOTH_ENDS, INCOMING, EQUIVALENCES, LAYER, GENERALIZE_OUT, FILTERED, OPPOSITE_OUT, SUBJECT_PREDICATE } EndpointMode;
static EndpointRows endpoint_query(State *st, const lp_id *keys, int nk, bool need_matches,
                                   const lp_id *goal, size_t ngoals, EndpointMode mode, const lp_id *objects, int nd,
                                   const Ids *operands){
    EndpointRows result={0};
    size_t extra=operands ? operands->n : 0;
    if ((!nk && !nd && !extra) || (st->witness_scoped && !st->nwitness_scope)) return result;
    if (mode==LAYER && (size_t)nk+(size_t)nd+extra>INT_MAX) { st->path_error=1; return result; }
    if (!require_probes(st,1)) return result;
    const Firmware *fw=st->fw;
    lp_mask256 required=fw->id.require_mask_bits;
    lp_mask256_set_bit(&required,LP_KIND_CLAIM);
    Args args={0};
    arg_ids(&args,keys,(size_t)nk);
    /* Both sides of an incoming join must be complete before ranking.
     * The firmware's ranked fan is not a prefix of either input. */
    if (mode != INCOMING && mode != SUBJECT_PREDICATE && mode != FILTERED &&
        mode != OPPOSITE_OUT && fw->fan > 0) arg_i64(&args,fw->fan);
    else arg_null(&args);
    arg_form_mask(&args,&required);
    const bool equiv=mode==EQUIVALENCES;
    arg_ids(&args,fw->id.refuse,equiv ? 0 : (size_t)fw->nrefuse_predicate);
    int16_t dir = mode==INCOMING ? 2 : (mode==GENERALIZE_OUT || mode==OPPOSITE_OUT || mode==SUBJECT_PREDICATE) ? 1 : 3;
    arg_i16(&args,dir);
    if (equiv) arg_ids(&args,st->lexical.eq,(size_t)st->lexical.neq);
    else if ((mode==FILTERED || mode==SUBJECT_PREDICATE) && objects && nd>0) arg_ids(&args,objects,(size_t)nd);
    else if (fw->nonly_predicate) arg_ids(&args,fw->id.only,(size_t)fw->nonly_predicate);
    else arg_null(&args);
    arg_i64(&args,(mode==INCOMING || mode==GENERALIZE_OUT || mode==FILTERED || mode==OPPOSITE_OUT || mode==SUBJECT_PREDICATE) ? 3 : 0);
    if ((mode==OPPOSITE_OUT || mode==INCOMING) && objects && nd>0) arg_ids(&args,objects,(size_t)nd);
    else if (goal) arg_ids(&args,goal,ngoals);
    else arg_null(&args);
    if (st->witness_scoped) arg_ids(&args,st->witness_scope,(size_t)st->nwitness_scope);
    else arg_null(&args);
    arg_form_bounds(&args,program_form(fw),false);
    LpSqlId sql=mode==BOTH_ENDS && goal && fw->fan ? LP_SQL_CLAIMS_EACH_TO_GOAL : LP_SQL_PROGRAM_ENDPOINTS;
    if ((nd || extra) && mode==LAYER) {
        lp_idmap *middle=lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(middle,&st->lexical.gloss,NULL);
        for (int i=0;i<fw->ngloss_predicate;i++)
            lp_idmap_put(middle,fw->id.gloss_rel+i,NULL);
        arg_ids(&args,objects,(size_t)nd);
        arg_ids(&args,lp_idmap_keys(middle),lp_idmap_count(middle));
        lp_idmap_free(middle);
        /* Only join unread middles against the actual layer operands.
         * Their logical middle can belong to any arity, including a run. */
        arg_ids(&args,operands->v,extra);
        arg_ids(&args,st->missing_predicates.v,st->missing_predicates.n);
        sql=LP_SQL_LAYER_ENDPOINTS;
    }
    const int trace=lp_program_cli_times && st->trace_out;
    if (trace) fprintf(st->trace_out,"[TIME] endpoint_query mode=%d keys=%d objects=%d goals=%zu predicate_operands=%zu\n",
                       mode,nk,nd,ngoals,extra);
    double started=trace ? now() : 0.0;
    PGresult *q=db_call(st->pg,sql,&args);
    double received=trace ? now() : 0.0;
    args_free(&args);
    result.owner=q;
    result.n=PQntuples(q);
    st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)result.n;
    if (!result.n) return result;
    result.rows=lp_alloc((size_t)result.n*sizeof *result.rows);
    int invalid=0;
    int max_ord = (mode == LAYER) ? nk + nd + (int)extra : nk;
    #pragma omp parallel for schedule(static) reduction(|:invalid)
    for (int r=0;r<result.n;r++){
        int64_t ordinal=col_i64(q,r,0);
        if (ordinal<1 || ordinal>max_ord || PQgetisnull(q,r,2) || PQgetisnull(q,r,3) ||
            PQgetisnull(q,r,7) || PQgetlength(q,r,8)!=sizeof(lp_mask256)){
            invalid=1; continue;
        }
        result.rows[r]=(Hold){.src=(int)ordinal-1,.entity=*col_id(q,r,1),.tier=col_i16(q,r,7),.claim=1,.stood=1,.has_mask=1,
            .path=(uint8_t *)PQgetvalue(q,r,2),.path_len=PQgetlength(q,r,2),
            .r=col_rating(q,r,3),.matches=(need_matches || (mode==LAYER && ordinal>nk+nd))?col_i64(q,r,6):0};
        memcpy(&result.rows[r].form,PQgetvalue(q,r,8),sizeof(lp_mask256));
    }
    if (invalid){
        st->path_error=1;
        release_endpoint_rows(&result);
        return result;
    }
    /* Named final hops and unrestricted degree searches reduce by
     * minimum cost and claim ID. Neither requires ordered input. */
    double decoded=trace ? now() : 0.0;
    if (!goal && fw->fan && result.n>1) lp_sort(result.rows,(size_t)result.n,sizeof(Hold),hold_order);
    if (trace) {
        double ordered=now();
        size_t bytes=0;
        for (int i=0;i<result.n;i++) bytes+=(size_t)result.rows[i].path_len;
        fprintf(st->trace_out,"[TIME] endpoint_read keys=%d rows=%d path_bytes=%zu query=%.1fms decode=%.1fms order=%.1fms\n",
                max_ord,result.n,bytes,(received-started)*1000,(decoded-received)*1000,(ordered-decoded)*1000);
    }
    return result;
}

EndpointRows read_endpoints(State *st, const lp_id *keys, int nk, bool need_matches){
    return endpoint_query(st,keys,nk,need_matches,NULL,0,BOTH_ENDS,NULL,0,NULL);
}

EndpointRows read_incoming_edges(State *st, const lp_idmap *labels, const lp_idmap *subjects){
    size_t n=lp_idmap_count(labels), ns=subjects ? lp_idmap_count(subjects) : 0;
    if (!n || (subjects && !ns)) return (EndpointRows){0};
    if (n>INT_MAX || ns>INT_MAX) { st->path_error=1; return (EndpointRows){0}; }
    return endpoint_query(st,lp_idmap_keys(labels),(int)n,true,NULL,0,INCOMING,
                          subjects ? lp_idmap_keys(subjects) : NULL,(int)ns,NULL);
}

EndpointRows read_equivalences(State *st,const lp_id *keys,int n){
    if (!st->lexical.neq) return (EndpointRows){0};
    return endpoint_query(st,keys,n,true,NULL,0,EQUIVALENCES,NULL,0,NULL);
}

/* The activity operator consumes descriptions whose object is a supported
 * operand. Intersect the relation and last-position postings in the same
 * probe. project_endpoints still checks the program's complete policy. */
EndpointRows read_layer_endpoints(State *st,const lp_id *keys,int n,const lp_id *objects,int nd,bool matches,const Ids *operands){
    return endpoint_query(st,keys,n,matches,NULL,0,LAYER,objects,nd,operands);
}

/* Lateral taxonomic ancestors traverse strictly outward (subject-only,
 * arity 3, single GIN scan per concept with no multi-predicate fanout).
 * Filtering to fw->id.generalize happens in C after the small subject-side
 * fetch (~20 rows), avoiding incoming hyponym/translation hub scans. */
EndpointRows read_generalize_out(State *st, const lp_id *keys, int nk){
    return endpoint_query(st,keys,nk,true,NULL,0,GENERALIZE_OUT,NULL,0,NULL);
}

EndpointRows read_filtered_endpoints(State *st, const lp_id *keys, int nk, const lp_id *only_preds, int nonly){
    if (!nk || !only_preds || nonly <= 0) return (EndpointRows){0};
    return endpoint_query(st,keys,nk,true,NULL,0,FILTERED,only_preds,nonly,NULL);
}

EndpointRows read_subject_targets(State *st, const lp_id *keys, int nk, const lp_id *preds, int np,
                                  const lp_idmap *targets){
    size_t count=targets ? lp_idmap_count(targets) : 0;
    if (targets && !count) return (EndpointRows){0};
    if (!nk || !np) return (EndpointRows){0};
    return endpoint_query(st,keys,nk,true,targets ? lp_idmap_keys(targets) : NULL,count,
                          SUBJECT_PREDICATE,preds,np,NULL);
}

EndpointRows read_subject_predicates(State *st, const lp_id *keys, int nk, const lp_id *preds, int np){
    return read_subject_targets(st,keys,nk,preds,np,NULL);
}

EndpointRows read_opposite_endpoints(State *st, const lp_id *keys, int nk, const lp_id *goals, int ngoal){
    if (!nk || !goals || ngoal <= 0) return (EndpointRows){0};
    return endpoint_query(st,keys,nk,false,NULL,0,OPPOSITE_OUT,goals,ngoal,NULL);
}

EndpointRows read_goal_endpoints(State *st, const lp_id *keys, int nk, const lp_id *goal){
    return endpoint_query(st,keys,nk,false,goal,1,BOTH_ENDS,NULL,0,NULL);
}

void release_endpoint_rows(EndpointRows *rows){
    if (rows->owner) PQclear(rows->owner);
    for (size_t i = 0; i < rows->attached.n; i++) PQclear(rows->attached.v[i]);
    lp_vec_free(&rows->attached);
    lp_free(rows->rows);
    *rows=(EndpointRows){0};
}

EndpointBatch project_endpoints(State *st, const lp_id *keys, int nk, const Hold *h,
                                int nh, const int *hub, int grain, const char *stage){
    EndpointBatch batch={0};
    if (nh <= 0) return batch;
    double start=now();
    const lp_id tag=lp_metadata_tag(st->c);
    const Firmware *fw=st->fw;
    const lp_highway *hw=fw->nproperty ? lp_highway_map(NULL) : NULL;
    int lanes=omp_get_max_threads();
    if (lanes>nh) lanes=nh;
    /* A width controls scheduling only. Cover the entire result even when
     * the last block has one member, or one operand exceeds a whole block. */
    int block=1+(nh-1)/lanes;
    if (grain>0 && grain<block) block=grain;
    batch.rows=lp_zalloc((size_t)nh*sizeof *batch.rows);
    int refused=0, accepted=0, properties=0, workers=0, invalid=0;
    #pragma omp parallel num_threads(lanes) reduction(+:refused,accepted,properties,workers) reduction(|:invalid)
    {
        int active=0;
        #pragma omp for schedule(static,block)
        for (int r=0;r<nh;r++){
            int s=h[r].src;
            if (s<0 || s>=nk || (hub && hub[2*s]) || !h[r].claim || !h[r].stood) continue;
            if (!hold_passes_fw_filters(fw,h+r)) continue;
            active=1;
            if (lp_is_metadata_path(&tag,h[r].path,(size_t)h[r].path_len)) continue;
            lp_path path=endpoint_path(h+r);
            lp_claim_parts parts;
            if (!lp_claim_decode(path,&parts)) continue;
            if (parts.arity >= 3 && (!lp_program_content_id(&parts.rel) || lp_path_is_prose_sequence(path))) continue;
            if (parts.arity>INT_MAX) { invalid=1; continue; }
            /* A run can touch both a terminal and a middle position.
             * The packed membership operator accounts for both roles. */
            if ((fw->nrefuse_predicate && lp_path_middle_any(path,fw->id.refuse,fw->nrefuse_predicate)) ||
                (fw->nonly_predicate && !lp_path_middle_any(path,fw->id.only,fw->nonly_predicate))) {
                refused++; continue;
            }
            bool first=lp_id_eq(keys+s,&parts.subj), last=lp_id_eq(keys+s,&parts.obj);
            if (first==last) continue;
            double weight=1.0;
            for (int j=0;j<fw->nweigh;j++)
                if (fw->weigh[j]<weight && lp_path_middle_any(path,fw->id.weigh+j,1)) weight=fw->weigh[j];
            int other=first?(int)parts.arity-1:0;
            batch.rows[r]=(Endpoint){.property=lp_property_endpoint(fw,hw,keys+s,&parts.rel,parts.arity,other,tuple_packed(path)),
                .to=first?parts.obj:parts.subj,.relation=parts.rel,
                .n=(int)parts.arity,.other=other,
                .confidence=lp_confidence(&h[r].r,fw->k),.weight=weight};
            properties+=batch.rows[r].property!=0;
            accepted++;
        }
        workers+=active;
    }
    if (invalid) st->path_error=1;
    if (accepted > 0) {
        uint32_t *src_cnt = lp_zalloc((size_t)(nk > 0 ? nk : 1) * sizeof *src_cnt);
        lp_strmap *rel_cnt = lp_strmap_sized(sizeof(uint32_t));
        for (int r = 0; r < nh; r++) {
            if (!batch.rows[r].n) continue;
            int s = h[r].src;
            src_cnt[s]++;
            lp_id rel = batch.rows[r].n >= 3 ? batch.rows[r].relation : keys[s];
            uint8_t sr_key[20];
            memcpy(sr_key, &s, 4);
            memcpy(sr_key + 4, rel.b, 16);
            bool fresh = false;
            uint32_t *cnt = lp_strmap_get(rel_cnt, sr_key, 20, &fresh);
            if (fresh) *cnt = 0;
            (*cnt)++;
        }
        for (int r = 0; r < nh; r++) {
            if (!batch.rows[r].n) continue;
            int s = h[r].src;
            lp_id rel = batch.rows[r].n >= 3 ? batch.rows[r].relation : keys[s];
            uint8_t sr_key[20];
            memcpy(sr_key, &s, 4);
            memcpy(sr_key + 4, rel.b, 16);
            const uint32_t *cnt = lp_strmap_lookup(rel_cnt, sr_key, 20);
            batch.rows[r].src_deg = src_cnt[s];
            batch.rows[r].rel_deg = (cnt && *cnt > 0) ? *cnt : 1u;
        }
        lp_strmap_free(rel_cnt);
        lp_free(src_cnt);
    }
    batch.refused=refused;
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] %s projection=%.1fms keys=%d rows=%d endpoints=%d properties=%d workers=%d\n",
                stage,(now()-start)*1000.0,nk,nh,accepted,properties,workers);
    return batch;
}

void release_endpoints(EndpointBatch *batch){
    lp_free(batch->rows);
    *batch=(EndpointBatch){0};
}
