/* Link against laplace_engine_abi. Run with conninfo, firmware and a
 * witnessed prompt. The first read measures the work of the actual turn.
 * Change only the resource preset tag and the explicit probe allowance. */
#include "engine_abi.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    char error[1024] = "";
    LpEngineHandle *engine = lp_engine_init(argv[1], error, sizeof error);
    if (!engine) { fprintf(stderr,"%s\n",error); return 1; }
    int failed = 0;
    lp_id decision = {{0}}, response = {{0}};
    uint64_t measured = 0;
    for (int i = 0; i < 3 && !failed; i++) {
        lp_envelope limits = {.preset=i ? LP_ENVELOPE_FAST : LP_ENVELOPE_STANDARD};
        if (i) limits.max_db_probes = measured - (i == 2);
        LpEngineTurnRequest req = {.model_name="program", .firmware_path=argv[2], .prompt=argv[3],
            .read_only=1, .temperature=-1.0, .seed=1, .envelope=&limits};
        LpEngineTurnResponse out = {0};
        int rc = lp_engine_turn(engine,&req,&out);
        printf("probe allowance=%llu used=%llu reason=%d bytes=%zu %s\n",
               (unsigned long long)limits.max_db_probes,(unsigned long long)out.work.db_probes,
               out.work.exhausted_reason,out.text_len,out.disposition);
        fflush(stdout);
        if (!i) {
            measured=out.work.db_probes;
            decision=out.decision_id;
            response=out.response_id;
        }
        if (i<2)
            failed=rc || measured<2 || out.work.truncated || !out.text_len ||
                   out.work.db_probes!=measured || memcmp(&decision,&out.decision_id,sizeof decision) ||
                   memcmp(&response,&out.response_id,sizeof response);
        else
            failed=rc || out.work.db_probes>limits.max_db_probes || !out.work.truncated ||
                   out.work.exhausted_reason!=LP_LIMIT_DB_PROBES ||
                   out.text_len || out.nsteps || out.nshares;
        lp_engine_turn_response_free(&out);
    }
    lp_engine_free(engine);
    return failed;
}
