#include "program_internal.h"

/* A leaf identifies one 64-position word. A branch splits on the highest
 * differing bit of its keys. Recursion depth is bounded by the width of
 * an index, independent of message length or the number of set bits. */
struct OccNode {
    unsigned key, split;
    union { uint64_t value; const OccNode *child[2]; };
};
typedef struct OccBlock {
    struct OccBlock *older;
    size_t used;
    OccNode nodes[4096 / sizeof(OccNode)];
} OccBlock;
struct OccPool { OccBlock *head; };

OccPool *occ_pool_new(void){ return lp_zalloc(sizeof(OccPool)); }
void occ_pool_free(OccPool *pool){
    if (!pool) return;
    while (pool->head) {
        OccBlock *block = pool->head;
        pool->head = block->older;
        lp_free(block);
    }
    lp_free(pool);
}

/* Column storage follows the full ordered decomposition. */
void lp_program_positions(State *st, int count){
    size_t n = count ? (size_t)count : 1;
    st->nocc = count;
    st->pool = occ_pool_new();
    st->occ = lp_zalloc(n * sizeof *st->occ);
    st->role = lp_zalloc(n * sizeof *st->role);
    st->composed = lp_zalloc(n * sizeof *st->composed);
    st->polarity = lp_zalloc(n * sizeof *st->polarity);
    st->role_read = lp_zalloc(n * sizeof *st->role_read);
    st->role_claim = lp_zalloc(n * sizeof *st->role_claim);
    st->role_arc = lp_zalloc(n * sizeof *st->role_arc);
    st->role_confidence = lp_zalloc(n * sizeof *st->role_confidence);
    st->role_lower = lp_zalloc(n * sizeof *st->role_lower);
    st->role_tied = lp_zalloc(n * sizeof *st->role_tied);
    st->role_upper = lp_zalloc(n * sizeof *st->role_upper);
    st->possible_weight = lp_zalloc(n * sizeof *st->possible_weight);
    st->df = lp_zalloc(n * sizeof *st->df);
    st->ctx = lp_zalloc(n * sizeof *st->ctx);
    st->ctx_n = lp_zalloc(n * sizeof *st->ctx_n);
    st->ctx_hub = lp_zalloc(n * sizeof *st->ctx_hub);
    st->salience = lp_zalloc(n * sizeof *st->salience);
    st->info_bits = lp_zalloc(n * sizeof *st->info_bits);
    st->occ_off = lp_zalloc(n * sizeof *st->occ_off);
    st->occ_len = lp_zalloc(n * sizeof *st->occ_len);
    st->sentence = lp_zalloc(n * sizeof *st->sentence);
    st->occ_tier = lp_zalloc(n * sizeof *st->occ_tier);
    st->df_exact = lp_zalloc(n * sizeof *st->df_exact);
    st->occ_lower = lp_zalloc(n * sizeof *st->occ_lower);
    st->has_occ_lower = lp_zalloc(n * sizeof *st->has_occ_lower);
    st->occ_interrogative = lp_zalloc(n * sizeof *st->occ_interrogative);
    st->occ_mask = lp_zalloc(n * sizeof *st->occ_mask);
    st->has_occ_mask = lp_zalloc(n * sizeof *st->has_occ_mask);
    st->oov_occ = lp_zalloc(n * sizeof *st->oov_occ);
}

static void record_segment(void *sink, size_t offset, size_t length, const lp_ref *value){
    PromptSegments *parts = sink;
    lp_push(parts, ((PromptSegment){value->id,offset,length,value->tier,0}));
}

/* Earlier messages are read operands. Keep their children private during
 * decomposition so they cannot enter the current observation's write set. */
typedef struct { size_t first; uint32_t count; uint8_t tier; } Children;
typedef struct { lp_idmap *nodes; Ids children; } MessageTree;

static lp_ref message_node(void *ctx,const lp_ref *children,uint32_t n,uint8_t tier){
    MessageTree *tree=ctx;
    lp_ref parent=lp_ref_compose(children,n,tier);
    bool fresh;
    Children *links=lp_idmap_get(tree->nodes,&parent.id,&fresh);
    if (fresh) {
        *links=(Children){tree->children.n,n,tier};
        lp_vec_reserve(&tree->children,tree->children.n+n);
        for (uint32_t i=0;i<n;i++) tree->children.v[tree->children.n++]=children[i].id;
    }
    return parent;
}

/* Walk only the tree above the UAX segments. Native has already recorded
 * the exact children, including collapsed singletons and packed runs.
 * A paragraph ID cannot be reconstructed by hashing its words flat. */
