/* Form alternatives are additional identities. Only the exact input can
 * supply the root, including the original layout and nested compositions. */
#include "engine_abi.h"
#include "program_internal.h"
#include <unicode/ucasemap.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int collect_spelling(Ctx *ctx,const uint8_t *s,size_t len,lp_idmap *members,lp_id *id){
    PromptSegments segments={0};
    PromptParents parents={0};
    Ref root={0};
    int ok=lp_program_text_parts(ctx,s,len,0,&root,&segments,&parents);
    if(ok){
        *id=root.id;
        for(size_t i=0;i<segments.n;i++){
            const PromptSegment *part=segments.v+i;
            if(lp_program_content_id(&part->id))lp_idmap_put(members,&part->id,NULL);
        }
        for(size_t i=0;i<parents.n;i++)lp_idmap_put(members,&parents.v[i].id,NULL);
    }
    lp_vec_free(&segments);
    lp_vec_free(&parents);
    return ok;
}

static int32_t spelling(UCaseMap *map,int mode,char *dst,int32_t size,
                        const char *s,int32_t len,UErrorCode *error){
    if(mode==0)return ucasemap_utf8ToLower(map,dst,size,s,len,error);
    if(mode==1)return ucasemap_utf8ToUpper(map,dst,size,s,len,error);
    return ucasemap_utf8ToTitle(map,dst,size,s,len,error);
}

void lp_engine_name_keys_free(LpEngineNameKeys *keys){
    if(!keys)return;
    free(keys->variants);
    free(keys->members);
    *keys=(LpEngineNameKeys){0};
}

static int copy_keys(const lp_idmap *map,lp_id **keys,int32_t *count){
    size_t n=lp_idmap_count(map);
    if(!n)return 1;
    if(n>INT_MAX)return 0;
    *keys=calloc(n,sizeof **keys);
    if(!*keys)return 0;
    memcpy(*keys,lp_idmap_keys(map),n*sizeof **keys);
    *count=(int32_t)n;
    return 1;
}

int32_t lp_engine_name_keys(const uint8_t *s,size_t bytes,int32_t discover,
                            LpEngineNameKeys *out,char *error,size_t capacity){
    if(!out || !error || capacity<2)return 2;
    *out=(LpEngineNameKeys){0}; *error=0;
    if(!s || !bytes || bytes>INT32_MAX || (discover!=0 && discover!=1)){
        snprintf(error,capacity,"Invalid name input");
        return 2;
    }
    for(size_t pos=0;pos<bytes;){
        uint32_t cp;
        if(!lp_utf8_next(s,bytes,&pos,&cp) || (cp>=0xd800 && cp<=0xdfff)){
            snprintf(error,capacity,"Name must be valid UTF-8");
            return 2;
        }
    }
    if(bytes==32){
        char hex[33];
        memcpy(hex,s,bytes); hex[32]=0;
        if(!memchr(s,0,bytes) && lp_id_unhex(hex,&out->root))return 0;
    }
    tier0_open(NULL);
    Ctx *ctx=lp_text_new(T0);
    lp_idmap *members=lp_idmap_new(),*variants=lp_idmap_new();
    int ok=collect_spelling(ctx,s,bytes,members,&out->root);
    if(ok && discover){
        UErrorCode status=U_ZERO_ERROR;
        UCaseMap *map=ucasemap_open("",0,&status);
        if(!map || U_FAILURE(status))ok=0;
        for(int mode=0;ok && mode<3;mode++){
            status=U_ZERO_ERROR;
            int32_t len=spelling(map,mode,NULL,0,(const char *)s,(int32_t)bytes,&status);
            if(len<=0 || len==INT32_MAX || (status!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status))){
                ok=0; break;
            }
            char *buf=malloc((size_t)len+1);
            if(!buf){ok=0;break;}
            status=U_ZERO_ERROR;
            int32_t written=spelling(map,mode,buf,len+1,(const char *)s,(int32_t)bytes,&status);
            if(written!=len || U_FAILURE(status))ok=0;
            else if(bytes!=(size_t)len || memcmp(buf,s,bytes)){
                lp_id alternate;
                ok=collect_spelling(ctx,(const uint8_t *)buf,(size_t)len,members,&alternate);
                if(ok && !lp_id_eq(&alternate,&out->root))lp_idmap_put(variants,&alternate,NULL);
            }
            free(buf);
        }
        if(map)ucasemap_close(map);
    }
    if(ok)ok=copy_keys(members,&out->members,&out->nmembers) &&
             copy_keys(variants,&out->variants,&out->nvariants);
    lp_idmap_free(members);
    lp_idmap_free(variants);
    lp_text_free(ctx);
    if(!ok){
        lp_engine_name_keys_free(out);
        snprintf(error,capacity,"Cannot resolve name input and its Unicode spellings");
        return 1;
    }
    return 0;
}
