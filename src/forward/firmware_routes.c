/* Compile the pull image's continuation selectors once on the client.
 * Each section is a projection (selector, firmware) -> selector. Typed
 * sections retain the subject domain and the logical axis ordinal. */
#include "query.h"
#include "laplace/perfcache.h"
#include <stdio.h>
#include <string.h>

typedef struct { lp_section desc; lp_idmap *ids; } RouteSet;

static lp_idmap *section(RouteSet *sets, size_t *n, const char *name)
{
    for (size_t i=0;i<*n;i++)
        if (!strcmp(sets[i].desc.name,name)) return sets[i].ids;
    RouteSet *set=&sets[(*n)++];
    strcpy(set->desc.name,name);
    set->desc.kind=LP_PERFCACHE_PAIRS;
    return set->ids=lp_idmap_new();
}

static int compare_pair(const void *a,const void *b) { return memcmp(a,b,sizeof(lp_id)); }

int firmware_routes(const Firmware *fw, const char *path)
{
    const lp_highway *hw=lp_highway_map(NULL);
    if (!hw || !fw->id.ready) { fputs("routes require resolved firmware and highway\n",stderr); return 1; }
    RouteSet sets[FW_PROP_NAMES/2+11]={0};
    size_t n=0;
    lp_idmap *local=section(sets,&n,"local");
    lp_idmap *only=section(sets,&n,"only");
    lp_idmap *internal=section(sets,&n,"internal");
    lp_idmap *refused=section(sets,&n,"refused");
    lp_idmap *riv_prom=section(sets,&n,"riv_prom");
    lp_idmap *riv_excl=section(sets,&n,"riv_excl");
    lp_idmap *tax_eq=section(sets,&n,"tax_eq");
    lp_idmap *tax_ant=section(sets,&n,"tax_ant");
    lp_idmap *tax_isa=section(sets,&n,"tax_isa");
    lp_idmap *tax_sub=section(sets,&n,"tax_sub");
    for (int i=0;i<fw->nrefuse_predicate;i++) lp_idmap_put(refused,&fw->id.refuse[i],NULL);
    for (int i=0;i<fw->nlateral_relation;i++) lp_idmap_put(local,&fw->id.lateral[i],NULL);
    for (int i=0;i<fw->nonly_predicate;i++) lp_idmap_put(only,&fw->id.only[i],NULL);
    for (int i=0;i<fw->nrivalry_prominence;i++) lp_idmap_put(riv_prom,&fw->id.rivalry_prominence[i],NULL);
    for (int i=0;i<fw->nrivalry_exclusive;i++) lp_idmap_put(riv_excl,&fw->id.rivalry_exclusive[i],NULL);
    for (int i=0;i<fw->ntaxonomic_equiv;i++) lp_idmap_put(tax_eq,&fw->id.taxonomic_equiv[i],NULL);
    for (int i=0;i<fw->nnegate_relation;i++) lp_idmap_put(tax_ant,&fw->id.negate_relation[i],NULL);
    for (int i=0;i<fw->ntaxonomic_isa;i++) lp_idmap_put(tax_isa,&fw->id.taxonomic_isa[i],NULL);
    for (int i=0;i<fw->ntaxonomic_sub;i++) lp_idmap_put(tax_sub,&fw->id.taxonomic_sub[i],NULL);
    for (int i=0;i<fw->ninternal_bank;i++) {
        const lp_bank *bank=lp_highway_bank(hw,fw->internal_bank[i]);
        if (!bank) goto invalid;
        for (uint32_t j=0;j<bank->list->count;j++)
            lp_idmap_put(internal,&lp_highway_at(hw,bank->list,j)->id,NULL);
    }
    for (int i=0;i<fw->nproperty/2;i++) {
        const lp_list *axis=fw->slot[i].axis;
        const char *domain=fw->slot[i].any_subject ? "*" : fw->slot[i].subjects->name;
        char key[sizeof(sets[0].desc.name)];
        int len=snprintf(key,sizeof key,"%c/%zu/%s",axis?'a':fw->slot[i].binary?'b':'p',
                         fw->slot[i].position,domain);
        if (len<0 || (size_t)len>=sizeof key) goto invalid;
        lp_idmap *ids=section(sets,&n,key);
        if (!axis) lp_idmap_put(ids,&fw->slot[i].predicate,NULL);
        else for (uint32_t j=0;j<axis->count;j++)
            lp_idmap_put(ids,&lp_highway_at(hw,axis,j)->id,NULL);
    }

    /* Deduplicate firmware relation weights (later declarations override earlier ones). */
    lp_idmap *wmap=lp_idmap_sized(sizeof(uint32_t));
    for (int i=0;i<fw->nweigh;i++) {
        double raw = fw->weigh[i] < 0.0 ? 0.0 : (fw->weigh[i] > 1.0 ? 1.0 : fw->weigh[i]);
        uint32_t bp = (uint32_t)(raw * 10000.0 + 0.5);
        *(uint32_t *)lp_idmap_get(wmap,&fw->id.weigh[i],NULL) = bp;
    }

    lp_section sections[FW_PROP_NAMES/2+13]={0};
    size_t count=1+lp_idmap_count(wmap);
    for (size_t k=0;k<n;k++) count+=lp_idmap_count(sets[k].ids);
    lp_pair *pairs=lp_alloc(count*sizeof(*pairs));
    size_t at=0;
    for (size_t k=0;k<n;k++) {
        sections[k]=sets[k].desc;
        size_t start=at;
        for (size_t j=0;j<lp_idmap_count(sets[k].ids);j++) {
            lp_id id=*lp_idmap_key(sets[k].ids,j);
            pairs[at++]=(lp_pair){id,fw->id.image_id,id};
        }
        sections[k].count=(uint32_t)(at-start);
        lp_sort(pairs+start,at-start,sizeof(lp_pair),compare_pair);
        lp_idmap_free(sets[k].ids);
    }
    sections[n]=(lp_section){"weights",LP_PERFCACHE_PAIRS,0,0,0};
    {
        size_t start=at;
        for (size_t j=0;j<lp_idmap_count(wmap);j++) {
            lp_id id=*lp_idmap_key(wmap,j);
            uint32_t bp=*(const uint32_t *)lp_idmap_at(wmap,j);
            lp_id payload={{0}};
            payload.b[0]=(uint8_t)(bp & 0xFFu);
            payload.b[1]=(uint8_t)((bp >> 8) & 0xFFu);
            payload.b[2]=(uint8_t)((bp >> 16) & 0xFFu);
            payload.b[3]=(uint8_t)((bp >> 24) & 0xFFu);
            pairs[at++]=(lp_pair){id,fw->id.image_id,payload};
        }
        sections[n].count=(uint32_t)(at-start);
        lp_sort(pairs+start,at-start,sizeof(lp_pair),compare_pair);
        lp_idmap_free(wmap);
    }
    n++;
    uint8_t depends[32],fingerprint[32];
    lp_tier0_fingerprint(T0,depends);
    lp_highway_fingerprint(hw,fingerprint);
    sections[n]=(lp_section){"binding",LP_PERFCACHE_PAIRS,0,1,0};
    memcpy(pairs[at].a.b,fingerprint,16);
    memcpy(pairs[at].b.b,fingerprint+16,16);
    pairs[at].c=fw->id.image_id;
    bool ok=lp_perfcache_write(path,"pull-routes-v2",depends,sections,n+1,NULL,0,pairs,count,NULL);
    lp_free(pairs);
    if (!ok) perror(path);
    return ok?0:1;
invalid:
    for (size_t k=0;k<n;k++) lp_idmap_free(sets[k].ids);
    fputs("cannot encode firmware route selector\n",stderr);
    return 1;
}
