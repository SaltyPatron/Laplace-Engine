#include "program_endpoints.h"

/* The CLI uses the same qualified, scoped endpoint projection as WALK.
 * Search weights affect cost, never the stored standing. A numeric fan
 * asks about the ranked subgraph. An omitted fan in search firmware
 * means all eligible destinations within depth. Batch is transfer only. */
typedef struct {
    lp_id id, claim, predicate;
    double cost;
    size_t prior, index;
    int hops;
    bool reverse, triple;
} DegreePath;
typedef lp_vec(DegreePath) DegreePaths;
typedef struct { int src; DegreePath path; } DegreeEdge;
typedef lp_vec(DegreeEdge) DegreeEdges;

/* The final hop to a named goal has one possible destination. Rank its
 * cheapest eligible strand by counting strictly preceding competitors,
 * including equal costs ordered by claim ID. No path to any other target
 * can continue at that depth. Keep only one scalar per input row. */
typedef struct { DegreeEdge best; size_t count,rank; } GoalRank;
static int strand_order(double a,const lp_id *left,double b,const lp_id *right){
    if (a!=b) return a<b?-1:1;
    return lp_id_cmp(left,right);
}
static int degree_edge_order(const void *a,const void *b){
    const DegreeEdge *x=a,*y=b;
    if (x->src!=y->src) return x->src<y->src?-1:1;
    return strand_order(x->path.cost,&x->path.claim,y->path.cost,&y->path.claim);
}
static int degree_path_order(const void *a,const void *b){
    const DegreePath *x=a,*y=b;
    if (x->cost!=y->cost) return x->cost<y->cost?-1:1;
    if (x->hops!=y->hops) return x->hops<y->hops?-1:1;
    return lp_id_cmp(&x->id,&y->id);
}

/* The remaining path costs at least one hop tax unless this is the
 * destination. When a goal is known, a strict inequality preserves
 * equal-cost tie choices. For the open result page the destination may
 * be this very edge, so no extra hop may be charged. */
static void degree_offer(lp_idmap *next,const DegreePath *from,DegreePath p,
                         const lp_id *goal,double *bound,double tax){
    p.cost+=from->cost;
    int hit=goal && lp_id_eq(&p.id,goal);
    if (p.cost>*bound || (goal && !hit && p.cost+tax>*bound)) return;
    if (hit && p.cost<*bound) *bound=p.cost;
    p.prior=from->index;
    p.hops=from->hops+1;
    bool fresh;
    DegreePath *winner=lp_idmap_get(next,&p.id,&fresh);
    if (fresh || p.cost<winner->cost || (p.cost==winner->cost && lp_id_cmp(&p.claim,&winner->claim)<0))
        *winner=p;
}

