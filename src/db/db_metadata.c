/* Stage loader lifecycle, indexed presence queries, metadata key replay, and observation series accumulation. */
#include "db_internal.h"
Fold *active_fold;
Loader writer;
int load_whole;
void start_loader(const char *conninfo, int requested){
    if (writer.series) return;
    writer.from_ingest = active_fold != NULL;
    PGconn *control = db_connect(conninfo);
    PGresult *q = db_call(control, LP_SQL_POOL_SLOTS, NULL);
    if (PQntuples(q) != 1 || PQgetisnull(q, 0, 0) || PQgetisnull(q, 0, 1) || PQgetisnull(q, 0, 2)) {
        fputs("ingest connections: invalid pool check result\n", stderr); PQclear(q); PQfinish(control); exit(1);
    }
    if (!col_bool(q, 0, 1)) {
        fputs("ingest requires the installed Native observation-window API (laplace 1.44)\n", stderr);
        PQclear(q); PQfinish(control); exit(1);
    }
    writer.window_index = col_bool(q, 0, 2);
    if (PQnfields(q) < 4 || !col_bool(q, 0, 3)) {
        fputs("ingest requires the claim-range publisher; reconcile the PostgreSQL extension before loading\n", stderr);
        PQclear(q); PQfinish(control); exit(1);
    }
    writer.has_pending_gin_probe = (PQnfields(q) >= 5 && !PQgetisnull(q, 0, 4) && col_bool(q, 0, 4)) ? 1 : 0;
    writer.direct_pending = 1;
    int available = col_i32(q, 0, 0); PQclear(q);
    int cores = omp_get_max_threads();
    if (requested <= 0 || requested > cores) requested = cores;
    int pool_cfg = os_config()->db_pool_size;
    /* The existing control becomes COPY lane zero. For n lanes we open
     * n-1 more COPY connections and one independent series connection.
     * The number of claim partitions constrains only the partition pass. */
    if (requested < 1 || available < 1) {
        PQfinish(control);
        fputs("ingest pool: no ordinary connection available for the series transaction\n", stderr);
        exit(1);
    }
    writer.ncopy = requested;
    if (pool_cfg > 0 && writer.ncopy > pool_cfg) writer.ncopy = pool_cfg;
    if (writer.ncopy > available) writer.ncopy = available;
    fprintf(stderr, "ingest pool: %d readers, %d configured limit (0 automatic), %d available, %d COPY slots on demand, 1 series connection\n",
            requested, pool_cfg, available, writer.ncopy);
    writer.copy = calloc((size_t)writer.ncopy, sizeof *writer.copy);
    writer.entity = calloc((size_t)writer.ncopy, sizeof *writer.entity);
    writer.path = calloc((size_t)writer.ncopy, sizeof *writer.path);
    if (!writer.copy || !writer.entity || !writer.path || writer.ncopy > UINT16_MAX) {
        fputs("ingest: cannot allocate bounded publication lanes\n", stderr); exit(1);
    }
    writer.copy[0] = control;
    if(db_hold_ingest_closure(control)!=0){PQfinish(control);exit(1);}
    /* Intermediate stage-merge and attestation-range commits flush asynchronously;
     * writer.series keeps synchronous_commit = on so the final source publication
     * commit flushes all prior WAL to disk atomically at source completion.
     * Every lane inherits the server's GIN policy; read the server limit once
     * so wave-boundary maintenance drains only when pending lists approach it. */
    db_exec_contract(control, LP_SQL_SET_SYNC_COMMIT_OFF, NULL);
    {
        PGresult *gl = db_call(control, LP_SQL_GIN_PENDING_LIMIT_PAGES, NULL);
        if (PQntuples(gl) == 1 && !PQgetisnull(gl, 0, 0)) {
            int64_t lim = col_i64(gl, 0, 0);
            if (lim > 0) writer.gin_pending_limit_pages = (uint64_t)lim;
        }
        PQclear(gl);
    }
    writer.conninfo = conninfo;
    db_exec_contract(control, LP_SQL_ENSURE_STAGE, NULL);
    db_exec_contract(control, LP_SQL_STAGE_RETIRE, NULL);
    q = db_call(control, LP_SQL_CURRENT_XACT, NULL);
    if (PQntuples(q) != 1 || PQgetisnull(q, 0, 0)) { fputs("ingest identity: invalid transaction id\n", stderr); PQclear(q); exit(1); }
    int64_t xid = col_i64(q, 0, 0);
    char suffix[40]; snprintf(suffix, sizeof suffix, "%lld", (long long)xid); PQclear(q);
    for (int lane=0; lane<writer.ncopy; lane++) {
        snprintf(writer.entity[lane], sizeof writer.entity[lane], "stage.lp_entity_%s_%d", suffix, lane);
        snprintf(writer.path[lane], sizeof writer.path[lane], "stage.lp_path_%s_%d", suffix, lane);
    }
    snprintf(writer.delta, sizeof writer.delta, "stage.lp_delta_%s", suffix);
    snprintf(writer.pending, sizeof writer.pending, "stage.lp_pending_%s", suffix);
    static const char hex[] = "0123456789abcdef";
    for (int b = 0; b < 16; b++)
        snprintf(writer.pending_part[b], sizeof writer.pending_part[b], "stage.lp_pending_%s_%c", suffix, hex[b]);
    snprintf(writer.witnesses, sizeof writer.witnesses, "stage.lp_witness_%s", suffix);
    snprintf(writer.affected, sizeof writer.affected, "stage.lp_affected_%s", suffix);
    db_tx(control, LP_SQL_TX_BEGIN);
    for (int lane=0; lane<writer.ncopy; lane++) {
        if (db_stage_create_pair(control, writer.entity[lane], writer.path[lane]) != 0) exit(1);
    }
    if (db_stage_create_series_partitioned(control, writer.pending, writer.witnesses) != 0) exit(1);
    /* Creation and the durable ownership marker become visible together.
     * The control connection holds the session lease across all COPY/source
     * transactions. A later load may reclaim these objects only after it exits. */
    size_t nowned = (size_t)writer.ncopy * 2u + 2u;
    const char **owned = malloc(nowned * sizeof *owned);
    if (!owned) { perror("stage ownership"); exit(1); }
    size_t k = 0;
    for (int lane = 0; lane < writer.ncopy; lane++) {
        owned[k++] = writer.entity[lane];
        owned[k++] = writer.path[lane];
    }
    owned[k++] = writer.pending;
    owned[k++] = writer.witnesses;
    Args ownership = {0};
    arg_i64(&ownership, xid);
    arg_text_array(&ownership, owned, nowned);
    db_exec_contract(control, LP_SQL_STAGE_OWN, &ownership);
    args_free(&ownership);
    free(owned);
    db_tx(control, LP_SQL_TX_COMMIT);
    writer.known = lp_idmap_sized(sizeof(Published));
    writer.series = db_connect(conninfo);
}
/* Only the current owner of a stage pair may obtain its connection.
 * A new lane is opened on first use and remains with the pair for reuse.
 * Unlike db_connect, db_try_err never updates the process-wide caller DSN. */
