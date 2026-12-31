/* Cache whole binary projection batches. Keeping ordinal, duplicate and
 * missing rows together preserves the logical work budget on a hit. */
#include "engine.h"
#include "read_cache.h"
#include <stdlib.h>

enum { SHARDS=32, BUCKETS=256 };
typedef struct Entry Entry;
struct Entry {
    lp_id key;
    PGresult *rows;
    size_t charge;
    Entry *newer,*older,*next;
};
typedef struct {
    pthread_mutex_t lock;
    Entry *head,*tail,*buckets[BUCKETS];
    DbReadMetrics metrics;
} Shard;
struct DbReadCache { uint64_t limit; Shard shards[SHARDS]; };

DbReadCache *db_cache_new(uint64_t budget){
    DbReadCache *c=calloc(1,sizeof *c);
    if(!c)return NULL;
    c->limit=budget/SHARDS;
    for(unsigned i=0;i<SHARDS;i++)pthread_mutex_init(&c->shards[i].lock,NULL);
    return c;
}
static Entry **locate(Shard *s,const lp_id *key){
    Entry **p=&s->buckets[((const uint8_t *)key)[1]%BUCKETS];
    while(*p && !lp_id_eq(&(*p)->key,key))p=&(*p)->next;
    return p;
}
static void unlink_entry(Shard *s,Entry *e){
    if(e->newer)e->newer->older=e->older;else s->head=e->older;
    if(e->older)e->older->newer=e->newer;else s->tail=e->newer;
}
static void promote(Shard *s,Entry *e){
    e->newer=NULL;e->older=s->head;
    if(s->head)s->head->newer=e;else s->tail=e;
    s->head=e;
}
static void evict(Shard *s){
    Entry *e=s->tail;
    *locate(s,&e->key)=e->next;
    unlink_entry(s,e);
    s->metrics.bytes-=e->charge;
    s->metrics.entries--;s->metrics.evictions++;
    PQclear(e->rows);free(e);
}
void db_cache_free(DbReadCache *c){
    if(!c)return;
    for(unsigned i=0;i<SHARDS;i++){
        Shard *s=&c->shards[i];
        while(s->tail)evict(s);
        pthread_mutex_destroy(&s->lock);
    }
    free(c);
}
void db_cache_inspect(DbReadCache *c,DbReadMetrics *m){
    *m=(DbReadMetrics){0};
    for(unsigned i=0;i<SHARDS;i++){
        Shard *s=&c->shards[i];
        pthread_mutex_lock(&s->lock);
        DbReadMetrics a=s->metrics;
        pthread_mutex_unlock(&s->lock);
        m->entries+=a.entries;m->evictions+=a.evictions;
        m->hits+=a.hits;m->misses+=a.misses;m->bytes+=a.bytes;
        m->path_hits+=a.path_hits;m->path_misses+=a.path_misses;
        m->salience_hits+=a.salience_hits;m->registry_hits+=a.registry_hits;
    }
}
static Shard *shard(DbReadCache *c,const lp_id *id){
    return &c->shards[*(const uint8_t *)id%SHARDS];
}
static bool salience(int id){
    return id==LP_SQL_SALIENCE || id==LP_SQL_SALIENCE_DF || id==LP_SQL_POSTING_STATS ||
           id==LP_SQL_SALIENCE_WITH_VARIANTS || id==LP_SQL_SALIENCE_WITH_WINDOWS;
}
static bool admitted(int id){
    switch(id){
    /* Only binary reads under the same authority, database and MVCC
     * snapshot. Parameter bytes include filters, order, page and bounds. */
    case LP_SQL_COOCCURRENCE_HANDLES: case LP_SQL_EXPLORE_FACETS:
    case LP_SQL_FILE_METADATA: case LP_SQL_CODE_HANDLES: case LP_SQL_CODE_SPANS:
    case LP_SQL_SHARED_TARGETS:
    case LP_SQL_RESPONSE_HANDLES: case LP_SQL_LEXICAL_HOLDERS: case LP_SQL_SENSE_HANDLES:
    case LP_SQL_BAND_LEADERS: case LP_SQL_PAGE_WALK_BRANCHES:
    case LP_SQL_MCP_WITNESS_INVENTORY:
    case LP_SQL_PAGE_ENTITY_FACETS_DETAIL:
    case LP_SQL_PAGE_EVIDENCE_COUNT:
    case LP_SQL_PAGE_ENTITY_PHYSICALITIES:
    case LP_SQL_PAGE_CONSENSUS_OUT_LABELED:
    case LP_SQL_PAGE_CONSENSUS_IN_LABELED:
    case LP_SQL_PAGE_TRAJECTORY:
    case LP_SQL_PAGE_EVIDENCE_SERIES_RECEIPT:
    case LP_SQL_PAGE_CLAIM_SPIDERS_BY_CLAIMS:
    case LP_SQL_PAGE_SALIENT_FACTS:
    case LP_SQL_PAGE_LEXICON_RELATIONS:
    case LP_SQL_PAGE_LEXICON_READINGS:
    case LP_SQL_PAGE_LEXICON_DESCRIPTIONS:
    case LP_SQL_PAGE_MESH_POSITION:
    case LP_SQL_PAGE_ENTITY_RECORD:
    case LP_SQL_PAGE_CONTRAST:
    case LP_SQL_PAGE_GRAPH_WALK:
    case LP_SQL_PAGE_GRAPH_WALK_FILTERED:
    case LP_SQL_PAGE_GRAPH_POINTS:
    case LP_SQL_PAGE_PREVIEW_LABELS:
    case LP_SQL_PAGE_RESOLVE_REFS:
    case LP_SQL_PAGE_DISPLAY_LABELS:
    case LP_SQL_EDITION_TRUNKS: case LP_SQL_EDITION_SUPPORT:
    case LP_SQL_SOURCE_HANDLES: case LP_SQL_NAME_HANDLES: case LP_SQL_LEADER_HANDLES:
    case LP_SQL_KNN4D_TIER: case LP_SQL_CLAIMS_EACH_MATCHES: case LP_SQL_CLAIMS_EACH_SCOPED:
    case LP_SQL_FORWARD_SUFFIX_SCOPED: case LP_SQL_FORWARD_SUFFIX:
    case LP_SQL_FORWARD_BATCH:
    case LP_SQL_CHESS_MOVE_STANDINGS: case LP_SQL_CHESS_VARIANT_CURVES:
    case LP_SQL_CHESS_PLAYER_HANDLES: case LP_SQL_CHESS_CONTINUATION_CURVES:
    case LP_SQL_WALK_TRACE_HANDLES: case LP_SQL_ENTITY_WEB_HANDLES:
    case LP_SQL_CLAIM_SUBJECTS: case LP_SQL_ATTESTED: case LP_SQL_WITNESS_LINEAGES:
    case LP_SQL_CLAIMS_EACH_FULL:
    case LP_SQL_CLAIMS_EACH: case LP_SQL_CLAIMS_EACH_TO_GOAL:
    case LP_SQL_LAYER_ENDPOINTS: case LP_SQL_PROGRAM_ENDPOINTS:
    case LP_SQL_BRIDGE_EVIDENCE: case LP_SQL_CLAIM_POSITIONS:
    case LP_SQL_HOLDERS: case LP_SQL_HOLDERS_WITH_STANDINGS: case LP_SQL_HOLDERS_WITH_STANDINGS_SCOPED:
    case LP_SQL_FORWARD_HOLDERS: case LP_SQL_ELECTED_HOLDERS: case LP_SQL_JOINT_HOLDERS:
    case LP_SQL_HOLDER_COUNTS: case LP_SQL_SUFFIX_PATHS:
    case LP_SQL_STANDINGS: case LP_SQL_STANDINGS_SCOPED:
    case LP_SQL_WITNESS_TRUST: case LP_SQL_ATTESTED_WITNESS: case LP_SQL_ATTESTED_ALL:
    case LP_SQL_PHYSICALITIES: case LP_SQL_STORED_PATH_MASKS:
    case LP_SQL_WITNESS_TRUST_ID_ORDERED: case LP_SQL_WITNESS_TRUST_ORDERED:
    case LP_SQL_WITNESS_TRUST_ALL: case LP_SQL_TESTIFIED_ENTITIES:
    case LP_SQL_ENTITY_POINTS: case LP_SQL_ENTITIES_TIER: case LP_SQL_ENTITIES_ORDINAL:
    case LP_SQL_ENTITIES_ORDINAL_HILBERT: case LP_SQL_ENTITIES_TIER_MASK:
    case LP_SQL_PRESENT_IDS: case LP_SQL_PRESENT_IDS_TIER: return true;
    default: return salience(id);
    }
}
PGresult *db_cache_lookup(const DbReadScope *scope,int id,int n,const char **vals,
                          const int *lens,const int *fmts,lp_id *key){
    if(!scope || !admitted(id))return NULL;
    lp_buf b={0};
    lp_buf_put(&b,&scope->generation,sizeof scope->generation);
    lp_buf_put(&b,&id,sizeof id);
    for(int i=0;i<n;i++){
        size_t size=!vals[i]?SIZE_MAX:fmts[i]?(size_t)lens[i]:strlen(vals[i]);
        lp_buf_byte(&b,(uint8_t)fmts[i]);
        lp_buf_put(&b,&size,sizeof size);
        if(vals[i])lp_buf_put(&b,vals[i],size);
    }
    bool hashed=lp_blake3_128(b.b,b.n,key);
    lp_buf_free(&b);
    if(!hashed)return NULL;
    Shard *s=shard(scope->cache,key);
    pthread_mutex_lock(&s->lock);
    Entry *e=*locate(s,key);
    PGresult *r=NULL;
    if(e && e->rows){
        unlink_entry(s,e);promote(s,e);
        r=PQcopyResult(e->rows,PG_COPYRES_ATTRS|PG_COPYRES_TUPLES);
    }
    if(r){
        s->metrics.hits++;
        if(id==LP_SQL_PHYSICALITIES)s->metrics.path_hits++;
        if(salience(id))s->metrics.salience_hits++;
        if(id==LP_SQL_WITNESS_TRUST_ID_ORDERED)s->metrics.registry_hits++;
    }else{
        s->metrics.misses++;
        if(id==LP_SQL_PHYSICALITIES)s->metrics.path_misses++;
    }
    pthread_mutex_unlock(&s->lock);
    return r;
}
static void insert(DbReadCache *cache,const lp_id *key,PGresult *copy){
    size_t charge=(copy?PQresultMemorySize(copy):0)+sizeof(Entry);
    Entry *e=charge<=cache->limit?calloc(1,sizeof *e):NULL;
    if(!e){PQclear(copy);return;}
    e->key=*key;e->rows=copy;e->charge=charge;
    Shard *s=shard(cache,key);
    pthread_mutex_lock(&s->lock);
    if(*locate(s,key)){
        pthread_mutex_unlock(&s->lock);
        PQclear(copy);free(e);return;
    }
    while(s->metrics.bytes>cache->limit-charge)evict(s);
    *locate(s,key)=e;
    promote(s,e);s->metrics.bytes+=charge;s->metrics.entries++;
    pthread_mutex_unlock(&s->lock);
}
void db_cache_store(const DbReadScope *scope,const lp_id *key,PGresult *rows){
    if(!scope || lp_id_eq(key,&(lp_id){{0}}) || PQresultStatus(rows)!=PGRES_TUPLES_OK ||
       PQresultMemorySize(rows)>scope->cache->limit)return;
    PGresult *copy=PQcopyResult(rows,PG_COPYRES_ATTRS|PG_COPYRES_TUPLES);
    if(!copy)return;
    insert(scope->cache,key,copy);
}

