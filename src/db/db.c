/* The client composes and prunes; PostgreSQL merges whole COPY windows.
 * Structural and observation windows commit privately as they flow. Only
 * canonical witness registration and authoritative standings share the final
 * publication transaction; parsing never retains consensus bucket locks. */
#include "db_internal.h"
#include "publication_masks.h"
#include "chess_cache.h"
#include "math_cache.h"
#include <blake3.h>
#include <threads.h>
typedef struct { Node **item; size_t n,cap; } Nodes;
static void add_node(Nodes *v,Node *node){
    if(v->n==v->cap){v->cap=v->cap?v->cap*2:256;v->item=xrealloc(v->item,v->cap*sizeof *v->item);}
    v->item[v->n++]=node;
}
/* Storage below a verified file does not itself request a metadata write.
 * A separate root, typed mask, annotation or pin can still select that ID. */
enum { INSERT_NODE=1, STORED=2, QUEUED=3, COVERED=4 };
static int path_annotations(const Node *node);
static void known_tree(Nodes *todo, Node *node,int descendants){
    /* A recovery load verifies every materialized node in tier sets. An
     * existing parent is not proof of its descendants after interruption.
     * The verified node itself can still skip its immutable bytes. */
    if(load_whole){node->keep=STORED;return;}
    if(node->keep==STORED)return;
    if(node->keep==COVERED){node->keep=STORED;return;}
    node->keep=STORED;
    if(node->nv)add_node(todo,node);
    while(todo->n){
        Node *x=todo->item[--todo->n];
        for(uint32_t i=0;i<x->nv;i++){
            Node *child=table_find_active(&VTX[x->voff+i].id);
            if(child && child->keep!=STORED && child->keep!=COVERED){
                child->keep=child->keep?STORED:descendants;
                if(child->nv)add_node(todo,child);
            }
        }
    }
}
static void queue_node(Nodes *frontier,Node *node){
    if(!node)return;
    if(node->keep==COVERED)node->keep=STORED;
    if(!node->keep){node->keep=QUEUED;add_node(&frontier[node->tier],node);}
}
static void queue_root(Nodes *frontier,const lp_id *id){
    queue_node(frontier,table_find_active(id));
}
static int record_root(const Node *node){
    return node->spine || (node->kind & (1u<<LP_KIND_RECORD));
}
static inline int pmask_any(const lp_mask256 *m){ return (m->w[0] | m->w[1] | m->w[2] | m->w[3]) != 0; }
static inline void pmask_or(lp_mask256 *dst, const lp_mask256 *src){
    for (int i = 0; i < LP_MASK256_WORDS; i++) dst->w[i] |= src->w[i];
}
/* File trunks commit after their structural closure. A hit covers that
 * closure only. The current reading still supplies events and annotations.
 * Streams pass the completed files separately from their shared roots. */
static void file_frontier(Loader *pool,Nodes *frontier,Nodes *todo,File *files,File *const *completed,size_t n,LoadStats *st){
    lp_id *ids=malloc(n*sizeof *ids);
    File **of=malloc(n*sizeof *of);
    if(!ids || !of){perror("file presence");exit(1);}
    size_t count=0;
    for(size_t i=0;i<n;i++){
        File *f=completed?completed[i]:files+i;
        if(f->skipped || !f->has_file)continue;
        ids[count]=f->file.id;of[count++]=f;
    }
    uint8_t *hit=recorded_files(pool,ids,count);
    st->checked+=count;st->rounds+=count!=0;
    for(size_t i=0;i<count;i++){
        Node *x=table_find_active(ids+i);
        of[i]->known=hit[i];
        if(hit[i]){
            st->known++;st->found++;
            if(x)known_tree(todo,x,COVERED);
        }else if(x && (!x->keep || x->keep==QUEUED)){
            /* Already checked this root. Start at its children. */
            x->keep=INSERT_NODE;st->new_nodes++;
            for(uint32_t j=0;j<x->nv;j++)queue_root(frontier,&VTX[x->voff+j].id);
        }
    }
    free(hit);free(ids);free(of);
}
static void prune(Loader *pool,File *files,int nfiles,File *const *completed,size_t ncomplete,LoadStats *st){
    /* Tiers are uint8_t. Queue a selected node once, in its actual tier,
     * instead of scanning the complete working table at every altitude. */
    Nodes frontier[UINT8_MAX+1]={0};
    Nodes todo={0};
    TABLE_EACH(x) x->keep=0;
    if(ncomplete)file_frontier(pool,frontier,&todo,files,completed,ncomplete,st);
    TABLE_EACH(x) if(x->pin || pmask_any(&x->mask) || path_annotations(x))queue_node(frontier,x);
    for(int i=0;i<nfiles;i++){
        File *f=&files[i]; if(f->skipped) continue;
        if(f->has_file) queue_root(frontier,&f->file.id); else {
            queue_root(frontier,&f->trunk.id);
            for(uint64_t j=0;j<f->nsaid;j++) queue_root(frontier,&f->said[j].id);
        }
        if(f->has_lineage) queue_root(frontier,&f->lineage.id);
    }
    if(load_whole) TABLE_EACH(x) queue_node(frontier,x);
    for(int tier=UINT8_MAX;tier>=0;tier--){
        Nodes *candidates=&frontier[tier];
        while(candidates->n){
        /* Only resolve the current demand. Higher hits have already
         * covered their children. The local publication cache is bound to
         * this loader and database, unlike the form-only highway ROM. */
        size_t count=0;
        for(size_t i=0;i<candidates->n;i++){
            Node *x=candidates->item[i];if(x->keep!=QUEUED)continue;
            const Published *seen=lp_idmap_lookup(pool->known,&x->id);
            if((seen && seen->metadata && seen->tier<=x->tier) ||
                lp_tier0_contains(T0,&x->id) || chess_cache_admitted(&x->id) || math_cache_admitted(&x->id)){
                known_tree(&todo,x,record_root(x)?COVERED:STORED);
                st->cached++;
            }else if(!tier){
                fputs("unresolved tier-zero composition in publication frontier\n",stderr);exit(1);
            }else candidates->item[count++]=x;
        }
        /* Equal-tier edges can occur at saturation. Compact once more
         * before submitting the set if a sibling's closure covered one. */
        size_t needed=0;
        for(size_t i=0;i<count;i++)if(candidates->item[i]->keep==QUEUED)
            candidates->item[needed++]=candidates->item[i];
        candidates->n=count=needed;
        if(count){
            lp_id *ids=malloc(count*sizeof *ids);
            if(!ids){perror("tier frontier");exit(1);}
            for(size_t i=0;i<count;i++)ids[i]=candidates->item[i]->id;
            /* physicality(entity,tier) has a foreign key to entity. Its
             * composite index proves both for records and ordinary nodes. */
            uint8_t *hit=recorded_tier(pool,ids,count,(int16_t)tier);
            st->rounds++;st->checked+=count;
            for(size_t i=0;i<count;i++){
                Node *x=candidates->item[i];
                if(x->keep!=QUEUED)continue;
                if(hit[i]){known_tree(&todo,x,record_root(x)?COVERED:STORED);st->found++;}
                else{x->keep=INSERT_NODE;st->new_nodes++;for(uint32_t j=0;j<x->nv;j++)queue_root(frontier,&VTX[x->voff+j].id);}
            }
            free(hit);free(ids);
        }
        /* Saturated tiers may have same-tier logical children as well. Keep
         * their frontier rather than losing it after the parent's probe. */
        size_t next=candidates->n-count;
        if(next)memmove(candidates->item,candidates->item+count,next*sizeof *candidates->item);
        candidates->n=next;
        }
    }
    for(unsigned tier=0;tier<=UINT8_MAX;tier++)free(frontier[tier].item);
    free(todo.item);
}

typedef struct { Node *node; uint64_t hilbert, ann_lo, ann_hi; lp_mask lexical; lp_mask256 pmask; uint32_t wave; uint16_t lane; uint8_t annotations; } Row;
/* A dependency edge is about the newly admitted in-memory DAG, not domain tier.
 * Recorded descendants and perf-cache leaves need no publication dependency.
 * Repeated path vertices are visited as stored; their runs are never expanded. */
static unsigned publication_lane(const lp_id *id,unsigned lanes){
    /* Partition all 256 id.b[0] advisory-lock buckets uniformly across lanes so
     * non-power-of-two pools (e.g. 12 threads) never hit 2:1 shard skew at wave
     * barriers while keeping every lane's advisory locks and PK key ranges disjoint. */
    return id->b[0]*lanes/256u;
}
/* A lane can span transactions. Within a lane the transport sorts by
 * tier, so a saturated or non-increasing edge also needs a commit fence. */
