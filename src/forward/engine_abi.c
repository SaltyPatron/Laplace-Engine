/* In-process fixed-width shared library ABI for Laplace-Engine (dotnet / MCP / native tests). */
#include "engine_abi.h"
#include "engine_abi_reads.h"
#include "engine_pool.h"
#include "program_internal.h"
#include "ooda.h"
#include "experiment.h"
#include "db/pg_plan.h"
#include "db/read_cache.h"
#include "codecs/codecs.h"
#include "chess/chess_search.h"
#include "chess/chess_documents.h"
#include "core/traj_field.h"
#include "chess/chess_tablebase.h"
#include "laplace_config.h"
#include "laplace/os.h"
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t abi_cfg_mu = PTHREAD_MUTEX_INITIALIZER;
static char abi_recipes[4096], abi_grammars[4096], abi_ucd[4096], abi_firmware[4096];
static char abi_manifest[4096], abi_data[4096], abi_work[4096];
static int abi_threads = 0;
static int abi_trace_enabled = 0;

static void abi_set_env(const char *k, const char *v){
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    setenv(k, v ? v : "", 1);
#endif
}

const char *laplace_recipes(void){
    if (abi_recipes[0]) return abi_recipes;
    const os_config_t *c = os_config();
    return c->recipes[0] ? c->recipes : LAPLACE_RECIPES_DEFAULT;
}
const char *laplace_grammars(void){
    if (abi_grammars[0]) return abi_grammars;
    const os_config_t *c = os_config();
    return c->grammars[0] ? c->grammars : LAPLACE_GRAMMARS_DEFAULT;
}
const char *laplace_ucd(void){
    if (abi_ucd[0]) return abi_ucd;
    const os_config_t *c = os_config();
    return c->ucd[0] ? c->ucd : LAPLACE_UCD_DEFAULT;
}

enum { ABI_FW_CACHE_CAP = 16 };
typedef struct {
    char      path[4200];
    Firmware *fw;
} AbiFwCacheEntry;

typedef struct {
    PGconn *pg;
    Ctx *text;
    struct LpHistoryIndex *history_index;
    OpeningBookCache *book;
} EngineLane;
static __thread EngineLane *active_lane;
static __thread LpEngineHandle *active_handle;
OpeningBookCache **lp_engine_chess_book_slot(void){return &active_lane->book;}

struct LpEngineHandle {
    pthread_mutex_t firmware_mu;
    pthread_mutex_t chess_mu;
    LpTrajField *opening;
    const LpChessLaw *opening_law;
    lp_id opening_generation,opening_id;
    OpeningBookCache *shared_book;
    lp_id shared_book_generation;
    bool shared_book_stamped;
    char *conninfo;
    LpLanePool *pool;
    DbReadCache *cache;
    unsigned capacity;
    EngineLane *lanes;
    AbiFwCacheEntry fw_cache[ABI_FW_CACHE_CAP];
    size_t          fw_cache_n;
};

OpeningBookCache *lp_engine_chess_book_get(const lp_id *generation){
    if(!active_handle || !generation)return NULL;
    OpeningBookCache *hit=NULL;
    pthread_mutex_lock(&active_handle->chess_mu);
    if(active_handle->shared_book && active_handle->shared_book_stamped &&
       lp_id_eq(&active_handle->shared_book_generation,generation)){
        hit=active_handle->shared_book;
        lp_chess_book_retain(hit);
    }
    pthread_mutex_unlock(&active_handle->chess_mu);
    return hit;
}

void lp_engine_chess_book_put(OpeningBookCache *book){
    if(!active_handle || !book)return;
    const DbReadScope *scope=active_lane && active_lane->pg ? db_cache_active(active_lane->pg) : NULL;
    if(!scope)return;
    pthread_mutex_lock(&active_handle->chess_mu);
    OpeningBookCache *old=active_handle->shared_book;
    lp_chess_book_retain(book);
    active_handle->shared_book=book;
    active_handle->shared_book_generation=scope->generation;
    active_handle->shared_book_stamped=true;
    pthread_mutex_unlock(&active_handle->chess_mu);
    lp_chess_book_free(old);
}

static int load_cached_firmware_locked(LpEngineHandle *h, const char *fw_path, Firmware *out, char *err, size_t err_cap){
    AbiFwCacheEntry *entry=NULL;
    for (size_t i=0;i<h->fw_cache_n;i++) {
        if (strcmp(h->fw_cache[i].path,fw_path)) continue;
        entry=&h->fw_cache[i];
        char changed[256];
        if (!firmware_source_image(entry->fw,NULL,NULL,changed,sizeof changed)) {
            *out=*entry->fw;
            return 0;
        }
        break;
    }
    Firmware *fresh=calloc(1,sizeof *fresh);
    if (!fresh) { snprintf(err,err_cap,"out of memory allocating firmware"); return 1; }
    int rc=firmware_load_checked(fw_path,FW_PULL,fresh,err,err_cap);
    if (rc) { free(fresh); return rc; }
    *out=*fresh;
    if (!entry && h->fw_cache_n<ABI_FW_CACHE_CAP) {
        entry=h->fw_cache+h->fw_cache_n++;
        snprintf(entry->path,sizeof entry->path,"%s",fw_path);
    }
    if (entry) {
        free(entry->fw);
        entry->fw=fresh;
    } else free(fresh);
    return 0;
}

static int authority_preflight(const LpEngineAuthorityScope *auth, uint32_t need_cap, int want_write,
                               char *disp_out, size_t disp_cap, char *err_out, size_t err_cap){
    if (!auth) return 0;
    if (auth->disposition == LP_DISPOSE_REFUSE || auth->disposition == LP_DISPOSE_QUARANTINE) {
        snprintf(disp_out, disp_cap, "refused: authority disposition blocks execution");
        snprintf(err_out, err_cap, "%s", disp_out);
        return 2;
    }
    if ((auth->capabilities & need_cap) != need_cap) {
        snprintf(disp_out, disp_cap, "refused: insufficient authority capability (need 0x%x)", need_cap);
        snprintf(err_out, err_cap, "%s", disp_out);
        return 2;
    }
    if (want_write && !auth->allow_write) {
        snprintf(disp_out, disp_cap, "refused: authority scope forbids writes");
        snprintf(err_out, err_cap, "%s", disp_out);
        return 2;
    }
    if (auth->scoped && auth->nwitnesses == 0) {
        snprintf(disp_out, disp_cap, "refused: empty witness allowlist");
        snprintf(err_out, err_cap, "%s", disp_out);
        return 2;
    }
    return 0;
}

int32_t lp_engine_ingest_submit(LpEngineHandle *h,const char *operand,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    char *queue_id,size_t queue_capacity,char *error,size_t capacity){
    if(!error || capacity<2 || !queue_id || queue_capacity<37)return 2;
    *error=0;*queue_id=0;
    char disposition[256];
    if(authority_preflight(authority,LP_CAP_INGEST,1,disposition,sizeof disposition,error,capacity))return 2;
    if(!h || !h->conninfo || !operand || !*operand || *operand=='-' || strlen(operand)>=4096 ||
       strpbrk(operand,"\n\r\t") || (authority && (authority->scoped || authority->nwitnesses || authority->min_trust))){
        snprintf(error,capacity,"Invalid or restricted ingest request");return 2;
    }
    bool is_path=operand[0]=='/' || (operand[1]==':' && (operand[2]=='/' || operand[2]=='\\'));
    const char *source=operand;
    if(is_path){
        struct stat st;
        if(stat(operand,&st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))){
            snprintf(error,capacity,"Expected a regular file or directory");return 2;
        }
        source="code";
    }else{
        Recipe *recipes=NULL;
        int n=0;
        recipes_load(laplace_recipes(),&recipes);
        Source *all=sources_loaded(&n);
        int i=0;
        while(i<n && !source_named(all+i,operand))i++;
        if(i==n){snprintf(error,capacity,"Unknown ingest source");return 2;}
        source=all[i].name;
    }
    if(cancel && cancel(context)){snprintf(error,capacity,"Submission cancelled");return 1;}
    int configured=0;
    PGconn *journal=db_connect_journal(h->conninfo,1,&configured,error,capacity);
    if(!journal){
        if(!*error)snprintf(error,capacity,"Application ingest queue is unavailable");
        return 1;
    }
    Args args={0};
    arg_text(&args,source);
    if(is_path)arg_text(&args,operand);else arg_slot(&args,SQL_TEXT);
    db_contract_cancel_hook(journal,cancel,context);
    PGresult *result=db_call_try(journal,LP_SQL_INGEST_SUBMIT,&args,error,capacity);
    db_contract_cancel_hook(journal,NULL,NULL);
    if(result && PQntuples(result)==1 && PQgetlength(result,0,0)==36)
        memcpy(queue_id,PQgetvalue(result,0,0),37);
    else if(!*error)snprintf(error,capacity,"No application queue receipt");
    PQclear(result);args_free(&args);PQfinish(journal);
    return *queue_id?0:1;
}

