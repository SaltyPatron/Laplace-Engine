/* Run only against an installed, populated substrate. No fixture admission.
 * A fixed seed and session make every request an independent replay. */
#include "engine_abi.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

static bool same_id(const lp_id &a,const lp_id &b){return !memcmp(&a,&b,sizeof a);}
static bool same(const LpEngineTurnResponse &a,const LpEngineTurnResponse &b){
    if(a.status_code || b.status_code || a.work.truncated || b.work.truncated ||
       !same_id(a.firmware_id,b.firmware_id) || !same_id(a.program_id,b.program_id) ||
       !same_id(a.prompt_id,b.prompt_id) || !same_id(a.decision_id,b.decision_id) ||
       !same_id(a.response_id,b.response_id) || !same_id(a.turn_id,b.turn_id) ||
       a.text_len!=b.text_len || (a.text_len && memcmp(a.text,b.text,a.text_len)) ||
       strcmp(a.disposition,b.disposition) || a.ordinal!=b.ordinal || a.turns_before!=b.turns_before ||
       a.mean_confidence!=b.mean_confidence || a.top_salience!=b.top_salience ||
       a.nshares!=b.nshares || a.nsteps!=b.nsteps)return false;
    for(unsigned i=0;i<a.nshares;i++){
        const auto &x=a.shares[i],&y=b.shares[i];
        if(!same_id(x.witness,y.witness) || x.trust!=y.trust || x.games!=y.games ||
           x.share_bp!=y.share_bp || x.fisher_info!=y.fisher_info)return false;
    }
    for(unsigned i=0;i<a.nsteps;i++){
        const auto &x=a.steps[i],&y=b.steps[i];
        if(x.step!=y.step || x.continuity!=y.continuity || !same_id(x.entity_id,y.entity_id) ||
           x.grounds!=y.grounds || x.confidence!=y.confidence || strcmp(x.kind,y.kind) ||
           x.text_len!=y.text_len || (x.text_len && memcmp(x.text,y.text,x.text_len)))return false;
    }
    return true;
}

int main(int argc,char **argv){
    if(argc!=3 || !getenv("LAPLACE_CONNINFO") || !getenv("LAPLACE_FIRMWARE")){
        fprintf(stderr,"Usage: live_pool <prompt> <expected substring or empty for abstention> with LAPLACE_CONNINFO and LAPLACE_FIRMWARE\n");
        return 2;
    }
    char error[512]={};
    auto *h=lp_engine_init(getenv("LAPLACE_CONNINFO"),error,sizeof error);
    if(!h){fprintf(stderr,"%s\n",error);return 2;}
    LpEngineTurnRequest req{};
    req.prompt=argv[1];req.model_name="program";req.seed=1;req.read_only=1;
    req.session="astra-pool-readback";req.firmware_path=getenv("LAPLACE_FIRMWARE");
    LpEngineTurnResponse reference{};
    int rc=lp_engine_turn(h,&req,&reference);
    bool ok=!rc && same(reference,reference) && (*argv[2] ?
        (reference.text && strstr(reference.text,argv[2])) :
        (!reference.text_len && strstr(reference.disposition,"abstained:")));
    printf("reference rc=%d probes=%llu rows=%llu text=%.*s disposition=%s error=%s\n",
        rc,(unsigned long long)reference.work.db_probes,(unsigned long long)reference.work.rows_scanned,
        (int)reference.text_len,reference.text?reference.text:"",reference.disposition,reference.error);
    fflush(stdout);
    LpEnginePoolStatus before{};
    if(lp_engine_pool_status(h,&before))ok=false;
    for(unsigned n:{1u,4u,16u}){
        if(!ok)break;
        std::vector<LpEngineTurnResponse> rows(n);
        std::vector<int> codes(n,-1);
        std::vector<std::thread> group;
        std::atomic<unsigned> ready{0};
        for(unsigned i=0;i<n;i++)group.emplace_back([&,i]{
            ++ready;
            while(ready.load()<n)std::this_thread::yield();
            codes[i]=lp_engine_turn(h,&req,&rows[i]);
        });
        for(auto &t:group)t.join();
        unsigned matches=0;
        for(unsigned i=0;i<n;i++){
            if(!codes[i] && same(reference,rows[i]))++matches;
            else fprintf(stderr,"width=%u worker=%u code=%d error=%s disposition=%s\n",
                         n,i,codes[i],rows[i].error,rows[i].disposition);
            lp_engine_turn_response_free(&rows[i]);
        }
        LpEnginePoolStatus status{};
        rc=lp_engine_pool_status(h,&status);
        printf("width=%u identical=%u capacity=%u peak=%u active=%u waiting=%u leases=%llu\n",
               n,matches,status.capacity,status.peak,status.active,status.waiting,(unsigned long long)status.leases);
        auto hits=status.path_hits-before.path_hits, misses=status.path_misses-before.path_misses;
        printf("warm path_batches=%llu/%llu salience_hits=%llu registry_hits=%llu bytes=%llu\n",
               (unsigned long long)hits,(unsigned long long)(hits+misses),
               (unsigned long long)(status.salience_hits-before.salience_hits),
               (unsigned long long)(status.registry_hits-before.registry_hits),
               (unsigned long long)status.cache_bytes);
        fflush(stdout);
        ok=!rc && matches==n && status.capacity && status.peak==(n<status.capacity?n:status.capacity)
            && !status.active && !status.waiting;
        if(n==16 && before.path_misses)ok=ok && hits>0 && hits>=9*misses;
    }
    lp_engine_turn_response_free(&reference);
    lp_engine_free(h);
    return ok?0:1;
}