static size_t publication_distance(const Node *parent,const Node *child,unsigned lanes){
    return child->tier>=parent->tier ||
        publication_lane(&parent->id,lanes)!=publication_lane(&child->id,lanes);
}
static int publication_child(void *context,size_t parent,size_t *cursor,size_t *out,size_t *distance){
    unsigned lanes=*(const unsigned *)context;
    Node *node=NODE+parent;
    if(!node->live || node->keep!=INSERT_NODE)return 1;
    while(*cursor<node->nv){
        const Vtx *vertex=VTX+node->voff+(*cursor)++;
        Node *child=table_find_active(&vertex->id);
        if(child && child->keep==INSERT_NODE){
            *out=(size_t)(child-NODE);
            *distance=publication_distance(node,child,lanes);
            return 0;
        }
    }
    return 1;
}
static int path_annotations(const Node *node){
    for(uint32_t i=0;i<node->nv;i++)if(VTX[node->voff+i].spare)return 1;
    return 0;
}
static int path_annotation_digest(const Node *node,uint64_t *lo,uint64_t *hi){
    int has=0;
    for(uint32_t i=0;i<node->nv;i++)if(VTX[node->voff+i].spare){has=1;break;}
    if(!has){*lo=0;*hi=0;return 0;}
    blake3_hasher h;blake3_hasher_init(&h);
    for(uint32_t i=0;i<node->nv;i++){
        uint32_t sp=VTX[node->voff+i].spare;
        if(!sp)continue;
        uint32_t pair[2]={i,sp};
        blake3_hasher_update(&h,pair,sizeof pair);
    }
    uint8_t out[16];blake3_hasher_finalize(&h,out,sizeof out);
    memcpy(lo,out,8);memcpy(hi,out+8,8);
    return 1;
}
/* Typed highway bank flags stamped on a node by say.c from explicit recipe
 * value/relate declarations. Never sniff arbitrary tuple children (which
 * falsely stamped wnframe on bare digits and upos=X on the letter X). */
static lp_mask256 projected_mask(const PublicationMasks *p,const Node *node,lp_mask *lexical){
    lp_mask256 out;
    *lexical=node->mask.w[0]&p->entity.w[0];
    for (unsigned w=0;w<LP_MASK256_WORDS;w++){
        out.w[w]=node->mask.w[w]&(p->path.w[w]|(w?p->entity.w[w]:0));
    }
    out.w[0]|=(lp_mask)node->kind;
    if (node->kind & (1u<<LP_KIND_CLAIM)) out.w[0]|=node->mask.w[0]&p->claim_flags;
    return out;
}
static void remember_publication(Loader *pool,const Row *row){
    Published *seen=lp_idmap_get(pool->known,&row->node->id,NULL);
    if(!seen->metadata || row->node->tier<seen->tier)seen->tier=row->node->tier;
    if(row->lexical)seen->lexical|=row->lexical;
    if(pmask_any(&row->pmask))pmask_or(&seen->pmask,&row->pmask);
    if(row->annotations){seen->ann_lo=row->ann_lo;seen->ann_hi=row->ann_hi;seen->ann_valid=1;}
    seen->kind|=row->node->kind;seen->metadata=1;
}

/* A recorded file can still add flags. Before opening two COPY streams
 * and merging a mask-only closure, read just the tier and low mask word
 * by exact ID. Higher words, lexical updates, annotations and new paths
 * always take the full merge path. Never infer coverage from a trunk. */
static size_t prune_stored_masks(Loader *pool,Row *rows,size_t count,const PublicationMasks *masks,LoadStats *st){
    if(!count || count>DB_ID_WINDOW)return count;
    for(size_t i=0;i<count;i++){
        const Row *r=rows+i;
        if(r->node->keep!=STORED || r->lexical || r->annotations)return count;
    }
    lp_id *ids=xrealloc(NULL,count*sizeof *ids);
    uint8_t *covered=calloc(count,1);
    if(!covered){perror("stored path masks");exit(1);}
    int16_t *tiers=xrealloc(NULL,count*sizeof *tiers);
    for(size_t i=0;i<count;i++) {
        ids[i]=rows[i].node->id;
        tiers[i]=(int16_t)rows[i].node->tier;
    }
    Args args={0};arg_ids(&args,ids,count);arg_i16_array(&args,tiers,count);
    free(tiers);
    PGresult *q=db_call(lp_db_lane(pool,0),LP_SQL_STORED_PATH_MASKS,&args);
    args_free(&args);free(ids);
    for(int k=0;k<PQntuples(q);k++){
        if(PQnfields(q)!=3 || PQgetlength(q,k,0)!=8 || PQgetlength(q,k,1)!=2 || PQgetlength(q,k,2)!=sizeof(lp_mask256)){
            fputs("invalid stored path mask result\n",stderr);exit(1);
        }
        int64_t ordinal=col_i64(q,k,0);
        if(ordinal<1 || (uint64_t)ordinal>count){fputs("invalid stored path ordinal\n",stderr);exit(1);}
        size_t i=(size_t)ordinal-1;
        if(col_i16(q,k,1)!=rows[i].node->tier)continue;
        lp_mask256 have=col_mask256(q,k,2);
        if(publication_covers(masks,0,&have,0,&rows[i].pmask))covered[i]=1;
    }
    PQclear(q);
    size_t n=0;
    for(size_t i=0;i<count;i++){
        if(!covered[i]){if(n!=i)rows[n]=rows[i];n++;continue;}
        remember_publication(pool,rows+i);
    }
    free(covered);
    st->mask_probes+=count;st->mask_hits+=count-n;
    return n;
}
static int publish_order(const void *a,const void *b){
    const Row *x=a,*y=b;
    if(x->wave!=y->wave)return x->wave<y->wave?-1:1;
    if(x->lane!=y->lane)return x->lane<y->lane?-1:1;
    if(x->node->tier!=y->node->tier)return x->node->tier<y->node->tier?-1:1;
    return memcmp(x->node->id.b,y->node->id.b,16);
}
/* Updating masks on known paths creates no insertion dependencies. Avoid
 * sizing and evaluating a level array for the whole decomposed file.
 * Align INSERT_NODE waves ALAP (root-aligned) after verifying acyclicity so
 * same-altitude siblings (e.g. tier-4 claims under tier-5 records) land in one
 * wave instead of scattering across ASAP depths 1..max_depth. */
static int order_publication_rows(Row *rows,size_t count,unsigned lanes){
    if(!count)return 1;
    size_t *levels=NULL;
    size_t nodes=0, insert_count=0;
    for(size_t i=0;i<count;i++)if(rows[i].node->keep==INSERT_NODE)insert_count++;
    if(insert_count){
        nodes=(size_t)table_end();
        if(nodes>SIZE_MAX/sizeof *levels){errno=EOVERFLOW;return 0;}
        levels=malloc(nodes*sizeof *levels);
        if(!levels || !lp_dag_levels(nodes,publication_child,&lanes,levels)){
            free(levels);return 0;
        }
    }
    size_t max_wave=1, min_wave=1;
    if(levels){
        max_wave=0;
        for(size_t i=0;i<count;i++){
            Node *x=rows[i].node;
            if(x->keep==INSERT_NODE){
                size_t d=levels[x-NODE];
                if(d>max_wave)max_wave=d;
            }
        }
        if(lanes>1 && max_wave>1){
            uint32_t *indeg=calloc(nodes,sizeof *indeg);
            size_t *queue=malloc(insert_count*sizeof *queue);
            if(!indeg || !queue){free(indeg);free(queue);free(levels);errno=ENOMEM;return 0;}
            for(size_t i=0;i<count;i++){
                Node *x=rows[i].node;
                if(x->keep!=INSERT_NODE)continue;
                for(uint32_t j=0;j<x->nv;j++){
                    Node *c=table_find_active(&VTX[x->voff+j].id);
                    if(c && c->keep==INSERT_NODE)indeg[c-NODE]++;
                }
            }
            size_t head=0,tail=0;
            for(size_t i=0;i<count;i++){
                Node *x=rows[i].node;
                if(x->keep!=INSERT_NODE)continue;
                size_t u=(size_t)(x-NODE);
                levels[u]=max_wave;
                if(!indeg[u])queue[tail++]=u;
            }
            while(head<tail){
                size_t p=queue[head++];
                const Node *pn=NODE+p;
                size_t pwave=levels[p];
                for(uint32_t j=0;j<pn->nv;j++){
                    Node *cn=table_find_active(&VTX[pn->voff+j].id);
                    if(!cn || cn->keep!=INSERT_NODE)continue;
                    size_t c=(size_t)(cn-NODE);
                    size_t dist=publication_distance(pn,cn,lanes);
                    size_t bound=pwave-dist;
                    if(levels[c]>bound)levels[c]=bound;
                    if(--indeg[c]==0)queue[tail++]=c;
                }
            }
            free(indeg);free(queue);
            if(tail!=insert_count){free(levels);errno=ELOOP;return 0;}
        }
        min_wave=max_wave;
        for(size_t i=0;i<count;i++){
            Node *x=rows[i].node;
            if(x->keep==INSERT_NODE && levels[x-NODE]<min_wave)min_wave=levels[x-NODE];
        }
    }
    for(size_t i=0;i<count;i++){
        Node *x=rows[i].node;
        size_t depth=x->keep==INSERT_NODE?levels[x-NODE]:min_wave;
        if(depth>UINT32_MAX){free(levels);errno=EOVERFLOW;return 0;}
        rows[i].wave=(uint32_t)depth;
        rows[i].lane=(uint16_t)publication_lane(&x->id,lanes);
    }
    free(levels);
    lp_sort(rows,count,sizeof *rows,publish_order);
    return 1;
}
static int tail_tier_id_order(const void *a,const void *b){
    const Row *x=a,*y=b;
    if(x->node->tier!=y->node->tier)return x->node->tier<y->node->tier?-1:1;
    return memcmp(x->node->id.b,y->node->id.b,16);
}
static uint64_t row_payload_bytes(const Row *row){
    return row->node->keep==INSERT_NODE ? 176u+(uint64_t)32*row->node->nv
        : 114u+(row->annotations?9u+(uint64_t)32*row->node->nv:0);
}
/* An indivisible path may exceed the payload target. Keep its row intact
 * and give it a transaction of its own. */