static int resolve_firmware_path(const LpEngineTurnRequest *req, char *buf, size_t cap, char *err, size_t err_cap){
    if (req->firmware_path && *req->firmware_path) {
        snprintf(buf, cap, "%s", req->firmware_path);
        return 0;
    }
    pthread_mutex_lock(&abi_cfg_mu);
    const char *base = abi_firmware[0] ? abi_firmware : firmware_path();
    char base_copy[4096];
    snprintf(base_copy, sizeof base_copy, "%s", base ? base : "");
    pthread_mutex_unlock(&abi_cfg_mu);

    if (req->model_name && *req->model_name &&
        strcmp(req->model_name, "laplace") != 0 &&
        strcmp(req->model_name, "default") != 0 &&
        strcmp(req->model_name, "program") != 0) {
        int safe_name = 1;
        for (const char *p = req->model_name; *p; p++) {
            unsigned char ch = (unsigned char)*p;
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
                safe_name = 0;
                break;
            }
        }
        if (!safe_name) {
            if (err && err_cap) snprintf(err, err_cap, "invalid model_name firmware identifier: %s", req->model_name);
            return 2;
        }
        char cand[4200];
        snprintf(cand, sizeof cand, "%s", base_copy);
        char *slash = strrchr(cand, '/'), *bslash = strrchr(cand, '\\');
        if (bslash > slash) slash = bslash;
        if (slash) {
            snprintf(slash + 1, sizeof cand - (size_t)(slash + 1 - cand), "%s.firmware", req->model_name);
            FILE *probe = fopen(cand, "rb");
            if (probe) {
                fclose(probe);
                snprintf(buf, cap, "%s", cand);
                return 0;
            }
        }
        if (err && err_cap) snprintf(err, err_cap, "unknown firmware profile for model_name '%s'", req->model_name);
        return 2;
    }
    snprintf(buf, cap, "%s", base_copy);
    return 0;
}

int lp_engine_read_selectors(LpEngineHandle *h,const char *single,lp_id *predicate,
    const char *group,lp_idmap *ids,char *error,size_t capacity){
    char path[4200];
    LpEngineTurnRequest req={0};
    if(resolve_firmware_path(&req,path,sizeof path,error,capacity))return -1;
    Firmware *fw=calloc(1,sizeof *fw);
    if(!fw){snprintf(error,capacity,"Cannot allocate reader firmware");return -1;}
    pthread_mutex_lock(&h->firmware_mu);
    int rc=load_cached_firmware_locked(h,path,fw,error,capacity);
    pthread_mutex_unlock(&h->firmware_mu);
    if(!rc){
        int matches=0;
        for(int i=0;i<fw->nread;i++){
            if(!strcmp(fw->read_key[i],single)){*predicate=fw->read_id[i];matches++;}
            if(!strcmp(fw->read_key[i],group))lp_idmap_put(ids,&fw->read_id[i],NULL);
        }
        if(matches!=1 || !lp_idmap_count(ids)){
            snprintf(error,capacity,"Missing or invalid reader selectors %s and %s",single,group);
            rc=-1;
        }
    }
    free(fw);
    return rc;
}

static EngineLane *borrow_lane(LpEngineHandle *h,LpLaneClass kind,LpEngineCancelled cancel,void *context){
    if(lane_context || file_table)return NULL;
    int slot=lp_pool_take(h->pool,kind,cancel,context);
    if(slot<0)return NULL;
    EngineLane *lane=h->lanes+slot;
    active_lane=lane;
    active_handle=h;
    lane_context=lane->text;
    table_reader_begin((unsigned)slot,0);
    return lane;
}

static void release_lane(LpEngineHandle *h,EngineLane *lane){
    if(lane->pg){
        db_contract_cancel_hook(lane->pg,NULL,NULL);
        db_contract_turn_guard(lane->pg,NULL,0);
        if(PQstatus(lane->pg)!=CONNECTION_OK || PQtransactionStatus(lane->pg)!=PQTRANS_IDLE){
            PQfinish(lane->pg);
            lane->pg=NULL;
        }
    }
    table_reader_end();
    lane_context=NULL;
    active_lane=NULL;
    active_handle=NULL;
    lp_pool_return(h->pool,(int)(lane-h->lanes));
}

static PGconn *lane_pg(LpEngineHandle *h,EngineLane *lane){
    if(!h->conninfo || !*h->conninfo)return NULL;
    if(lane->pg && PQstatus(lane->pg)!=CONNECTION_OK){
        PQfinish(lane->pg);
        lane->pg=NULL;
    }
    if(!lane->pg)lane->pg=db_try(h->conninfo);
    if(lane->pg)db_cache_bind(lane->pg,h->cache);
    return lane->pg;
}

_Static_assert(sizeof(LpEnginePoolStatus)==112 &&
    offsetof(LpEnginePoolStatus,by_class)==16 && offsetof(LpEnginePoolStatus,leases)==32 &&
    offsetof(LpEnginePoolStatus,cache_entries)==96 && offsetof(LpEnginePoolStatus,evictions)==104,
    "Engine pool ABI layout changed");
int32_t lp_engine_pool_status(LpEngineHandle *h,LpEnginePoolStatus *status){
    if(!h || !status)return 2;
    lp_pool_inspect(h->pool,status);
    DbReadMetrics m;
    db_cache_inspect(h->cache,&m);
    status->cache_hits=m.hits;status->cache_misses=m.misses;
    status->path_hits=m.path_hits;status->path_misses=m.path_misses;
    status->salience_hits=m.salience_hits;status->registry_hits=m.registry_hits;
    status->cache_bytes=m.bytes;status->cache_entries=m.entries;status->evictions=m.evictions;
    return 0;
}

