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
    lp_id edge, subject;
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
        const Range *a=lp_idmap_lookup(claims,&pairs[i].edge);
        const Range *b=lp_idmap_lookup(claims,&pairs[i].property->row->entity);
        for (int j=a->begin,k=b->begin;j<a->end && k<b->end;) {
            int cmp=lp_id_cmp(&witness[j],&witness[k]);
            if (!cmp) { pairs[i].supported=1; break; }
            if (cmp<0) j++; else k++;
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

void lp_program_join_claims(State *st, Field *fd, const Hold *rows, int n){
    const Firmware *fw=st->fw;
    if (fw->hops<2 || fw->rounds<2 || bit_count_and(&st->open,&st->open)<2) return;
    lp_idmap *subjects=lp_idmap_sized(sizeof(size_t)), *seen=lp_idmap_new();
    lp_vec(Property) props={0};
    /* COUPLE already read all incident claims, including predicates. */
    for (int i=0;i<n;i++) {
        lp_claim_parts p;
        double confidence;
        if (!positive(st,rows+i,&p,&confidence)) continue;
        const WitnessPositions *pred=lp_idmap_lookup(st->witness_positions,&p.rel);
        if (!pred || !bit_any(&pred->positions)) continue;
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
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i] || st->polarity[i]<0 || !bit_test(&st->open,i)) continue;
        bit_set(st->pool,&position_entry(labels,&st->occ[i])->positions,i);
        lp_id key;
        for (int title=0;title<=1;title++)
            if (lp_program_case_key(st,i,title,&key))
                bit_set(st->pool,&position_entry(labels,&key)->positions,i);
    }
    /* Only probe incoming edges from subjects already bound to a
     * requested predicate. Both directions obey the same firmware. */
    EndpointRows edges=read_incoming_edges(st,labels,subjects);
    lp_vec(Join) pairs={0};
    for (int i=0;i<edges.n;i++) {
        lp_claim_parts p;
        double strength;
        const Hold *edge=edges.rows+i;
        if (!positive(st,edge,&p,&strength) || is_lateral_hop_rel(st,&p.rel) ||
            is_lexical_sense_rel(st,&p.rel) || is_gloss_rel(st,&p.rel)) continue;
        const size_t *head=lp_idmap_lookup(subjects,&p.subj);
        const WitnessPositions *label=lp_idmap_lookup(labels,&p.obj);
        if (!head || !label) continue;
        for (size_t k=*head;k;) {
            const Property *prop=props.v+k-1;
            k=prop->next;
            if (eq(prop->rel,p.rel) || eq(prop->value,p.obj) || eq(prop->value,prop->rel)) continue;
            Join pair={.edge=edge->entity,.subject=p.subj,.property=prop};
            if (!positions(st,&label->positions,&prop->predicate->positions,&pair)) continue;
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
        if (b->ambiguous) continue;
        const Property *prop=p->property;
        Bits covered={0};
        bit_set(st->pool,&covered,p->operand);
        bit_set(st->pool,&covered,p->predicate);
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
    }
    lp_strmap_free(bindings);
    lp_vec_free(&pairs);
    lp_idmap_free(labels); lp_idmap_free(subjects);
    lp_vec_free(&props);
}
