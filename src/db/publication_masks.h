#pragma once
#include "laplace/highway.h"
#include <string.h>

/* Resolve carrier descriptors once per publication window. Keep entity
 * and occurrence coverage independent even where their slot IDs agree. */
typedef struct {
    const lp_highway *highway;
    lp_mask256 entity, path, enums;
    lp_mask claim_flags;
} PublicationMasks;

static inline PublicationMasks publication_masks(const lp_highway *hw){
    PublicationMasks p={.highway=hw};
    if (!hw) return p;
    for (size_t i=0;i<hw->nbanks;i++){
        const lp_bank *b=hw->bank+i;
        uint32_t w=lp_bank_word(b);
        if (w>=LP_MASK256_WORDS) continue;
        uint64_t field=lp_bank_word_field(b);
        if (!strcmp(b->carrier,"entity")) p.entity.w[w]|=field;
        if (!strcmp(b->carrier,"physicality") || !strcmp(b->carrier,"occurrence"))
            p.path.w[w]|=field;
        if (!b->flags) p.enums.w[w]|=field;
        if (!w && b->flags && !strcmp(b->name,"upos")) p.claim_flags=field;
    }
    return p;
}

/* Bit inclusion suffices for flags. For enum slot+1, 011 includes 001
 * as bits but is a different value. Defer the uncommon ambiguous case
 * to the same field-aware merge used by PostgreSQL. */
static inline bool publication_covers(const PublicationMasks *p,
        lp_mask entity, const lp_mask256 *path, lp_mask want_entity, const lp_mask256 *want_path){
    if ((entity & want_entity)!=want_entity) return false;
    bool check_path=false;
    for (unsigned w=0;w<LP_MASK256_WORDS;w++){
        uint64_t have=path->w[w], want=want_path->w[w], enums=p->enums.w[w];
        if ((have & want)!=want) return false;
        if ((want & enums) && ((have ^ want) & enums)) check_path=true;
    }
    lp_mask merged;
    lp_mask256 merged_path;
    if ((want_entity & p->enums.w[0]) && ((entity ^ want_entity) & p->enums.w[0]) &&
        !lp_mask_merge(p->highway,entity,want_entity,&merged)) return false;
    return !check_path || lp_mask256_merge(p->highway,path,want_path,&merged_path);
}
