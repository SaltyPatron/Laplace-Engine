#include "program_evidence.h"

/* Keep the original Merkle handles. For ordered comparisons only, expose
 * text segments below sentence/paragraph nodes. Stop before spelling out
 * words. One frontier per structural level for the entire joined set. */
typedef struct { int tier; Ids parts; } TextNode;
static void include_node(lp_idmap *nodes,lp_id id){
    bool fresh;
    TextNode *node=lp_idmap_get(nodes,&id,&fresh);
    if(fresh) *node=(TextNode){.tier=lp_tier0_codepoint(T0,&id)>=0 ? 0 : -1};
}
static void load_nodes(Evidence *e,lp_idmap *nodes){
    State *st=e->st;
    Ids wave={0};
    for(size_t from=0;from<lp_idmap_count(nodes);){
        size_t end=lp_idmap_count(nodes);
        wave.n=0;
        for(size_t i=from;i<end;i++){
            const TextNode *x=lp_idmap_at(nodes,i);
            if(x->tier<0) lp_push(&wave,lp_idmap_keys(nodes)[i]);
        }
        if(!wave.n) break;
        size_t probes=(wave.n+DB_ID_WINDOW-1)/DB_ID_WINDOW;
        if(wave.n>INT_MAX || !require_probes(st,probes)){e->exhausted=1;break;}
        int n=0;
        Hold *rows=paths_into_reader(st->pg,st->rd,wave.v,(int)wave.n,&n);
        st->work.db_probes+=probes; st->trips+=probes; st->work.rows_scanned+=n;
        for(int i=0;i<n;i++){
            const Hold *r=rows+i;
            TextNode *x=lp_idmap_lookup(nodes,&r->entity);
            if(!x || x->tier>=0) continue;
            x->tier=r->tier;
            if(x->tier<2) continue;
            lp_path path=lp_path_of(r->path,r->path_len);
            for(uint32_t j=0;j<path.n;j++){
                lp_realize_child child={lp_path_id(path,j),lp_path_run(path,j),lp_path_said(path,j)};
                if(!reader_part_visible(&child)) continue;
                for(uint32_t k=0;k<child.run;k++) lp_push(&x->parts,child.id);
            }
        }
        holds_free(rows,n);
        for(size_t i=from;i<end;i++){
            const TextNode *x=lp_idmap_at(nodes,i);
            if(x->tier<=2) continue;
            Ids parts=x->parts;
            for(size_t j=0;j<parts.n;j++) include_node(nodes,parts.v[j]);
        }
        from=end;
    }
    lp_vec_free(&wave);
}
static int segments(lp_idmap *nodes,lp_id id,int parent,Ids *out){
    const TextNode *x=lp_idmap_lookup(nodes,&id);
    if(!x || x->tier<0 || x->tier>=parent) return 0;
    if(x->tier<2){lp_push(out,id);return 1;}
    if(!x->parts.n) return 0;
    for(size_t i=0;i<x->parts.n;i++){
        if(x->tier==2) lp_push(out,x->parts.v[i]);
        else if(!segments(nodes,x->parts.v[i],x->tier,out)) return 0;
    }
    return 1;
}
static void free_nodes(lp_idmap *nodes){
    for(size_t i=0;i<lp_idmap_count(nodes);i++){
        TextNode *node=lp_idmap_at(nodes,i);
        lp_vec_free(&node->parts);
    }
    lp_idmap_free(nodes);
}

/* A native sentence boundary may fall inside an observed operand.
 * Compose only the intervals delimited by the open position and an
 * observed predicate. Query that additional frontier in one batch. */
static void nested_operand(State *st,lp_idmap *ids,int first,int end){
    while(first<end && !st->composed[first]) first++;
    while(first<end && !st->composed[end-1]) end--;
    if(first>=end || st->sentence[first]==st->sentence[end-1]) return;
    size_t offset=st->occ_off[first],last=st->occ_off[end-1],length=st->occ_len[end-1];
    if(!st->prompt_text || offset>last || last>st->prompt_len || length>st->prompt_len-last) return;
    lp_id id;
    if(lp_text_id(st->c,(const char *)st->prompt_text+offset,last-offset+length,&id))
        lp_idmap_put(ids,&id,NULL);
}
static void nested_spans(Evidence *e,lp_idmap *forms,lp_idmap *spans,const uint8_t *focus,int begin,int end){
    State *st=e->st;
    if(begin>=end || st->sentence[begin]==st->sentence[end-1]) return;
    lp_idmap *ids=lp_idmap_new();
    for(int i=begin;i<end;i++){
        if(lp_idmap_find(forms,st->occ+i)<0) continue;
        for(int f=begin;f<end;f++) if(focus[f] && f!=i){
            int a=f<i?f:i,b=f<i?i:f;
            nested_operand(st,ids,begin,a);
            nested_operand(st,ids,a+1,b);
            nested_operand(st,ids,b+1,end);
        }
    }
    Strands extra={0};
    collect(e,ids,e->schema+FB_SURFACE,&extra);
    for(size_t i=0;i<extra.n;i++)
        if(lp_idmap_find(ids,&extra.v[i].b)>=0) lp_idmap_put(spans,&extra.v[i].a,NULL);
    lp_vec_free(&extra);
    lp_idmap_free(ids);
}

