/* Read the visible occurrences of an already prefetched path as handles. */
#include "handle_path.h"
#include <unicode/uchar.h>

int lp_handle_digit(const lp_id *id){
    int32_t cp=lp_tier0_codepoint(T0,id);
    return cp<0 ? -1 : u_charDigitValue((UChar32)cp);
}

bool lp_handle_alpha(const lp_id *id){
    int32_t cp=lp_tier0_codepoint(T0,id);
    if(cp<0)return false;
    const lp_layout *flags=lp_flags_map(NULL);
    const lp_field *alpha=flags ? lp_flags_field(flags,"Alphabetic") : NULL;
    return alpha && lp_flags_get(flags,(uint32_t)cp,alpha);
}

bool lp_handle_scalars(Reader *rd,const lp_id *root,size_t capacity,Ids *out){
    out->n=0;
    lp_vec(lp_realize_child) stack={0};
    lp_push(&stack,((lp_realize_child){*root,1,0}));
    lp_idmap *active=lp_idmap_sized(sizeof(bool));
    bool complete=false;
    while(stack.n){
        lp_realize_child node=stack.v[--stack.n];
        if(!node.run){
            bool *ancestor=lp_idmap_lookup(active,&node.id);
            *ancestor=false;
            continue;
        }
        if(lp_tier0_codepoint(T0,&node.id)>=0){
            if(node.run>capacity-out->n || node.run>SIZE_MAX/sizeof(lp_id)-out->n)goto done;
            for(uint32_t i=0;i<node.run;i++)lp_push(out,node.id);
            continue;
        }
        const lp_realize_child *child;
        size_t n;
        if(!reader_cached_children(rd,&node.id,&child,&n) || !n)goto done;
        bool fresh;
        bool *ancestor=lp_idmap_get(active,&node.id,&fresh);
        if(!fresh && *ancestor)goto done;
        *ancestor=true;
        /* A run repeats the entire subtree. Close before reentering. */
        if(node.run>1){node.run--;lp_push(&stack,node);}
        lp_push(&stack,((lp_realize_child){node.id,0,0}));
        for(size_t j=n;j-->0;){
            if(!reader_part_visible(child+j))continue;
            if(!child[j].run)goto done;
            lp_push(&stack,child[j]);
        }
    }
    complete=out->n!=0;
done:
    if(!complete)out->n=0;
    lp_idmap_free(active);
    lp_vec_free(&stack);
    return complete;
}