static LpEngineHandle *init_handle(const LpEngineConfig *cfg,bool deferred,char *err,size_t err_cap){
    if (err && err_cap) err[0] = 0;
    db_conninfo_default(LAPLACE_CONNINFO_DEFAULT);
    const char *cfg_path = (cfg && cfg->config_path && *cfg->config_path) ? cfg->config_path : NULL;
    const char *cfg_prof = (cfg && cfg->profile && *cfg->profile) ? cfg->profile : NULL;
    if (!os_config_init(cfg_path, cfg_prof, err, err_cap)) {
        if (err && err_cap && !err[0]) snprintf(err, err_cap, "configuration initialization failed");
        return NULL;
    }
    pthread_mutex_lock(&abi_cfg_mu);
    if (cfg) {
        if (cfg->tier0_path || cfg->flags_path || cfg->highway_path || cfg->chess_path) {
            lp_configure_caches(cfg->tier0_path, cfg->flags_path, cfg->highway_path, cfg->chess_path, 1);
        }
        if (cfg->recipes_path && *cfg->recipes_path) snprintf(abi_recipes, sizeof abi_recipes, "%s", cfg->recipes_path);
        if (cfg->grammars_path && *cfg->grammars_path) snprintf(abi_grammars, sizeof abi_grammars, "%s", cfg->grammars_path);
        if (cfg->ucd_path && *cfg->ucd_path) snprintf(abi_ucd, sizeof abi_ucd, "%s", cfg->ucd_path);
        if (cfg->firmware_path && *cfg->firmware_path) snprintf(abi_firmware, sizeof abi_firmware, "%s", cfg->firmware_path);
        if (cfg->chess_firmware_path && *cfg->chess_firmware_path) {
            FILE *cf = fopen(cfg->chess_firmware_path, "rb");
            if (!cf) {
                pthread_mutex_unlock(&abi_cfg_mu);
                if (err && err_cap) snprintf(err, err_cap, "chess_firmware_path not found: %s", cfg->chess_firmware_path);
                return NULL;
            }
            fclose(cf);
            lp_chess_set_firmware_path(cfg->chess_firmware_path);
        }
        if (cfg->syzygy_path && *cfg->syzygy_path) {
            if (!os_is_dir(cfg->syzygy_path)) {
                pthread_mutex_unlock(&abi_cfg_mu);
                if (err && err_cap) snprintf(err, err_cap, "syzygy_path directory not found: %s", cfg->syzygy_path);
                return NULL;
            }
            lp_tablebase_set_dir(cfg->syzygy_path);
        }
        if (cfg->manifest_path && *cfg->manifest_path) {
            snprintf(abi_manifest, sizeof abi_manifest, "%s", cfg->manifest_path);
            abi_set_env("LAPLACE_MANIFEST", abi_manifest);
        }
        if (cfg->data_path && *cfg->data_path) {
            snprintf(abi_data, sizeof abi_data, "%s", cfg->data_path);
            abi_set_env("LAPLACE_DATA", abi_data);
        }
        if (cfg->work_path && *cfg->work_path) {
            snprintf(abi_work, sizeof abi_work, "%s", cfg->work_path);
            abi_set_env("LAPLACE_WORK", abi_work);
        }
        if (cfg->threads > 0) {
            abi_threads = cfg->threads;
            omp_set_num_threads(abi_threads);
        }
        abi_trace_enabled = cfg->abi_trace ? 1 : os_config()->abi_trace;
    } else {
        abi_trace_enabled = os_config()->abi_trace;
    }
    tier0_open(NULL);
    table_init();
    if(!shared_contexts)ctx_open(abi_threads > 0 ? abi_threads : 1);
    int workers=omp_get_num_procs();
    int requested=os_config()->db_pool_size;
    unsigned count=(unsigned)(requested>0 ? requested : (workers<16 ? workers : 16));
    LpLanePool *pool=count && count<=table_reader_capacity() ? lp_pool_create(count) : NULL;
    if(pool)table_readers_open(count);
    pthread_mutex_unlock(&abi_cfg_mu);
    if(!pool){
        if(err && err_cap)snprintf(err,err_cap,"Cannot allocate process Engine pool of %u lanes or change its configured size",count);
        return NULL;
    }

    LpEngineHandle *h = calloc(1, sizeof *h);
    if (!h) {
        lp_pool_close(pool);
        if (err && err_cap) snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    h->pool=pool;
    pthread_mutex_init(&h->firmware_mu,NULL);
    pthread_mutex_init(&h->chess_mu,NULL);
    h->cache=db_cache_new(os_config()->batch_mb*UINT64_C(1048576));
    if(!h->cache){
        if(err && err_cap)snprintf(err,err_cap,"Cannot allocate Engine read cache");
        lp_engine_free(h);return NULL;
    }
    h->lanes=calloc(count,sizeof *h->lanes);
    if(h->lanes) for(;h->capacity<count;h->capacity++){
        h->lanes[h->capacity].text=lp_text_new(T0);
        if(!h->lanes[h->capacity].text)break;
    }
    if(h->capacity!=count){
        if(err && err_cap)snprintf(err,err_cap,"Cannot initialize Engine lane contexts");
        lp_engine_free(h);return NULL;
    }
    const char *conninfo = (cfg && cfg->conninfo && *cfg->conninfo) ? cfg->conninfo : laplace_db();
    if (conninfo && *conninfo) {
        char resolved[4096];
        os_config_resolve_conninfo(conninfo, resolved, sizeof resolved);
        h->conninfo = strdup(resolved);
        char derr[256] = "";
        if(h->conninfo && !deferred)h->lanes[0].pg = db_try_err(h->conninfo, derr, sizeof derr);
        if (!h->conninfo || (!deferred && !h->lanes[0].pg)) {
            if (err && err_cap) snprintf(err, err_cap, "%s", !h->conninfo ? "out of memory" :
                (derr[0] ? derr : "failed to connect to PostgreSQL"));
            lp_engine_free(h);
            return NULL;
        }
        db_note(h->conninfo);
    }
    return h;
}

LpEngineHandle *lp_engine_init_config(const LpEngineConfig *cfg,char *err,size_t err_cap){
    return init_handle(cfg,false,err,err_cap);
}

LpEngineHandle *lp_engine_init_deferred(const LpEngineConfig *cfg,char *err,size_t err_cap){
    return init_handle(cfg,true,err,err_cap);
}

LpEngineHandle *lp_engine_init(const char *conninfo, char *err, size_t err_cap){
    LpEngineConfig cfg = { 0 };
    cfg.conninfo = conninfo;
    return lp_engine_init_config(&cfg, err, err_cap);
}

typedef struct {
    LpEngineTurnStep *items;
    uint32_t          count;
    uint32_t          cap;
} TurnStepCollector;

static void collect_turn_step(void *ctx, int step, const char *kind, const lp_id *id,
                              const char *text, double grounds, int continuity, double confidence){
    TurnStepCollector *c = (TurnStepCollector *)ctx;
    if (!c) return;
    if (c->count == c->cap) {
        uint32_t ncap = c->cap ? c->cap * 2u : 16u;
        LpEngineTurnStep *next = realloc(c->items, sizeof(LpEngineTurnStep) * (size_t)ncap);
        if (!next) return;
        c->items = next;
        c->cap = ncap;
    }
    LpEngineTurnStep *s = &c->items[c->count++];
    memset(s, 0, sizeof *s);
    s->step = step;
    s->continuity = continuity;
    if (id) s->entity_id = *id;
    s->grounds = grounds;
    s->confidence = confidence;
    if (kind && *kind) snprintf(s->kind, sizeof s->kind, "%s", kind);
    if (text && *text) {
        s->text_len = strlen(text);
        s->text = malloc(s->text_len + 1);
        if (s->text) memcpy(s->text, text, s->text_len + 1);
        else s->text_len = 0;
    }
}

_Static_assert(sizeof(LpEngineAttributionQuery)==16 && sizeof(LpEngineWitnessShare)==48 &&
               offsetof(LpEngineWitnessShare,share_bp)==40,"attribution ABI");

static int support_shares(PGconn *pg,const lp_id *ids,int n,const LpEngineAuthorityScope *scope,
                          LpEngineWitnessShare **shares){
    *shares=NULL;
    if(!n)return 0;
    int natt=0;
    Attested *att=attested(pg,ids,n,&natt,NULL);
    if(!natt){free(att);return 0;}
    LpWitnessShare *w=lp_zalloc((size_t)natt*sizeof *w);
    int count=witness_attribution_bp(att,natt,scope?scope->witnesses:NULL,
        scope?(int)scope->nwitnesses:0,scope?scope->scoped:0,w,natt);
    free(att);
    if(count){
        *shares=lp_zalloc((size_t)count*sizeof **shares);
        for(int i=0;i<count;i++)(*shares)[i]=(LpEngineWitnessShare){
            .witness=w[i].witness,.trust=w[i].trust,.fisher_info=w[i].fisher_info,
            .games=w[i].games,.share_bp=w[i].share_bp};
    }
    lp_free(w);
    return count;
}

typedef struct {
    const LpEngineAttributionQuery *query;
    LpEngineWitnessShare *shares;
    int32_t count;
} SupportPage;
static int read_support(PGconn *pg,void *data,char *error,size_t capacity){
    SupportPage *out=data;
    lp_idmap *distinct=lp_idmap_new();
    for(int i=0;i<out->query->count;i++)lp_idmap_put(distinct,out->query->claims+i,NULL);
    out->count=support_shares(pg,lp_idmap_keys(distinct),(int)lp_idmap_count(distinct),NULL,&out->shares);
    lp_idmap_free(distinct);
    int64_t total=0;
    for(int i=0;i<out->count;i++)total+=out->shares[i].share_bp;
    if(out->count && total!=10000){snprintf(error,capacity,"Invalid attribution total");return -1;}
    return out->count;
}
void lp_engine_witness_shares_free(LpEngineWitnessShare *page,int32_t count){
    (void)count;lp_free(page);
}
int32_t lp_engine_witness_attribution_bp(LpEngineHandle *h,const LpEngineAttributionQuery *query,
    const char *snapshot,const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineWitnessShare **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query || query->count<0 || (query->count && !query->claims)){
        snprintf(error,capacity,"Invalid claims");return 2;
    }
    SupportPage out={.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,read_support,&out,error,capacity);
    if(rc)lp_free(out.shares);
    else{*page=out.shares;*count=out.count;}
    return rc;
}