static void degree_expand(State *st,const DegreePath *wave,int n,lp_idmap *next,
                          double *bound,const lp_id *goal,uint64_t *crossed,uint64_t *overflow,size_t *excluded_rank){
    lp_id *keys=lp_alloc(sizeof(lp_id)*(size_t)n);
    for (int i=0;i<n;i++) keys[i]=wave[i].id;
    /* Every batch belongs to one hop. Earlier hops may still reach the
     * goal indirectly and therefore require all admissible destinations. */
    bool terminal=goal && wave[0].hops+1==st->fw->hops;
    EndpointRows input=terminal ? read_goal_endpoints(st,keys,n,goal) : read_endpoints(st,keys,n,false);
    if (st->path_error) { fprintf(stderr,"degrees received an invalid endpoint row\n"); exit(1); }
    EndpointBatch batch=project_endpoints(st,keys,n,input.rows,input.n,NULL,0,"degrees");
    if (st->path_error) { fprintf(stderr,"degrees: unrepresentable claim arity\n"); exit(1); }
    const lp_highway *hw=lp_highway_map(NULL);
    if (!hw) { fprintf(stderr,"degrees requires the highway ROM for bank membership\n"); exit(1); }
    DegreeEdges edges={0};
    bool ranked=st->fw->fan>0;
    GoalRank *targets=terminal && ranked ? lp_zalloc((size_t)n*sizeof *targets) : NULL;
    double *costs=targets && input.n ? lp_alloc((size_t)input.n*sizeof *costs) : NULL;
    for (int i=0;i<input.n;i++) {
        if (targets) costs[i]=-1.0;
        const Endpoint *e=batch.rows+i;
        if (!e->n || e->weight<=0) continue;
        /* Web 15.5. An active intrinsic mask slot cannot act as a
         * generic pivot between unrelated entities. An explicitly named
         * goal may itself be a slot. This does not exclude highway IDs
         * that are not members of a registered mask bank. */
        const lp_id *other=&e->to;
        if (lp_highway_bank_of(hw,other,NULL) && (!goal || !lp_id_eq(other,goal))) continue;
        const Hold *h=input.rows+i;
        double cost=lp_cost(&h->r,st->fw->k,st->fw->lambda)-log(e->weight);
        if (!isfinite(cost) || cost<0) { fprintf(stderr,"degrees requires finite nonnegative crossing costs\n"); exit(1); }
        DegreeEdge edge={.src=h->src,.path={.id=e->to,.claim=h->entity,
            .cost=cost,.reverse=e->other==0,.triple=e->n==3}};
        if (edge.path.triple) edge.path.predicate=e->relation;
        if (!ranked) {
            /* No per-origin order statistic was requested. Reduce each
             * eligible edge once, without materializing a sorted fan. */
            if (terminal && !lp_id_eq(other,goal)) continue;
            (*crossed)++;
            degree_offer(next,wave+h->src,edge.path,goal,bound,st->fw->lambda);
            continue;
        }
        if (!terminal) { lp_push(&edges,edge); continue; }
        GoalRank *g=targets+h->src;
        costs[i]=cost;
        g->count++;
        if (lp_id_eq(other,goal) && (!g->rank || degree_edge_order(&edge,&g->best)<0)) {
            g->best=edge;
            g->rank=1;
        }
    }
    if (targets) {
        for (int i=0;i<input.n;i++) {
            if (costs[i]<0) continue;
            const Hold *h=input.rows+i;
            GoalRank *g=targets+h->src;
            if (g->rank && strand_order(costs[i],&h->entity,g->best.path.cost,&g->best.path.claim)<0)
                g->rank++;
        }
        for (int i=0;i<n;i++) {
            const GoalRank *g=targets+i;
            if (g->count>(size_t)st->fw->fan) (*overflow)++;
            if (!g->rank) continue;
            if (g->rank>(size_t)st->fw->fan) {
                if (!*excluded_rank || g->rank<*excluded_rank) *excluded_rank=g->rank;
                continue;
            }
            lp_push(&edges,g->best);
        }
        lp_free(costs); lp_free(targets);
    }
    release_endpoints(&batch);
    release_endpoint_rows(&input);
    lp_free(keys);
    if (!terminal && edges.n>1) lp_sort(edges.v,edges.n,sizeof *edges.v,degree_edge_order);
    size_t first=0;
    for (size_t i=0;i<edges.n;i++){
        DegreeEdge *e=edges.v+i;
        if (!i || e->src!=edges.v[i-1].src) first=i;
        if (i-first>=(size_t)st->fw->fan) {
            if (i-first==(size_t)st->fw->fan) (*overflow)++;
            continue;
        }
        (*crossed)++;
        degree_offer(next,wave+e->src,e->path,goal,bound,st->fw->lambda);
    }
    lp_vec_free(&edges);
}

static void degree_show(FILE *report,Reader *rd,const DegreePaths *paths,const DegreePath *result,double tax){
    size_t n=(size_t)result->hops+1;
    const DegreePath **chain=lp_alloc(n*sizeof *chain);
    size_t at=result->index;
    for (size_t i=n;i>0;i--){
        const DegreePath *p=paths->v+at;
        chain[i-1]=p;
        reader_want(rd,&p->id);
        if (i>1) reader_want(rd,p->triple?&p->predicate:&p->claim);
        at=p->prior;
    }
    fprintf(report,"%10.3g %5d   ",exp(-(result->cost-tax*result->hops)),result->hops);
    for (size_t i=0;i<n;i++){
        const DegreePath *p=chain[i];
        if (i) {
            char *label=reader_text(rd,p->triple?&p->predicate:&p->claim,0);
            fprintf(report,p->reverse?" <-[%s]- ":" -[%s]-> ",label);
            free(label);
        }
        char *text=reader_text(rd,&p->id,0);
        fprintf(report,"%s",text);
        free(text);
    }
    fprintf(report,"\n");
    lp_free(chain);
}

