/* Catalog support is a proof on ordered claims. A label names a handle.
 * Neither a second label nor a shared neighbour proves a type constraint. */
#include "program_endpoints.h"
#include <limits.h>

size_t catalog_append(State *st, size_t previous, lp_id claim){
    lp_push(&st->catalog, ((CatalogProof){previous,claim}));
    return st->catalog.n;
}

static int statement(const Hold *row, lp_claim_parts *p){
    return row->claim && row->stood && row->r.rating>LP_GLICKO_RATING &&
           lp_claim_decode(endpoint_path(row),p) && p->arity==3;
}

/* The firmware can require an open statement. Qualifiers are testimony
 * about the exact claim. Never classify the subject or object as closed. */
void catalog_qualifiers(State *st, const EndpointRows *rows){
    const Firmware *fw=st->fw;
    if (!fw->ncatalog_end || !rows->n) return;
    lp_idmap *claims=lp_idmap_new();
    for (int i=0;i<rows->n;i++) {
        lp_claim_parts p;
        if (statement(rows->rows+i,&p)) lp_idmap_put(claims,&rows->rows[i].entity,NULL);
    }
    EndpointRows q=read_subject_predicates(st,lp_idmap_keys(claims),(int)lp_idmap_count(claims),
                                             fw->catalog_end_id,fw->ncatalog_end);
    for (int i=0;i<q.n;i++) {
        lp_claim_parts p;
        if (!statement(q.rows+i,&p) || lp_idmap_find(claims,&p.subj)<0) continue;
        if (!st->end_qualified) st->end_qualified=lp_idmap_new();
        lp_idmap_put(st->end_qualified,&p.subj,NULL);
    }
    release_endpoint_rows(&q);
    lp_idmap_free(claims);
}

typedef struct {
    int root;
    size_t previous, proof;
    double strength;
} Reach;
typedef lp_vec(Reach) Reaches;

typedef struct {
    int root;
    const Cell *goal;
    size_t proof;
    double strength;
} TypeMatch;

static int match_order(const void *left, const void *right){
    const TypeMatch *a=left,*b=right;
    if (a->root!=b->root) return a->root<b->root?-1:1;
    if (a->strength!=b->strength) return a->strength>b->strength?-1:1;
    int order=memcmp(a->goal->id.b,b->goal->id.b,sizeof a->goal->id.b);
    if (order) return order;
    return (a->proof>b->proof)-(a->proof<b->proof);
}

static void add_reach(lp_idmap *keys, Reaches *links, lp_id key, int root,
                      size_t proof, double strength){
    bool fresh;
    size_t *head=lp_idmap_get(keys,&key,&fresh);
    lp_push(links,((Reach){root,fresh?0:*head,proof,strength}));
    *head=links->n;
}

/* For each prefix of the firmware's type chain, join all distinct keys
 * in one directed probe. Keep the source of every path through a shared
 * class. Alternative routes to one occurrence are not independent votes. */