int32_t lp_engine_turn(LpEngineHandle *h, const LpEngineTurnRequest *req, LpEngineTurnResponse *out){
    return lp_engine_turn_cancelable(h,req,out,NULL,NULL);
}

typedef struct {
    LpEngineCancelled caller;
    void *context;
    double start;
    uint64_t deadline_us;
    int cancelled,expired;
} TurnGuard;

static int32_t turn_cancelled(void *context){
    TurnGuard *g=context;
    if(g->cancelled || g->expired)return 1;
    if(g->caller && g->caller(g->context))g->cancelled=1;
    if(g->deadline_us && (now()-g->start)*1e6>=(double)g->deadline_us)g->expired=1;
    return g->cancelled || g->expired;
}

/* The envelope owns time exhaustion, including queueing and SQL waits.
 * A caller disconnect remains an error. Never return a partial emission. */
static int32_t deadline_response(LpEngineTurnResponse *out,const TurnGuard *guard){
    lp_work_counters work=out->work;
    lp_id prompt=out->prompt_id,firmware=out->firmware_id,program=out->program_id;
    lp_engine_turn_response_free(out);
    out->firmware_id=firmware;out->program_id=program;out->prompt_id=prompt;
    work.wall_us=(uint64_t)((now()-guard->start)*1e6);
    work.truncated=1;
    work.exhausted_reason=LP_LIMIT_WALL_US;
    out->work=work;
    snprintf(out->disposition,sizeof out->disposition,"truncated: wall deadline exceeded");
    return 0;
}

static int32_t run_turn(LpEngineHandle *h,const LpEngineTurnRequest *req,
    LpEngineTurnResponse *out,LpEngineCancelled cancelled,void *context,FILE *receipt,FILE *trace){
    double started=now();
    if (!h || !req || !out) return 2;
    memset(out, 0, sizeof *out);

    int32_t auth_rc = authority_preflight(req->authority, LP_CAP_READ | (req->read_only ? 0u : LP_CAP_ATTEST),
                                          !req->read_only, out->disposition, sizeof out->disposition, out->error, sizeof out->error);
    if (auth_rc) { out->status_code = auth_rc; return auth_rc; }

    char fw_path[4200];
    int rrc = resolve_firmware_path(req, fw_path, sizeof fw_path, out->error, sizeof out->error);
    if (rrc) {
        out->status_code = rrc;
        snprintf(out->disposition, sizeof out->disposition, "error: unknown firmware");
        return rrc;
    }
    Firmware *fw = calloc(1, sizeof *fw);
    if (!fw) {
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "out of memory allocating firmware");
        snprintf(out->disposition, sizeof out->disposition, "error: out of memory");
        return 1;
    }
    char ferr[512] = "";
    pthread_mutex_lock(&h->firmware_mu);
    int frc = load_cached_firmware_locked(h, fw_path, fw, ferr, sizeof ferr);
    pthread_mutex_unlock(&h->firmware_mu);
    if (frc) {
        free(fw);
        out->status_code = frc;
        snprintf(out->error, sizeof out->error, "%s", ferr);
        snprintf(out->disposition, sizeof out->disposition, "error: invalid firmware");
        return frc;
    }

    /* Extract prompt and multi-turn discourse from OpenAI messages[] when present */
    const char *raw_prompt = req->prompt;
    int is_ooda = (req->verify_cmd != NULL || req->code_path != NULL || req->code_text != NULL || req->ooda_rounds > 0);
    int last_user_idx = -1;
    if (req->messages && req->nmessages > 0) {
        for (uint32_t i = 0; i < req->nmessages; i++) {
            const LpEngineChatMessage *m = &req->messages[i];
            if (!m->role || !m->content || !*m->content) continue;
            if (!strcmp(m->role, "user")) { raw_prompt = m->content; last_user_idx = (int)i; }
        }
    }
    if ((!raw_prompt || !*raw_prompt) && !is_ooda) {
        free(fw);
        out->status_code = 2;
        snprintf(out->error, sizeof out->error, "turn request contains no prompt or user message");
        snprintf(out->disposition, sizeof out->disposition, "error: empty prompt");
        return 2;
    }

    const char *eff_prompt = (raw_prompt && *raw_prompt) ? raw_prompt : (req->code_path ? req->code_path : "");

    lp_envelope env = req->envelope ? *req->envelope : lp_default_turn_envelope();
    if (req->max_tokens > 0 && (env.max_tokens_out == 0 || (uint32_t)req->max_tokens < env.max_tokens_out))
        env.max_tokens_out = (uint32_t)req->max_tokens;

    TurnGuard guard={.caller=cancelled,.context=context,.start=started,.deadline_us=env.max_wall_us};
    LpEngineCancelled check=cancelled || guard.deadline_us ? turn_cancelled:NULL;
    EngineLane *lane=borrow_lane(h,is_ooda ? LP_BACKGROUND : LP_TURN,check,&guard);
    if(!lane){
        free(fw);
        if(guard.expired)return deadline_response(out,&guard);
        out->status_code=1;
        snprintf(out->error,sizeof out->error,"%s",guard.cancelled?"Turn cancelled":"Turn lane unavailable");
        return 1;
    }
    Ids disc = {0};
    lp_vec(LpPriorMessage) prior={0};
    /* Each segment consumes at least one byte. Reserve enough for a full
     * message, keeping order and duplicates until the indexed lookup. */
    size_t messages = req->messages ? req->nmessages : 0;
    for (size_t i = 0; i <= messages; i++) {
        const char *text = req->system_prompt;
        const char *role = NULL;
        if (i < messages) {
            const LpEngineChatMessage *m = &req->messages[i];
            if (!m->role) continue;
            role = m->role;
            text = m->content;
            if (!text || !*text) continue;
            if (!strcmp(role, "user") || !strcmp(role, "assistant")) {
                if (last_user_idx >= 0 && i >= (size_t)last_user_idx) continue;
                lp_push(&prior, ((LpPriorMessage){
                    .text = text, .assistant = !strcmp(role, "assistant"), .ring = LP_RING_USER
                }));
                continue; /* Dialogue enters through the ordered history reader. */
            }
            if (strcmp(role, "system") != 0) {
                /* Untrusted observed data (e.g. "tool", "email", "document",
                 * "observation", "attachment") enters Ring 2 with its own
                 * content-addressed doc_id rather than collapsing into Ring 1
                 * or losing clause structure inside raw discourse. */
                lp_id doc_id = {{0}};
                lp_text_id(CTX[0], text, strlen(text), &doc_id);
                lp_push(&prior, ((LpPriorMessage){
                    .text = text, .assistant = 0, .ring = LP_RING_OBSERVED,
                    .source_id = doc_id, .label = role
                }));
                continue;
            }
            if (last_user_idx >= 0 && i >= (size_t)last_user_idx) continue;
        }
        if (!text || !*text) continue;
        size_t bytes = strlen(text), got = 0;
        lp_vec_reserve(&disc, disc.n + bytes);
        text_occurrences(CTX[0], (const uint8_t *)text, bytes, disc.v + disc.n, bytes, &got);
        disc.n += got;
    }
    PGconn *pg = lane_pg(h,lane);
    if (!pg && !is_ooda) {
        release_lane(h,lane);
        free(fw);
        lp_vec_free(&disc);
        lp_vec_free(&prior);
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "no database connection");
        snprintf(out->disposition, sizeof out->disposition, "error: offline");
        return 1;
    }

    TurnStepCollector steps_col = { 0 };
    LpForwardRequest freq = {
        .pg = pg,
        .conninfo = (!req->read_only && h->conninfo) ? h->conninfo : NULL,
        .fw = fw,
        .prompt_text = (const uint8_t *)eff_prompt,
        .prompt_len = strlen(eff_prompt),
        .user = req->user ? req->user : "user",
        .session = req->session ? req->session : "stateless",
        .responder = "Laplace",
        .seed_value = req->seed,
        .read_only = req->read_only || (!is_ooda && !(req->authority && req->authority->allow_write)),
        .max_emit = req->max_tokens,
        .temperature = req->temperature,
        .stop_sequences = req->stop_sequences,
        .nstop_sequences = (int)req->nstop_sequences,
        .min_trust = req->authority ? req->authority->min_trust : 0,
        .witness_scope = req->authority ? req->authority->witnesses : NULL,
        .nwitness_scope = req->authority ? (int)req->authority->nwitnesses : 0,
        .witness_scoped = req->authority ? req->authority->scoped : 0,
        .envelope = &env,
        .discourse = disc.v,
        .ndiscourse = disc.n,
        .prior_messages = prior.v,
        .nprior_messages = prior.n,
        .history_index = &lane->history_index,
        .on_step = collect_turn_step,
        .on_step_ctx = &steps_col,
        .receipt_out = receipt,
        .trace_out = trace ? trace : (abi_trace_enabled || os_config()->abi_trace) ? stderr : NULL,
        .code_path = req->code_path,
        .code_text = req->code_text,
        .code_len = req->code_len,
        .code_lang = req->code_lang,
        .verify_cmd = req->verify_cmd,
        .ooda_rounds = req->ooda_rounds,
        .write_file = req->write_file
    };
    LpForwardResult fres = { 0 };
    char turn_error[512]={0};
    if(pg){
        db_contract_turn_guard(pg,turn_error,sizeof turn_error);
        db_contract_cancel_hook(pg,check,&guard);
        if(guard.deadline_us)db_contract_deadline(pg,guard.start+(double)guard.deadline_us/1e6);
    }
    bool snapshot=freq.read_only && !is_ooda && pg;
    int rc;
    if(snapshot && !db_read_begin(pg,NULL)){
        snprintf(fres.error,sizeof fres.error,"Cannot start turn read snapshot: %s",PQerrorMessage(pg));
        snapshot=false;rc=1;
    }else rc=lp_forward_execute(&freq,&fres);

    /* A route and an emitted entity can have unrelated witnesses. Only
     * realized support claims participate in answer attribution. */
    if (rc == 0 && fres.n_emitted > 0 && fres.emitted_claims && pg) {
        lp_idmap *claims = lp_idmap_new();
        for (int i = 0; i < fres.n_emitted; i++) {
            const lp_id *claim = &fres.emitted_claims[i];
            if (!lp_id_eq(claim, &(lp_id){{0}})) lp_idmap_put(claims, claim, NULL);
            if (fres.binding_claims && !lp_id_eq(&fres.binding_claims[i], &(lp_id){{0}}))
                lp_idmap_put(claims, &fres.binding_claims[i], NULL);
        }
        for (size_t i=0;i<fres.operation_claims.n;i++)
            lp_idmap_put(claims,fres.operation_claims.v+i,NULL);
        int nattr = (int)lp_idmap_count(claims);
        out->nshares=(uint32_t)support_shares(pg,lp_idmap_keys(claims),nattr,req->authority,&out->shares);
        lp_idmap_free(claims);
    }
    if(check)check(&guard);
    if(snapshot && !db_read_end(pg)){
        snprintf(fres.error,sizeof fres.error,"Cannot release turn read snapshot: %s",PQerrorMessage(pg));
        rc=1;
    }
    release_lane(h,lane);
    free(fw);
    lp_vec_free(&disc);
    lp_vec_free(&prior);
    out->status_code = rc;
    if (!rc && receipt && !is_ooda && lp_forward_write_work(receipt,&fres)) {
        snprintf(fres.error,sizeof fres.error,"Cannot write work counters");
        out->status_code=rc=1;
    }
    out->firmware_id = fres.firmware_id;
    out->program_id = fres.program_id;
    out->decision_id = fres.decision_id;
    out->prompt_id = fres.prompt_id;
    out->response_id = fres.response_id;
    out->turn_id = fres.turn_id;
    out->top_salience = fres.top_salience;
    out->mean_confidence = fres.mean_confidence;
    out->work = fres.work;
    out->ooda_verified = fres.ooda_verified;
    out->ooda_unverified = fres.ooda_unverified;
    out->ooda_rounds_run = fres.ooda_rounds_run;
    out->culprit_id = fres.culprit_id;
    out->culprit_contrast = fres.culprit_contrast;
    out->patched_code = fres.patched_code;
    out->patched_len = fres.patched_len;
    fres.patched_code = NULL;
    out->text = fres.text;
    out->text_len = fres.text_len;
    fres.text = NULL;
    out->ordinal = fres.ordinal > 0 ? fres.ordinal : 1;
    out->turns_before = fres.turns_before;
    out->steps = steps_col.items;
    out->nsteps = steps_col.count;
    snprintf(out->disposition, sizeof out->disposition, "%s", fres.disposition);
    snprintf(out->error, sizeof out->error, "%s", fres.error);
    lp_forward_result_free(&fres);
    if(guard.expired)return deadline_response(out,&guard);
    if(guard.cancelled || turn_error[0]){
        lp_engine_turn_response_free(out);
        out->status_code=1;
        snprintf(out->error,sizeof out->error,"%s",guard.cancelled?"Turn cancelled":turn_error);
        snprintf(out->disposition,sizeof out->disposition,"error: turn interrupted");
        return 1;
    }
    return rc;
}