static size_t merge_end(const Row *rows,size_t at,size_t end,uint64_t limit,uint64_t *bytes){
    size_t first=at;
    *bytes=0;
    while(at<end && rows[at].wave==rows[first].wave){
        uint64_t n=row_payload_bytes(rows+at);
        if(at!=first && (*bytes>=limit || n>limit-*bytes))break;
        *bytes+=n;
        at++;
    }
    return at;
}
/* Rejected COPY input is retained. Identify the actual violated invariant
 * without weakening validation or dumping the batch/content into the log.
 * This set query runs only after a failed merge, outside its rolled-back
 * statement; it never changes either the caller's staging or public rows. */
static void coordinate_failure_chain(PGconn *pg,const Node *node,unsigned depth,const TableImage *image){
    const Vtx *vertices=image?image->vertices:VTX;
    char id[33];id_text(&node->id,id);
    fprintf(stderr,"    coordinate trace depth=%u id=%s tier=%u parts=%u vertices=%u\n",depth,id,node->tier,node->len,node->nv);
                lp_id *ids=malloc((size_t)node->nv*sizeof *ids);
                if(ids){
                    for(uint32_t i=0;i<node->nv;i++)ids[i]=vertices[node->voff+i].id;
                    Args input={0};arg_ids(&input,ids,node->nv);free(ids);
                    PGresult *children=db_call(pg,LP_SQL_ENTITY_POINTS,&input);
                    const Node *next=NULL;unsigned changed=0;lp_coord_sum local_sum={{0},0},recorded_sum={{0},0};
                    for(int i=0;i<PQntuples(children);i++){
                        uint64_t ordinal=(uint64_t)col_i64(children,i,0);if(!ordinal || ordinal>node->nv)continue;
                        int known=0;Ref local=table_image_ref(image,col_id(children,i,1),&known);lp_coord recorded;
                        if(!known || PQgetisnull(children,i,2) || PQgetisnull(children,i,3) || PQgetisnull(children,i,4) || PQgetisnull(children,i,5))continue;
                        int valid_pt=1;
                        for(int d=0;d<4;d++){
                            double v=col_f64(children,i,2+d);
                            if(!isfinite(v) || fabs(v)>1.0){valid_pt=0;break;}
                            recorded.m[d]=(int64_t)llround(v*LP_FIXED_ONE);
                        }
                        if(!valid_pt)continue;
                        uint64_t run=VRUN(vertices[node->voff+ordinal-1].m);
                        for(int d=0;d<4;d++){local_sum.s[d]+=(__int128)local.c.m[d]*run;recorded_sum.s[d]+=(__int128)recorded.m[d]*run;}
                        local_sum.n+=run;recorded_sum.n+=run;
                        if(memcmp(local.c.m,recorded.m,sizeof recorded.m) && changed++<8){
                            if(!next)next=table_image_find(image,&local.id);
                            char child[33];id_text(&local.id,child);
                            fprintf(stderr,"    child coordinate conflict id=%s local_tier=%u local=(%.17g %.17g %.17g %.17g) recorded=(%.17g %.17g %.17g %.17g)\n",child,local.tier,
                                local.c.m[0]/LP_FIXED_ONE,local.c.m[1]/LP_FIXED_ONE,local.c.m[2]/LP_FIXED_ONE,local.c.m[3]/LP_FIXED_ONE,
                                recorded.m[0]/LP_FIXED_ONE,recorded.m[1]/LP_FIXED_ONE,recorded.m[2]/LP_FIXED_ONE,recorded.m[3]/LP_FIXED_ONE);
                        }
                    }
                    lp_coord local,recorded;lp_coord_mean(&local_sum,&local);lp_coord_mean(&recorded_sum,&recorded);
                    fprintf(stderr,"    child coordinate conflicts=%u measured_runs=%llu local_mean=(%.17g %.17g %.17g %.17g) recorded_mean=(%.17g %.17g %.17g %.17g)\n",changed,(unsigned long long)local_sum.n,
                        local.m[0]/LP_FIXED_ONE,local.m[1]/LP_FIXED_ONE,local.m[2]/LP_FIXED_ONE,local.m[3]/LP_FIXED_ONE,
                        recorded.m[0]/LP_FIXED_ONE,recorded.m[1]/LP_FIXED_ONE,recorded.m[2]/LP_FIXED_ONE,recorded.m[3]/LP_FIXED_ONE);
                    PQclear(children);args_free(&input);
                    if(next && depth<12)coordinate_failure_chain(pg,next,depth+1,image);
                }
}
static void merge_failure(PGconn *pg, const char *entities, const char *paths, const char *error,const TableImage *image){
    const Vtx *vertices=image?image->vertices:VTX;
    fprintf(stderr,"stage merge: %s",error);
    Args args={0};arg_text(&args,entities);arg_text(&args,paths);
    char err[512];PGresult *detail=db_call_try(pg,LP_SQL_MERGE_DIAGNOSTICS,&args,err,sizeof err);
    args_free(&args);
    if(detail){
        for(int row=0;row<PQntuples(detail);row++){
            const char *reason=PQgetisnull(detail,row,0)?"":col_str(detail,row,0);
            const char *msg=PQgetisnull(detail,row,2)?"":col_str(detail,row,2);
            lp_id id={0};char idhex[33]="";
            int has_id=!PQgetisnull(detail,row,1) && PQgetlength(detail,row,1)==16;
            if(has_id){id=*col_id(detail,row,1);id_text(&id,idhex);}
            fprintf(stderr,"  stage rejection: %s id=%s %s\n",reason,idhex,msg);
            if(!has_id)continue;
            const Node *node=table_image_find(image,&id);if(!node)continue;
            fprintf(stderr,"    staged decomposition: tier=%u parts=%u vertices=%u\n",node->tier,node->len,node->nv);
            for(uint32_t i=0;i<node->nv && i<8;i++){
                const Vtx *v=&vertices[node->voff+i];char child[33];id_text(&v->id,child);
                fprintf(stderr,"    child=%s run=%u\n",child,VRUN(v->m));
            }
            if(!strcmp(reason,"entity identity conflict") && node->nv)coordinate_failure_chain(pg,node,0,image);
            if(!PQgetisnull(detail,row,3)){
                size_t len=(size_t)PQgetlength(detail,row,3);
                if(len>161)len=161;
                char hex[323];lp_hex((const uint8_t *)PQgetvalue(detail,row,3),len,hex);
                fprintf(stderr,"    recorded path prefix=%s\n",hex);
            }
        }
        PQclear(detail);
    }else fprintf(stderr,"stage rejection diagnostic: %s\n",err);
}
typedef struct { lp_id *ids;uint64_t *runs;uint32_t *spare;uint8_t *bytes;size_t capacity,byte_capacity; } PathEncoding;
static size_t encode_node_path(const Node *x,PathEncoding *path,const Vtx *vertices){
    if(x->nv>path->capacity){path->capacity=x->nv;path->ids=xrealloc(path->ids,path->capacity*sizeof *path->ids);
        path->runs=xrealloc(path->runs,path->capacity*sizeof *path->runs);path->spare=xrealloc(path->spare,path->capacity*sizeof *path->spare);}
    for(uint32_t j=0;j<x->nv;j++){const Vtx *v=&vertices[x->voff+j];path->ids[j]=v->id;path->runs[j]=v->m;path->spare[j]=v->spare;}
    size_t size=lp_ewkb_runs_spare(path->ids,path->runs,path->spare,x->nv,NULL,0);
    if(!size){
        char id[33];id_text(&x->id,id);fprintf(stderr,"invalid native path before COPY: entity=%s vertices=%u\n",id,x->nv);
        for(uint32_t j=0;j<x->nv;j++)if(path->runs[j]>(UINT64_C(1)<<53)-1 || (path->spare[j]>>LP_SPARE_BITS))
            fprintf(stderr,"  vertex=%u M=%llu spare=%u\n",j,(unsigned long long)path->runs[j],path->spare[j]);
        exit(1);
    }
    if(size>path->byte_capacity){path->byte_capacity=size;path->bytes=xrealloc(path->bytes,size);}
    if(lp_ewkb_runs_spare(path->ids,path->runs,path->spare,x->nv,path->bytes,size)!=size){fputs("native path size changed during COPY\n",stderr);exit(1);}
    return size;
}
static void copy_rows(Loader *pool,PGconn *pg,int lane,const Row *rows,size_t lo,size_t hi,const Vtx *vertices){
    lp_copy copy={0}; uint8_t geometry[128];
    db_copy_open_stage_pair(&copy,pg,pool->entity[lane],pool->path[lane]);
    for(size_t i=lo;i<hi;i++){
        const Node *x=rows[i].node;uint8_t present=x->keep==STORED;
        lp_copy_row(&copy,5);lp_copy_id(&copy,&x->id);
        if(present){lp_copy_null(&copy);lp_copy_null(&copy);}
        else{
            double point[4];for(int axis=0;axis<4;axis++)point[axis]=(double)x->m[axis]/LP_FIXED_ONE;
            size_t size=lp_ewkb_point4(point,geometry,sizeof geometry);
            lp_copy_field(&copy,geometry,(uint32_t)size);
            lp_copy_i64(&copy,(int64_t)(rows[i].hilbert^UINT64_C(0x8000000000000000)));
        }
        lp_copy_i64(&copy,(int64_t)rows[i].lexical);lp_copy_field(&copy,&present,1);
    }
    copy_next(&copy);
    PathEncoding path={0};
    for(size_t i=lo;i<hi;i++){
        const Node *x=rows[i].node;uint8_t present=x->keep==STORED;
        lp_copy_row(&copy,5);lp_copy_id(&copy,&x->id);lp_copy_i16(&copy,x->tier);
        if(present && !rows[i].annotations)lp_copy_null(&copy);
        else{size_t size=encode_node_path(x,&path,vertices);lp_copy_field(&copy,path.bytes,(uint32_t)size);}
        lp_copy_field(&copy,rows[i].pmask.w,sizeof rows[i].pmask.w);lp_copy_field(&copy,&present,1);
    }
    copy_close(&copy);lp_buf_free(&copy.buf);
    free(path.ids);free(path.runs);free(path.spare);free(path.bytes);
}
static void maintenance_partitions(IndexPartitions *out,const PGresult *q){
    size_t bytes=(size_t)PQgetlength(q,0,3);const uint8_t *p=(const uint8_t *)PQgetvalue(q,0,3);
    if(PQgetisnull(q,0,3) || bytes<12 || lp_be(p+4,4) || lp_be(p+8,4)!=26)goto invalid;
    uint64_t dimensions=lp_be(p,4);
    if(!dimensions && bytes==12)return;
    if(dimensions!=1 || bytes<20 || lp_be(p+16,4)!=1)goto invalid;
    uint64_t n=lp_be(p+12,4);
    if(n!=(bytes-20)/8 || (bytes-20)%8)goto invalid;
    for(size_t i=0;i<(size_t)n;i++){
        const uint8_t *element=p+20+i*8;
        if(lp_be(element,4)!=4)goto invalid;
        uint32_t oid=(uint32_t)lp_be(element+4,4);if(!oid)goto invalid;
        lp_push(out,oid);
    }
    return;
invalid:
    fputs("publication: invalid Native index-maintenance partition array\n",stderr);exit(1);
}
static int partition_order(const void *a,const void *b){
    uint32_t x=*(const uint32_t *)a,y=*(const uint32_t *)b;return (x>y)-(x<y);
}
static void deduplicate_partitions(IndexPartitions *partitions){
    if(partitions->n<=1)return;
    lp_sort(partitions->v,partitions->n,sizeof *partitions->v,partition_order);
    size_t n=0;
    for(size_t i=0;i<partitions->n;i++)
        if(!i || partitions->v[i]!=partitions->v[i-1])partitions->v[n++]=partitions->v[i];
    partitions->n=n;
}
/* Ownership moves once. Only the consumer uses the loader connections
 * and committed-ID map until join, only the producer touches NODE/VTX. */