PGconn *lp_db_lane(Loader *pool,int lane){
    if(pool->copy[lane])return pool->copy[lane];
    char err[512]={0};
    PGconn *pg=db_try_err(pool->conninfo,err,sizeof err);
    if(!pg){fprintf(stderr,"ingest pool: PostgreSQL refused a writer connection: %s\n",err);exit(1);}
    db_exec_contract(pg,LP_SQL_SET_SYNC_COMMIT_OFF,NULL);
    pool->copy[lane]=pg;
    return pg;
}
void load_begin(const char *conninfo,int npg){start_loader(conninfo,npg);writer.from_ingest=1;}
void load_budget(uint64_t working_bytes){
    uint64_t half = working_bytes / 2u;
    writer.known_budget = half > (UINT64_C(64) << 20) ? half : (UINT64_C(64) << 20);
}

typedef struct { lp_id id; uint64_t orig; } ProbeKey;
static int probe_key_cmp(const void *a, const void *b){
    const ProbeKey *x = a, *y = b;
    int c = memcmp(x->id.b, y->id.b, 16);
    return c ? c : (x->orig > y->orig) - (x->orig < y->orig);
}

/* Each presence operator returns one-based ordinals within its input array.
 * Split only at PostgreSQL's varlena limit, allowing for the
 * one-dimensional array header and each length-prefixed binary ID. */
