/* laplace: Laplace itself, one program.
 *
 *   laplace tier0   generate tier 0 from the Unicode data, and print its fingerprint
 *   laplace highway generate the highway: the types the resources list, and the mappings between them
 *   laplace deploy  make a database a Laplace database: extensions, schema, semantics, settings
 *   laplace ingest  files through their recipes: decompose, deduplicate trunk to leaf, record, attest
 *   laplace forget  what one witness said, taken back out
 *   laplace sweep   whatever nothing holds, removed
 *   laplace index   build the indexes after a bulk load
 *   laplace tree    a file's syntax tree as its recipe's grammar reads it, for writing recipes
 *   laplace text    a text's ID, tier, coordinate and constituents, computed here without the database
 *   laplace hop     everything attested about an entity, by how hard each strand tugs back
 *   laplace translate  a word up to its concepts and down into other languages
 *   laplace degrees how far one entity is from another over rated claims, or what is nearest one
 *   laplace fills   what follows a phrase, counted across every source
 *   laplace status  what a database holds
 *   laplace bench   every native operation measured on this machine
 *   laplace model   a transformer checkpoint read as "b beats c given a"
 *
 * Where things are comes from the environment (laplace.env), else from what the engine was built with. */
#include "query.h"
#include "op.h"
#include "laplace_config.h"
#include "laplace/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omp.h>

const char *laplace_recipes(void){
    const os_config_t *c = os_config();
    if (c->recipes[0]) return c->recipes;
    return LAPLACE_RECIPES_DEFAULT;
}
const char *laplace_grammars(void){
    const os_config_t *c = os_config();
    if (c->grammars[0]) return c->grammars;
    return LAPLACE_GRAMMARS_DEFAULT;
}
const char *laplace_ucd(void){
    const os_config_t *c = os_config();
    if (c->ucd[0]) return c->ucd;
    return LAPLACE_UCD_DEFAULT;
}

int main(int argc, char **argv){
    db_conninfo_default(LAPLACE_CONNINFO_DEFAULT);
    os_stdio_linebuf(stdout);
    os_stdio_linebuf(stderr);

    const char *cli_config = NULL, *cli_profile = NULL, *cli_db = NULL;
    int want_where = 0;
    int argi = 1;
    while (argi < argc) {
        if (!strcmp(argv[argi], "--config") || !strcmp(argv[argi], "-C")) {
            if (argi + 1 >= argc) { fprintf(stderr, "laplace: missing argument for %s\n", argv[argi]); return 2; }
            cli_config = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "--profile")) {
            if (argi + 1 >= argc) { fprintf(stderr, "laplace: missing argument for --profile\n"); return 2; }
            cli_profile = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "-d")) {
            if (argi + 1 >= argc) { fprintf(stderr, "laplace: missing argument for -d\n"); return 2; }
            cli_db = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "--where")) {
            want_where = 1; argi++;
        } else {
            break;
        }
    }

    char cfg_err[512] = "";
    if (!os_config_init(cli_config, cli_profile, cfg_err, sizeof cfg_err)) {
        fprintf(stderr, "laplace: %s\n", cfg_err[0] ? cfg_err : "configuration failed");
        return 2;
    }
    if (cli_db) db_conninfo_override(cli_db);

    if (want_where || (argi < argc && !strcmp(argv[argi], "config"))) {
        lp_buf out = { 0 };
        os_config_where_json("laplace", &out);
        fwrite(out.b, 1, out.n, stdout);
        lp_buf_free(&out);
        return 0;
    }

    int rem_argc = argc - (argi - 1);
    char **rem_argv = argv + (argi - 1);
    rem_argv[0] = argv[0];

    if (rem_argc > 1 && !strcmp(rem_argv[1], "describe")) { op_describe(stdout); return 0; }          /* the catalog, for every other surface */
    if (rem_argc > 2 && !strcmp(rem_argv[1], "help") && op_named(rem_argv[2])) { op_usage(stdout, op_named(rem_argv[2])); return 0; }
    const Op *op = rem_argc > 1 ? op_named(rem_argv[1]) : NULL;
    if (op && rem_argc == 3 && !strcmp(rem_argv[2], "--help")) {
        op_usage(stdout, op);
        return 0;
    }
    if (op) return op->run(rem_argc - 1, rem_argv + 1);
    fprintf(stderr, "laplace [--config FILE] [--profile NAME] [-d DB] <operation> [options]\n"
                    "laplace --where       laplace help <operation>       laplace describe (every operation, as JSON)\n\n");
    for (size_t i = 0; i < NOPS; i++) fprintf(stderr, "  %-10s %s\n", OPS[i].name, OPS[i].what);
    fprintf(stderr, "\n  config    %s%s%s\n  database  %s\n  tier 0    %s\n  recipes   %s\n  grammars  %s\n  firmware  %s\n",
            os_config()->config_source,
            os_config()->config_path[0] ? " (" : "",
            os_config()->config_path[0] ? os_config()->config_path : "",
            laplace_db(), lp_tier0_path(), laplace_recipes(), laplace_grammars(), firmware_path());
    return 2;
}

