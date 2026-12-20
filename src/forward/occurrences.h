#ifndef LAPLACE_FORWARD_OCCURRENCES_H
#define LAPLACE_FORWARD_OCCURRENCES_H

#include <stdint.h>

/* Bits is a value. Candidates, snapshots of open obligations and saved
 * proofs copy it by assignment. The two inline words are an optimization.
 * Additional nonzero words live in a persistent, compressed binary trie
 * owned by this turn. Sharing subtrees cannot mutate an earlier proof. */
typedef struct OccNode OccNode;
typedef struct OccPool OccPool;
typedef struct { uint64_t w[2]; const OccNode *more; } Bits;
typedef enum { OCC_UNION, OCC_INTERSECTION, OCC_DIFFERENCE } OccOperation;

OccPool *occ_pool_new(void);
void occ_pool_free(OccPool *pool);
uint64_t occ_lookup(const OccNode *node, unsigned word);
const OccNode *occ_replace(OccPool *pool, const OccNode *node, unsigned word, uint64_t value);
const OccNode *occ_combine(OccPool *pool, const OccNode *a, const OccNode *b, OccOperation op);
int occ_overlap(const OccNode *a, const OccNode *b);
int occ_same(const OccNode *a, const OccNode *b);

static inline uint64_t bit_word(const Bits *b, unsigned word){
    return word < 2 ? b->w[word] : (b->more ? occ_lookup(b->more, word) : 0);
}
static inline int bit_any(const Bits *b){
    return b->w[0] || b->w[1] || b->more;
}
static inline int bit_test(const Bits *b, int i){
    return i >= 0 && (bit_word(b, (unsigned)i >> 6) & (UINT64_C(1) << (i & 63))) != 0;
}
static inline void bit_write(OccPool *pool, Bits *b, unsigned word, uint64_t value){
    if (word < 2) b->w[word] = value;
    else if (value || b->more) b->more = occ_replace(pool, b->more, word, value);
}
static inline void bit_set(OccPool *pool, Bits *b, int i){
    if (i < 0) return;
    unsigned word = (unsigned)i >> 6;
    bit_write(pool, b, word, bit_word(b, word) | (UINT64_C(1) << (i & 63)));
}
static inline int bit_count_and(const Bits *a, const Bits *b){
    return __builtin_popcountll(a->w[0] & b->w[0]) + __builtin_popcountll(a->w[1] & b->w[1])
         + (a->more && b->more ? occ_overlap(a->more, b->more) : 0);
}
static inline int bit_equal(const Bits *a, const Bits *b){
    return a->w[0]==b->w[0] && a->w[1]==b->w[1] && occ_same(a->more,b->more);
}
static inline void bit_union(OccPool *pool, Bits *a, const Bits *b){
    a->w[0] |= b->w[0]; a->w[1] |= b->w[1];
    if (b->more) a->more = occ_combine(pool, a->more, b->more, OCC_UNION);
}
static inline void bit_intersect(OccPool *pool, Bits *a, const Bits *b){
    a->w[0] &= b->w[0]; a->w[1] &= b->w[1];
    if (a->more) a->more = occ_combine(pool, a->more, b->more, OCC_INTERSECTION);
}
static inline void bit_clear(OccPool *pool, Bits *a, const Bits *b){
    a->w[0] &= ~b->w[0]; a->w[1] &= ~b->w[1];
    if (a->more && b->more) a->more = occ_combine(pool, a->more, b->more, OCC_DIFFERENCE);
}
#endif