static size_t probe_array_capacity(void){
    const size_t header=5*sizeof(int32_t), element=sizeof(int32_t)+sizeof(lp_id);
    /* COPY grain is not a lookup budget. Each active lane sends its
     * complete tier slice in a single parameter wherever representable. */
    const size_t bytes=(1u<<30)-1;
    return (bytes-header)/element;
}
static uint8_t *recorded_impl(Loader *pool,PGconn **pg,int npg,const lp_id *ids,uint64_t n,LpSqlId qid,int16_t tier){
    uint8_t *hit=calloc(n?(size_t)n:1,1);
    if(!hit){perror("presence bitmap");exit(1);}
    if(!n)return hit;
    int workers=npg;
    if(workers<=1 || n<4096)workers=1;
    else if((uint64_t)workers>n/1024u)workers=(int)(n/1024u);
    ProbeKey *sorted=NULL;
    size_t capacity=probe_array_capacity();
    if(workers>1){
        if(n>SIZE_MAX/sizeof *sorted){fputs("presence frontier overflow\n",stderr);exit(1);}
        sorted=malloc((size_t)n*sizeof *sorted);
        if(!sorted){perror("recorded sort");exit(1);}
        for(uint64_t i=0;i<n;i++)sorted[i]=(ProbeKey){.id=ids[i],.orig=i};
        lp_sort(sorted,(size_t)n,sizeof *sorted,probe_key_cmp);
    }
    #pragma omp parallel for num_threads(workers) if(workers>1) schedule(static,1)
    for(int w=0;w<workers;w++){
        size_t lo=((size_t)n*(size_t)w)/(size_t)workers;
        size_t hi=((size_t)n*(size_t)(w+1))/(size_t)workers;
        size_t cap=hi-lo>capacity?capacity:hi-lo;
        lp_id *chunk=sorted?malloc(cap*sizeof *chunk):NULL;
        if(sorted && !chunk){perror("presence chunk");exit(1);}
        while(lo<hi){
            size_t len=hi-lo>cap?cap:hi-lo;
            if(sorted)for(size_t i=0;i<len;i++)chunk[i]=sorted[lo+i].id;
            Args input={0};arg_ids(&input,sorted?chunk:ids+lo,len);
            if(qid==LP_SQL_PRESENT_IDS_TIER)arg_i16(&input,tier);
            PGresult *result=db_call(pool?lp_db_lane(pool,w):pg[w],qid,&input);
            for(int row=0;row<PQntuples(result);row++){
                int64_t ordinal=PQgetlength(result,row,0)==8?col_i64(result,row,0):0;
                if(ordinal<1 || (size_t)ordinal>len){
                    fprintf(stderr,"%s: invalid ordinal for %zu IDs\n",lp_sql_name(qid),len);
                    exit(1);
                }
                size_t pos=lo+(size_t)ordinal-1;
                hit[sorted?sorted[pos].orig:pos]=1;
            }
            PQclear(result);args_free(&input);lo+=len;
        }
        free(chunk);
    }
    free(sorted);
    return hit;
}
uint8_t *recorded(PGconn **pg,int npg,const lp_id *ids,uint64_t n){
    return recorded_impl(NULL,pg,npg,ids,n,LP_SQL_PRESENT_IDS,-1);
}
uint8_t *recorded_tier(Loader *pool,const lp_id *ids,uint64_t n,int16_t tier){
    return recorded_impl(pool,NULL,pool->ncopy,ids,n,tier>=0?LP_SQL_PRESENT_IDS_TIER:LP_SQL_PRESENT_IDS,tier);
}
uint8_t *db_recorded(const char *conninfo, const lp_id *ids, uint64_t n){
    PGconn *pg = db_connect(conninfo); uint8_t *hit = recorded(&pg, 1, ids, n); PQfinish(pg); return hit;
}
int db_all_recorded(const char *conninfo, const lp_id *ids, const uint8_t *tiers, uint64_t n){
    (void)tiers; uint8_t *hit = db_recorded(conninfo, ids, n); int all = 1;
    for (uint64_t i = 0; i < n; i++) all &= hit[i] != 0;
    free(hit); return all;
}

uint8_t *recorded_files(Loader *pool, const lp_id *ids, size_t count){
    return recorded_impl(pool,NULL,pool->ncopy,ids,count,LP_SQL_FILES_KNOWN,-1);
}


