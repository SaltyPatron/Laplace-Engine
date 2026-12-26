/* Join two directed claims on the same first operand. An occurrence at
 * the far end of the first edge can constrain a requested predicate on
 * the second. The intermediate handle is neither an alias nor an answer. */
#include "program_endpoints.h"
#include "program_evidence.h"

typedef struct {
    const Hold *row;
    lp_id rel, value;
    const WitnessPositions *predicate;
    double confidence;
    size_t next;
} Property;

typedef struct {
    const Property *property;
    lp_id edge, subject, previous_edge, previous_value;
    int operand, predicate;
    double confidence;
    int supported;
} Join;

typedef struct { int begin,end; } Range;
typedef struct { lp_id subject; int ambiguous; } Binding;

/* The provenance reader returns (claim, witness) order. Require a common
 * positive witness inside the authorized set. Global ratings alone cannot
 * join unrelated uses of a short handle across independent sources. */
static void support_joins(State *st, Join *pairs, size_t n){
    if (!n || !require_depth(st,2) || !require_probes(st,1)) return;
    lp_idmap *claims=lp_idmap_sized(sizeof(Range)), *scope=lp_idmap_new();
    for (size_t i=0;i<n;i++) {
        lp_idmap_put(claims,&pairs[i].edge,NULL);
        lp_idmap_put(claims,&pairs[i].property->row->entity,NULL);
        if (!missing(pairs[i].previous_edge)) {
            lp_idmap_put(claims,&pairs[i].previous_edge,NULL);
            lp_idmap_put(claims,&pairs[i].previous_value,NULL);
        }
    }
    for (int i=0;i<st->nwitness_scope;i++) lp_idmap_put(scope,st->witness_scope+i,NULL);
    Args args={0};
    arg_ids(&args,lp_idmap_keys(claims),lp_idmap_count(claims));
    PGresult *q=call_st(st,LP_SQL_ATTESTED_WITNESS,&args);
    args_free(&args);
    int count=PQntuples(q);
    lp_id *witness=lp_alloc((size_t)(count?count:1)*sizeof *witness);
    for (size_t i=0;i<lp_idmap_count(claims);i++) *(Range *)lp_idmap_at(claims,i)=(Range){0};
    int used=0;
    for (int r=0;r<count;r++) {
        const lp_id *id=col_id(q,r,1);
        if (st->witness_scoped && lp_idmap_find(scope,id)<0) continue;
        double games=col_f64(q,r,2);
        if (!(games>0.0 && col_f64(q,r,4)*2>games && col_f64(q,r,6)>0.0)) continue;
        Range *range=lp_idmap_lookup(claims,col_id(q,r,0));
        if (!range) { st->path_error=1; break; }
        if (!range->end) range->begin=used;
        witness[used++]=*id;
        range->end=used;
    }
    PQclear(q);
    for (size_t i=0;i<n;i++) {
        const Join *p=pairs+i;
        const lp_id ids[]={p->edge,p->property->row->entity,p->previous_edge,p->previous_value};
        size_t count=missing(p->previous_edge)?2:4;
        Range ranges[4];
        for (size_t k=0;k<count;k++) ranges[k]=*(const Range *)lp_idmap_lookup(claims,ids+k);
        for (int j=ranges[0].begin;j<ranges[0].end;j++) {
            size_t k=1;
            for (;k<count;k++) {
                Range *r=ranges+k;
                while (r->begin<r->end && lp_id_cmp(&witness[r->begin],&witness[j])<0) r->begin++;
                if (r->begin==r->end || !eq(witness[r->begin],witness[j])) break;
            }
            if (k==count) { pairs[i].supported=1; break; }
        }
    }
    lp_free(witness);
    lp_idmap_free(scope); lp_idmap_free(claims);
}

static int positive(const State *st, const Hold *row, lp_claim_parts *p, double *confidence){
    if (!row->claim || !row->stood || row->matches<=0 || !(row->r.rating>LP_GLICKO_RATING) ||
        !lp_claim_decode(endpoint_path(row),p) || p->arity!=3 ||
        eq(p->subj,p->obj) || internal_head(st,&p->rel) || is_neg_rel(st,&p->rel) ||
        lp_is_internal_metadata_path(st->c,row->path,(size_t)row->path_len)) return 0;
    lp_id parts[]={p->subj,p->rel,p->obj};
    if (!head_read(st->fw,parts,3)) return 0;
    *confidence=lp_cond_series(lp_confidence(&row->r,st->fw->k),
                               strand_weight(st->fw,st->fw->id.weigh,parts,3));
    return *confidence>0.0;
}

/* A single vertex discharges one occurrence, never every repetition.
 * Match both ends in the same sentence. */