int32_t lp_engine_turn_cancelable(LpEngineHandle *h,const LpEngineTurnRequest *req,
    LpEngineTurnResponse *out,LpEngineCancelled cancelled,void *context){
    return run_turn(h,req,out,cancelled,context,NULL,NULL);
}

_Static_assert(sizeof(LpEngineDiagnostics)==32 && offsetof(LpEngineDiagnostics,trace)==16,"diagnostic ABI");

void lp_engine_diagnostics_free(LpEngineDiagnostics *d){
    if(!d)return;
    free(d->receipt);free(d->trace);
    *d=(LpEngineDiagnostics){0};
}

bool lp_engine_read_channel(FILE *stream,char **out,size_t *bytes){
    if(ferror(stream) || fflush(stream))return false;
    int64_t n=os_ftell64(stream);
    if(n<0 || (uint64_t)n>=SIZE_MAX || os_fseek64(stream,0,SEEK_SET))return false;
    *out=malloc((size_t)n+1);
    if(!*out || fread(*out,1,(size_t)n,stream)!=(size_t)n)return false;
    (*out)[n]=0;*bytes=(size_t)n;
    return true;
}

int32_t lp_engine_turn_diagnostics(LpEngineHandle *h,const LpEngineTurnRequest *req,
    LpEngineTurnResponse *out,LpEngineCancelled cancelled,void *context,LpEngineDiagnostics *d){
    if(!d || !out)return 2;
    *d=(LpEngineDiagnostics){0};
    memset(out,0,sizeof *out);
    if(!h || !req)return out->status_code=2;
    /* The CLI writers target FILE*. Use private delete-on-close channels
     * and never redirect process-wide stdout/stderr across concurrent turns. */
    FILE *receipt=os_tmpfile(),*trace=os_tmpfile();
    int rc=1;
    if(receipt && trace){
        rc=run_turn(h,req,out,cancelled,context,receipt,trace);
        if(!rc && (!lp_engine_read_channel(receipt,&d->receipt,&d->receipt_bytes) ||
                   !lp_engine_read_channel(trace,&d->trace,&d->trace_bytes))){
            lp_engine_diagnostics_free(d);
            lp_engine_turn_response_free(out);
            snprintf(out->error,sizeof out->error,"Cannot read turn diagnostics");
            rc=out->status_code=1;
        }
    }else{
        snprintf(out->error,sizeof out->error,"Cannot open private turn diagnostics");
        out->status_code=1;
    }
    if(trace)fclose(trace);
    if(receipt)fclose(receipt);
    return rc;
}

void lp_engine_turn_response_free(LpEngineTurnResponse *out){
    if (!out) return;
    free(out->text);
    free(out->patched_code);
    lp_free(out->shares);
    if (out->steps) {
        for (uint32_t i = 0; i < out->nsteps; i++) free(out->steps[i].text);
        free(out->steps);
    }
    memset(out, 0, sizeof *out);
}