Fold *fold_new(void){
    Fold *f = calloc(1,sizeof *f); f->series = lp_strmap_sized(sizeof(Series)); active_fold = f; return f;
}
void fold_free(Fold *f){
    if (!f) return;
    if (active_fold == f) active_fold = NULL;
    lp_strmap_free(f->series); lp_vec_free(&f->dirty); free(f);
}
uint64_t fold_count(const Fold *f){ return f ? (uint64_t)lp_strmap_count(f->series) : 0; }
void fold_events(Fold *f, const File *files, int nfiles){
    for (int fi = 0; fi < nfiles; fi++) {
        const File *file = &files[fi]; if (file->known || file->skipped) continue;
        /* A file of no source whose recipe names no class is content, not a witness: it attests nothing. */
        if (!file->source && file->trust == 0.0) continue;
        if (!file->ev.n) continue;
        Ref source = file->has_file ? file->file : file->witness;
        double trust = file->trust;
        if (file->source) {
            char wbuf[512];
            const char *name = source_has_witness_template(file->source)
                ? (source_named_for(file->source->witness, file->path, wbuf, sizeof wbuf), wbuf)
                : source_called(file->source);
            if (!name || !*name) { fprintf(stderr,"source %s has no declared source record\n",file->source->name); exit(1); }
            /* The file's own worker folds while lane zero may still be
             * composing another input with its mutable ICU iterators. */
            source = string_ref((const uint8_t *)name,strlen(name)); trust = file->source->trust;
        }
        if (!isfinite(trust) || trust < -1 || trust > 1) { fprintf(stderr,"invalid declared witness trust\n"); exit(1); }
        for (uint64_t i=0;i<file->ev.n;i++) {
            const Event *event=&file->ev.e[i];
            if (event->kind!=EV_CLAIM) continue;
            Node *node=table_find(&event->claim);
            if (!node) {
                if (lp_tier0_codepoint(T0,&event->claim)>=0 || (HW && lp_highway_find(HW,&event->claim))) continue;
                char hx[33]; lp_id_hex(&event->claim,hx);
                fprintf(stderr,"fold_events: claim %s in %s missing from active node table (refusing silent attestation loss)\n",
                    hx, file->path ? file->path : "(unknown)");
                exit(1);
            }
            if (node->len<2) continue;
            lp_id lineage=file->lineage.id; uint8_t has_lineage=(uint8_t)file->has_lineage; double observation_trust=trust;
            if (event->has_dependence) { lineage=event->dependence; has_lineage=1; observation_trust=event->dependence_trust; }
            uint8_t key[49]={0}; memcpy(key,event->claim.b,16); memcpy(key+16,source.id.b,16); key[48]=has_lineage;
            if (has_lineage) memcpy(key+32,lineage.b,16);
            bool fresh; size_t index=lp_strmap_put(f->series,key,sizeof key,&fresh);
            Series *s=lp_strmap_at(f->series,index);
            if (fresh) *s=(Series){.claim=event->claim,.witness=source.id,.lineage=lineage,
                .trust=observation_trust,.has_lineage=has_lineage,.claim_tier=node->tier};
            if(s->claim_tier!=node->tier && node->tier<s->claim_tier)s->claim_tier=node->tier;
            if(s->trust!=observation_trust){fputs("inconsistent trust for one claim, witness and lineage\n",stderr);exit(1);}
            uint64_t run = event->run ? event->run : 1, played = event->games ? run : 1;   /* a stated count is games; a record's repeat, tokens */
            if (s->t.tokens > 9007199254740992.0 - (double)run) { fprintf(stderr,"series exceeds exact Native game range\n"); exit(1); }
            /* Map slots are stable while a window grows. The database retains
             * totals; the client releases this map after every committed window. */
            if(!s->dirty)lp_push(&f->dirty,index);
            lp_tally_add(&s->t, (double)played, (double)run, lp_score_carried(event->score)*(double)played, event->position);
            s->dirty=1;
        }
    }
}
/* The one accumulation of observations into the pending series: whatever is staged in writer.delta (a window's
 * events, or a recorded file's restored testimony) is folded by laplace_accumulate_series, its claims marked affected,
 * and the delta emptied. Runs inside the caller's transaction. */