void catalog_types(State *st, Field *fd, const Bits *anchors){
    const Firmware *fw=st->fw;
    int need=bit_count_and(anchors,anchors);
    if (!fw->ncatalog_type || need<2) return;
    lp_idmap *keys=lp_idmap_sized(sizeof(size_t));
    Reaches links={0};
    lp_vec(TypeMatch) matches={0};
    for (int i=0;i<fd->n;i++) {
        Cell *x=fd->c+i;
        if (!x->catalog_proof || !x->evidence_predicate || x->lateral_hop ||
            bit_count_and(&x->evidence_support,anchors)>=need) continue;
        add_reach(keys,&links,x->id,i,0,1.0);
    }
    /* The final step can only close on a directly labelled prompt
     * occurrence. Keep intermediate classes unrestricted. Join the
     * whole terminal set in the index and recheck each root below. */
    lp_idmap *targets=lp_idmap_new();
    for (int i=0;i<fd->n && links.n;i++) {
        const Cell *g=fd->c+i;
        if (g->label_origin==1 && !g->label_indirect && g->label_conf>0 &&
            bit_count_and(&g->label_support,anchors))
            lp_idmap_put(targets,&g->id,NULL);
    }
    for (int depth=0;depth<fw->ncatalog_type && links.n && lp_idmap_count(targets) && !envelope_hit(st);depth++) {
        if (lp_idmap_count(keys)>INT_MAX) { st->path_error=1; break; }
        uint32_t reached=0;
        for (size_t i=0;i<links.n;i++) {
            const Cell *source=fd->c+links.v[i].root;
            uint32_t hop=(uint32_t)source->layer+(uint32_t)depth+1;
            if (hop>reached) reached=hop;
        }
        if (!require_depth(st,reached)) break;
        if (st->work.hops<reached) st->work.hops=reached;
        EndpointRows rows=read_subject_targets(st,lp_idmap_keys(keys),(int)lp_idmap_count(keys),
                                              fw->catalog_type_id+depth,1,
                                              depth+1==fw->ncatalog_type ? targets : NULL);
        lp_idmap *next=lp_idmap_sized(sizeof(size_t));
        Reaches out={0};
        catalog_qualifiers(st,&rows);
        for (int j=0;j<rows.n;j++) {
            const Hold *h=rows.rows+j;
            lp_claim_parts p;
            if (!statement(h,&p) || !lp_id_eq(&p.rel,fw->catalog_type_id+depth)) continue;
            if (st->end_qualified && lp_idmap_find(st->end_qualified,&h->entity)>=0) continue;
            const size_t *head=lp_idmap_lookup(keys,&p.subj);
            const Cell *goal=cell_find(fd,&p.obj);
            double edge=lp_confidence(&h->r,fw->k);
            for (size_t k=head?*head:0;k;k=links.v[k-1].previous) {
                Reach r=links.v[k-1];
                Cell *x=fd->c+r.root;
                if (bit_count_and(&x->evidence_support,anchors)>=need) continue;
                double conf=lp_cond_series(r.strength,edge);
                if (!(conf>0.0)) continue;
                size_t proof=catalog_append(st,r.proof,h->entity);
                if (goal && goal->label_origin==1 && !goal->label_indirect && goal->label_conf>0 &&
                    bit_count_and(&goal->label_support,anchors) &&
                    !bit_count_and(&goal->label_support,&x->evidence_support)) {
                    lp_push(&matches,((TypeMatch){r.root,goal,proof,lp_cond_series(conf,goal->label_conf)}));
                }
                if (depth+1<fw->ncatalog_type && bit_count_and(&x->evidence_support,anchors)<need)
                    add_reach(next,&out,p.obj,r.root,proof,conf);
            }
        }
        release_endpoint_rows(&rows);
        lp_idmap_free(keys); lp_vec_free(&links);
        keys=next; links=out;
    }
    lp_idmap_free(keys); lp_vec_free(&links);
    lp_idmap_free(targets);
    /* Rank the completed routes together. Do not let query order decide
     * which reading survives or overwrite proof for a different slot. */
    if (matches.n>1) lp_sort(matches.v,matches.n,sizeof *matches.v,match_order);
    for (size_t i=0;i<matches.n;i++) {
        const TypeMatch *m=matches.v+i;
        Cell *x=fd->c+m->root;
        const Bits *positions=&m->goal->label_support;
        if (bit_count_and(&x->evidence_support,positions)) continue;
        bit_union(st->pool,&x->evidence_support,positions);
        bit_union(st->pool,&x->direct_support,positions);
        bit_union(st->pool,&x->support,positions);
        x->evidence_conf=lp_cond_series(x->evidence_conf,m->strength);
        for (size_t k=m->proof;k;k=st->catalog.v[k-1].previous)
            x->catalog_proof=catalog_append(st,x->catalog_proof,st->catalog.v[k-1].claim);
        x->catalog_proof=catalog_append(st,x->catalog_proof,m->goal->label_claim);
    }
    lp_vec_free(&matches);
}