typedef struct {
    TableImage image;
    Fold observations;
    Row *rows;
    size_t count;
    unsigned lanes;
    uint64_t grain,rounds;
    DbTraffic before;
    LoadStats delta;
    double started,ended;
} Publication;
static int apply_window(Loader *pool,Publication *job);
/* A fresh OS thread per window leaves a separate OpenMP team behind on
 * some runtimes. Keep one owner of the writer connections for this run.
 * Only the producer changes started/outstanding. The slot stays occupied
 * until load_finish has collected the receipt and released its image. */
static struct {
    Publication pending;
    thrd_t thread;
    mtx_t lock;
    cnd_t changed;
    int started, outstanding, ready, stop, status;
} publisher;
static void check_publisher(int result){
    if(result!=thrd_success){
        fprintf(stderr,"publication worker synchronization failed (%d)\n",result);
        exit(1);
    }
}
static int publish_loop(void *unused){
    (void)unused;
    check_publisher(mtx_lock(&publisher.lock));
    for(;;){
        while(!publisher.ready && !publisher.stop)
            check_publisher(cnd_wait(&publisher.changed,&publisher.lock));
        if(publisher.stop)break;
        check_publisher(mtx_unlock(&publisher.lock));
        int status=apply_window(&writer,&publisher.pending);
        check_publisher(mtx_lock(&publisher.lock));
        publisher.status=status;
        publisher.ready=0;
        check_publisher(cnd_signal(&publisher.changed));
    }
    check_publisher(mtx_unlock(&publisher.lock));
    return 0;
}
static void submit_window(Publication job,LoadStats *st){
    if(!publisher.started){
        check_publisher(mtx_init(&publisher.lock,mtx_plain));
        check_publisher(cnd_init(&publisher.changed));
        check_publisher(thrd_create(&publisher.thread,publish_loop,NULL));
        publisher.started=1;
        st->publisher_starts++;
    }
    check_publisher(mtx_lock(&publisher.lock));
    publisher.pending=job;
    publisher.ready=publisher.outstanding=1;
    check_publisher(cnd_signal(&publisher.changed));
    check_publisher(mtx_unlock(&publisher.lock));
    st->queued_windows++;
}
static void collect_window(LoadStats *st,Publication *job){
    LoadStats *d=&job->delta;
    if(st->publish_lanes<d->publish_lanes)st->publish_lanes=d->publish_lanes;
    st->publish_waves+=d->publish_waves;
    st->merge_calls+=d->merge_calls;
    if(st->max_merge_rows<d->max_merge_rows)st->max_merge_rows=d->max_merge_rows;
    if(st->max_merge_bytes<d->max_merge_bytes)st->max_merge_bytes=d->max_merge_bytes;
    st->ent_rows+=d->ent_rows;st->phy_rows+=d->phy_rows;
    st->t_transfer+=d->t_transfer;st->t_publish+=d->t_publish;
    st->t_copy+=d->t_copy;st->t_sem+=d->t_sem;st->t_index+=d->t_index;
    st->staged+=d->staged;
}
void load_finish(LoadStats *st){
    if(!publisher.outstanding)return;
    double wait=now();
    check_publisher(mtx_lock(&publisher.lock));
    while(publisher.ready)
        check_publisher(cnd_wait(&publisher.changed,&publisher.lock));
    check_publisher(mtx_unlock(&publisher.lock));
    if(publisher.status){
        fputs("publication worker failed\n",stderr);exit(1);
    }
    st->t_wait+=now()-wait;
    Publication *job=&publisher.pending;
    double end=job->ended<wait?job->ended:wait;
    if(end>job->started)st->t_overlap+=end-job->started;
    collect_window(st,job);
    table_release_image(&job->image);
    publisher.outstanding=0;
}
void load_stop_publisher(LoadStats *st){
    if(!publisher.started)return;
    load_finish(st);
    check_publisher(mtx_lock(&publisher.lock));
    publisher.stop=1;
    check_publisher(cnd_signal(&publisher.changed));
    check_publisher(mtx_unlock(&publisher.lock));
    int status;
    check_publisher(thrd_join(publisher.thread,&status));
    if(status){fputs("publication worker failed to stop\n",stderr);exit(1);}
    cnd_destroy(&publisher.changed);
    mtx_destroy(&publisher.lock);
    publisher.started=publisher.stop=0;
}
int load(const char *conninfo,int npg,File *files,int nfiles,LoadStats *st){
    return load_window(conninfo,npg,files,nfiles,NULL,0,st,0);
}
static int write_window(Loader *pool,Fold *fold,File *files,int nfiles,File *const *completed,size_t ncomplete,LoadStats *st,int handoff){
    if(!table_masks_valid())return 1;
    if(!file_table)table_kinds(); /* Private readers classified their nodes before joining the pool-> */
    DbTraffic before=pool->team?db_thread_traffic():db_traffic();uint64_t tier_rounds=st->rounds;
    for(int i=0;i<nfiles;i++)for(uint64_t j=0;j<files[i].ev.n;j++){
        const Event *event=&files[i].ev.e[j];Node *node=table_find_active(&event->claim);
        if(node)node->kind|=(uint8_t)(1u<<(event->kind==EV_RECORD?LP_KIND_RECORD:node->len>=2?LP_KIND_CLAIM:LP_KIND_TUPLE));
    }
    TABLE_EACH(x) if(x->len<2)x->kind&=(uint8_t)~(1u<<LP_KIND_CLAIM);
    double begin=now();uint64_t cached_before=st->cached, ids_before=st->checked;
    file_phase(pool->team,FILE_DEDUP,1);
    prune(pool,files,nfiles,completed,ncomplete,st);
    file_phase(pool->team,FILE_DEDUP,0);
    uint64_t queries=(pool->team?db_thread_traffic():db_traffic()).commands-before.commands;
    st->presence_calls+=queries;
    fprintf(stderr,"presence: %llu rounds, %llu SQL commands, %llu IDs sent, %llu cached roots\n",
        (unsigned long long)(st->rounds-tier_rounds),(unsigned long long)queries,
        (unsigned long long)(st->checked-ids_before),(unsigned long long)(st->cached-cached_before));
    fflush(stderr);
    st->t_dedup+=now()-begin;begin=now();
    file_phase(pool->team,FILE_PREPARE,1);
    const PublicationMasks masks=publication_masks(HW);
    lp_vec(Row) selected={0};
    TABLE_EACH(x)if(x->keep==INSERT_NODE || x->keep==STORED){
        lp_mask lexical;lp_mask256 pmask=projected_mask(&masks,x,&lexical);
        uint64_t ann_lo=0,ann_hi=0;
        uint8_t annotations=(uint8_t)path_annotation_digest(x,&ann_lo,&ann_hi);
        if(x->keep==STORED){
            if(!pmask_any(&pmask) && !lexical && !annotations){
                /* The pruning pass proved this ID present. Remember the
                 * hit now, without a second traversal after publication. */
                Published *known=lp_idmap_get(pool->known,&x->id,NULL);
                if(!known->metadata || x->tier<known->tier)known->tier=x->tier;
                known->metadata=1;
                continue;
            }
            const Published *seen=lp_idmap_lookup(pool->known,&x->id);
            if(seen && seen->metadata && seen->tier<=x->tier
                && publication_covers(&masks,seen->lexical,&seen->pmask,lexical,&pmask)
                && (!annotations || (seen->ann_valid && seen->ann_lo==ann_lo && seen->ann_hi==ann_hi)))continue;
        }
        uint64_t hilbert=0;
        if(x->keep==INSERT_NODE){lp_coord c;memcpy(c.m,x->m,sizeof c.m);hilbert=lp_hilbert4(&c);}
        lp_push(&selected,((Row){.node=x,.hilbert=hilbert,.ann_lo=ann_lo,.ann_hi=ann_hi,.lexical=lexical,.pmask=pmask,.annotations=annotations}));
    }
    size_t count=selected.n;Row *rows=selected.v;
    if(ncomplete && !load_whole)count=prune_stored_masks(pool,rows,count,&masks,st);
    size_t complete=0,metadata=0,overlays=0;
    for(size_t i=0;i<count;i++)if(rows[i].node->keep==INSERT_NODE)complete++;
        else{metadata++;overlays+=rows[i].annotations!=0;}
    fprintf(stderr,"batch transport: %zu complete payloads, %zu existing metadata IDs, %zu annotation overlays\n",complete,metadata,overlays);
    fflush(stderr);
    /* Size parallel publication lanes using a 512 KiB per-lane threshold
     * (publish_grain / 8) so real waves engage all open PostgreSQL writer lanes
     * instead of serializing 4-16 MiB waves onto a single connection. */
    uint64_t payload=0;
    for(size_t i=0;i<count;i++) payload+=row_payload_bytes(rows+i);
    uint64_t grain = lp_db_publish_grain();
    uint64_t wave_grain = grain >= (UINT64_C(512) << 10) ? grain / 8u : grain;
    if (wave_grain < (UINT64_C(64) << 10)) wave_grain = UINT64_C(64) << 10;
    if (wave_grain > grain) wave_grain = grain;
    uint64_t wanted=(payload + wave_grain - 1u)/wave_grain;
    unsigned lanes=wanted<(uint64_t)pool->ncopy?(unsigned)wanted:(unsigned)pool->ncopy;
    /* Distinct ID ranges can share a connection pool without sharing a
     * staging table. Make more ranges than workers for large payloads. */
    uint64_t ranges=payload/grain+(payload%grain!=0);
    if(ranges>UINT8_MAX+1u)ranges=UINT8_MAX+1u;
    if(ranges>lanes)lanes=(unsigned)ranges;
    if(!lanes)lanes=1;
    if(!order_publication_rows(rows,count,lanes)){
        fprintf(stderr,"invalid Native publication DAG: %s\n",strerror(errno));exit(1);
    }
    file_phase(pool->team,FILE_PREPARE,0);
    st->t_prepare+=now()-begin;
    Publication job={.rows=rows,.count=count,.lanes=lanes,.grain=wave_grain,.before=before,.rounds=st->rounds-tier_rounds};
    if(fold && fold->dirty.n){
        job.observations=*fold;
        *fold=(Fold){.series=lp_strmap_sized(sizeof(Series))};
    }
    if(handoff){
        table_handoff(&job.image);
        submit_window(job,st);
        return 0;
    }
    if(apply_window(pool,&job))return 1;
    collect_window(st,&job);
    return 0;
}
int load_window(const char *conninfo,int npg,File *files,int nfiles,File *const *completed,size_t ncomplete,LoadStats *st,int handoff){
    load_finish(st);
    start_loader(conninfo,npg);
    if(write_window(&writer,active_fold,files,nfiles,completed,ncomplete,st,handoff))return 1;
    return handoff||writer.from_ingest?0:merge(conninfo,npg,st);
}
int db_write_file(Loader *pool,Fold *fold,File *file,LoadStats *delta){
    return write_window(pool,fold,file,1,NULL,1,delta,0);
}
void lp_db_collect_indexes(IndexPartitions *parts){
    for(size_t i=0;i<parts->n;i++)lp_push(&writer.touched_partitions,parts->v[i]);
    deduplicate_partitions(&writer.touched_partitions);
}
static int apply_window(Loader *pool,Publication *job){
    job->started=now();
    const TableImage *image=job->image.nodes?&job->image:NULL;
    const Vtx *vertices=image?image->vertices:VTX;
    LoadStats *st=&job->delta;
    unsigned lanes=job->lanes;
    unsigned workers=lanes<(unsigned)pool->ncopy?lanes:(unsigned)pool->ncopy;
    uint64_t merge_bytes=lp_db_publish_grain();
    Row *rows=job->rows;size_t count=job->count;
    uint64_t grain=job->grain;
    /* The private observation partitions have no structural dependency.
     * Stage them immediately. Public admission still requires the verified
     * witness and all underlying structural commits. */
    if(job->observations.series){
        st->staged=job->observations.dirty.n;
        file_phase(pool->team,FILE_OBSERVE,1);
        flush_series(pool,&job->observations);
        file_phase(pool->team,FILE_OBSERVE,0);
        lp_strmap_free(job->observations.series);
        lp_vec_free(&job->observations.dirty);
    }
    file_phase(pool->team,FILE_PERSIST,1);
    double persistence_begin=now();st->t_sem=persistence_begin-job->started;
    size_t *bounds=malloc(((size_t)lanes+1)*sizeof *bounds);
    if(!bounds){perror("publication lane bounds");exit(1);}
    IndexPartitions *maintenance=calloc(lanes,sizeof *maintenance);
    if(!maintenance){perror("publication maintenance lanes");exit(1);}
    uint64_t waves=0;
    for(size_t lo=0;lo<count;){
        size_t hi=lo+1;while(hi<count && rows[hi].wave==rows[lo].wave)hi++;
        uint64_t wave_bytes=0;
        for(size_t i=lo;i<hi;i++) wave_bytes+=row_payload_bytes(rows+i);
        unsigned team=workers,ranges=lanes;
        if(lanes>1 && wave_bytes>=grain){
            size_t at=lo;
            for(unsigned lane=0;lane<lanes;lane++){
                bounds[lane]=at;
                while(at<hi && rows[at].lane==(uint16_t)lane)at++;
            }
            bounds[lanes]=hi;
        }else{
            /* Coalesce only genuinely tiny sparse tail waves (< wave_grain) into
             * one atomic single-lane commit (capped at wave_grain, never 16 MiB)
             * so substantial waves always engage all parallel writer lanes. */
            uint64_t merged_bytes=wave_bytes;
            while(hi<count && merged_bytes<grain){
                size_t next_hi=hi+1;
                while(next_hi<count && rows[next_hi].wave==rows[hi].wave)next_hi++;
                uint64_t next_bytes=0;
                for(size_t i=hi;i<next_hi;i++) next_bytes+=row_payload_bytes(rows+i);
                if(next_bytes>grain-merged_bytes) break;
                hi=next_hi;
                merged_bytes+=next_bytes;
            }
            /* The coalesced tail is one atomic merge. Sorting by tier must
             * not reintroduce transaction boundaries between its old waves. */
            for(size_t i=lo+1;i<hi;i++)rows[i].wave=rows[lo].wave;
            lp_sort(rows+lo,hi-lo,sizeof *rows,tail_tier_id_order);
            team=ranges=1;bounds[0]=lo;bounds[1]=hi;
        }
        /* Dispatch independent ranges to free connections. Keep each
         * range ordered and drain its COPY pair before reusing the stage. */
        uint64_t entities=0,paths=0,calls=0,peak_rows=0,peak_bytes=0;
        double transfer=0,publish=0;
        unsigned active=0;
        #pragma omp parallel num_threads(team) if(team>1) reduction(+:entities,paths,active,calls) reduction(max:transfer,publish,peak_rows,peak_bytes)
        {
            unsigned used=0,lane=(unsigned)omp_get_thread_num();
            transfer=publish=0;
            peak_rows=peak_bytes=0;
            #pragma omp for schedule(dynamic,1)
            for(unsigned range=0;range<ranges;range++){
                size_t at=bounds[range],end=bounds[range+1];
                while(at<end){
                    used=1;
                    uint64_t bytes;
                    size_t next=merge_end(rows,at,end,merge_bytes,&bytes);
                    double phase=now();
                    PGconn *pg=lp_db_lane(pool,(int)lane);
                    file_phase(pool->team,FILE_TRANSFER,1);
                    copy_rows(pool,pg,lane,rows,at,next,vertices);
                    file_phase(pool->team,FILE_TRANSFER,0);
                    double copied=now();
                    transfer+=copied-phase;
                    Args ma={0};arg_text(&ma,pool->entity[lane]);arg_text(&ma,pool->path[lane]);
                    if(pool->window_index)arg_bool(&ma,true);
                    char err[512];
                    file_phase(pool->team,FILE_MERGE,1);
                    PGresult *q=db_call_try(pg,
                        pool->window_index?LP_SQL_MERGE_STAGE:LP_SQL_MERGE_STAGE_DEFAULT,&ma,err,sizeof err);
                    file_phase(pool->team,FILE_MERGE,0);
                    args_free(&ma);
                    if(!q){
                        merge_failure(pool->copy[lane],pool->entity[lane],pool->path[lane],err,image);
                        exit(1);
                    }
                    if(PQntuples(q)!=1 || PQnfields(q)!=(pool->window_index?4:3)
                        || PQgetisnull(q,0,0) || PQgetisnull(q,0,1)){
                        fputs("publication: invalid Native merge result\n",stderr);PQclear(q);exit(1);
                    }
                    entities+=(uint64_t)col_i64(q,0,0);
                    paths+=(uint64_t)col_i64(q,0,1);
                    if(pool->window_index)maintenance_partitions(maintenance+lane,q);
                    PQclear(q);
                    publish+=now()-copied;
                    calls++;
                    if(next-at>peak_rows)peak_rows=next-at;
                    if(bytes>peak_bytes)peak_bytes=bytes;
                    at=next;
                }
            }
            active+=used;
        }
        st->merge_calls+=calls;
        if(peak_rows>st->max_merge_rows)st->max_merge_rows=peak_rows;
        if(peak_bytes>st->max_merge_bytes)st->max_merge_bytes=peak_bytes;
        if(st->publish_lanes<active)st->publish_lanes=active;
        st->ent_rows+=entities;st->phy_rows+=paths;
        st->t_transfer+=transfer;st->t_publish+=publish;
        if(pool->window_index){
            for(unsigned lane=0;lane<team;lane++){
                for(size_t k=0;k<maintenance[lane].n;k++)
                    lp_push(&pool->touched_partitions,maintenance[lane].v[k]);
                maintenance[lane].n=0;
            }
            deduplicate_partitions(&pool->touched_partitions);
            if(!pool->team)lp_db_drain_wave(st);
        }
        waves++;lo=hi;
    }
    free(bounds);st->publish_waves+=waves;
    for(unsigned lane=0;lane<lanes;lane++)lp_vec_free(maintenance+lane);
    free(maintenance);
    for(size_t i=0;i<count;i++)remember_publication(pool,rows+i);
    /* Bound the client-side committed-ID memo cache proportionally to the
     * working-set budget so multi-gigabyte streaming corpora never exhaust host
     * RAM or push PostgreSQL page cache into swap. Retain low-tier reusable
     * entries (tier <= 2) that actually recur across streaming windows. */
    {
        uint64_t known_budget = pool->known_budget ? pool->known_budget : (UINT64_C(512) << 20);
        size_t entry_bytes = sizeof(lp_id) + sizeof(Published) + 32u;
        size_t nknown = lp_idmap_count(pool->known);
        if ((uint64_t)nknown * (uint64_t)entry_bytes * 2u > known_budget) {
            lp_idmap *compact = lp_idmap_sized(sizeof(Published));
            size_t keep_cap = (size_t)(known_budget / ((uint64_t)entry_bytes * 4u));
            for (size_t k = 0; k < nknown && lp_idmap_count(compact) < keep_cap; k++) {
                const Published *p = lp_idmap_at(pool->known, k);
                if (p->tier <= 2) {
                    Published *dst = lp_idmap_get(compact, lp_idmap_key(pool->known, k), NULL);
                    *dst = *p;
                }
            }
            lp_idmap_free(pool->known);
            pool->known = compact;
        }
    }
    lp_free(rows);
    job->ended=now();st->t_copy=job->ended-persistence_begin;
    file_phase(pool->team,FILE_PERSIST,0);
    DbTraffic after=pool->team?db_thread_traffic():db_traffic();
    double batch_s = job->ended - job->started;
    double batch_rps = batch_s > 0.0 ? (double)(st->ent_rows + st->phy_rows) / batch_s : 0.0;
    fprintf(stderr,"batch database: %llu tier rounds, %llu SQL commands, %llu COPY streams, %.2f s (%.0f rows/s); startup and source registration separate\n",
        (unsigned long long)job->rounds,(unsigned long long)(after.commands-job->before.commands),
        (unsigned long long)(after.copy_streams-job->before.copy_streams), batch_s, batch_rps);
    fflush(stderr);
    return 0;
}