/* Bind a single open occurrence only when the remaining ordered prompt
 * matches a witnessed construction and both spans belong to its sense. */
static int stop_handle(State *st,lp_id id){
    for(int i=0;i<st->fw->nscope_stop;i++) if(eq(id,st->fw->id.scope_stop[i])) return 1;
    return 0;
}
FrameProjection lp_program_observation(State *st,const Hold *rows,int n,FILE *receipt){
    FrameProjection out={.ordinal=-1};
    if(st->fw->nframe!=FB_COUNT || !st->rd || !st->pg || !st->nocc) return out;
    Evidence e={.st=st,.schema=st->fw->id.frame};
    const lp_id *v=e.schema;
    lp_idmap *forms=lp_idmap_new(),*pred=lp_idmap_new(),*spans=lp_idmap_new(),*keys=lp_idmap_new();
    Strands links={0}, surfaces={0}, slots={0};
    Ids tests={0}, words={0}, part={0};
    uint8_t *positive=NULL;
    int focus=-1,ambiguous=0,begin=0,end=st->nocc;
    lp_id answer={{0}},proof={{0}},origin={{0}};
    for(int i=0;i<n;i++){
        const Hold *h=rows+i;
        if(!h->claim || !h->stood || h->matches<=0 || h->r.rating<=LP_GLICKO_RATING) continue;
        lp_path p=lp_path_of(h->path,h->path_len);
        if(p.n!=3) continue;
        lp_id rel=lp_path_id(p,1),subject=lp_path_id(p,0),obj=lp_path_id(p,2);
        if(eq(rel,v[FB_PREDICATE]) && allowed(&e,rel) && lp_idmap_find(st->witness_positions,&obj)>=0){
            lp_idmap_put(pred,&subject,NULL);
            lp_idmap_put(forms,&obj,NULL);
        }
        if(eq(rel,v[FB_SURFACE]) && allowed(&e,rel) && lp_idmap_find(st->witness_positions,&obj)>=0)
            lp_idmap_put(spans,&subject,NULL);
    }
    if(receipt) fprintf(receipt,"{\"event\":\"observation_keys\",\"pred\":%zu,\"args\":%zu}\n",lp_idmap_count(pred),lp_idmap_count(spans));
    if(!lp_idmap_count(pred)) goto finish;
    lp_id feature=pair_id(v[FB_PRON_TYPE],v[FB_INTERROGATIVE]);
    for(int i=0;i<st->nocc;i++) lp_push(&tests,pair_id(st->occ[i],feature));
    positive=lp_alloc(tests.n);
    probe(&e,tests.v,(int)tests.n,positive);
    for(int i=0;i<st->nocc;i++){
        positive[i]=positive[i] && st->composed[i] && !stop_handle(st,st->occ[i]);
        if(positive[i] && focus<0) focus=i;
    }
    if(focus<0) goto finish;
    while(begin<focus && st->sentence[begin]!=st->sentence[focus]) begin++;
    while(begin<focus && !st->composed[begin]) begin++;
    while(end>focus+1 && (!st->composed[end-1] || stop_handle(st,st->occ[end-1]))) end--;
    for(int i=0;i<end;i++) if(st->composed[i] && st->polarity[i]<0) goto finish;
    nested_spans(&e,forms,spans,positive,begin,end);
    if(!lp_idmap_count(spans)) goto finish;
    collect(&e,pred,NULL,&links);
    lp_idmap *matched=lp_idmap_new(),*senses=lp_idmap_new(),*args=lp_idmap_new();
    for(size_t i=0;i<links.n;i++){
        Strand x=links.v[i];
        if(lp_idmap_find(pred,&x.a)>=0 && lp_idmap_find(spans,&x.b)>=0) lp_idmap_put(matched,&x.a,NULL);
    }
    for(size_t i=0;i<links.n;i++){
        Strand x=links.v[i];
        if(eq(x.rel,v[FB_OCCURRENCE]) && lp_idmap_find(matched,&x.b)>=0) lp_idmap_put(keys,&x.a,NULL);
        if(lp_idmap_find(matched,&x.a)<0) continue;
        if(eq(x.rel,v[FB_SENSE])) lp_idmap_put(senses,&x.b,NULL);
    }
    collect(&e,senses,&v[FB_SLOT],&slots);
    lp_idmap *declared=lp_idmap_new();
    for(size_t i=0;i<slots.n;i++)
        if(lp_idmap_find(senses,&slots.v[i].a)>=0) lp_idmap_put(declared,&slots.v[i].b,NULL);
    for(size_t i=0;i<links.n;i++){
        Strand x=links.v[i];
        if(lp_idmap_find(matched,&x.a)>=0 && lp_idmap_find(declared,&x.rel)>=0)
            lp_idmap_put(args,&x.b,NULL);
    }
    lp_idmap_free(declared);
    collect(&e,args,&v[FB_SURFACE],&surfaces);
    if(receipt) fprintf(receipt,"{\"event\":\"observation_join\",\"focus\":%d,\"start\":%d,\"end\":%d,\"links\":%zu,\"matches\":%zu,\"slots\":%zu,\"surfaces\":%zu,\"keys\":%zu}\n",focus,begin,end,links.n,lp_idmap_count(matched),slots.n,surfaces.n,lp_idmap_count(keys));
    if(lp_idmap_count(keys)&&room(&e)){
        lp_idmap *nodes=lp_idmap_sized(sizeof(TextNode));
        for(size_t i=0;i<lp_idmap_count(keys);i++) include_node(nodes,lp_idmap_keys(keys)[i]);
        for(size_t i=0;i<surfaces.n;i++)
            if(lp_idmap_find(args,&surfaces.v[i].a)>=0) include_node(nodes,surfaces.v[i].b);
        load_nodes(&e,nodes);
        for(size_t i=0;i<links.n;i++){
            const Strand *o=links.v+i;
            if(!eq(o->rel,v[FB_OCCURRENCE]) || lp_idmap_find(matched,&o->b)<0) continue;
            words.n=0;
            if(!segments(nodes,o->a,INT_MAX,&words)) continue;
            size_t nw=words.n;
            if(nw && stop_handle(st,words.v[nw-1])){
                nw--;
                while(nw && !lp_program_content_id(words.v+nw-1)) nw--;
            }
            /* An earlier proposition is a constraint. Retain every interior
             * word and separator and refuse divergent context. */
            if(begin){
                int limit=begin;
                while(limit && (!st->composed[limit-1] || stop_handle(st,st->occ[limit-1]))) limit--;
                if((size_t)limit!=nw || memcmp(words.v,st->occ,nw*sizeof(lp_id))) continue;
            }
            for(int f=begin;f<end;f++){
                if(!positive[f]) continue;
                size_t before=(size_t)(f-begin),after=(size_t)(end-f-1);
                if(nw<=before+after || memcmp(words.v,st->occ+begin,before*sizeof(lp_id)) ||
                   memcmp(words.v+nw-after,st->occ+f+1,after*sizeof(lp_id))) continue;
                for(size_t j=0;j<links.n;j++){
                    const Strand *s=links.v+j;
                    if(!eq(s->a,o->b)||!eq(s->rel,v[FB_SENSE])) continue;
                    const Strand *known=NULL;
                    for(size_t k=0;k<links.n;k++){
                        const Strand *a=links.v+k;
                        if(eq(a->a,o->b) && lp_idmap_find(spans,&a->b)>=0 && edge(&slots,s->b,v[FB_SLOT],a->rel)){
                            known=a;break;
                        }
                    }
                    if(!known) continue;
                    for(size_t k=0;k<links.n;k++){
                        const Strand *a=links.v+k;
                        if(!eq(a->a,o->b)||eq(a->b,known->b)||!edge(&slots,s->b,v[FB_SLOT],a->rel)) continue;
                        for(size_t m=0;m<surfaces.n;m++){
                            const Strand *surface=surfaces.v+m;
                            if(!eq(surface->a,a->b)) continue;
                            part.n=0;
                            if(!segments(nodes,surface->b,INT_MAX,&part) || part.n!=nw-before-after ||
                               memcmp(words.v+before,part.v,part.n*sizeof(lp_id))) continue;
                            if(!missing(answer)&&!eq(answer,surface->b)) ambiguous=1;
                            answer=surface->b;proof=a->id;origin=o->b;
                            out.proposal.conf=a->confidence;
                        }
                    }
                }
            }
        }
        free_nodes(nodes);
    }
    lp_idmap_free(matched);lp_idmap_free(senses);lp_idmap_free(args);
    if(!missing(answer)&&!ambiguous&&!e.exhausted&&!envelope_hit(st)){
        out.active=1;out.prior_stored=1;out.attested_surface=1;
        out.proposal.id=answer;out.proposal.kind=P_BOUND;out.proposal.occ=-1;
        out.proposal.shape=INFINITY;out.proposal.force=out.proposal.conf;
        for(int i=0;i<st->nocc;i++) if(st->composed[i]) bit_set(st->pool,&out.proposal.by[CH_STRAND],i);
        if(receipt){ fputs("{\"event\":\"observation\"",receipt);write_id(receipt,"occurrence",origin);
            write_id(receipt,"binding",proof);write_id(receipt,"answer",answer);fputs("}\n",receipt);}
    }
finish:
    lp_free(positive);lp_vec_free(&part);
    lp_idmap_free(forms);lp_idmap_free(pred);lp_idmap_free(spans);lp_idmap_free(keys);
    lp_vec_free(&tests);lp_vec_free(&words);lp_vec_free(&links);lp_vec_free(&surfaces);lp_vec_free(&slots);
    lp_vec_free(&e.annotations);
    return out;
}
