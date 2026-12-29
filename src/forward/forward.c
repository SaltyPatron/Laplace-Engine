/* laplace pull: read-only forward pass routed through the single unified
 * forward program (lp_forward_execute, Sequence/Forward.md 20.1-20.12).
 * No rival cognition path exists; every surface executes the same internal
 * instruction set under the selected personality firmware. */
#include "query.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int lp_program_cli_times;

int cmd_pull(int argc,char **argv){
    return lp_query_pull(NULL,stdout,argc,argv);
}

int lp_query_pull(PGconn *leased,FILE *report,int argc,char **argv){
    const char *conninfo = laplace_db(), *fwp = NULL;
    int a = 1, show_times = 0, receipt_stdout = 0;
    int64_t seed = 0;
    for (; a < argc && argv[a][0] == '-' && argv[a][1]; a++) {
        if (!strcmp(argv[a], "--")) { a++; break; }
        else if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--firmware") && a + 1 < argc) fwp = argv[++a];
        else if (!strcmp(argv[a], "--seed") && a + 1 < argc) seed = strtoll(argv[++a], NULL, 10);
        else if (!strcmp(argv[a], "--times")) show_times = 1;
        else if (!strcmp(argv[a], "--receipt-stdout")) receipt_stdout = 1;
        else { fprintf(stderr, "pull: unknown or incomplete option: %s\n", argv[a]); return 2; }
    }
    if (a >= argc) {
        fprintf(stderr, "usage: laplace pull [-d conninfo] [--firmware FILE] [--seed N] [--times] [--receipt-stdout] prompt\n");
        return 2;
    }
    if (show_times && leased) return 2;
    if (show_times) lp_program_cli_times = 1;

    Firmware *fw = calloc(1, sizeof *fw);
    if (!fw) { fprintf(stderr, "pull: out of memory\n"); return 1; }
    char err[512] = "";
    int rc = firmware_load_checked(fwp, FW_PULL, fw, err, sizeof err);
    if (rc) {
        fprintf(stderr, "%s", err[0] ? err : "pull: failed to load firmware\n");
        free(fw);
        return rc;
    }

    const char *prompt = argv[a];
    LpForwardRequest req = {
        .pg          = leased,
        .conninfo    = leased ? NULL : conninfo,
        .fw          = fw,
        .prompt_text = (const uint8_t *)prompt,
        .prompt_len  = strlen(prompt),
        .seed_value  = seed,
        .read_only   = 1,
        .trace_out   = receipt_stdout ? NULL : report,
        .receipt_out = receipt_stdout ? report : NULL,
    };
    LpForwardResult res = { 0 };
    rc = lp_forward_execute(&req, &res);
    if (rc && res.error[0]) fprintf(stderr, "%s\n", res.error);
    lp_forward_result_free(&res);
    free(fw);
    return rc;
}