/* Only callers supplying a stored file without a fresh reading need this. */
static void restore_files(const lp_idmap *files,const LoadWitness *roots,size_t count){
    Args args={0};
    arg_ids(&args,lp_idmap_keys(files),lp_idmap_count(files));
    arg_text(&args,writer.witnesses);arg_text(&args,writer.pending);
    if(count==1)arg_id(&args,&roots[0].id);else arg_null(&args);
    PGresult *result=db_call(writer.series,LP_SQL_STAGE_RESTORE_PRUNED,&args);
    if(PQntuples(result)!=1 || PQgetlength(result,0,0)!=8 || col_i64(result,0,0)<0){
        fputs("stored file restoration: missing observation count\n",stderr);exit(1);
    }
    writer.restored_pending+=(uint64_t)col_i64(result,0,0);
    PQclear(result);
    args_free(&args);
    writer.series_changed=1;
}
int load_register(const char *conninfo,int npg,const LoadWitness *roots,size_t count,const File *files,int nfiles){
    if(!count)return 0;start_loader(conninfo,npg);
    db_tx(writer.series,LP_SQL_TX_BEGIN_RC);
    if(!writer.registered)writer.registered=lp_idmap_new();
    if(!writer.new_witnesses)writer.new_witnesses=lp_idmap_new();
    lp_id *ids=malloc(count*sizeof *ids);
    if(!ids){perror("witness measurement roots");return 1;}
    for(size_t i=0;i<count;i++){ids[i]=roots[i].id;lp_idmap_put(writer.registered,ids+i,NULL);}
    Args existing_args={0};arg_ids(&existing_args,ids,count);free(ids);
    PGresult *existing=db_call(writer.series,LP_SQL_WITNESSES_EXISTING,&existing_args);
    lp_idmap *known_witnesses=lp_idmap_new();
    for(int i=0;i<PQntuples(existing);i++)lp_idmap_put(known_witnesses,col_id(existing,i,0),NULL);
    for(size_t i=0;i<count;i++)if(lp_idmap_find(known_witnesses,&roots[i].id)<0){
        lp_idmap_put(writer.new_witnesses,&roots[i].id,NULL);
        writer.witness_changed=1;
    }
    lp_idmap_free(known_witnesses);PQclear(existing);args_free(&existing_args);
    lp_copy copy={0};
    db_copy_open_stage_witnesses(&copy,writer.series,writer.witnesses);
    for(size_t i=0;i<count;i++){
        if(!isfinite(roots[i].trust) || roots[i].trust < -1 || roots[i].trust > 1){fprintf(stderr,"invalid witness trust\n");exit(1);}
        lp_copy_row(&copy,3);lp_copy_id(&copy,&roots[i].id);
        if(roots[i].has_lineage)lp_copy_id(&copy,&roots[i].lineage);else lp_copy_null(&copy);
        lp_copy_f64(&copy,roots[i].trust);
    }
    copy_close(&copy);lp_buf_free(&copy.buf);
    if(count==1){
        /* Resolve the provisional witness in memory as each range is read. */
        writer.has_single_witness=1;
        writer.single_witness=roots[0].id;
    }
    if(nfiles && (writer.series_changed || writer.witness_changed || writer.counts_unknown)){
        /* Optional stored-only input. An ordinary ingest supplies no files
         * here because it already staged the observed claim IDs. */
        lp_idmap *reused=lp_idmap_new();
        for(int i=0;i<nfiles;i++)if(files[i].known && !files[i].skipped && files[i].has_file){
            lp_idmap_put(reused,&files[i].file.id,NULL);
        }
        if(lp_idmap_count(reused))restore_files(reused,roots,count);
        lp_idmap_free(reused);
    }
    return 0;
}
void load_reject(LoadStats *stats){
    if(!writer.series)return;
    PGTransactionStatusType state=PQtransactionStatus(writer.series);
    if(state==PQTRANS_INTRANS || state==PQTRANS_INERROR){
        char err[512];
        if(db_tx_try(writer.series,LP_SQL_TX_ROLLBACK,err,sizeof err)){
            fprintf(stderr,"ingest rejection: rollback failed before GIN maintenance: %s\n",err);
            return;
        }
    }else if(state!=PQTRANS_IDLE){
        fputs("ingest rejection: connection unavailable for GIN maintenance\n",stderr);
        return;
    }
    if(!writer.window_index || !writer.touched_partitions.n)return;
    /* COPY lanes committed these paths independently. Run only index jobs,
     * without registering witnesses or publishing staged observations. */
    deduplicate_partitions(&writer.touched_partitions);
    lp_db_publish_pending(0,stats);
}
int merge(const char *conninfo,int npg,LoadStats *stats){
    (void)conninfo;(void)npg;if(!writer.series)return 0;
    if(writer.window_index && writer.touched_partitions.n){
        if(PQtransactionStatus(writer.series)!=PQTRANS_IDLE)db_tx(writer.series,LP_SQL_TX_COMMIT);
        deduplicate_partitions(&writer.touched_partitions);
    }
    if(PQtransactionStatus(writer.series)==PQTRANS_IDLE)db_tx(writer.series,LP_SQL_TX_BEGIN_RC);
    int publish=lp_idmap_count(writer.registered) && (writer.series_changed || writer.witness_changed || writer.counts_unknown);
    if(publish){
        Args ra={0};arg_text(&ra,writer.witnesses);
        db_exec_contract(writer.series,LP_SQL_REGISTER_WITNESSES,&ra);
        args_free(&ra);
        /* Every lane sees the same registered witness and restored testimony. */
        db_tx(writer.series,LP_SQL_TX_COMMIT);
    }
    uint64_t admitted=lp_db_publish_pending(publish,stats);
    if(publish)db_tx(writer.series,LP_SQL_TX_BEGIN_RC);
    size_t ndrop=(size_t)writer.ncopy*2u+2u;
    const char **drops=malloc(ndrop*sizeof *drops);
    if(!drops){perror("stage drop");return 1;}
    size_t dk=0;
    for(int lane=0;lane<writer.ncopy;lane++){drops[dk++]=writer.entity[lane];drops[dk++]=writer.path[lane];}
    drops[dk++]=writer.pending;drops[dk++]=writer.witnesses;
    if(db_stage_drop(writer.series,drops,ndrop)!=0){free(drops);return 1;}
    free(drops);
    db_tx(writer.series,LP_SQL_TX_COMMIT);
    int maintenance_failed=0;
    if(stats && (stats->ent_rows || stats->phy_rows || admitted)){
        /* Partition growth does not predict the selectivity of a new
         * witness. Refresh that column after its first publication even
         * when the parent does not yet need full statistics. */
        Args aa={0};
        arg_i64(&aa,(int64_t)stats->ent_rows);
        arg_i64(&aa,(int64_t)stats->phy_rows);
        arg_i64(&aa,(int64_t)admitted);
        char check_err[256];
        PGresult *aq=db_call_try(writer.series,LP_SQL_SUBSTRATE_ANALYZE_NEEDED,&aa,check_err,sizeof check_err);
        args_free(&aa);
        if(!aq){
            fprintf(stderr,"publication committed, ANALYZE planning failed: %s\n",check_err);
            maintenance_failed=1;
        }else{
            LpSqlId jobs[5]; int njobs=0;
            int new_distribution=writer.witness_changed && admitted>0;
            int need_vm_phys=(stats->phy_rows>=4096);
            for(int r=0;r<PQntuples(aq) && njobs<4;r++){
                if(PQgetisnull(aq,r,0))continue;
                const char *rel=col_str(aq,r,0);
                if(!strcmp(rel,"entity"))jobs[njobs++]=LP_SQL_ANALYZE_ENTITY;
                else if(!strcmp(rel,"physicality")){
                    jobs[njobs++]=need_vm_phys ? LP_SQL_VACUUM_VM_ANALYZE_PHYSICALITY : LP_SQL_ANALYZE_PHYSICALITY;
                    need_vm_phys=0;
                }
                else if(!strcmp(rel,"attestation")){
                    jobs[njobs++]=LP_SQL_ANALYZE_ATTESTATION;
                    new_distribution=0;
                }
                else if(!strcmp(rel,"consensus"))jobs[njobs++]=LP_SQL_ANALYZE_CONSENSUS;
            }
            PQclear(aq);
            if(need_vm_phys && njobs<5)jobs[njobs++]=LP_SQL_VACUUM_VM_PHYSICALITY;
            if(new_distribution && njobs<5)jobs[njobs++]=LP_SQL_ANALYZE_WITNESS;
            if(njobs>0){
                int a_lanes=njobs<writer.ncopy?njobs:writer.ncopy;
                if(a_lanes<1)a_lanes=1;
                #pragma omp parallel for num_threads(a_lanes) schedule(static,1) reduction(|:maintenance_failed)
                for(int j=0;j<njobs;j++){
                    int lane=omp_get_thread_num();
                    char analyze_err[256];
                    if(db_exec_contract_try(lp_db_lane(&writer,lane),jobs[j],NULL,analyze_err,sizeof analyze_err)){
                        fprintf(stderr,"publication committed, %s failed: %s\n",lp_sql_name(jobs[j]),analyze_err);
                        maintenance_failed=1;
                    }
                }
            }
        }
    }
    if(stats){stats->attestations+=admitted;stats->attestations_measured=1;}
    PQfinish(writer.series);
    int opened=0;
    for(int i=0;i<writer.ncopy;i++)if(writer.copy[i]){PQfinish(writer.copy[i]);opened++;}
    fprintf(stderr,"ingest pool: used %d of %d COPY connections\n",opened,writer.ncopy);
    free(writer.copy);free(writer.entity);free(writer.path);lp_idmap_free(writer.known);
    lp_idmap_free(writer.registered);lp_idmap_free(writer.new_witnesses);
    lp_vec_free(&writer.touched_partitions);writer=(Loader){0};return maintenance_failed;
}
/* Single-connection interactive turn publisher: reuses an idle/read-ended PGconn without spawning extra worker connections. */
int lp_stage_publish_fast(PGconn *pg,Fold *f,const LoadWitness *roots,size_t nroots,File *files,int nfiles,LoadStats *st){
    if(!pg || !table_masks_valid())return 1;
    if(!db_read_end(pg))return 1;
    if(PQtransactionStatus(pg)!=PQTRANS_IDLE){
        db_tx_try(pg,LP_SQL_TX_ROLLBACK,NULL,0);
        if(PQtransactionStatus(pg)!=PQTRANS_IDLE)return 1;
    }
    PGconn *lane_conn=pg;
    char ent_tbl[96],path_tbl[96];
    memset(&writer,0,sizeof writer);
    writer.from_ingest=1;
    writer.ncopy=1;
    writer.copy=&lane_conn;
    writer.series=pg;
    writer.known=lp_idmap_sized(sizeof(Published));
    db_exec_contract(pg,LP_SQL_ENSURE_STAGE,NULL);
    PGresult *xq=db_call(pg,LP_SQL_CURRENT_XACT,NULL);
    if(!xq || PQntuples(xq)!=1 || PQgetisnull(xq,0,0)){if(xq)PQclear(xq);lp_idmap_free(writer.known);writer=(Loader){0};return 1;}
    int64_t xid=col_i64(xq,0,0);PQclear(xq);
    snprintf(ent_tbl,sizeof ent_tbl,"stage.lp_entity_%lld_0",(long long)xid);
    snprintf(path_tbl,sizeof path_tbl,"stage.lp_path_%lld_0",(long long)xid);
    writer.entity=(char (*)[96])ent_tbl;
    writer.path=(char (*)[96])path_tbl;
    snprintf(writer.delta,sizeof writer.delta,"stage.lp_delta_%lld",(long long)xid);
    snprintf(writer.pending,sizeof writer.pending,"stage.lp_pending_%lld",(long long)xid);
    snprintf(writer.witnesses,sizeof writer.witnesses,"stage.lp_witness_%lld",(long long)xid);
    snprintf(writer.affected,sizeof writer.affected,"stage.lp_affected_%lld",(long long)xid);

    db_tx(pg,LP_SQL_TX_BEGIN);
    if(db_stage_create_pair(pg,ent_tbl,path_tbl)!=0 ||
       db_stage_create_series(pg,writer.delta,writer.pending,writer.witnesses,writer.affected)!=0){
        db_tx_try(pg,LP_SQL_TX_ROLLBACK,NULL,0);lp_idmap_free(writer.known);writer=(Loader){0};return 1;
    }
    const char *owned[6]={ent_tbl,path_tbl,writer.delta,writer.pending,writer.witnesses,writer.affected};
    Args ownership={0};arg_i64(&ownership,xid);arg_text_array(&ownership,owned,6);
    db_exec_contract(pg,LP_SQL_STAGE_OWN,&ownership);args_free(&ownership);
    db_tx(pg,LP_SQL_TX_COMMIT);

    table_kinds();
    for(int i=0;i<nfiles;i++)for(uint64_t j=0;j<files[i].ev.n;j++){
        const Event *event=&files[i].ev.e[j];Node *node=table_find_active(&event->claim);
        if(node)node->kind|=(uint8_t)(1u<<(event->kind==EV_RECORD?LP_KIND_RECORD:node->len>=2?LP_KIND_CLAIM:LP_KIND_TUPLE));
    }
    TABLE_EACH(x) if(x->len<2)x->kind&=(uint8_t)~(1u<<LP_KIND_CLAIM);
    LoadStats local={0};if(!st)st=&local;
    prune(&writer,files,nfiles,NULL,0,st);
    const PublicationMasks masks=publication_masks(HW);
    lp_vec(Row) selected={0};
    TABLE_EACH(x)if(x->keep==INSERT_NODE || x->keep==STORED){
        lp_mask lexical;lp_mask256 pmask=projected_mask(&masks,x,&lexical);uint8_t annotations=x->keep==STORED?path_annotations(x):0;
        if(x->keep==STORED && !pmask_any(&pmask) && !lexical && !annotations)continue;
        uint64_t hilbert=0;
        if(x->keep==INSERT_NODE){lp_coord c;memcpy(c.m,x->m,sizeof c.m);hilbert=lp_hilbert4(&c);}
        lp_push(&selected,((Row){.node=x,.hilbert=hilbert,.lexical=lexical,.pmask=pmask,.annotations=annotations}));
    }
    size_t count=selected.n;Row *rows=selected.v;
    if(count){
        if(!order_publication_rows(rows,count,1)){
            lp_vec_free(&selected);lp_idmap_free(writer.known);writer=(Loader){0};return 1;
        }
        for(size_t lo=0;lo<count;){
            uint64_t bytes;
            size_t hi=merge_end(rows,lo,count,lp_db_publish_grain(),&bytes);
            copy_rows(&writer,pg,0,rows,lo,hi,VTX);
            Args ma={0};arg_text(&ma,ent_tbl);arg_text(&ma,path_tbl);
            char err[512];PGresult *q=db_call_try(pg,LP_SQL_MERGE_STAGE_DEFAULT,&ma,err,sizeof err);args_free(&ma);
            if(!q){merge_failure(pg,ent_tbl,path_tbl,err,NULL);lp_vec_free(&selected);lp_idmap_free(writer.known);writer=(Loader){0};return 1;}
            st->ent_rows+=(uint64_t)col_i64(q,0,0);st->phy_rows+=(uint64_t)col_i64(q,0,1);
            PQclear(q);lo=hi;
        }
    }
    lp_vec_free(&selected);
    flush_series(&writer,f);

    uint64_t admitted=0;
    if(nroots>0 && roots){
        db_tx(pg,LP_SQL_TX_BEGIN_RC);
        writer.registered=lp_idmap_new();writer.new_witnesses=lp_idmap_new();
        lp_id *wids=malloc(nroots*sizeof *wids);
        for(size_t i=0;i<nroots;i++){wids[i]=roots[i].id;lp_idmap_put(writer.registered,wids+i,NULL);}
        Args ea={0};arg_ids(&ea,wids,nroots);free(wids);
        PGresult *eq=db_call(pg,LP_SQL_WITNESSES_EXISTING,&ea);
        lp_idmap *known_w=lp_idmap_new();
        for(int r=0;r<PQntuples(eq);r++)lp_idmap_put(known_w,col_id(eq,r,0),NULL);
        for(size_t i=0;i<nroots;i++)if(lp_idmap_find(known_w,&roots[i].id)<0){
            lp_idmap_put(writer.new_witnesses,&roots[i].id,NULL);writer.witness_changed=1;
        }
        lp_idmap_free(known_w);PQclear(eq);args_free(&ea);
        lp_copy wcopy={0};db_copy_open_stage_witnesses(&wcopy,pg,writer.witnesses);
        for(size_t i=0;i<nroots;i++){
            lp_copy_row(&wcopy,3);lp_copy_id(&wcopy,&roots[i].id);
            if(roots[i].has_lineage)lp_copy_id(&wcopy,&roots[i].lineage);else lp_copy_null(&wcopy);
            lp_copy_f64(&wcopy,roots[i].trust);
        }
        copy_close(&wcopy);lp_buf_free(&wcopy.buf);
        if(writer.series_changed || writer.witness_changed){
            Args ra={0};arg_text(&ra,writer.witnesses);
            db_exec_contract(pg,LP_SQL_REGISTER_WITNESSES,&ra);
            args_free(&ra);
            Args pa={0};arg_text(&pa,writer.pending);
            arg_text(&pa,writer.affected);
            if(lp_idmap_count(writer.new_witnesses))
                arg_ids(&pa,lp_idmap_keys(writer.new_witnesses),lp_idmap_count(writer.new_witnesses));
            else arg_null(&pa);
            PGresult *pub=db_call(pg,LP_SQL_STAGE_PUBLISH_ATTESTATIONS,&pa);args_free(&pa);
            if(!pub || PQntuples(pub)!=1 || PQgetisnull(pub,0,0)){
                if(pub)PQclear(pub);db_tx_try(pg,LP_SQL_TX_ROLLBACK,NULL,0);
                lp_idmap_free(writer.known);lp_idmap_free(writer.registered);lp_idmap_free(writer.new_witnesses);
                writer=(Loader){0};return 1;
            }
            admitted=(uint64_t)col_i64(pub,0,0);PQclear(pub);
        }
        db_tx(pg,LP_SQL_TX_COMMIT);
    }
    db_tx(pg,LP_SQL_TX_BEGIN_RC);
    db_stage_drop(pg,owned,6);
    db_tx(pg,LP_SQL_TX_COMMIT);
    st->attestations+=admitted;st->attestations_measured=1;
    lp_idmap_free(writer.known);
    if(writer.registered)lp_idmap_free(writer.registered);
    if(writer.new_witnesses)lp_idmap_free(writer.new_witnesses);
    writer=(Loader){0};
    TABLE_EACH(x) x->keep=0;
    return 0;
}
int cmd_merge(int argc,char **argv){
    const char *conninfo=laplace_db();
    int at=opts(argc,argv,(const Opt[]){ {.flag="-d",.kind='s',.at=&conninfo}, {0} });
    if(at<argc){fputs("usage: laplace merge [-d conninfo]\n",stderr);return 2;}
    PGconn *pg=db_connect(conninfo);db_exec_contract(pg,LP_SQL_ENSURE_STAGE,NULL);
    Args ma={0};arg_text(&ma,"stage.entity");arg_text(&ma,"stage.physicality");
    char err[512];PGresult *q=db_call_try(pg,LP_SQL_MERGE_STAGE_DEFAULT,&ma,err,sizeof err);args_free(&ma);
    if(!q){merge_failure(pg,"stage.entity","stage.physicality",err,NULL);PQfinish(pg);return 1;}
    printf("merged %lld entities, %lld paths, %lld existing rows updated\n",
        (long long)col_i64(q,0,0),(long long)col_i64(q,0,1),(long long)col_i64(q,0,2));
    PQclear(q);PQfinish(pg);return 0;
}
int cmd_projection(int argc,char **argv){
    const char *conninfo=laplace_db(); int apply=0;
    int at=opts(argc,argv,(const Opt[]){
        {.flag="-d",.kind='s',.at=&conninfo}, {.flag="--apply",.kind='b',.at=&apply}, {0}});
    if(at<argc){fputs("usage: laplace projection [-d conninfo] [--apply]\n",stderr);return 2;}
    PGconn *pg=db_connect(conninfo);
    Args ra={0};arg_bool(&ra,apply!=0);
    char err[512];PGresult *result=db_call_try(pg,LP_SQL_RECOORDINATE,&ra,err,sizeof err);args_free(&ra);
    if(!result || PQntuples(result)!=1 || PQnfields(result)!=2){
        fprintf(stderr,"projection %s: %s\n",apply?"repair":"audit",result?"invalid result":err);
        PQclear(result);PQfinish(pg);return 1;
    }
    printf("projection %s: %lld entity coordinates, %lld path Hilbert keys %s\n",
        apply?"applied":"audit",(long long)col_i64(result,0,0),(long long)col_i64(result,0,1),apply?"corrected":"need correction");
    PQclear(result);PQfinish(pg);return 0;
}