int32_t lp_engine_chess_trajectory_cap(void){
    int32_t cap,fan;
    return lp_chess_trajectory_limits(&cap,&fan) ? cap : 0;
}

_Static_assert(sizeof(LpEngineChessRequestV2)==88 && offsetof(LpEngineChessRequestV2,cancel_flag)==80 &&
    sizeof(LpEngineChessResponseV2)==680 && offsetof(LpEngineChessResponseV2,pv)==420 &&
    sizeof(((LpEngineChessResponseV2 *)0)->pv)==sizeof(((LpChessSearchResult *)0)->pv),"Chess ABI layout");

static int32_t stop_requested(void *p){
    const LpEngineChessRequestV2 *req=p;
    return req->cancel_flag && __atomic_load_n(req->cancel_flag,__ATOMIC_ACQUIRE);
}

typedef struct {
    const char *fen,*variant;
    LpEngineCancelled cancel;
    void *ctx;
    LpEngineHandle *handle;
} PrepareRoot;

static int prepare_root(PGconn *pg,void *data,char *error,size_t capacity){
    PrepareRoot *p=data;
    LpChessSearchPolicy policy=lp_chess_search_policy();
    LpTrajField *field=NULL;
    policy.prepare_only=true;
    policy.prepared=&field;
    policy.cancelled=p->cancel;
    policy.cancel_context=p->ctx;
    LpChessSearchResult result={0};
    int rc=lp_chess_search(pg,p->fen,p->variant,NULL,0,0,&policy,&result);
    const DbReadScope *scope=db_cache_active(pg);
    const LpChessLaw *law=lp_chess_law_named(p->variant,p->variant?strlen(p->variant):0);
    Bd start;
    if(!rc && !*error && scope && field && law && lp_chess_board_law_start(&start,law)){
        lp_id id;
        lp_chess_id_position(&start,&id);
        if(lp_id_eq(&result.position_id,&id)){
            LpEngineHandle *h=p->handle;
            pthread_mutex_lock(&h->chess_mu);
            LpTrajField *old=h->opening;
            h->opening=field;
            h->opening_id=id;
            h->opening_law=law;
            h->opening_generation=scope->generation;
            pthread_mutex_unlock(&h->chess_mu);
            field=old;
        }
    }
    lp_traj_field_free(field);
    if(rc && !*error)snprintf(error,capacity,"Cannot prepare chess root (status %d)",rc);
    return rc?-1:1;
}

int32_t lp_engine_chess_prepare(LpEngineHandle *h,const char *fen,const char *variant,
    LpEngineCancelled cancel,void *context,char *error,size_t capacity){
    if(!fen || !*fen || !error || capacity<2)return 2;
    *error=0;
    PrepareRoot p={fen,variant,cancel,context,h};
    return lp_engine_lane_page(LP_CHESS,h,NULL,NULL,cancel,context,prepare_root,&p,error,capacity);
}

/* A UCI driver can advance the position without another isready. The first
 * clocked iteration can evaluate a witnessed descendant using the exact
 * game trajectories already read for this law. A scoped request cannot
 * inherit unrestricted evidence, even in the same transaction generation. */
static LpTrajField *opening_evidence(LpEngineHandle *h,PGconn *pg,const char *fen,const char *variant){
    const DbReadScope *scope=db_cache_active(pg);
    const LpChessLaw *law=lp_chess_law_named(variant,variant?strlen(variant):0);
    Bd board;
    if(!scope || !law || !lp_chess_board_law_fen(&board,fen,strlen(fen),law))return NULL;
    lp_id id;
    lp_chess_id_position(&board,&id);
    LpTrajField *field=NULL;
    pthread_mutex_lock(&h->chess_mu);
    if(h->opening && h->opening_law==law && lp_id_eq(&scope->generation,&h->opening_generation) &&
       !lp_id_eq(&id,&h->opening_id) && lp_traj_field_lookup_state(h->opening,&id,NULL,NULL))
        field=lp_traj_field_retain(h->opening);
    pthread_mutex_unlock(&h->chess_mu);
    return field;
}

int32_t lp_engine_chess_play(LpEngineHandle *h,const LpEngineChessRequest *req,LpEngineChessResponse *out){
    if(!req || !out)return 2;
    LpEngineChessRequestV2 extended={.base=*req};
    LpEngineChessResponseV2 result={0};
    int rc=lp_engine_chess_play_v2(h,&extended,&result);
    *out=result.base;
    return rc;
}

int32_t lp_engine_chess_play_v2(LpEngineHandle *h,const LpEngineChessRequestV2 *input,LpEngineChessResponseV2 *result){
    return lp_engine_chess_analyse(h,input,result,NULL,NULL);
}

int32_t lp_engine_chess_analyse(LpEngineHandle *h,const LpEngineChessRequestV2 *input,
    LpEngineChessResponseV2 *result,LpEngineChessProgress progress,void *context){
    if(!input || !result)return 2;
    memset(result,0,sizeof *result);
    const LpEngineChessRequest *req=&input->base;
    LpEngineChessResponse *out=&result->base;
    if (!req || !out || !req->fen || !*req->fen) return 2;
    memset(out, 0, sizeof *out);

    char dummy_disp[160] = "";
    int32_t auth_rc = authority_preflight(req->authority, LP_CAP_READ, 0,
                                          dummy_disp, sizeof dummy_disp, out->error, sizeof out->error);
    if (auth_rc) { out->status_code = auth_rc; return auth_rc; }

    LpChessSearchPolicy pol = lp_chess_search_policy();
    if (req->max_depth > 0) pol.max_depth = req->max_depth;
    if (req->quiesce_depth > 0) pol.quiesce_depth = req->quiesce_depth;
    if (req->max_nodes > 0) pol.max_nodes = req->max_nodes;
    if (req->max_wall_us > 0) pol.max_wall_us = req->max_wall_us==UINT64_MAX ? 0:req->max_wall_us;

    if(req->max_depth<0 || req->max_depth>LP_CHESS_SEARCH_DEPTH || req->quiesce_depth<0 ||
       req->quiesce_depth>LP_CHESS_SEARCH_LINE || !isfinite(input->temperature) || input->temperature<0 ||
       input->nuci_moves>INT32_MAX || (input->nuci_moves && !input->uci_moves)){
        snprintf(out->error,sizeof out->error,"Invalid chess search limits or moves");return out->status_code=2;
    }
    pol.completed=progress;
    pol.progress_context=context;
    pol.temperature=input->temperature;
    pol.seed=input->seed;
    TurnGuard guard={.caller=stop_requested,.context=(void *)input,.start=now(),.deadline_us=pol.max_wall_us};
    LpEngineCancelled check=input->cancel_flag || pol.max_wall_us?turn_cancelled:NULL;
    pol.cancelled=check;
    pol.cancel_context=&guard;
    PGconn *pg = NULL;
    EngineLane *lane=h ? borrow_lane(h,LP_CHESS,check,&guard) : NULL;
    if(h && !lane){out->status_code=1;snprintf(out->error,sizeof out->error,"Chess lane unavailable");return 1;}
    const char *fen=req->fen;
    char current[LP_CHESS_FEN];
    LpChessSearchResult sr={0};
    int rc=2;
    uint64_t *history=NULL;
    if(input->nuci_moves){
        const LpChessLaw *law=lp_chess_law_named(req->variant,req->variant?strlen(req->variant):0);
        Bd b;
        if(!law || !lp_chess_board_law_fen(&b,fen,strlen(fen),law))goto finish_chess;
        history=calloc(input->nuci_moves,sizeof *history);
        if(!history){rc=3;goto finish_chess;}
        for(uint32_t i=0;i<input->nuci_moves;i++){
            if(check && check(&guard)){rc=4;goto finish_chess;}
            history[i]=lp_chess_board_hash(&b);
            if(!lp_chess_apply_uci(&b,input->uci_moves[i])){
                snprintf(out->error,sizeof out->error,"Illegal UCI move at ply %u",i+1);
                goto finish_chess;
            }
        }
        if(!lp_chess_fen_of(&b,current))goto finish_chess;
        fen=current;
    }
    if(lane){
        pg=lane_pg(h,lane);
        if(h->conninfo && *h->conninfo && !pg){rc=3;goto finish_chess;}
    }
    char failure[256]={0};
    if(pg){
        if(!db_read_begin(pg,NULL)){rc=3;goto finish_chess;}
        db_contract_turn_guard(pg,failure,sizeof failure);
        db_contract_cancel_hook(pg,check,&guard);
        if(guard.deadline_us)db_contract_deadline(pg,guard.start+(double)guard.deadline_us/1e6);
    }
    LpChessSearchResult iteration={0};
    pol.started=guard.start;
    if(pg && progress && !req->authority && pol.max_wall_us && pol.book_weight>0){
        LpTrajField *field=opening_evidence(h,pg,fen,req->variant);
        if(field){
            LpChessSearchPolicy first=pol;
            first.prior=field;
            first.max_depth=1;
            first.quiesce_depth=0;
            int first_rc=lp_chess_search_with_history(NULL,fen,req->variant,NULL,0,0,
                history,(int)input->nuci_moves,&first,&iteration);
            lp_traj_field_free(field);
            if(!first_rc)pol.prior_nodes=iteration.nodes_searched;
        }
    }
    rc = lp_chess_search_with_history(pg, fen, req->variant,
        req->authority ? req->authority->witnesses : NULL,
        req->authority ? (int)req->authority->nwitnesses : 0,
        req->authority ? req->authority->scoped : 0,
        history,(int)input->nuci_moves,&pol,&sr);
    if(pg){
        int released=db_read_end(pg);
        /* A transport error, failed rollback or invalid row invalidates the
         * decision. Only an explicit stop or clock expiry can end iterative
         * deepening at the last completed principal variation. */
        bool stopped=(guard.expired || guard.cancelled) &&
            ((rc==4 && !failure[0]) || (rc==3 && db_contract_was_cancelled(pg)));
        if(released && stopped && iteration.depth_reached>0){
            uint64_t probes=sr.db_probes;
            sr=iteration;
            sr.db_probes+=probes;
            sr.wall_us=(uint64_t)((now()-guard.start)*1e6);
            snprintf(sr.source,sizeof sr.source,"opening-curves+%s",guard.expired?"clock":"stop");
            rc=0;
        }else if(!released || failure[0]){
            rc=3;
            snprintf(out->error,sizeof out->error,"%s",failure[0]?failure:"Chess snapshot release failed");
        }
    }
finish_chess:
    free(history);
    if (h) release_lane(h,lane);
    if(rc){
        out->status_code=rc;
        if(!out->error[0])snprintf(out->error,sizeof out->error,"Chess search incomplete (rc=%d)",rc);
        return rc;
    }
    result->npv=sr.npv;
    memcpy(result->pv,sr.pv,sizeof sr.pv);

    out->status_code = rc;
    out->score_cp = sr.score_cp;
    out->depth_reached = sr.depth_reached;
    out->syzygy_wdl = sr.syzygy_wdl;
    out->from_syzygy = sr.from_syzygy;
    out->nodes_searched = sr.nodes_searched;
    out->wall_us = sr.wall_us;
    out->db_probes = sr.db_probes;
    out->position_id = sr.position_id;
    out->move_id = sr.move_id;
    out->next_position_id = sr.next_position_id;
    out->claim_id = sr.claim_id;
    snprintf(out->best_uci, sizeof out->best_uci, "%s", sr.best_uci);
    snprintf(out->best_san, sizeof out->best_san, "%s", sr.best_san);
    snprintf(out->source, sizeof out->source, "%s", sr.source);
    return rc;
}

