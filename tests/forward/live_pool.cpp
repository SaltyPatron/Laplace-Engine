/* Run only against an installed, populated substrate. No fixture admission.
 * A fixed seed and session make every request an independent replay. */
#include "engine_abi.h"
#include "laplace/os.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

/* Let the installed release and a build use the same caller without the
 * loader picking a sibling DLL from the test executable's directory. */
static struct {
    decltype(&lp_engine_init) init;
    decltype(&lp_engine_turn) turn;
    decltype(&lp_engine_turn_response_free) turn_response_free;
    decltype(&lp_engine_turn_cancelable) turn_cancelable;
    decltype(&lp_engine_pool_status) pool_status;
    decltype(&lp_engine_free) free;
} api;
static bool load_api(){
    const char *path=getenv("LAPLACE_ENGINE_ABI");
    if(!path || !*path)path=LP_POOL_BUILD_ABI;
    printf("pool_library=%s\n",path);
    void *lib=os_dl_open(path);
    if(!lib){fprintf(stderr,"%s\n",os_dl_error());return false;}
    api.init=reinterpret_cast<decltype(api.init)>(os_dl_sym(lib,"lp_engine_init"));
    api.turn=reinterpret_cast<decltype(api.turn)>(os_dl_sym(lib,"lp_engine_turn"));
    api.turn_response_free=reinterpret_cast<decltype(api.turn_response_free)>(os_dl_sym(lib,"lp_engine_turn_response_free"));
    api.turn_cancelable=reinterpret_cast<decltype(api.turn_cancelable)>(os_dl_sym(lib,"lp_engine_turn_cancelable"));
    api.pool_status=reinterpret_cast<decltype(api.pool_status)>(os_dl_sym(lib,"lp_engine_pool_status"));
    api.free=reinterpret_cast<decltype(api.free)>(os_dl_sym(lib,"lp_engine_free"));
    return api.init && api.turn && api.turn_response_free && api.turn_cancelable && api.pool_status && api.free;
}
static bool bits(double a,double b){return !memcmp(&a,&b,sizeof a);}
static bool same_id(const lp_id &a,const lp_id &b){return !memcmp(&a,&b,sizeof a);}
static bool same(const LpEngineTurnResponse &a,const LpEngineTurnResponse &b){
    /* wall_us measures this invocation. Compare every deterministic field,
     * including signed zero, and only the owned bytes behind pointers. */
    if(a.ooda_verified!=b.ooda_verified || a.ooda_unverified!=b.ooda_unverified ||
       a.ooda_rounds_run!=b.ooda_rounds_run || !same_id(a.culprit_id,b.culprit_id) ||
       !bits(a.culprit_contrast,b.culprit_contrast) || strcmp(a.error,b.error) ||
       a.patched_len!=b.patched_len || (a.patched_len && memcmp(a.patched_code,b.patched_code,a.patched_len)))
        return false;
    if(a.work.db_probes!=b.work.db_probes || a.work.rows_scanned!=b.work.rows_scanned ||
       a.work.bytes_alloc!=b.work.bytes_alloc)
        fprintf(stderr,"expected/actual probes=%llu/%llu rows=%llu/%llu bytes=%llu/%llu\n",
                (unsigned long long)a.work.db_probes,(unsigned long long)b.work.db_probes,
                (unsigned long long)a.work.rows_scanned,(unsigned long long)b.work.rows_scanned,
                (unsigned long long)a.work.bytes_alloc,(unsigned long long)b.work.bytes_alloc);
    if(a.work.db_probes!=b.work.db_probes || a.work.rows_scanned!=b.work.rows_scanned ||
       a.work.hops!=b.work.hops || a.work.tokens_out!=b.work.tokens_out ||
       a.work.exhausted_reason!=b.work.exhausted_reason || a.work.bytes_alloc!=b.work.bytes_alloc ||
       a.status_code || b.status_code || a.work.truncated || b.work.truncated ||
       !same_id(a.firmware_id,b.firmware_id) || !same_id(a.program_id,b.program_id) ||
       !same_id(a.prompt_id,b.prompt_id) || !same_id(a.decision_id,b.decision_id) ||
       !same_id(a.response_id,b.response_id) || !same_id(a.turn_id,b.turn_id) ||
       a.text_len!=b.text_len || (a.text_len && memcmp(a.text,b.text,a.text_len)) ||
       strcmp(a.disposition,b.disposition) || a.ordinal!=b.ordinal || a.turns_before!=b.turns_before ||
       !bits(a.mean_confidence,b.mean_confidence) || !bits(a.top_salience,b.top_salience) ||
       a.nshares!=b.nshares || a.nsteps!=b.nsteps)return false;
    for(unsigned i=0;i<a.nshares;i++){
        const auto &x=a.shares[i],&y=b.shares[i];
        if(!same_id(x.witness,y.witness) || !bits(x.trust,y.trust) || x.games!=y.games ||
           x.share_bp!=y.share_bp || !bits(x.fisher_info,y.fisher_info))return false;
    }
    for(unsigned i=0;i<a.nsteps;i++){
        const auto &x=a.steps[i],&y=b.steps[i];
        if(x.step!=y.step || x.continuity!=y.continuity || !same_id(x.entity_id,y.entity_id) ||
           !bits(x.grounds,y.grounds) || !bits(x.confidence,y.confidence) || strcmp(x.kind,y.kind) ||
           x.text_len!=y.text_len || (x.text_len && memcmp(x.text,y.text,x.text_len)))return false;
    }
    return true;
}

static int32_t stopped(void *p){
    return static_cast<std::atomic<bool> *>(p)->load()?1:0;
}