static int positions(const State *st, const Bits *labels, const Bits *predicates, Join *pair){
    for (int w=0;w<position_words(st);w++)
        for (uint64_t l=bit_word(labels,w);l;l&=l-1) {
            int a=64*w+__builtin_ctzll(l);
            for (int v=0;v<position_words(st);v++)
                for (uint64_t p=bit_word(predicates,v);p;p&=p-1) {
                    int b=64*v+__builtin_ctzll(p);
                    if (a==b || st->sentence[a]!=st->sentence[b]) continue;
                    pair->operand=a;
                    pair->predicate=b;
                    return 1;
                }
        }
    return 0;
}

typedef struct {
    lp_id relation, key, edge, value;
    int ambiguous, contradicted;
} Focus;

/* Recover a relation only when its operand and the observed reply both
 * match a witnessed subject. A prior utterance is never testimony. */
static Focus prior_focus(State *st,const FrameInput *in,const Hold *rows,int n){
    Focus f={0};
    if (!in->current) return f;
    const FrameWord *last=in->words.v+in->current-1;
    if (!last->assistant || !last->message || lp_pf_word_ring(last) == LP_RING_OBSERVED) return f;
    size_t ask=last->message-1;
    lp_id answer=in->roots.v[last->message];
    lp_idmap *keys=lp_idmap_new(), *values=lp_idmap_sized(sizeof(lp_claim_parts));
    for (int i=in->current-1;i>=0;i--) {
        const FrameWord *w=in->words.v+i;
        if (w->message<ask) break;
        if (w->message!=ask || w->assistant || !w->composed || lp_pf_word_ring(w) == LP_RING_OBSERVED) continue;
        if (w->polarity<0) goto done;
        lp_idmap_put(keys,&w->id,NULL);
    }
    if (lp_idmap_count(keys)<2) goto done;
    for (int i=0;i<n;i++) {
        lp_claim_parts p; double confidence;
        if (!positive(st,rows+i,&p,&confidence) || lp_idmap_find(keys,&p.rel)<0) continue;
        const lp_claim_parts *old=lp_idmap_lookup(values,&p.subj);
        if (old && eq(old->obj,answer)) {
            if (eq(p.obj,answer) && !eq(old->rel,p.rel)) { f.ambiguous=1; goto done; }
            continue;
        }
        *(lp_claim_parts *)lp_idmap_get(values,&p.subj,NULL)=p;
    }
    if (!lp_idmap_count(values)) goto done;
    for (int i=0;i<n;i++) {
        lp_claim_parts p; double confidence;
        if (!positive(st,rows+i,&p,&confidence) || lp_idmap_find(keys,&p.obj)<0) continue;
        const lp_claim_parts *v=lp_idmap_lookup(values,&p.subj);
        if (!v || eq(v->rel,p.obj) || eq(v->rel,p.rel) || eq(p.obj,answer)) continue;
        if (!eq(v->obj,answer)) { if (missing(f.edge)) f.contradicted=1; continue; }
        if (!missing(f.edge) && !eq(f.edge,rows[i].entity)) { f.ambiguous=1; break; }
        f=(Focus){.relation=v->rel,.key=p.rel,.edge=rows[i].entity,.value=triple_id(v->subj,v->rel,v->obj)};
    }
done:
    lp_idmap_free(keys); lp_idmap_free(values);
    return f;
}