static int index_parents(const MessageTree *tree,const PromptSegments *parts,PromptParents *parents,
                         lp_id id,int begin){
    if ((size_t)begin>=parts->n) return -1;
    if (lp_id_eq(&id,&parts->v[begin].id)) return begin+1;
    const Children *links=tree->nodes ? lp_idmap_lookup(tree->nodes,&id) : NULL;
    const Node *node=tree->nodes ? NULL : table_find(&id);
    if (!links && !node) return -1;
    uint32_t count=links ? links->count : node->nv;
    uint8_t tier=links ? links->tier : node->tier;
    int end=begin;
    for (uint32_t v=0;v<count;v++){
        const Vtx *vertex=node ? VTX+node->voff+v : NULL;
        lp_id child=vertex ? vertex->id : tree->children.v[links->first+v];
        uint32_t runs=vertex ? VRUN(vertex->m) : 1;
        for (uint32_t r=0;r<runs;r++){
            end=index_parents(tree,parts,parents,child,end);
            if (end<0) return -1;
        }
    }
    if (begin || (size_t)end!=parts->n)
        lp_push(parents,((PromptParent){id,begin,end,tier}));
    return end;
}

/* Sentence boundaries belong to the current ICU decomposition. Capture
 * them before another operation on the same text context overwrites them. */
int lp_program_text_parts(Ctx *ctx,const uint8_t *text,size_t bytes,int record,Ref *root,
                          PromptSegments *parts,PromptParents *parents){
    MessageTree tree={0};
    if (record) *root=text_visit(ctx,text,bytes,record_segment,parts);
    else {
        tree.nodes=lp_idmap_sized(sizeof(Children));
        *root=lp_text_decompose_segments(ctx,text,bytes,message_node,&tree,record_segment,parts);
    }
    int valid=parts->n<=INT_MAX && (parts->n<2 ||
        index_parents(&tree,parts,parents,root->id,0)==(int)parts->n);
    if (tree.nodes) lp_idmap_free(tree.nodes);
    lp_vec_free(&tree.children);
    if (!valid) return 0;
    size_t count=lp_text_sentence_ends(ctx,NULL,0);
    size_t *ends=count ? lp_alloc(count*sizeof *ends) : NULL;
    if (count) lp_text_sentence_ends(ctx,ends,count);
    size_t sentence=0;
    for (size_t i=0;i<parts->n;i++) {
        while (sentence<count && parts->v[i].offset>=ends[sentence]) sentence++;
        parts->v[i].sentence=(unsigned)sentence;
    }
    lp_free(ends);
    return 1;
}

