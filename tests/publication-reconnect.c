/* Keep one real writer across socket disconnects. Run via publication-reconnect.sh. */
#include "engine_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 2 || !getenv("LAPLACE_CONNINFO")) return 2;
    char err[1024] = {0};
    LpEngineConfig cfg = {
        .conninfo = getenv("LAPLACE_CONNINFO"),
        .tier0_path = getenv("LAPLACE_TIER0"), .flags_path = getenv("LAPLACE_FLAGS"),
        .highway_path = getenv("LAPLACE_HIGHWAY"), .chess_path = getenv("LAPLACE_CHESS"),
        .recipes_path = getenv("LAPLACE_RECIPES"), .firmware_path = getenv("LAPLACE_FIRMWARE"),
        .manifest_path = getenv("LAPLACE_MANIFEST"), .grammars_path = getenv("LAPLACE_GRAMMARS"),
        .work_path = getenv("LAPLACE_WORK"), .threads = 1
    };
    LpEngineHandle *h = lp_engine_init_config(&cfg, err, sizeof err);
    if (!h) { fprintf(stderr, "init: %s\n", err); return 3; }
    LpEngineAuthorityScope auth = {.capabilities = LP_CAP_READ | LP_CAP_ATTEST, .allow_write = 1};
    char session[128];
    while (fgets(session, sizeof session, stdin)) {
        session[strcspn(session, "\r\n")] = 0;
        int second = !strcmp(session, "second") || !strcmp(session, "repeat");
        LpEngineTurnRequest req = {
            .authority = &auth, .user = argv[1], .session = session,
            .prompt = second ? "Could rivers freeze?" : "What does the archive contain?",
            .model_name = "program", .temperature = -1.0, .seed = -1
        };
        LpEngineTurnResponse r = {0};
        int rc = lp_engine_turn(h, &req, &r);
        LpEnginePoolStatus stats = {0};
        lp_engine_pool_status(h, &stats);
        if (rc || r.status_code) fprintf(stderr, "%s: %s\n", session, r.error);
        printf("turn %d %d %d %llu %llu\n", rc, r.status_code, r.ordinal,
               (unsigned long long)stats.cache_hits, (unsigned long long)stats.cache_misses);
        lp_engine_turn_response_free(&r);
        fflush(stdout);
    }
    lp_engine_free(h);
    return 0;
}