static void join_claims(State *st, Field *fd, const Hold *rows,int n,const lp_idmap *probed,
                        const Focus *focus,FrameProjection *out){
    const Firmware *fw=st->fw;
    if (fw->hops<2 || fw->rounds<2 || bit_count_and(&st->open,&st->open)<(focus?1:2)) return;
    lp_idmap *subjects=lp_idmap_sized(sizeof(size_t)), *seen=lp_idmap_new();
    lp_vec(Property) props={0};
    /* COUPLE already read all incident claims, including predicates. */
    for (int i=0;i<n;i++) {
        lp_claim_parts p;
        double confidence;
        if (!positive(st,rows+i,&p,&confidence)) continue;
        const WitnessPositions *pred=lp_idmap_lookup(st->witness_positions,&p.rel);
        if (focus ? !eq(focus->relation,p.rel) : (!pred || !bit_any(&pred->positions))) continue;
        bool fresh;
        lp_idmap_put(seen,&rows[i].entity,&fresh);
        if (!fresh) continue;
        size_t *head=lp_idmap_get(subjects,&p.subj,&fresh);
        lp_push(&props,((Property){rows+i,p.rel,p.obj,pred,confidence,fresh?0:*head}));
        *head=props.n;
    }
    lp_idmap_free(seen);
    if (!props.n) { lp_idmap_free(subjects); return; }

    lp_idmap *labels=lp_idmap_sized(sizeof(WitnessPositions));
    double j_mean_r = lp_mean_composed_role(st);
    int j_n_anc = 0;
    int64_t j_min_anc_df = INT64_MAX;
    if (!focus && st->df_ready && !st->witness_scoped) {
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && bit_test(&st->open, i) && st->polarity[i] >= 0 && lp_is_anchor_occ(st, i, j_mean_r)) {
                j_n_anc++;
                if (st->df_exact[i] > 0 && st->df_exact[i] < j_min_anc_df) j_min_anc_df = st->df_exact[i];
            }
        }
    }
    int j_has_sel = (!focus && j_n_anc >= 2 && j_min_anc_df > 0 && j_min_anc_df <= (int64_t)fw->fan);
    lp_idmap *deferred_keys = lp_idmap_new();
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i] || st->polarity[i]<0 || !bit_test(&st->open,i)) continue;
        int is_deferred_hub = 0;
        if (!focus && st->df_ready && !st->witness_scoped) {
            if (!lp_is_anchor_occ(st, i, j_mean_r) && st->df_exact[i] > (int64_t)fw->fan)
                is_deferred_hub = 1;
            else if (j_has_sel && st->df_exact[i] > (int64_t)fw->fan * 2 && st->df_exact[i] > j_min_anc_df * 4)
                is_deferred_hub = 1;
        }
        bit_set(st->pool,&position_entry(labels,&st->occ[i])->positions,i);
        if (is_deferred_hub) lp_idmap_put(deferred_keys, &st->occ[i], NULL);
        lp_id key;
        for (int title=0;title<=1;title++) {
            if (lp_program_case_key(st,i,title,&key)) {
                bit_set(st->pool,&position_entry(labels,&key)->positions,i);
                if (is_deferred_hub) lp_idmap_put(deferred_keys, &key, NULL);
            }
        }
    }
    /* FORWARD_HOLDERS returns the complete scoped claim posting for
     * each key, even when the separate observation posting saturates.
     * Read only absent non-deferred labels (including additional case variants).
     * Never defeat query-conditioned hub deferral by re-querying deferred
     * function-word or mega-hub case variants via incoming edges. */
    lp_idmap *unread=lp_idmap_new();
    for (size_t i=0;i<lp_idmap_count(labels);i++) {
        const lp_id *key=lp_idmap_key(labels,i);
        if (lp_idmap_find(probed,key)<0 && lp_idmap_find(deferred_keys,key)<0) lp_idmap_put(unread,key,NULL);
    }
    lp_idmap_free(deferred_keys);
    EndpointRows edges=read_incoming_edges(st,unread);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] join subjects=%zu labels=%zu reused=%zu additional=%zu rows=%d\n",
                lp_idmap_count(subjects),lp_idmap_count(labels),
                lp_idmap_count(labels)-lp_idmap_count(unread),lp_idmap_count(unread),edges.n);
    lp_idmap_free(unread);
    lp_vec(Join) pairs={0};
    for (size_t i=0;i<(size_t)n+(size_t)edges.n;i++) {
        lp_claim_parts p;
        double strength;
        const Hold *edge=i<(size_t)n ? rows+i : edges.rows+(i-(size_t)n);
        const lp_id *origin=NULL;
        /* A claim can also have arrived via its predicate, subject, or
         * another discourse key. Only its object posting owns this join. */
        if (i<(size_t)n) {
            if (!edge->claim || !edge->stood) continue;
            if ((size_t)edge->src>=lp_idmap_count(probed)) { st->path_error=1; break; }
            origin=lp_idmap_key(probed,(size_t)edge->src);
            if (lp_idmap_find(labels,origin)<0) continue;
        }
        if (!positive(st,edge,&p,&strength) || is_lateral_hop_rel(st,&p.rel) ||
            is_lexical_sense_rel(st,&p.rel) || is_gloss_rel(st,&p.rel)) continue;
        if (origin && !eq(p.obj,*origin)) continue;
        const size_t *head=lp_idmap_lookup(subjects,&p.subj);
        const WitnessPositions *label=lp_idmap_lookup(labels,&p.obj);
        if (!head || !label) continue;
        for (size_t k=*head;k;) {
            const Property *prop=props.v+k-1;
            k=prop->next;
            if (eq(prop->rel,p.rel) || eq(prop->value,p.obj) || eq(prop->value,prop->rel)) continue;
            Join pair={.edge=edge->entity,.subject=p.subj,.property=prop};
            if (focus) {
                if (!eq(focus->key,p.rel)) continue;
                pair.operand=-1;
                for (int j=0;j<st->nocc;j++) if (bit_test(&label->positions,j)) { pair.operand=j; break; }
                if (pair.operand<0) continue;
                pair.predicate=-1;
                pair.previous_edge=focus->edge;
                pair.previous_value=focus->value;
            } else if (!positions(st,&label->positions,&prop->predicate->positions,&pair)) continue;
            pair.confidence=lp_cond_series(lp_cond_series(strength,prop->confidence),1.0-fw->lambda);
            if (pair.confidence>0.0) lp_push(&pairs,pair);
        }
    }
    release_endpoint_rows(&edges);
    support_joins(st,pairs.v,pairs.n);
    /* A shared value cannot silently select one of several subjects.
     * Group by actual occurrence, preserving repeated positions. */
    lp_strmap *bindings=lp_strmap_sized(sizeof(Binding));
    for (size_t i=0;i<pairs.n;i++) {
        const Join *p=pairs.v+i;
        if (!p->supported) continue;
        bool fresh;
        int key[]={p->operand,p->predicate};
        Binding *b=lp_strmap_get(bindings,(const uint8_t *)key,sizeof key,&fresh);
        if (fresh) *b=(Binding){.subject=p->subject};
        else if (!eq(b->subject,p->subject)) b->ambiguous=1;
    }
    for (size_t i=0;i<pairs.n;i++) {
        const Join *p=pairs.v+i;
        if (!p->supported) continue;
        int key[]={p->operand,p->predicate};
        const Binding *b=lp_strmap_lookup(bindings,(const uint8_t *)key,sizeof key);
        if (b->ambiguous) {
            if (focus) { out->active=1; out->reason="abstained: ambiguous reply operand"; }
            continue;
        }
        const Property *prop=p->property;
        Bits covered={0};
        bit_set(st->pool,&covered,p->operand);
        if (!focus) bit_set(st->pool,&covered,p->predicate);
        if (focus && out->active && !eq(out->proposal.id,prop->value)) {
            out->reason="abstained: competing witnessed replies";
            continue;
        }
        if (st->work.hops<2) st->work.hops=2;
        Cell *x=cell(fd,&prop->value);
        if (!retain_tuple_support(st,x,prop->row->entity,1,p->confidence,covered)) continue;
        x->binding_claim=p->edge;
        x->r=prop->row->r; x->has_r=1;
        x->via=p->subject; x->rel=prop->rel; x->claim_id=x->evidence;
        x->lateral_hop=0;
        x->routes[R_CLAIM]++;
        x->force=lp_cond_parallel(x->force,p->confidence);
        bit_union(st->pool,&x->direct_support,&covered);
        bit_union(st->pool,&x->support,&covered);
        cell_note_head(x,&prop->rel);
        if (focus) {
            out->active=1;
            out->proposal=(Prop){.kind=P_CHAIN,.id=prop->value,.chain_claim=prop->row->entity,
                .conf=p->confidence,.occ=p->operand,.agree=1};
            out->proposal.by[CH_STRAND]=covered;
        }
    }
    lp_strmap_free(bindings);
    lp_vec_free(&pairs);
    lp_idmap_free(labels); lp_idmap_free(subjects);
    lp_vec_free(&props);
}