void series_delta_apply(void){
    Args a={0}; arg_text(&a,writer.pending); arg_text(&a,writer.delta); arg_text(&a,writer.affected);
    PGresult *q=db_call(writer.series,LP_SQL_STAGE_FLUSH_CLAIMS,&a);
    writer.series_changed |= col_i64(q,0,0)!=0;
    PQclear(q); args_free(&a);
}
void encode_series_rows(lp_copy *copy,const Fold *f,const size_t *indices,size_t n,int commit){
    for (size_t i = 0; i < n; i++) {
        const Series *s = lp_strmap_at(f->series, indices[i]);
        lp_copy_row(copy, commit ? 10 : 9); lp_copy_id(copy, &s->claim); lp_copy_id(copy, &s->witness);
        if (s->has_lineage) lp_copy_id(copy, &s->lineage); else lp_copy_null(copy);
        lp_copy_i64(copy, (int64_t)s->t.games); lp_copy_i64(copy, (int64_t)(s->t.tokens >= s->t.games ? s->t.tokens : s->t.games));
        lp_copy_f64(copy, s->t.wins / s->t.games);
        if (s->t.position) lp_copy_i32(copy, (int32_t)s->t.position); else lp_copy_null(copy);
        lp_copy_f64(copy, s->trust);
        lp_copy_f64(copy, s->t.wins);
        if(commit){
            if(s->claim_tier)lp_copy_i16(copy,s->claim_tier);
            else lp_copy_null(copy);
        }
    }
}
static void copy_series_rows(PGconn *pg, const char *tbl, const Fold *f, const size_t *indices, size_t n, int commit){
    if (!n) return;
    lp_copy copy = {0};
    if (commit) db_copy_open_stage_pending(&copy, pg, tbl);
    else db_copy_open_stage_delta(&copy, pg, tbl);
    encode_series_rows(&copy,f,indices,n,commit);
    copy_close(&copy); lp_buf_free(&copy.buf);
}
void flush_series(Loader *pool,Fold *f){
    if (!f || !f->dirty.n) return;
    if (pool->direct_pending && pool->ncopy > 0) {
        /* Count every destination, even when sending a single binary
         * stream to the partitioned parent. A small file should not open
         * a COPY on every leaf. Larger closures use disjoint writers. */
        size_t counts[16] = {0};
        for (size_t i = 0; i < f->dirty.n; i++) {
            const Series *s = lp_strmap_at(f->series, f->dirty.v[i]);
            counts[s->claim.b[0] >> 4]++;
        }
        const size_t row_bytes=2*sizeof(int16_t)+11*sizeof(int32_t)+3*sizeof(lp_id)
                              +2*sizeof(int64_t)+3*sizeof(double);
        uint64_t single_series_limit = lp_db_publish_grain();
        if (single_series_limit > (UINT64_C(2) << 20)) single_series_limit = UINT64_C(2) << 20;
        if(f->dirty.n<=single_series_limit/row_bytes){
            copy_series_rows(lp_db_lane(pool,0),pool->pending,f,f->dirty.v,f->dirty.n,1);
        }else{
            size_t *bidx[16] = {0};
            size_t bpos[16] = {0};
            for (int b = 0; b < 16; b++) {
                if (counts[b]) {
                    bidx[b] = malloc(counts[b] * sizeof *bidx[b]);
                    if (!bidx[b]) { perror("series bucket partition"); exit(1); }
                }
            }
            for (size_t i = 0; i < f->dirty.n; i++) {
                const Series *s = lp_strmap_at(f->series, f->dirty.v[i]);
                int b = s->claim.b[0] >> 4;
                bidx[b][bpos[b]++] = f->dirty.v[i];
            }
            int lanes = pool->ncopy < 16 ? pool->ncopy : 16;
            #pragma omp parallel for num_threads(lanes) schedule(static,1)
            for (int lane = 0; lane < lanes; lane++) {
                int b_lo = (16 * lane) / lanes, b_hi = (16 * (lane + 1)) / lanes;
                for (int b = b_lo; b < b_hi; b++) {
                    if (counts[b]) copy_series_rows(lp_db_lane(pool,lane), pool->pending_part[b], f, bidx[b], counts[b], 1);
                }
            }
            for (int b = 0; b < 16; b++) free(bidx[b]);
        }
        for (int b = 0; b < 16; b++) pool->pending_bucket_rows[b] += counts[b];
        pool->series_changed = 1;
        lp_strmap_free(f->series); f->series = lp_strmap_sized(sizeof(Series));
        f->dirty.n = 0;
        return;
    }
    copy_series_rows(pool->series, pool->delta, f, f->dirty.v, f->dirty.n, 0);
    series_delta_apply(); db_tx(pool->series, LP_SQL_TX_COMMIT);
    lp_strmap_free(f->series); f->series = lp_strmap_sized(sizeof(Series));
    f->dirty.n = 0;
}