static int degree_unsigned(const char *s){
    char *end=NULL;
    errno=0;
    long value=strtol(s,&end,10);
    if (errno || end==s || *end || value<0 || value>INT_MAX) {
        fprintf(stderr,"degrees requires a nonnegative integer, got %s\n",s);
        exit(2);
    }
    return (int)value;
}
static double degree_number(const char *s){
    char *end=NULL;
    errno=0;
    double value=strtod(s,&end);
    if (errno || end==s || *end || !isfinite(value) || value<0) {
        fprintf(stderr,"degrees requires a finite nonnegative number, got %s\n",s);
        exit(2);
    }
    return value;
}

int cmd_degrees(int argc,char **argv){
    return lp_query_degrees(NULL,stdout,argc,argv);
}

int lp_query_degrees(PGconn *leased,FILE *report,int argc,char **argv){
    /* The page size and transfer width are the published A_DEGREES CLI
     * defaults. Only the page size affects how many final results print. */
    const char *conninfo=laplace_db(),*fwp=NULL;
    int limit=24,fan=-1,hops=-1,batch=64,a=1;
    double k=-1,tax=-1;
    for (;a<argc && argv[a][0]=='-' && argv[a][1];a++) {
        if (a+1==argc) return 2;
        if (!strcmp(argv[a],"-d")) conninfo=argv[++a];
        else if (!strcmp(argv[a],"--firmware")) fwp=argv[++a];
        else if (!strcmp(argv[a],"-n")) limit=degree_unsigned(argv[++a]);
        else if (!strcmp(argv[a],"--fan")) fan=degree_unsigned(argv[++a]);
        else if (!strcmp(argv[a],"--hops")) hops=degree_unsigned(argv[++a]);
        else if (!strcmp(argv[a],"--batch")) batch=degree_unsigned(argv[++a]);
        else if (!strcmp(argv[a],"--k")) k=degree_number(argv[++a]);
        else if (!strcmp(argv[a],"--per-hop")) tax=degree_number(argv[++a]);
        else { fprintf(stderr,"unknown degrees option %s\n",argv[a]); return 2; }
    }
    if (a>=argc || argc-a>2 || batch<1 || limit<1) {
        fprintf(stderr,"usage: laplace degrees [-d conninfo] [--firmware file] [-n N] [--hops H] [--fan K] [--batch B] [--k K] [--per-hop C] from [to]\n");
        return 2;
    }
    Firmware fw; char error[512]={0};
    if(firmware_load_checked(fwp,FW_SEARCH,&fw,error,sizeof error)){
        fprintf(stderr,"%s\n",error);
        return 2;
    }

    if (fan==0) { fprintf(stderr,"degrees --fan requires a positive rank. Omit it for the firmware policy.\n"); return 2; }
    if (fan>0) fw.fan=fan;
    if (hops>=0) fw.hops=hops;
    if (k>=0) fw.k=k;
    if (tax>=0) fw.lambda=tax;
    if (fw.hops<0 || fw.fan<0 || !isfinite(fw.lambda) || fw.lambda<0 || !isfinite(fw.k)) {
        fprintf(stderr,"invalid degrees firmware controls\n"); return 2;
    }
    if(!leased)tier0_open(NULL);
    firmware_ids(&fw);
    firmware_say(&fw,FW_SEARCH);
    double start=now();
    State *st=lp_zalloc(sizeof *st);
    st->fw=&fw;
    st->c=lp_text_new(T0);
    lp_ref from=entity_named(st->c,argv[a],NULL,0,NULL),to={0};
    bool goal=a+1<argc;
    show_ref(report,"from",&from);
    if (goal) { to=entity_named(st->c,argv[a+1],NULL,0,NULL); show_ref(report,"to",&to); }
    st->pg=leased ? leased : db_read(conninfo);
    Reader *rd=reader_new(st->pg);
    DegreePaths paths={0},results={0};
    lp_idmap *best=lp_idmap_sized(sizeof(size_t));
    *(size_t *)lp_idmap_get(best,&from.id,NULL)=0;
    lp_push(&paths,((DegreePath){.id=from.id}));
    uint64_t expanded=0,crossed=0,overflow=0;
    size_t begin=0,excluded_rank=0;
    /* A caller-specified ranked graph can be directed even with symmetric storage.
     * A reverse expansion need not admit the same edge. Advance from the
     * source, finishing each hop before dominance tests. At a given hop,
     * a cheaper path to the same ID dominates. Earlier hops have already
     * propagated and their immutable back-pointers remain valid. */
    while (begin<paths.n && paths.v[begin].hops<fw.hops) {
        double bound=INFINITY;
        if (goal) {
            const size_t *hit=lp_idmap_lookup(best,&to.id);
            if (hit) bound=paths.v[*hit].cost;
        } else if (lp_idmap_count(best)-1>=(size_t)limit) {
            results.n=0;
            for (size_t i=1;i<lp_idmap_count(best);i++)
                lp_push(&results,paths.v[*(size_t *)lp_idmap_at(best,i)]);
            lp_sort(results.v,results.n,sizeof *results.v,degree_path_order);
            bound=results.v[limit-1].cost;
        }
        size_t end=paths.n;
        lp_idmap *next=lp_idmap_sized(sizeof(DegreePath));
        for (size_t pos=begin;pos<end;) {
            /* lp_cost includes nonnegative tax and strand_weight<=1.
             * A strict bound retains all equal-cost ID tie candidates. */
            if (paths.v[pos].cost+fw.lambda>bound) break;
            size_t n=0;
            while (n<(size_t)batch && pos+n<end && paths.v[pos+n].cost+fw.lambda<=bound) n++;
            degree_expand(st,paths.v+pos,(int)n,next,&bound,goal?&to.id:NULL,&crossed,&overflow,&excluded_rank);
            pos+=n;
            expanded+=n;
        }
        begin=end;
        for (size_t i=0;i<lp_idmap_count(next);i++){
            DegreePath p=*(DegreePath *)lp_idmap_at(next,i);
            if (p.cost>bound || (goal && !lp_id_eq(&p.id,&to.id) && p.cost+fw.lambda>bound)) continue;
            const size_t *seen=lp_idmap_lookup(best,&p.id);
            if (!seen || p.cost<paths.v[*seen].cost) lp_push(&paths,p);
        }
        lp_idmap_free(next);
        if (paths.n>begin+1) lp_sort(paths.v+begin,paths.n-begin,sizeof *paths.v,degree_path_order);
        for (size_t i=begin;i<paths.n;i++) {
            paths.v[i].index=i;
            *(size_t *)lp_idmap_get(best,&paths.v[i].id,NULL)=i;
        }
    }
    double search=now()-start;
    results.n=0;
    if (goal) {
        const size_t *hit=lp_idmap_lookup(best,&to.id);
        if (hit) lp_push(&results,paths.v[*hit]);
        else {
            fprintf(report,"%s\n",fw.fan ? "\nno chain within the admitted fan and hop scope" : "\nno chain within the requested hop scope");
            if (excluded_rank)
                fprintf(report,"best rejected final-hop rank %zu among examined origins, fan %d\n",excluded_rank,fw.fan);
        }
    } else {
        for (size_t i=1;i<lp_idmap_count(best);i++)
            lp_push(&results,paths.v[*(size_t *)lp_idmap_at(best,i)]);
        if (results.n>1) lp_sort(results.v,results.n,sizeof *results.v,degree_path_order);
    }
    if (results.n) fprintf(report,"\n%10s %5s   %s\n","confidence","hops",goal?"chain":"reached");
    for (size_t i=0;i<results.n && i<(size_t)limit;i++) degree_show(report,rd,&paths,results.v+i,fw.lambda);
    fprintf(report,"\n%llu entities expanded in %llu round trips, %llu claims admitted, %zu entities reached, %llu expansions exceeded fan; search %.1f ms, total %.1f ms\n",
           (unsigned long long)expanded,(unsigned long long)st->trips,(unsigned long long)crossed,
           lp_idmap_count(best),(unsigned long long)overflow,search*1000,(now()-start)*1000);
    fprintf(report,"scope     depth %d, %s, endpoint rows read %llu\n",fw.hops,
           fw.fan ? "ranked fan" : "all eligible strands", (unsigned long long)st->work.rows_scanned);
    int rc=goal && !results.n;
    lp_vec_free(&paths); lp_vec_free(&results); lp_idmap_free(best);
    reader_free(rd); if(!leased)PQfinish(st->pg); lp_text_free(st->c); lp_free(st);
    return rc;
}