void lp_program_join_claims(State *st,Field *fd,const Hold *rows,int n,const lp_idmap *probed){
    join_claims(st,fd,rows,n,probed,NULL,NULL);
}

FrameProjection lp_program_reply(State *st,const FrameInput *in,Field *fd,const Hold *rows,int n,
                                  const lp_idmap *probed,FILE *receipt){
    FrameProjection out={.ordinal=-1};
    /* A new explicit relation has its own operands. Never fill its slots
     * with the relation from an earlier turn. */
    if (!in->current || bit_count_and(&st->open,&st->open)!=1) return out;
    Focus f=prior_focus(st,in,rows,n);
    if (f.ambiguous) {
        out.active=1; out.reason="abstained: ambiguous previous relation";
    } else if (f.contradicted) {
        out.active=1; out.reason="abstained: previous reply lacks matching evidence";
    } else if (!missing(f.edge)) {
        join_claims(st,fd,rows,n,probed,&f,&out);
        if (!out.active) {
            out.active=1;
            out.reason="abstained: no supported value for the previous relation";
        }
    }
    if (out.active && receipt) {
        char edge[33],value[33];
        lp_id_hex(&f.edge,edge); lp_id_hex(&f.value,value);
        fprintf(receipt,"{\"event\":\"reply\",\"previous_binding\":\"%s\",\"previous_claim\":\"%s\",\"supported\":%s}\n",
                edge,value,out.reason?"false":"true");
    }
    return out;
}