static bool stop_group(LpEngineHandle *h,const LpEngineTurnRequest &req){
    LpEnginePoolStatus s{};
    if(api.pool_status(h,&s) || !s.capacity)return false;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> cancelled{0};
    std::vector<std::thread> group;
    for(unsigned i=0;i<s.capacity;i++)group.emplace_back([&]{
        LpEngineTurnResponse out{};
        int rc=api.turn_cancelable(h,&req,&out,stopped,&stop);
        if(rc && !out.nsteps && !out.text_len && !out.nshares &&
           strstr(out.error,"cancelled"))++cancelled;
        else fprintf(stderr,"cancel code=%d error=%s disposition=%s\n",rc,out.error,out.disposition);
        api.turn_response_free(&out);
    });
    using namespace std::chrono;
    auto start=steady_clock::now();
    do{
        std::this_thread::sleep_for(milliseconds(5));
        if(api.pool_status(h,&s))break;
    }while(s.active<s.capacity && steady_clock::now()-start<seconds(3));
    printf("running=%u capacity=%u\n",s.active,s.capacity);fflush(stdout);
    bool full=s.active==s.capacity;
    std::this_thread::sleep_for(milliseconds(250));
    start=steady_clock::now();
    stop=true;
    for(auto &t:group)t.join();
    double ms=duration<double,std::milli>(steady_clock::now()-start).count();
    if(api.pool_status(h,&s))return false;
    printf("cancelled=%u active=%u waiting=%u ms=%.3f\n",cancelled.load(),s.active,s.waiting,ms);
    return full && cancelled.load()==s.capacity && !s.active && !s.waiting && ms<2000;
}

int main(int argc,char **argv){
    if((argc!=3 && (argc!=4 || strcmp(argv[3],"--cancel"))) || !getenv("LAPLACE_CONNINFO") || !getenv("LAPLACE_FIRMWARE")){
        fprintf(stderr,"Usage: live_pool <prompt> <expected substring or empty for abstention> [--cancel] with LAPLACE_CONNINFO and LAPLACE_FIRMWARE\n");
        return 2;
    }
    char error[512]={};
    if(!load_api()){fprintf(stderr,"Cannot bind selected Engine library\n");return 2;}
    auto *h=api.init(getenv("LAPLACE_CONNINFO"),error,sizeof error);
    if(!h){fprintf(stderr,"%s\n",error);return 2;}
    LpEngineTurnRequest req{};
    req.prompt=argv[1];req.model_name="program";req.seed=1;req.read_only=1;
    req.session="astra-pool-readback";req.firmware_path=getenv("LAPLACE_FIRMWARE");
    if(argc==4 && !stop_group(h,req)){api.free(h);return 1;}
    LpEngineTurnResponse reference{};
    int rc=api.turn(h,&req,&reference);
    bool ok=!rc && same(reference,reference) && (*argv[2] ?
        (reference.text && strstr(reference.text,argv[2])) :
        (!reference.text_len && strstr(reference.disposition,"abstained:")));
    printf("reference rc=%d probes=%llu rows=%llu text=%.*s disposition=%s error=%s\n",
        rc,(unsigned long long)reference.work.db_probes,(unsigned long long)reference.work.rows_scanned,
        (int)reference.text_len,reference.text?reference.text:"",reference.disposition,reference.error);
    fflush(stdout);
    LpEnginePoolStatus before{};
    if(api.pool_status(h,&before))ok=false;
    for(unsigned n:{1u,4u,16u}){
        if(!ok)break;
        auto start=std::chrono::steady_clock::now();
        std::vector<LpEngineTurnResponse> rows(n);
        std::vector<int> codes(n,-1);
        std::vector<std::thread> group;
        std::atomic<unsigned> ready{0};
        for(unsigned i=0;i<n;i++)group.emplace_back([&,i]{
            ++ready;
            while(ready.load()<n)std::this_thread::yield();
            codes[i]=api.turn(h,&req,&rows[i]);
        });
        for(auto &t:group)t.join();
        double elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        printf("group_ms=%.3f ",elapsed);
        unsigned matches=0;
        for(unsigned i=0;i<n;i++){
            if(!codes[i] && same(reference,rows[i]))++matches;
            else fprintf(stderr,"width=%u worker=%u code=%d error=%s disposition=%s\n",
                         n,i,codes[i],rows[i].error,rows[i].disposition);
            api.turn_response_free(&rows[i]);
        }
        LpEnginePoolStatus status{};
        rc=api.pool_status(h,&status);
        printf("width=%u identical=%u capacity=%u peak=%u active=%u waiting=%u leases=%llu\n",
               n,matches,status.capacity,status.peak,status.active,status.waiting,(unsigned long long)status.leases);
        auto hits=status.path_hits-before.path_hits, misses=status.path_misses-before.path_misses;
        printf("warm path_batches=%llu/%llu salience_hits=%llu registry_hits=%llu bytes=%llu\n",
               (unsigned long long)hits,(unsigned long long)(hits+misses),
               (unsigned long long)(status.salience_hits-before.salience_hits),
               (unsigned long long)(status.registry_hits-before.registry_hits),
               (unsigned long long)status.cache_bytes);
        fflush(stdout);
        ok=!rc && matches==n && status.capacity && status.peak==(argc==4 || n>=status.capacity?status.capacity:n)
            && !status.active && !status.waiting;
        if(n==16 && before.path_misses)ok=ok && hits>0 && hits>=9*misses;
        before=status;
    }
    api.turn_response_free(&reference);
    api.free(h);
    return ok?0:1;
}