int lp_engine_mold_execute(PGconn *pg, const LpEngineMoldRequest *req, LpEngineMoldResponse *out);

int32_t lp_engine_mold_checkpoint(LpEngineHandle *h, const LpEngineMoldRequest *req, LpEngineMoldResponse *out){
    if (!req || !out || !req->out_path || !*req->out_path) return 2;
    memset(out, 0, sizeof *out);

    char dummy_disp[160] = "";
    int32_t auth_rc = authority_preflight(req->authority, LP_CAP_READ | LP_CAP_EXPORT, 0,
                                          dummy_disp, sizeof dummy_disp, out->error, sizeof out->error);
    if (auth_rc) { out->status_code = auth_rc; return auth_rc; }

    if (req->format != 0 && req->format != 1) {
        out->status_code = 2;
        snprintf(out->error, sizeof out->error, "unsupported mold export format %d (expected 0=GGUF or 1=SafeTensors)", req->format);
        return 2;
    }

    int rc = 1;
    if (h) {
        EngineLane *lane=borrow_lane(h,LP_BACKGROUND,NULL,NULL);
        if(!lane){out->status_code=1;snprintf(out->error,sizeof out->error,"Export lane unavailable");return 1;}
        PGconn *pg = lane_pg(h,lane);
        rc = lp_engine_mold_execute(pg, req, out);
        release_lane(h,lane);
    } else {
        out->status_code = 1;
        snprintf(out->error, sizeof out->error, "mold export requires initialized engine handle with PostgreSQL substrate");
    }
    return rc;
}

int32_t lp_engine_contrast(LpEngineHandle *h,const char *witness_ids,const char *relation,
                            const char *object,const char *subject_ids,int32_t paths,
                            const LpEngineAuthorityScope *authority,char **json,char *error,size_t error_cap){
    if(!json || !error || !error_cap) return 2;
    *json=NULL;
    error[0]=0;
    char disp[160]={0};
    if(authority_preflight(authority,LP_CAP_READ,0,disp,sizeof disp,error,error_cap)) return 2;
    int ns=0,n=0,rc=2;
    lp_id *scope=witness_ids?lp_parse_id_selection(witness_ids,&ns):NULL;
    lp_id *subjects=subject_ids?lp_parse_id_selection(subject_ids,&n):NULL;
    bool direct=!relation && !object;
    if(!h || !scope || (paths!=0 && paths!=1) || (subject_ids && !subjects) ||
       (direct && !subjects) || (!direct && (!relation || !*relation || !object || !*object))){
        snprintf(error,error_cap,"expected distinct witness IDs and an outcome pair or subject IDs");
        goto done;
    }
    if(authority && authority->scoped){
        for(int i=0;i<ns;i++){
            bool allowed=false;
            for(uint32_t j=0;authority->witnesses && j<authority->nwitnesses;j++)
                if(lp_id_eq(scope+i,authority->witnesses+j)){allowed=true;break;}
            if(!allowed){snprintf(error,error_cap,"witness outside authority scope");goto done;}
        }
    }
    EngineLane *lane=borrow_lane(h,LP_BACKGROUND,NULL,NULL);
    if(!lane){snprintf(error,error_cap,"Contrast lane unavailable");goto done;}
    PGconn *pg=lane_pg(h,lane);
    if(!pg || !db_read_begin(pg,NULL)){
        snprintf(error,error_cap,"contrast snapshot unavailable");
    }else{
        tier0_open(NULL);
        LpExperiment x={.tx=lp_text_new(T0),.paths=paths!=0,.direct=direct,
                        .min_trust=authority?authority->min_trust:0};
        bool ok=direct || (lp_text_id(x.tx,relation,strlen(relation),&x.rel) &&
                           lp_text_id(x.tx,object,strlen(object),&x.obj));
        if(ok) ok=lp_experiment_load(&x,pg,scope,ns,subjects,(size_t)n,NULL);
        if(!db_read_end(pg)) ok=false;
        /* Do not expose any text or path from a caller-supplied handle
         * without testimony about it in the requested scope. */
        for(size_t i=0;i<x.rows.n;i++) if(!x.rows.v[i].evidence) ok=false;
        if(ok){
            LpContrast r=lp_contrast(x.rows.v,x.rows.n);
            lp_buf b={0};
            lp_experiment_json(&b,&x,&r,relation,object);
            *json=lp_buf_take(&b);
            lp_contrast_free(&r);
            rc=0;
        }else snprintf(error,error_cap,"incomplete or out-of-scope contrast inputs");
        lp_experiment_free(&x);
    }
    release_lane(h,lane);
done:
    free(scope); free(subjects);
    return rc;
}

void lp_engine_contrast_free(char *json){lp_free(json);}