/* Positive proofs only. Bound to both the physical database identity
 * (cluster system_identifier, database OID, extension/entity catalog identity)
 * and the deletion epoch so reconnecting to a replaced database on the same
 * name/socket never reuses stale existence proofs (Laplace-Engine#199).
 * Never use a presence hit to suppress mask enrichment. */
static lp_id presence_key(const lp_id *db_identity,int64_t epoch,const lp_id *id,uint8_t tier){
    uint8_t bytes[sizeof *db_identity+sizeof *id+sizeof epoch+1];
    memcpy(bytes,db_identity,sizeof *db_identity);
    memcpy(bytes+sizeof *db_identity,id,sizeof *id);
    memcpy(bytes+sizeof *db_identity+sizeof *id,&epoch,sizeof epoch);
    bytes[sizeof bytes-1]=tier;
    lp_id key;
    lp_blake3_128(bytes,sizeof bytes,&key);
    return key;
}
bool db_known_path(DbReadCache *cache,const lp_id *db_identity,int64_t epoch,const lp_id *id,uint8_t tier){
    if(!cache || !db_identity)return false;
    lp_id key=presence_key(db_identity,epoch,id,tier);
    Shard *s=shard(cache,&key);
    pthread_mutex_lock(&s->lock);
    Entry *e=*locate(s,&key);
    bool hit=e && !e->rows;
    if(hit){unlink_entry(s,e);promote(s,e);s->metrics.hits++;}
    else s->metrics.misses++;
    pthread_mutex_unlock(&s->lock);
    return hit;
}
void db_remember_path(DbReadCache *cache,const lp_id *db_identity,int64_t epoch,const lp_id *id,uint8_t tier){
    if(!cache || !db_identity)return;
    lp_id key=presence_key(db_identity,epoch,id,tier);
    insert(cache,&key,NULL);
}
