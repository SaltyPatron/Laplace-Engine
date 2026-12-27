/* The node table: every composition decomposed in this run, keyed by ID. One flat table of slots, open addressing by
 * linear probing, shared by every thread without a lock (Research/Performance.md, concurrent tables): a slot is a
 * word, empty, or the ID's tag over the node's index; a hit is plain loads and never writes; a miss claims an empty
 * slot by compare-and-swap, marked busy while this thread writes the node, then published. The nodes and their
 * vertices go in two arrays reserved once and filled a thread's chunk at a time, so nothing is reallocated while
 * another thread reads. 256 locked shards made every thread composing the same new node wait on one lock. */
#include "engine.h"
#include "laplace/highway.h"
#include <omp.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <immintrin.h>
#include <blake3.h>
#include <errno.h>
#include <unistd.h>
#include "laplace/tier0.h"
#include "laplace_reader_source.h"
#include "chess_cache.h"

NodeTable shared_table;
__thread NodeTable *file_table;
static NodeTable *readers;
static TableImage file_spare;
static unsigned reader_count;
const lp_tier0_record *T0;

static __thread const File *reading_file;
const File *table_reading_file(const File *file){
    const File *previous = reading_file; reading_file = file; return previous;
}
void table_reading_invalid(void){
    /* File owns mutable admission state; workers share only its immutable
     * reading fields. Rejection is monotonic across those workers. */
    if(reading_file)__atomic_store_n(&((File *)reading_file)->invalid,1,__ATOMIC_RELAXED);
}
static void input_error_prefix(void){
    if (reading_file) fprintf(stderr, "%s: ", reading_file->path);
}


#define IDX_BITS 40
#define IDX_MASK ((1ull << IDX_BITS) - 1)
#define BUSY IDX_MASK                                   /* a slot claimed, its node still being written */
#define SLOTS_MAX (1ull << 32)                          /* the most a table can be: reserved, touched only as used */
#define NCHUNK 4096                                     /* nodes a thread takes at a time */
#define VCHUNK (1u << 16)                               /* vertices a thread takes at a time */

/* Source-lifetime and pair-scoped key lookup, independent of the batch's
 * NODE/VTX storage. Same-rank waiting->declaration upgrades update in place
 * (no dead waiting nodes left in bucket chains); pair-scoped keys live in a
 * dedicated arena discarded in O(1) via keys_reset_pair() as each pair ends. */
#define KEY_BUCKETS (UINT64_C(1) << 24)
#define KEY_CAPACITY (UINT64_C(1) << 29)
#define KEY_TEXT_CAPACITY (UINT64_C(8) << 30)
#define PAIR_KEY_CAPACITY (UINT64_C(1) << 28)
#define PAIR_KEY_TEXT_CAPACITY (UINT64_C(2) << 30)
typedef struct { lp_id hash; KeyField field; KeyRank rank; uint64_t next; } KeyEntry;
typedef struct { uint64_t *head, top, count, revision, text_top; KeyEntry *entry; uint8_t *text; } KeyTable;
static KeyTable keys, pair_keys;
static uint8_t *key_readers;
static __thread uint64_t key_reader = UINT64_MAX;
void keys_reader_file(uint64_t file){ key_reader = file; }


static void *reserve(size_t bytes){
    void *p = os_reserve(bytes);
    if (!p) { perror("reserve"); exit(1); }
    return p;
}
/* The table sized for what one batch can make: twice the nodes it is expected to hold, so it stays at most half full.
 * Only while the table is empty. */
static void table_size_slots(uint64_t want){
    NodeTable *tbl=active_table();
    uint64_t n = file_table ? 4*NCHUNK : 1u << 20;
    while (n < want && n < tbl->slots_max) n <<= 1;
    tbl->smask = n - 1; tbl->node_cap = n - n / 8; tbl->grow_at = n / 2;  /* half full, it doubles; past seven eighths, probing is no longer a table */
}
static inline uint64_t hkey(const lp_id *id);
static inline uint64_t tag_of(const lp_id *id);
uint64_t table_end(void);
void table_size(uint64_t bytes){
    NodeTable *tbl=active_table();
    uint64_t per = os_config()->nodes_per_mb ? os_config()->nodes_per_mb : 32768; /* measured: Universal Dependencies made 9,100 a MB */
    uint64_t want=2 * ((bytes >> 20) + 1) * per;
    uint64_t old=tbl->smask+1,end=tbl->slot ? table_end() : 0;
    if (want<2*end) want=2*end;
    table_size_slots(want);
    if (!end || old==tbl->smask+1) return;
    /* File metadata and lookup keys can already have composed nodes before
     * the first batch is sized. Changing the mask must preserve their slots.
     * Callers resize only while record workers are idle. */
    uint64_t *next=tbl->area[!tbl->side]; os_discard(next,(tbl->smask+1)*sizeof *next);
    for (uint64_t i=0; i<end; i++) {
        const Node *node=NODE+i; if (!node->live) continue;
        uint64_t at=hkey(&node->id)&tbl->smask;
        while (next[at]) at=(at+1)&tbl->smask;
        next[at]=tag_of(&node->id)|(i+1);
    }
    os_discard(tbl->slot,old*sizeof *tbl->slot); tbl->slot=next; tbl->side=!tbl->side;
}
void table_init(void){
    NodeTable *tbl=active_table();
    if (tbl->slot) return;
    tbl->slots_max = SLOTS_MAX;
    tbl->area[0] = reserve(SLOTS_MAX * sizeof *tbl->slot); tbl->area[1] = reserve(SLOTS_MAX * sizeof *tbl->slot); tbl->slot = tbl->area[0]; tbl->side = 0;
    tbl->vtx_cap = SLOTS_MAX * 4;
    NODE = reserve(SLOTS_MAX * sizeof(Node)); VTX = reserve(tbl->vtx_cap * sizeof(Vtx));
    keys.head = reserve(KEY_BUCKETS * sizeof *keys.head);
    keys.entry = reserve(KEY_CAPACITY * sizeof *keys.entry);
    keys.text = reserve(KEY_TEXT_CAPACITY);
    pair_keys.head = reserve(KEY_BUCKETS * sizeof *pair_keys.head);
    pair_keys.entry = reserve(PAIR_KEY_CAPACITY * sizeof *pair_keys.entry);
    pair_keys.text = reserve(PAIR_KEY_TEXT_CAPACITY);
    key_readers = reserve(UINT64_C(1)<<32);
    table_size_slots(1ull << 26);
}