size_t lp_program_decompose(State *st, Ctx *ctx, const uint8_t *text, size_t bytes, Ref *root){
    PromptSegments parts = {0};
    if (!lp_program_text_parts(ctx,text,bytes,1,root,&parts,&st->parents)) st->path_error=1;
    size_t n = parts.n;
    if (n <= INT_MAX) {
        lp_program_positions(st,(int)n);
        for (size_t i=0;i<n;i++) {
            const PromptSegment *p = parts.v+i;
            st->sentence[i] = p->sentence;
            st->occ[i] = p->id;
            st->occ_off[i] = p->offset;
            st->occ_len[i] = p->length;
            st->occ_tier[i] = p->tier;
        }
    }
    lp_vec_free(&parts);
    return n;
}
void lp_program_positions_free(State *st){
    lp_vec_free(&st->parents);
    lp_free(st->occ);
    lp_free(st->role);
    lp_free(st->composed);
    lp_free(st->polarity);
    lp_free(st->role_read);
    lp_free(st->role_claim);
    lp_free(st->role_arc);
    lp_free(st->role_confidence);
    lp_free(st->role_lower);
    lp_free(st->role_tied);
    lp_free(st->role_upper);
    lp_free(st->possible_weight);
    lp_free(st->df);
    lp_free(st->ctx);
    lp_free(st->ctx_n);
    lp_free(st->ctx_hub);
    lp_free(st->salience);
    lp_free(st->info_bits);
    lp_free(st->occ_off);
    lp_free(st->occ_len);
    lp_free(st->sentence);
    lp_free(st->occ_tier);
    lp_free(st->df_exact);
    lp_free(st->occ_lower);
    lp_free(st->has_occ_lower);
    lp_free(st->occ_interrogative);
    lp_free(st->occ_mask);
    lp_free(st->has_occ_mask);
    lp_free(st->oov_occ);
    occ_pool_free(st->pool);
}
static OccNode *reserve_node(OccPool *pool){
    OccBlock *block = pool->head;
    if (!block || block->used == sizeof block->nodes / sizeof *block->nodes) {
        block = lp_alloc(sizeof *block);
        block->older = pool->head;
        block->used = 0;
        pool->head = block;
    }
    return &block->nodes[block->used++];
}
static const OccNode *leaf(OccPool *pool, unsigned key, uint64_t value){
    if (!value) return NULL;
    OccNode *n = reserve_node(pool);
    *n = (OccNode){.key=key,.value=value};
    return n;
}
static const OccNode *branch(OccPool *pool, unsigned split, const OccNode *a, const OccNode *b){
    if (!a || !b) return a ? a : b;
    OccNode *n = reserve_node(pool);
    *n = (OccNode){.key=a->key,.split=split,.child={a,b}};
    return n;
}
static const OccNode *join(OccPool *pool, const OccNode *a, const OccNode *b){
    unsigned split = (UINT_MAX ^ (UINT_MAX >> 1)) >> __builtin_clz(a->key ^ b->key);
    return a->key < b->key ? branch(pool,split,a,b) : branch(pool,split,b,a);
}
static int contains_word(const OccNode *n, unsigned key){
    if (!n->split) return n->key == key;
    return (n->key ^ key) <= (n->split | (n->split - 1));
}
static const OccNode *replace_child(OccPool *pool, const OccNode *n, int side, const OccNode *subtree){
    if (n->child[side] == subtree) return n;
    return side ? branch(pool,n->split,n->child[0],subtree) : branch(pool,n->split,subtree,n->child[1]);
}
uint64_t occ_lookup(const OccNode *n, unsigned word){
    while (n->split) n = n->child[(word & n->split) != 0];
    return n->key == word ? n->value : 0;
}
const OccNode *occ_replace(OccPool *pool, const OccNode *n, unsigned word, uint64_t value){
    if (!n) return leaf(pool,word,value);
    if (!contains_word(n,word)) return value ? join(pool,n,leaf(pool,word,value)) : n;
    if (!n->split) return n->value == value ? n : leaf(pool,word,value);
    int side = (n->split & word) != 0;
    return replace_child(pool,n,side,occ_replace(pool,n->child[side],word,value));
}
const OccNode *occ_combine(OccPool *pool, const OccNode *a, const OccNode *b, OccOperation op){
    if (a == b) return op == OCC_DIFFERENCE ? NULL : a;
    if (!a) return op == OCC_UNION ? b : NULL;
    if (!b) return op == OCC_INTERSECTION ? NULL : a;
    const OccNode *outer = a->split >= b->split ? a : b;
    const OccNode *inner = outer == a ? b : a;
    if (!contains_word(outer,inner->key)) {
        if (op == OCC_UNION) return join(pool,a,b);
        return op == OCC_DIFFERENCE ? a : NULL;
    }
    if (a->split != b->split) {
        int side = (inner->key & outer->split) != 0;
        const OccNode *sub = outer == a ? occ_combine(pool,a->child[side],b,op)
                                        : occ_combine(pool,a,b->child[side],op);
        if (op == OCC_INTERSECTION || (op == OCC_DIFFERENCE && outer == b)) return sub;
        return replace_child(pool,outer,side,sub);
    }
    if (!a->split) {
        uint64_t value = op == OCC_UNION ? a->value | b->value :
                         op == OCC_INTERSECTION ? a->value & b->value : a->value & ~b->value;
        if (value == a->value) return a;
        if (value == b->value) return b;
        return leaf(pool,a->key,value);
    }
    const OccNode *left = occ_combine(pool,a->child[0],b->child[0],op);
    const OccNode *right = occ_combine(pool,a->child[1],b->child[1],op);
    if (left == a->child[0] && right == a->child[1]) return a;
    if (left == b->child[0] && right == b->child[1]) return b;
    return branch(pool,a->split,left,right);
}
int occ_overlap(const OccNode *a, const OccNode *b){
    if (a->split < b->split) return occ_overlap(b,a);
    if (!contains_word(a,b->key)) return 0;
    if (a->split > b->split) return occ_overlap(a->child[(b->key & a->split)!=0],b);
    if (!a->split) return __builtin_popcountll(a->value & b->value);
    return occ_overlap(a->child[0],b->child[0]) + occ_overlap(a->child[1],b->child[1]);
}
int occ_same(const OccNode *a, const OccNode *b){
    if (a==b) return 1;
    if (!a || !b || a->key!=b->key || a->split!=b->split) return 0;
    if (!a->split) return a->value == b->value;
    return occ_same(a->child[0],b->child[0]) && occ_same(a->child[1],b->child[1]);
}