int32_t lp_engine_read_page(LpEngineHandle *h,const LpEngineAuthorityScope *authority,
    const char *snapshot,LpEngineCancelled cancelled,void *context,LpPageRead read,void *request,
    char *error,size_t capacity){
    return lp_engine_lane_page(LP_INTERACTIVE,h,authority,snapshot,cancelled,context,read,request,error,capacity);
}

/* Do not lease a read snapshot for an atomic publication. Maintenance owns
 * a session lock, so discard its connection on every exit, including cancel. */
int32_t lp_engine_write_page(LpEngineHandle *h,LpEngineCancelled cancel,void *context,
    LpPageRead write,void *request,bool maintenance,char *error,size_t capacity){
    if(!h || !write || !error || capacity<2)return 2;
    *error=0;
    EngineLane *lane=borrow_lane(h,LP_BACKGROUND,cancel,context);
    if(!lane){snprintf(error,capacity,"Write cancelled or lane unavailable");return 1;}
    PGconn *pg=lane_pg(h,lane);
    int rc=1;
    if(!pg)snprintf(error,capacity,"Writer connection unavailable");
    else if(cancel && cancel(context))snprintf(error,capacity,"Write cancelled");
    else{
        db_contract_turn_guard(pg,error,capacity);
        db_contract_cancel_hook(pg,cancel,context);
        rc=write(pg,request,error,capacity);
        if(maintenance){
            db_contract_cancel_hook(pg,NULL,NULL);
            db_contract_turn_guard(pg,NULL,0);
            PQfinish(pg);lane->pg=NULL;
        }
    }
    release_lane(h,lane);
    if(rc && !*error)snprintf(error,capacity,"Native publication failed");
    return rc || *error ? 1 : 0;
}

/* A local report still needs a private decomposer table and a reader slot.
 * It never needs a connection, snapshot or generation query. */
int32_t lp_engine_local_page(LpEngineHandle *h,LpEngineCancelled cancel,void *context,
    LpPageRead read,void *request,char *error,size_t capacity){
    if(!h || !read || !error || capacity<2)return 2;
    EngineLane *lane=borrow_lane(h,LP_INTERACTIVE,cancel,context);
    if(!lane){snprintf(error,capacity,"Local reader unavailable");return 1;}
    int rows=read(NULL,request,error,capacity);
    release_lane(h,lane);
    if(rows<0 || *error || (cancel && cancel(context))){
        if(!*error)snprintf(error,capacity,"Local operation failed or cancelled");
        return 1;
    }
    return 0;
}

typedef struct {
    LpEngineHandle *handle;
    PGconn *pg;
    LpEngineVisitSnapshot visit;
    void *context;
} SnapshotVisit;
static _Thread_local SnapshotVisit *active_visit;

static int visit_snapshot(PGconn *pg,void *request,char *error,size_t capacity){
    SnapshotVisit *v=request;
    const DbReadScope *scope=db_cache_active(pg);
    if(!scope){snprintf(error,capacity,"Unstamped snapshot");return -1;}
    v->pg=pg;
    active_visit=v;
    int rc=v->visit(v->context,db_read_snapshot(pg),&scope->generation);
    active_visit=NULL;
    if(rc){snprintf(error,capacity,"Snapshot consumer failed");return -1;}
    return 0;
}

int32_t lp_engine_visit_snapshot(LpEngineHandle *h,const LpEngineAuthorityScope *authority,
    LpEngineCancelled cancel,void *context,LpEngineVisitSnapshot visit,void *user,char *error,size_t capacity){
    if(!visit || active_visit || !error || capacity<2)return 2;
    *error=0;
    SnapshotVisit v={.handle=h,.visit=visit,.context=user};
    return lp_engine_read_page(h,authority,NULL,cancel,context,visit_snapshot,&v,error,capacity);
}

int32_t lp_engine_lane_page(LpLaneClass kind,LpEngineHandle *h,const LpEngineAuthorityScope *authority,
    const char *snapshot,LpEngineCancelled cancelled,void *context,LpPageRead read,void *request,
    char *error,size_t capacity){
    return lp_engine_evidence_page(kind,h,authority,snapshot,cancelled,context,read,request,false,error,capacity);
}

int32_t lp_engine_evidence_page(LpLaneClass kind,LpEngineHandle *h,const LpEngineAuthorityScope *authority,
    const char *snapshot,LpEngineCancelled cancelled,void *context,LpPageRead read,void *request,
    bool optional,char *error,size_t capacity){
    char disposition[160]={0};
    if(authority_preflight(authority,LP_CAP_READ,0,disposition,sizeof disposition,error,capacity))return 2;
    if(authority && (authority->scoped || authority->nwitnesses || authority->min_trust!=0)){
        snprintf(error,capacity,"Page selection requires an unrestricted evidence scope");
        return 2;
    }
    if(!h){snprintf(error,capacity,"Missing Engine handle");return 2;}
    if(active_visit){
        PGconn *pg=active_visit->pg;
        if(active_visit->handle!=h || kind!=LP_INTERACTIVE || !snapshot || strcmp(snapshot,db_read_snapshot(pg))){
            snprintf(error,capacity,"Projection does not belong to the active snapshot");return 2;
        }
        if(cancelled && cancelled(context)){snprintf(error,capacity,"Projection cancelled");return 1;}
        int selected=read(pg,request,error,capacity);
        if(selected<0 && !*error)snprintf(error,capacity,"Snapshot projection failed");
        return *error || selected<0 || (cancelled && cancelled(context)) ? 1 : 0;
    }
    TurnGuard guard={
        .caller=cancelled,
        .context=context,
        .start=now(),
        .deadline_us=(kind==LP_INTERACTIVE || kind==LP_CHESS) ? UINT64_C(120000000) : 0
    };
    LpEngineCancelled check=(cancelled || guard.deadline_us) ? turn_cancelled : NULL;
    void *check_ctx=check ? &guard : NULL;
    int rows=-1;
    EngineLane *lane=borrow_lane(h,kind,check,check_ctx);
    if(!lane){snprintf(error,capacity,"%s",guard.expired?"Page read timed out waiting for lane":"Page cancelled or lane unavailable");return 1;}
    if(check && check(check_ctx)){
        snprintf(error,capacity,"%s",guard.expired?"Page read timed out":"Page selection cancelled");
    }else{
        PGconn *pg=lane_pg(h,lane);
        if(!pg && optional && !authority && !snapshot){
            /* Only a reader which explicitly represents absent testimony can
             * run without PostgreSQL. Never retry a failed snapshot locally. */
            rows=read(NULL,request,error,capacity);
        }else if(!pg || !db_read_begin(pg,snapshot)){
            snprintf(error,capacity,"Read snapshot unavailable");
        }else{
            db_contract_turn_guard(pg,error,capacity);
            db_contract_cancel_hook(pg,check,check_ctx);
            if(guard.deadline_us)db_contract_deadline(pg,guard.start+(double)guard.deadline_us/1e6);
            rows=read(pg,request,error,capacity);
            db_contract_cancel_hook(pg,NULL,NULL);
            if(!db_read_end(pg)){
                PQfinish(lane->pg); lane->pg=NULL;
                if(!*error)snprintf(error,capacity,"Cannot release read snapshot");
            }
        }
    }
    release_lane(h,lane);
    if(rows<0 || *error || (check && check(check_ctx))){
        if(!*error)snprintf(error,capacity,"%s",guard.expired?"Page read timed out":"Page selection failed or cancelled");
        return 1;
    }
    return 0;
}

void lp_engine_free(LpEngineHandle *h){
    if (!h) return;
    lp_pool_close(h->pool);
    for(unsigned i=0;i<h->capacity;i++){
        EngineLane *lane=h->lanes+i;
        if(lane->pg)PQfinish(lane->pg);
        lp_chess_book_free(lane->book);
        lp_program_history_free(lane->history_index);
        lp_text_free(lane->text);
    }
    free(h->lanes);
    db_cache_free(h->cache);
    for(size_t i=0;i<h->fw_cache_n;i++)free(h->fw_cache[i].fw);
    free(h->conninfo);
    lp_chess_book_free(h->shared_book);
    lp_traj_field_free(h->opening);
    pthread_mutex_destroy(&h->chess_mu);
    pthread_mutex_destroy(&h->firmware_mu);
    free(h);
}