/* This hash indexes a recipe-local symbol, never mints a content entity ID. */
void keys_domain(const char *recipe, const char *tier, uint8_t key_namespace, lp_id *out){
    blake3_hasher hash; blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, recipe, strlen(recipe) + 1);
    blake3_hasher_update(&hash, tier, strlen(tier) + 1);
    blake3_hasher_update(&hash, &key_namespace, 1);
    blake3_hasher_finalize(&hash, out->b, sizeof out->b);
}
/* A compiled field selector has its own namespace underneath a declaration.
 * These hashes index bindings, never identify substrate content. */
void keys_field_domain(const lp_id *domain, const char *path, lp_id *out){
    blake3_hasher hash; blake3_hasher_init(&hash); uint8_t field = 1;
    blake3_hasher_update(&hash, domain->b, sizeof domain->b);
    blake3_hasher_update(&hash, &field, 1);
    blake3_hasher_update(&hash, path, strlen(path));
    blake3_hasher_finalize(&hash, out->b, sizeof out->b);
}
static lp_id key_hash(const lp_id *domain, const uint8_t *text, size_t length){
    blake3_hasher hash; lp_id id; blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, domain->b, sizeof domain->b);
    blake3_hasher_update(&hash, text, length);
    blake3_hasher_finalize(&hash, id.b, sizeof id.b); return id;
}
static int key_rank_before(const KeyRank *a, const KeyRank *b){
    return a->file != b->file ? a->file < b->file : a->at != b->at ? a->at < b->at :
        a->unit != b->unit ? a->unit < b->unit : a->member < b->member;
}
static void key_publish_into(KeyTable *kt, uint64_t cap, uint64_t text_cap,
                             const lp_id *hash, const KeyField *field, const KeyRank *rank){
    uint64_t bucket; memcpy(&bucket, hash->b, sizeof bucket);
    uint64_t *head = &kt->head[bucket & (KEY_BUCKETS - 1)], index = 0;
    uint64_t observed = __atomic_load_n(head, __ATOMIC_ACQUIRE);
    for (;;) {
        KeyEntry *previous = NULL;
        for (uint64_t at = observed; at; at = kt->entry[at - 1].next)
            if (lp_id_eq(&kt->entry[at - 1].hash, hash)) { previous = &kt->entry[at - 1]; break; }
        if (previous && !key_rank_before(rank, &previous->rank)) {
            /* A declaration may acquire its native product after the key
             * barrier. A later duplicate must never supply a missing field. */
            int same = !key_rank_before(&previous->rank, rank);
            uint8_t prev_has = __atomic_load_n(&previous->field.has_value, __ATOMIC_ACQUIRE);
            uint8_t prev_blk = __atomic_load_n(&previous->field.blocked, __ATOMIC_ACQUIRE);
            int improves = (!prev_has && field->has_value) || (prev_blk && !field->blocked);
            if (!same || !improves) return;
            /* Same (hash, rank) monotonic upgrade: update in place instead of
             * allocating a second KeyEntry and leaving a dead waiting node in
             * the hash chain. Each record rank is owned by one worker lane. */
            if (field->has_value) previous->field.value = field->value;
            if (field->has_text && field->length && !previous->field.has_text) {
                uint64_t at = __atomic_fetch_add(&kt->text_top, field->length, __ATOMIC_RELAXED);
                if (at > text_cap || field->length > text_cap - at) {
                    fputs("source key field text capacity exhausted\n", stderr); exit(1);
                }
                memcpy(kt->text + at, field->text, field->length);
                previous->field.text = kt->text + at;
                previous->field.length = field->length;
                __atomic_store_n(&previous->field.has_text, 1, __ATOMIC_RELEASE);
            }
            if (field->has_value) __atomic_store_n(&previous->field.has_value, 1, __ATOMIC_RELEASE);
            if (!field->blocked) __atomic_store_n(&previous->field.blocked, 0, __ATOMIC_RELEASE);
            __atomic_fetch_add(&keys.revision, 1, __ATOMIC_RELEASE);
            return;
        }
        if (!index) {
            index = __atomic_fetch_add(&kt->top, 1, __ATOMIC_RELAXED) + 1;
            if (index > cap) { fputs("source key table capacity exhausted\n", stderr); exit(1); }
            KeyField owned = *field;
            if (field->has_text && field->length) {
                uint64_t at = __atomic_fetch_add(&kt->text_top, field->length, __ATOMIC_RELAXED);
                if (at > text_cap || field->length > text_cap - at) {
                    fputs("source key field text capacity exhausted\n", stderr); exit(1);
                }
                memcpy(kt->text + at, field->text, field->length); owned.text = kt->text + at;
            } else owned.text = NULL;
            kt->entry[index - 1] = (KeyEntry){.hash=*hash, .field=owned, .rank=*rank};
        }
        kt->entry[index - 1].next = observed;
        if (__atomic_compare_exchange_n(head, &observed, index, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (!previous) __atomic_fetch_add(&kt->count, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&keys.revision, 1, __ATOMIC_RELEASE);
            return;
        }
    }
}
void keys_field_put_scoped(const lp_id *domain, const uint8_t *text, size_t length,
                           const KeyField *field, const KeyRank *rank, int pair_scoped){
    if (field->has_value) table_pin(&field->value.id);
    lp_id hash = key_hash(domain, text, length);
    if (pair_scoped)
        key_publish_into(&pair_keys, PAIR_KEY_CAPACITY, PAIR_KEY_TEXT_CAPACITY, &hash, field, rank);
    else
        key_publish_into(&keys, KEY_CAPACITY, KEY_TEXT_CAPACITY, &hash, field, rank);
}
void keys_field_put(const lp_id *domain, const uint8_t *text, size_t length, const KeyField *field, const KeyRank *rank){
    keys_field_put_scoped(domain, text, length, field, rank, 0);
}
static const KeyField *key_lookup_in(const KeyTable *kt, const lp_id *hash){
    uint64_t bucket; memcpy(&bucket, hash->b, sizeof bucket);
    for (uint64_t at = __atomic_load_n(&kt->head[bucket & (KEY_BUCKETS - 1)], __ATOMIC_ACQUIRE);
         at; at = kt->entry[at - 1].next)
        if (lp_id_eq(&kt->entry[at - 1].hash, hash)) return &kt->entry[at - 1].field;
    return NULL;
}
const KeyField *keys_field_get_scoped(const lp_id *domain, const uint8_t *text, size_t length, int pair_scoped){
    if (key_reader<=UINT32_MAX) __atomic_store_n(&key_readers[key_reader],1,__ATOMIC_RELEASE);
    lp_id hash = key_hash(domain, text, length);
    const KeyField *found = key_lookup_in(pair_scoped ? &pair_keys : &keys, &hash);
    if (!found && pair_scoped) found = key_lookup_in(&keys, &hash);
    return found;
}
const KeyField *keys_field_get(const lp_id *domain, const uint8_t *text, size_t length){
    return keys_field_get_scoped(domain, text, length, 0);
}
void keys_reset_pair(void){
    if (!pair_keys.head) return;
    uint64_t top = __atomic_load_n(&pair_keys.top, __ATOMIC_ACQUIRE);
    uint64_t ttop = __atomic_load_n(&pair_keys.text_top, __ATOMIC_ACQUIRE);
    if (!top && !ttop) return;
    os_discard(pair_keys.head, KEY_BUCKETS * sizeof *pair_keys.head);
    if (top) os_discard(pair_keys.entry, top * sizeof *pair_keys.entry);
    if (ttop) os_discard(pair_keys.text, ttop);
    pair_keys.top = pair_keys.count = pair_keys.text_top = 0;
}
void keys_put(const lp_id *domain, const uint8_t *text, size_t length, Ref value, const KeyRank *rank){
    KeyField field = {.value=value, .has_value=1}; keys_field_put(domain, text, length, &field, rank);
}
int keys_get(const lp_id *domain, const uint8_t *text, size_t length, Ref *out){
    const KeyField *field = keys_field_get(domain, text, length);
    if (!field || !field->has_value) return 0;
    *out = field->value; return 1;
}
uint64_t keys_held(void){
    return __atomic_load_n(&keys.count, __ATOMIC_ACQUIRE) + __atomic_load_n(&pair_keys.count, __ATOMIC_ACQUIRE);
}
uint64_t keys_revision(void){ return __atomic_load_n(&keys.revision, __ATOMIC_ACQUIRE); }

void tier0_open(const char *path){
    T0 = lp_tier0_map(path);
    if (!T0) { fprintf(stderr, "cannot map tier 0 at %s (LAPLACE_TIER0; generate it with: laplace tier0)\n", path && *path ? path : lp_tier0_path()); exit(1); }
}

Ref atom(uint32_t cp){ Ref r = lp_ref_atom(T0, cp); r.said = 0; return r; }

static inline uint64_t hkey(const lp_id *id){ uint64_t k; memcpy(&k, id->b + 1, 8); return k; }
static inline uint64_t tag_of(const lp_id *id){ return ((uint64_t)id->b[9] | (uint64_t)id->b[10] << 8 | (uint64_t)id->b[11] << 16) << IDX_BITS; }
static inline uint64_t published(uint64_t *s){         /* a slot's word once its node is written */
    uint64_t w = __atomic_load_n(s, __ATOMIC_ACQUIRE);
    while ((w & IDX_MASK) == BUSY) { _mm_pause(); w = __atomic_load_n(s, __ATOMIC_ACQUIRE); }
    return w;
}
static void full(const char *what){
    fprintf(stderr, "\nthe node table is full of %s: a batch made more than LAPLACE_NODES_PER_MB allows (%llu slots); raise it or LAPLACE_BATCH_MB lower\n",
            what, (unsigned long long)(active_table()->smask + 1));
    exit(1);
}

/* What this thread has already found in the table, by ID: a repeat (the same tag, the same empty field, the same small
 * tuple, row after row) is answered without touching the shared slots. Its chunks of nodes and vertices, and its
 * counts, are here too. The table emptied between batches empties these: a cache holds only what the table holds now
 * (its epoch). */
#define SEEN (1u << 15)
typedef struct Seen { uint64_t active, epoch, hits, added, n_at, n_end, v_at, v_end; struct Seen *next; lp_id id[SEEN]; } Seen;
static uint64_t epoch = 1; static Seen *seen_all; static pthread_mutex_t seen_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread Seen *seen_here, *file_seen;
static void discard_image(const TableImage *image);

/* Partition one virtual reservation across the readers and an in-flight
 * publication. Physical pages are committed on touch, discarded at join.
 * Only the coordinator exchanges the spare. No per-file reservations. */
void table_readers_open(unsigned count){
    if(readers){
        if(count>reader_count){fputs("file reader pool size changed\n",stderr);exit(1);}
        return;
    }
    uint64_t capacity=SLOTS_MAX;
    while(capacity>SLOTS_MAX/(count+1))capacity/=2;
    if(capacity<4*NCHUNK){fputs("too many file readers\n",stderr);exit(1);}
    size_t total=(size_t)capacity*(count+1);
    readers=calloc(count,sizeof *readers);
    if(!readers){perror("file tables");exit(1);}
    reader_count=count;
    Node *nodes=reserve(total*sizeof *nodes);
    Vtx *vertices=reserve(total*4*sizeof *vertices);
    uint64_t *slots=reserve(total*2*sizeof *slots);
    for(unsigned i=0;i<count;i++){
        size_t at=(size_t)i*capacity;
        readers[i]=(NodeTable){.nodes=nodes+at,.vertices=vertices+at*4,
            .slot=slots+at,.area={slots+at,slots+total+at},.slots_max=capacity,.vtx_cap=capacity*4};
    }
    size_t at=(size_t)count*capacity;
    file_spare=(TableImage){.nodes=nodes+at,.vertices=vertices+at*4,.slots=slots+at,.independent=1};
}
void table_reader_begin(unsigned lane,uint64_t bytes){
    if(file_table || lane>=reader_count){fputs("invalid file reader lane\n",stderr);exit(1);}
    file_table=readers+lane;
    if(!file_seen)file_seen=calloc(1,sizeof *file_seen);
    if(!file_seen){perror("file reader cache");exit(1);}
    memset(file_seen,0,sizeof *file_seen);
    strings_clear_local();
    table_size(bytes);
}
void table_reader_end(void){
    if(file_table->node_top || file_table->vtx_top){
        TableImage image={NODE,VTX,file_table->slot,file_table->smask,table_end(),file_table->vtx_top,1};
        discard_image(&image);
        file_table->node_top=file_table->vtx_top=0;
    }
    file_table->mask_error=0;
    strings_clear_local();
    file_table=NULL;
}
static Seen *seen_of(void){
    if(file_table)return file_seen;
    Seen *c = seen_here;
    if (!c) { c = calloc(1, sizeof *c); if (!c) { perror("calloc"); exit(1); } pthread_mutex_lock(&seen_mu); c->next = seen_all; seen_all = c; pthread_mutex_unlock(&seen_mu); seen_here = c; }
    uint64_t e = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
    if (c->epoch != e) { memset(c->id, 0, sizeof c->id); c->n_at = c->n_end = c->v_at = c->v_end = 0; c->epoch = e; }
    return c;
}
/* The table doubles when it is half full: what a batch makes is not known before it is decomposed (Unicode's small files
 * make far more nodes a byte than a corpus). A thread inside the table says so (active); the thread that doubles it waits
 * until none is, puts every node into slots twice as many, and lets them go on. Nothing is copied but the slots. */
static inline void enter(Seen *c){
    NodeTable *tbl=active_table();
    for (;;) {
        __atomic_store_n(&c->active, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&tbl->resizing, __ATOMIC_SEQ_CST)) return;
        __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE);
        while (__atomic_load_n(&tbl->resizing, __ATOMIC_ACQUIRE)) _mm_pause();
    }
}
static inline void leave(Seen *c){ __atomic_store_n(&c->active, 0, __ATOMIC_RELEASE); }
uint64_t table_end(void);
static void grow(void){
    NodeTable *tbl=active_table();
    int z = 0;
    if (!__atomic_compare_exchange_n(&tbl->resizing, &z, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { while (__atomic_load_n(&tbl->resizing, __ATOMIC_ACQUIRE)) _mm_pause(); return; }
    if (__atomic_load_n(&tbl->node_top, __ATOMIC_ACQUIRE) > tbl->grow_at && tbl->smask + 1 < tbl->slots_max) {      /* not already doubled by another */
        if(!file_table){
            pthread_mutex_lock(&seen_mu);
            for (Seen *s = seen_all; s; s = s->next) while (__atomic_load_n(&s->active, __ATOMIC_SEQ_CST)) _mm_pause();
            pthread_mutex_unlock(&seen_mu);
        }
        uint64_t old = tbl->smask + 1, n = old * 2, m = n - 1, end = table_end(); uint64_t *ns = tbl->area[!tbl->side];
        for (uint64_t i = 0; i < end; i++) { const Node *x = &NODE[i]; if (!x->live) continue;
            uint64_t k = hkey(&x->id) & m; while (ns[k]) k = (k + 1) & m; ns[k] = tag_of(&x->id) | (i + 1); }
        os_discard(tbl->slot, old * sizeof *tbl->slot);                    /* the old slots, empty for the next time */
        tbl->slot = ns; tbl->side = !tbl->side; tbl->smask = m; tbl->node_cap = n - n / 8; tbl->grow_at = n / 2;
    }
    __atomic_store_n(&tbl->resizing, 0, __ATOMIC_SEQ_CST);
}
static Node *node_new(Seen *c){
    NodeTable *tbl=active_table();
    if (c->n_at == c->n_end) {
        uint64_t a = __atomic_fetch_add(&tbl->node_top, NCHUNK, __ATOMIC_RELAXED);
        if (a + NCHUNK > tbl->node_cap) full("nodes");
        c->n_at = a; c->n_end = a + NCHUNK;
    }
    return &NODE[c->n_at++];
}
/* Room for n vertices, in a run: from the thread's chunk, or a run of its own for a node too long for one. */
static uint64_t vtx_room(Seen *c, uint32_t n, int *own){
    NodeTable *tbl=active_table();
    *own = 0;
    if (c->v_end - c->v_at >= n) return c->v_at;
    if (n > VCHUNK / 4) { uint64_t a = __atomic_fetch_add(&tbl->vtx_top, n, __ATOMIC_RELAXED); if (a + n > tbl->vtx_cap) full("vertices"); *own = 1; return a; }
    uint64_t a = __atomic_fetch_add(&tbl->vtx_top, VCHUNK, __ATOMIC_RELAXED); if (a + VCHUNK > tbl->vtx_cap) full("vertices");
    c->v_at = a; c->v_end = a + VCHUNK; return a;
}

uint8_t ref_above(const Ref *r, size_t n){ uint8_t t = 0; for (size_t i = 0; i < n; i++) if (r[i].tier > t) t = r[i].tier; if (t == UINT8_MAX) { if(n==1)return t; fputs("composition exceeds the Native tier representation\n", stderr); exit(2); } return (uint8_t)(t + 1); }
/* What a child is within this path, above its run: what it is said to be and, a claim of a record, how the record said
 * it (lp_m_full); the spare bits carry a score. Zero above the run is a child said nothing of. */
static inline uint64_t m_above(const Ref *c){ return lp_m_full(1, c->said, c->outcome, c->position) & ~((1ull << LP_M_RUN_BITS) - 1); }
static uint64_t said_differently;                                       /* a record composed again whose claims were said otherwise (records_differ) */
uint64_t records_differ(void){ return __atomic_load_n(&said_differently, __ATOMIC_RELAXED); }
/* A composition met again whose children say how they are said: the node keeps what was said first, and a record whose
 * claims were said otherwise (another outcome or place) under the same ID is counted. Its ID is its content's either
 * way; what differs is metadata that ID cannot hold twice. */
static void said_same(const Ref *ch, uint32_t n, const lp_id *id){
    int any = 0; for (uint32_t i = 0; i < n && !any; i++) any = ch[i].outcome || ch[i].position || ch[i].spare;
    if (!any) return;
    Node *x = table_find(id); if (!x) return; uint32_t v = 0, r = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (v >= x->nv) { table_reading_invalid(); __atomic_fetch_add(&said_differently, 1, __ATOMIC_RELAXED); return; }
        const Vtx *w = &VTX[x->voff + v];
        if ((w->m & ~((1ull << LP_M_RUN_BITS) - 1)) != m_above(&ch[i]) || w->spare != ch[i].spare) { table_reading_invalid(); __atomic_fetch_add(&said_differently, 1, __ATOMIC_RELAXED); return; }
        if (++r == VRUN(w->m)) { v++; r = 0; } }
}
/* A composition, recorded: Laplace-Native gives its ID and coordinate; the table keeps it, once, with its path. */
Ref compose(const Ref *ch, uint32_t n, uint8_t tier){
    NodeTable *tbl=active_table();
    if (!n) return lp_ref_compose(ch, 0, tier);
    static const lp_id absent = {{0}};
    for (uint32_t i=0; i<n; i++) if (lp_id_eq(&ch[i].id,&absent)) {
        input_error_prefix();
        fprintf(stderr,"invalid scalar content or unresolved child at composition operand %u\n",i); exit(1);
    }
    if (n == 1) return ch[0];
    tier = ref_above(ch, n);
    Ref r = lp_ref_compose(ch, n, tier); r.said = 0; r.outcome = 0; r.position = 0; r.spare = 0;
    Seen *c = seen_of(); uint64_t h = hkey(&r.id); uint32_t at = (uint32_t)(h >> 17) & (SEEN - 1);
    if (!memcmp(&c->id[at], &r.id, 16)) { c->hits++; said_same(ch, n, &r.id); return r; }   /* in the table, as this thread found */
    c->id[at] = r.id;                                                   /* in the table once this returns, found or added */
    if (__atomic_load_n(&tbl->node_top, __ATOMIC_RELAXED) > tbl->grow_at) grow();
    enter(c);
    uint64_t tag = tag_of(&r.id), k = h & tbl->smask;
    for (;;) {
        uint64_t w = __atomic_load_n(&tbl->slot[k], __ATOMIC_ACQUIRE);
        if (!w) {
            if (!__atomic_compare_exchange_n(&tbl->slot[k], &w, tag | BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;  /* another thread took it: look again */
            Node *x = node_new(c); int own; uint64_t vo = vtx_room(c, n, &own); Vtx *vt = &VTX[vo]; uint32_t nv = 0;
            x->id = r.id; memcpy(x->m, r.c.m, 32); x->tier = tier; x->len = n; x->voff = vo; lp_mask256_zero(&x->mask); x->keep = 0; x->kind = 0; x->spine = x->pin = 0;
            for (uint32_t i = 0; i < n; i++) {                                          /* runs of the same child said the same way; what each is within this path, above the run */
                uint64_t above = m_above(&ch[i]);
                if (nv && !memcmp(&vt[nv - 1].id, &ch[i].id, 16) && (vt[nv - 1].m & ~((1ull << LP_M_RUN_BITS) - 1)) == above && vt[nv - 1].spare == ch[i].spare
                       && VRUN(vt[nv - 1].m) < (1u << LP_M_RUN_BITS) - 1) { vt[nv - 1].m++; continue; }
                vt[nv].id = ch[i].id; vt[nv].m = 1ull | above; vt[nv].spare = ch[i].spare; nv++;
            }
            x->nv = nv; x->live = 1; if (!own) c->v_at += nv;
            __atomic_store_n(&tbl->slot[k], tag | (uint64_t)(x - NODE + 1), __ATOMIC_RELEASE);
            leave(c); c->added++; return r;
        }
        if ((w & ~IDX_MASK) == tag) {
            if ((w & IDX_MASK) == BUSY) w = published(&tbl->slot[k]);
            if (!memcmp(&NODE[(w & IDX_MASK) - 1].id, &r.id, 16)) { leave(c); c->hits++; said_same(ch, n, &r.id); return r; }
        }
        k = (k + 1) & tbl->smask;
    }
}
/* The caller holds a table guard, or has joined all composers and owns
 * the frozen table until the end of the current publication plan. */
static inline Node *lookup_node(Node *nodes,uint64_t *slots,uint64_t mask,const lp_id *id){
    Node *found = NULL;
    uint64_t tag = tag_of(id), k = hkey(id) & mask, w;
    while ((w = __atomic_load_n(&slots[k], __ATOMIC_ACQUIRE))) {
        if ((w & ~IDX_MASK) == tag) { if ((w & IDX_MASK) == BUSY) w = published(&slots[k]);
            Node *x = &nodes[(w & IDX_MASK) - 1]; if (!memcmp(&x->id, id, 16)) { found = x; break; } }
        k = (k + 1) & mask;
    }
    return found;
}
Node *table_find_active(const lp_id *id){
    NodeTable *tbl=active_table();
    return lookup_node(NODE,tbl->slot,tbl->smask,id);
}
Node *table_image_find(const TableImage *image,const lp_id *id){
    return image ? lookup_node(image->nodes,image->slots,image->mask,id) : table_find(id);
}
/* A node by its ID; safe while others insert (a slot being written is waited for). */
Node *table_find(const lp_id *id){
    if (!active_table()->slot) return NULL;
    Seen *c=seen_of(); enter(c); Node *found=table_find_active(id); leave(c); return found;
}
void table_pin(const lp_id *id){
    Node *node = table_find(id); if (node) __atomic_store_n(&node->pin, 1, __ATOMIC_RELEASE);
}
int table_masks_valid(void){return !__atomic_load_n(&active_table()->mask_error,__ATOMIC_ACQUIRE);}
static void reject_mask(const Node *node,const lp_bank *bank,const char *reason){
    table_reading_invalid();
    if(__atomic_exchange_n(&active_table()->mask_error,1,__ATOMIC_ACQ_REL))return;
    __atomic_fetch_add(&said_differently,1,__ATOMIC_RELAXED);
    char id[33];lp_id_hex(&node->id,id);
    input_error_prefix();
    fprintf(stderr,"highway mask rejected for %s (%s): %s\n",id,bank?bank->name:"registry",reason);
}

/* The same field merge applies to a typed recipe value and a precomputed
 * form. An incompatible enum rejects the window, even on A,B,A replay.
 * Clearing the field on B allowed the last worker to install any value. */
static void mark_field(Node *node,const lp_bank *bank,uint32_t word,uint64_t encoded){
    if(word && !strcmp(bank->carrier,"entity")){
        reject_mask(node,bank,"field exceeds the bigint entity carrier");return;
    }
    if(bank->flags){
        __atomic_fetch_or(&node->mask.w[word],encoded,__ATOMIC_RELAXED);
        return;
    }
    uint64_t field=lp_bank_word_field(bank);
    uint64_t cur=__atomic_load_n(&node->mask.w[word],__ATOMIC_RELAXED);
    for(;;){
        uint64_t have=cur&field;
        if(have==encoded)return;
        if(have){reject_mask(node,bank,"conflicting enum values");return;}
        if(__atomic_compare_exchange_n(&node->mask.w[word],&cur,cur|encoded,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return;
    }
}
void table_mark_bank(const lp_id *id,const lp_bank *bank,uint32_t slot){
    Node *node=id?table_find(id):NULL;
    if(!node)return;
    lp_mask256 encoded={0};
    if(!bank || !lp_mask256_put(&encoded,bank,slot)){
        reject_mask(node,bank,"invalid slot");return;
    }
    uint32_t w=lp_bank_word(bank);
    mark_field(node,bank,w,encoded.w[w]);
}
void table_mark_mask256(const lp_id *id,const lp_mask256 *m){
    if(!id || !m)return;
    Node *node=table_find(id);if(!node)return;
    if(!HW){reject_mask(node,NULL,"unavailable while assigning structural form");return;}
    lp_mask256 remaining=*m;
    for(size_t i=0;i<HW->nbanks;i++){
        const lp_bank *bank=HW->bank+i;
        uint32_t w=lp_bank_word(bank);
        if(w>=LP_MASK256_WORDS)continue;
        uint64_t bits=remaining.w[w]&lp_bank_word_field(bank);
        if(!bits)continue;
        if(lp_mask256_get(m,bank)==-1){reject_mask(node,bank,"invalid field");return;}
        mark_field(node,bank,w,bits);
        remaining.w[w]&=~bits;
    }
    for(unsigned w=0;w<LP_MASK256_WORDS;w++)
        if(remaining.w[w]){reject_mask(node,NULL,"unassigned bits");return;}
}
size_t table_parts(const lp_id *id, lp_id *out, size_t cap){
    Node *x = table_find(id); if (!x) return 0; size_t n = 0;
    for (uint32_t v = 0; v < x->nv && n < cap; v++) for (uint32_t r = 0; r < VRUN(VTX[x->voff + v].m) && n < cap; r++) out[n++] = VTX[x->voff + v].id;
    return n;
}
uint64_t table_end(void){
    NodeTable *tbl=active_table();
    uint64_t e=__atomic_load_n(&tbl->node_top,__ATOMIC_ACQUIRE);
    return e<tbl->node_cap?e:tbl->node_cap;
}
/* What each child of every node is said to be, kept on the child: a claim, a record, a tuple, a file's metadata (its
 * holder is a file). Read off the vertices' M after the decomposition, when nothing inserts. */
static void table_kind(const lp_id *id, uint64_t said, int active){
    uint8_t bit = said == LP_SAID_CLAIM ? LP_KIND_CLAIM : said == LP_SAID_RECORD ? LP_KIND_RECORD : said == LP_SAID_TUPLE ? LP_KIND_TUPLE : 255;
    if (said!=LP_SAID_HOLDS && bit==255) return;
    Node *child=active?table_find_active(id):table_find(id); if (!child) return;
    if (said==LP_SAID_HOLDS) __atomic_store_n(&child->spine,1,__ATOMIC_RELAXED);
    if (bit!=255) __atomic_fetch_or(&child->kind,(uint8_t)(1u<<bit),__ATOMIC_RELAXED);
}
void table_annotate_roots(const Ref *roots, size_t count){
    for(size_t i=0;i<count;i++)table_kind(&roots[i].id,roots[i].said,0);
}
void table_kinds(void){
    uint64_t end = table_end();
    #pragma omp parallel if(!file_table)
    {
        /* This scan never composes. Protect its stable slot area once per
         * worker rather than issuing a resize fence for every marked edge. */
        Seen *c=seen_of(); enter(c);
        #pragma omp for schedule(dynamic, 65536)
        for (uint64_t i = 0; i < end; i++) { Node *x = &NODE[i]; if (!x->live) continue;
            for (uint32_t v = 0; v < x->nv; v++) { uint64_t said = VSAID(VTX[x->voff + v].m); if (!said) continue;
                table_kind(&VTX[x->voff + v].id, said,1);
                if (said == LP_SAID_METADATA) __atomic_fetch_or(&x->kind, (uint8_t)(1u << LP_KIND_FILE), __ATOMIC_RELAXED); } }
        leave(c);
    }
}
static lp_ref compose_sink(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier){ (void)sink; return compose(ch, n, tier); }

/* Text, decomposed by Laplace-Native and recorded here. */
Ctx **CTX; const lp_highway *HW;
Ref highway_typed(const char *list, const uint8_t *kv, size_t kn, int *has){
    *has = 0; Ref x; memset(&x, 0, sizeof x); if (!HW || !kn || kn > 1000) return x;
    char key[1001]; memcpy(key, kv, kn); key[kn] = 0;
    const lp_list *typed=lp_highway_list(HW,list);
    const char *space=typed ? typed->name : list; uint32_t cursor=0;
    const lp_tier0_record *rec=lp_highway_resolve_next(HW,space,key,&cursor); if (!rec) return x;
    if (lp_highway_resolve_next(HW,space,key,&cursor)) { *has=-1; return x; }
    x.id = rec->id; memcpy(x.c.m, rec->m, 32); x.tier = (uint8_t)rec->pad; *has = 1; return x;
}
void ctx_open(int threads){
    if (!HW) HW = lp_highway_map(NULL);                                    /* the types' mask bits, when the highway is there */
    CTX = malloc(sizeof(Ctx *) * (size_t)threads);
    for (int i = 0; i < threads; i++) { CTX[i] = lp_text_new(T0); if (!CTX[i]) { fprintf(stderr, "cannot open ICU's break iterators\n"); exit(1); } }
}
typedef struct { lp_id *out; size_t cap, count; } TextOccurrences;
static void text_occurrence(void *sink, size_t offset, size_t length, const lp_ref *value){
    TextOccurrences *parts = sink; (void)offset; (void)length;
    if (parts->count < parts->cap) parts->out[parts->count] = value->id;
    parts->count++;
}
Ref text_visit(Ctx *c, const uint8_t *s, size_t n, lp_text_segment_fn visit, void *sink){
    /* Native owns the canonical UAX #29 tree. A worker or byte-window boundary
     * must never introduce a second text decomposition or change its ID. */
    Ref r = lp_text_decompose_segments(c, s, n, compose_sink, NULL, visit, sink);
    r.said = 0;
    static const lp_id absent = {{0}};
    if (n && lp_id_eq(&r.id,&absent)) { input_error_prefix(); fputs("invalid scalar content has no canonical text entity\n",stderr); exit(1); }
    return r;
}
Ref text_occurrences(Ctx *c, const uint8_t *s, size_t n, lp_id *out, size_t cap, size_t *count){
    TextOccurrences parts = { out, cap, 0 };
    Ref r = text_visit(c, s, n, count ? text_occurrence : NULL, &parts);
    if (count) *count = parts.count;
    return r;
}
Ref text_ref(Ctx *c, const uint8_t *s, size_t n){
    return text_occurrences(c, s, n, NULL, 0, NULL);
}

static uint64_t nodes_before, hits_before;
static uint64_t seen_sum(int forget){
    uint64_t n = 0; pthread_mutex_lock(&seen_mu);
    for (Seen *c = seen_all; c; c = c->next) { n += forget == 2 ? c->added : c->hits; if (forget == 1) c->hits = 0; if (forget == 3) c->added = 0; }
    pthread_mutex_unlock(&seen_mu); return n;
}
uint64_t table_count(void){ return seen_sum(2); }
uint64_t table_resident_bytes(void){
    NodeTable *tbl=active_table();
    return (tbl->smask + 1) * sizeof *tbl->slot + table_end() * sizeof *NODE
        + __atomic_load_n(&tbl->vtx_top, __ATOMIC_ACQUIRE) * sizeof *VTX;
}
void strings_forget(void);
/* Emptied between batches: the pages handed back are zero when touched again, so the slots are empty and the nodes'
 * live marks clear without a pass over them. */
static TableImage spare;
static void discard_image(const TableImage *image){
    os_discard(image->slots,(image->mask+1)*sizeof *image->slots);
    os_discard(image->nodes,image->node_count*sizeof *image->nodes);
    os_discard(image->vertices,image->vertex_count*sizeof *image->vertices);
}
void table_release_image(TableImage *image){
    discard_image(image);
    if(image->independent)file_spare=*image;
    else spare=*image;
    *image=(TableImage){0};
}
void table_handoff(TableImage *image){
    NodeTable *tbl=active_table();
    __atomic_store_n(&tbl->mask_error,0,__ATOMIC_RELEASE);
    if(file_table){
        nodes_before+=file_seen->added; hits_before+=file_seen->hits;
    }else{
        strings_forget();
        nodes_before += seen_sum(2); seen_sum(3); hits_before += seen_sum(0); seen_sum(1);
    }
    uint64_t nv=__atomic_load_n(&tbl->vtx_top,__ATOMIC_ACQUIRE);
    TableImage old={NODE,VTX,tbl->slot,tbl->smask,table_end(),nv<tbl->vtx_cap?nv:tbl->vtx_cap,0};
    if(image && file_table){
        if(!file_spare.nodes){fputs("file publication slot not released\n",stderr);exit(1);}
        old.independent=1;
        *image=old;
        NODE=file_spare.nodes; VTX=file_spare.vertices;
        file_table->area[file_table->side]=file_table->slot=file_spare.slots;
        file_spare=(TableImage){0};
    }else if(image){
        if(!spare.nodes){
            spare.nodes=reserve(SLOTS_MAX*sizeof(Node));
            spare.vertices=reserve(tbl->vtx_cap*sizeof(Vtx));
            spare.slots=reserve(SLOTS_MAX*sizeof *tbl->slot);
        }
        *image=old;
        NODE=spare.nodes; VTX=spare.vertices;
        tbl->area[tbl->side]=tbl->slot=spare.slots;
        spare=(TableImage){0};
    }else discard_image(&old);
    tbl->node_top=tbl->vtx_top=0;
    if(!file_table)__atomic_fetch_add(&epoch,1,__ATOMIC_RELEASE);
}
void table_reset(void){ table_handoff(NULL); }
uint64_t table_total(void){ return nodes_before + table_count(); }
uint64_t table_hits(void){ return hits_before + seen_sum(0); }
/* The active node table and immutable caches own canonical reference geometry. */
Ref ref_of_id(const lp_id *id, int *ok){return table_image_ref(NULL,id,ok);}
Ref table_image_ref(const TableImage *image,const lp_id *id,int *ok){
    Ref r; memset(&r, 0, sizeof r); *ok = 1;
    Node *x = table_image_find(image,id); if (x) { r.id = *id; memcpy(r.c.m, x->m, 32); r.tier = x->tier; return r; }
    int64_t cp = lp_tier0_codepoint(T0, id); if (cp >= 0) return atom((uint32_t)cp);
    const lp_tier0_record *cached=lp_highway_find(HW,id);
    if (cached) { r.id=*id; memcpy(r.c.m,cached->m,sizeof r.c.m); r.tier=(uint8_t)cached->pad; return r; }
    if (chess_cache_ref(id, &r)) return r;                                 /* chess vocabulary the table never composed */
    *ok = 0; r.id = *id; return r;
}
