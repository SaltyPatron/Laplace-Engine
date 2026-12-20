/* The personality firmware: a pull's decisions, read from a file and never from the records. The knowledge is the
 * records; how they are navigated and how an answer is reached is the firmware, one for each human being
 * (Semantics: Personality firmware). What the file can say is described in firmware/program.firmware.
 *
 *   $LAPLACE_FIRMWARE, or --firmware FILE on a command: the firmware a pull runs under */
#include "query.h"
#include "laplace/os.h"
#include "laplace/highway.h"
#include <stdarg.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *OPS[FW_OPS] = { "hop", "search", "translate", "follows", "pull" };

/* A directory selects its program. Resolve it before choosing sibling profiles
 * and before fopen (which can open a directory for reading on POSIX). */
static const char *firmware_file(const char *path){
    if (!os_is_dir(path)) return path;
    static _Thread_local char file[sizeof ((Firmware *)0)->path + sizeof "/program.firmware"];
    snprintf(file, sizeof file, "%s/program.firmware", path);
    return file;
}

const char *firmware_path(void){
    const os_config_t *c = os_config();
    if (c->firmware[0]) return firmware_file(c->firmware);
    static _Thread_local char p[4200]; snprintf(p, sizeof p, "%s/../firmware/program.firmware", laplace_recipes()); return p;
}

static int fw_fail(char *err, size_t err_cap, int code, const char *fmt, ...){
    if (err && err_cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, err_cap, fmt, ap);
        va_end(ap);
    }
    return code;
}

static int names_chk(char (*into)[96], int *n, int cap, const char *path, int line, char *err, size_t err_cap){
    char *tok; int any = 0;
    while ((tok = strtok(NULL, " \t\r\n"))) {
        if (tok[0] == '#') break;
        if (*n >= cap) return fw_fail(err, err_cap, 2, "%s:%d: more names than a firmware holds (%d)\n", path, line, cap);
        /* The destination is the firmware ABI field. Never truncate an
         * identity or use snprintf's would-have-written size as an index. */
        int quoted = tok[0]=='"';
        if (quoted) tok++;
        size_t used=0;
        for (;;) {
            size_t len=strlen(tok);
            int done=!quoted || (len && tok[len-1]=='"');
            if (done && quoted) len--;
            size_t space=used!=0;
            if (used+space+len>=sizeof *into)
                return fw_fail(err,err_cap,2,"%s:%d: name exceeds firmware field\n",path,line);
            if (space) into[*n][used++]=' ';
            memcpy(into[*n]+used,tok,len);
            used+=len;
            if (done) break;
            tok=strtok(NULL," \t\r\n");
            if (!tok) return fw_fail(err,err_cap,2,"%s:%d: unterminated name\n",path,line);
        }
        if (!used) return fw_fail(err,err_cap,2,"%s:%d: empty name\n",path,line);
        into[*n][used]=0;
        (*n)++;
        any=1;
    }
    if (!any) return fw_fail(err, err_cap, 2, "%s:%d: nothing is named\n", path, line);
    return 0;
}

static int parse_number(const char *path, int line, const char *tok, double *out, char *err, size_t err_cap){
    char *v = strtok(NULL, " \t\r\n");
    if (!v) return fw_fail(err, err_cap, 2, "%s:%d: %s N\n", path, line, tok);
    char *e_ = NULL;
    double d_ = strtod(v, &e_);
    if (*e_ || !isfinite(d_)) return fw_fail(err, err_cap, 2, "%s:%d: %s is not a number\n", path, line, v);
    *out = d_;
    return 0;
}

static int parse_toggle(const char *path, int line, const char *tok, int *out, char *err, size_t err_cap){
    char *v = strtok(NULL, " \t\r\n");
    if (!v) return fw_fail(err, err_cap, 2, "%s:%d: %s on | off\n", path, line, tok);
    if (!strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "yes")) { *out = 1; return 0; }
    if (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no")) { *out = 0; return 0; }
    return fw_fail(err, err_cap, 2, "%s:%d: %s on | off\n", path, line, tok);
}

static int firmware_parse_file(const char *file_path, int op, Firmware *fw_heap, int depth, char *err, size_t err_cap){
    #define fw (*fw_heap)
    if (depth > 8) return fw_fail(err, err_cap, 2, "%s: firmware include depth exceeded (cycle?)\n", file_path);
    FILE *f = fopen(file_path, "r");
    if (!f) return fw_fail(err, err_cap, 1, "%s: cannot open firmware (LAPLACE_FIRMWARE names the firmware a pull runs under)\n", file_path);

    char buf[1024]; int line = 0, in = -1, rc = 0;
    while (!rc && fgets(buf, sizeof buf, f)) {
        line++; char *c = buf; while (*c == ' ' || *c == '\t') c++;
        if (*c == '#' || *c == '\n' || *c == '\r' || !*c) continue;
        char *tok = strtok(c, " \t\r\n"); if (!tok) continue;
        if (!strcmp(tok, "include")) {
            char *inc = strtok(NULL, " \t\r\n");
            if (!inc || inc[0] == '#') {
                rc = fw_fail(err, err_cap, 2, "%s:%d: include FILE\n", file_path, line);
                break;
            }
            char inc_path[4200];
            if (strchr(inc, '/') || strchr(inc, '\\')) {
                snprintf(inc_path, sizeof inc_path, "%s", inc);
            } else {
                const char *sl = strrchr(file_path, '/'), *bs = strrchr(file_path, '\\');
                if (bs && (!sl || bs > sl)) sl = bs;
                size_t pfx = sl ? (size_t)(sl + 1 - file_path) : 0;
                snprintf(inc_path, sizeof inc_path, "%.*s%s", (int)pfx, file_path, inc);
            }
            rc = firmware_parse_file(inc_path, op, fw_heap, depth + 1, err, err_cap);
            continue;
        }
        if (!strcmp(tok, "for")) {
            tok = strtok(NULL, " \t\r\n"); in = -2;
            for (int i = 0; tok && i < FW_OPS; i++) if (!strcmp(tok, OPS[i])) in = i;
            if (in == -2) rc = fw_fail(err, err_cap, 2, "%s:%d: %s is not an operation of the forward pass (hop, search, translate, follows, pull)\n", file_path, line, tok ? tok : "");
            continue;
        }
        if (in >= 0 && in != op) continue;
        char *v = NULL; double nv = 0.0;
        #define NUM(dst) do { rc = parse_number(file_path, line, tok, &nv, err, err_cap); if (rc) goto done; (dst) = nv; } while (0)
        if (!strcmp(tok, "k")) NUM(fw.k);
        else if (!strcmp(tok, "lambda")) NUM(fw.lambda);
        else if (!strcmp(tok, "fan")) {
            NUM(nv);
            if (nv < 1 || nv > INT_MAX || nv != (int)nv) rc = fw_fail(err, err_cap, 2, "%s:%d: fan requires a positive integer within the reader range\n", fw.path, line);
            else fw.fan = (int)nv;
        }
        else if (!strcmp(tok, "hops")) {
            NUM(nv);
            if (nv < 0 || nv > INT_MAX || nv != (int)nv) rc = fw_fail(err, err_cap, 2, "%s:%d: hops requires a nonnegative integer within the reader range\n", fw.path, line);
            else fw.hops = (int)nv;
        }
        else if (!strcmp(tok, "fact")) NUM(fw.fact);
        else if (!strcmp(tok, "emit")) {
            NUM(nv);
            if (nv < 1 || nv > INT_MAX || nv != (int)nv) rc = fw_fail(err, err_cap, 2, "%s:%d: emit requires a positive integer within the reader range\n", fw.path, line);
            else fw.emit = (int)nv;
        }
        else if (!strcmp(tok, "enough")) { NUM(fw.enough); if (fw.enough < 0 || fw.enough > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: enough is between 0 and 1\n", fw.path, line); }
        else if (!strcmp(tok, "ooda")) { NUM(nv); if (nv < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: ooda N (0 or positive)\n", fw.path, line); else fw.ooda_rounds = (int)nv; }
        else if (!strcmp(tok, "salience")) { NUM(fw.salience_floor); if (fw.salience_floor < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: salience N (>= 0)\n", fw.path, line); }
        else if (!strcmp(tok, "multitier")) rc = parse_toggle(fw.path, line, tok, &fw.multi_tier, err, err_cap);
        else if (!strcmp(tok, "combine")) rc = parse_toggle(fw.path, line, tok, &fw.combine_clauses, err, err_cap);
        else if (!strcmp(tok, "top")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "always")) fw.top_within = 0;
            else if (v && !strcmp(v, "within")) NUM(fw.top_within);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: top always | within N\n", fw.path, line);
        } else if (!strcmp(tok, "order")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "witness")) fw.order_witness = 1;
            else if (v && !strcmp(v, "standing")) fw.order_witness = 0;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: order witness | standing\n", fw.path, line);
        } else if (!strcmp(tok, "prevalence")) {
            char *rest = strtok(NULL, "\r\n"); while (rest && (*rest == ' ' || *rest == '\t')) rest++;
            if (!rest || !*rest) rc = fw_fail(err, err_cap, 2, "%s:%d: prevalence RELATION\n", fw.path, line);
            else {
                snprintf(fw.prevalence, sizeof fw.prevalence, "%s", rest);
                fw.prevalence_pair = !strcmp(rest, "pair");
                size_t L = strlen(fw.prevalence);
                while (L && (fw.prevalence[L - 1] == ' ' || fw.prevalence[L - 1] == '\t')) fw.prevalence[--L] = 0;
            }
        } else if (!strcmp(tok, "frames")) {
            if (in != FW_PULL || fw.nframe)
                rc = fw_fail(err, err_cap, 2, "%s:%d: frames requires one declaration under for pull\n", fw.path, line);
            else {
                rc = names_chk(fw.frame, &fw.nframe, FB_COUNT, fw.path, line, err, err_cap);
                if (!rc && fw.nframe != FB_COUNT)
                    rc = fw_fail(err, err_cap, 2, "%s:%d: frames requires %d vocabulary operands\n", fw.path, line, FB_COUNT);
            }
        } else if (!strcmp(tok, "agreement")) {
            if (in != FW_PULL || !fw.nframe || fw.nagreement)
                rc = fw_fail(err, err_cap, 2, "%s:%d: declare agreement once after frames under for pull\n", fw.path, line);
            else {
                rc = names_chk(fw.agreement, &fw.nagreement, FW_NAMES, fw.path, line, err, err_cap);
                if (!rc && (!fw.nagreement || fw.nagreement%2))
                    rc = fw_fail(err, err_cap, 2, "%s:%d: agreement requires attribute and value pairs\n", fw.path, line);
            }
        } else if (!strcmp(tok, "property")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: property requires for pull\n",fw.path,line);
            else {
                rc=names_chk(fw.property,&fw.nproperty,FW_NAMES,fw.path,line,err,err_cap);
                if (!rc && fw.nproperty%2)
                    rc=fw_fail(err,err_cap,2,"%s:%d: property requires highway list and predicate pairs\n",fw.path,line);
            }
        } else if (!strcmp(tok, "internal")) {
            v = strtok(NULL, " \t\r\n");
            if (in != FW_PULL || !v || strcmp(v, "bank"))
                rc = fw_fail(err, err_cap, 2, "%s:%d: expected internal bank NAME... under for pull\n", fw.path, line);
            else rc = names_chk(fw.internal_bank, &fw.ninternal_bank, FW_NAMES, fw.path, line, err, err_cap);
        } else if (!strcmp(tok, "only")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "predicate")) rc = names_chk(fw.only_predicate, &fw.nonly_predicate, FW_NAMES, fw.path, line, err, err_cap);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: only predicate NAME...\n", fw.path, line);
        } else if (!strcmp(tok, "refuse")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "predicate")) rc = names_chk(fw.refuse_predicate, &fw.nrefuse_predicate, FW_NAMES, fw.path, line, err, err_cap);
            else if (v && !strcmp(v, "witness")) rc = names_chk(fw.refuse_witness, &fw.nrefuse_witness, FW_NAMES, fw.path, line, err, err_cap);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: refuse predicate NAME... | witness NAME...\n", fw.path, line);
        } else if (!strcmp(tok, "lateral")) rc = names_chk(fw.lateral_relation, &fw.nlateral_relation, FW_NAMES, fw.path, line, err, err_cap);
        else if (!strcmp(tok, "negate")) rc = names_chk(fw.negate, &fw.nnegate, FW_NAMES, fw.path, line, err, err_cap);
        else if (!strcmp(tok, "negate_relation")) rc = names_chk(fw.negate_relation, &fw.nnegate_relation, FW_NAMES, fw.path, line, err, err_cap);
        else if (!strcmp(tok, "scope_stop")) rc = names_chk(fw.scope_stop, &fw.nscope_stop, FW_NAMES, fw.path, line, err, err_cap);
        else if (!strcmp(tok, "weigh")) {
            double w; NUM(w); char *nm; int any = 0;
            if (w < 0 || w > 1) { rc = fw_fail(err, err_cap, 2, "%s:%d: a weight is between 0 and 1\n", fw.path, line); goto done; }
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (fw.nweigh >= FW_WEIGHS) { rc = fw_fail(err, err_cap, 2, "%s:%d: more weights than a firmware holds (%d)\n", fw.path, line, FW_WEIGHS); goto done; }
                snprintf(fw.weigh_name[fw.nweigh], 96, "%s", nm); fw.weigh[fw.nweigh++] = w; any = 1;
            }
            if (!any) rc = fw_fail(err, err_cap, 2, "%s:%d: weigh N KIND...\n", fw.path, line);
        } else if (!strcmp(tok, "role")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "by")) {
                v = strtok(NULL, " \t\r\n");
                if (!v) rc = fw_fail(err, err_cap, 2, "%s:%d: role by KIND\n", fw.path, line);
                else snprintf(fw.role_by, sizeof fw.role_by, "%s", v);
            } else {
                char *e_ = NULL; double w = v ? strtod(v, &e_) : -1; char *nm;
                if (!v || *e_ || w < 0 || w > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: role by KIND | role N VALUE... (N between 0 and 1)\n", fw.path, line);
                else while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                    if (fw.nrole >= FW_WEIGHS) { rc = fw_fail(err, err_cap, 2, "%s:%d: more roles than a firmware holds\n", fw.path, line); goto done; }
                    snprintf(fw.role_name[fw.nrole], 96, "%s", nm); fw.role[fw.nrole++] = w;
                }
            }
        } else if (!strcmp(tok, "walks")) { NUM(nv); if (nv < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: walks N (0: none)\n", fw.path, line); else fw.walks = (int)nv; }
        else if (!strcmp(tok, "rounds")) { NUM(nv); if (nv < 1) rc = fw_fail(err, err_cap, 2, "%s:%d: rounds N (at least 1)\n", fw.path, line); else fw.rounds = (int)nv; }
        else if (!strcmp(tok, "breadth")) { NUM(nv); if (nv < 1) rc = fw_fail(err, err_cap, 2, "%s:%d: breadth N\n", fw.path, line); else fw.breadth = (int)nv; }
        else if (!strcmp(tok, "nearest")) { NUM(nv); if (nv < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: nearest N\n", fw.path, line); else fw.nearest = (int)nv; }
        else if (!strcmp(tok, "walkfan")) { NUM(nv); if (nv < 1) rc = fw_fail(err, err_cap, 2, "%s:%d: walkfan N\n", fw.path, line); else fw.walk_fan = (int)nv; }
        else if (!strcmp(tok, "steps")) { NUM(nv); if (nv < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: steps N\n", fw.path, line); else fw.steps = (int)nv; }
        else if (!strcmp(tok, "restart")) { NUM(fw.restart); if (fw.restart < 0 || fw.restart > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: restart is between 0 and 1\n", fw.path, line); }
        else if (!strcmp(tok, "sure")) { NUM(fw.sure); if (fw.sure < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: sure N (standard errors)\n", fw.path, line); }
        else if (!strcmp(tok, "lift")) { NUM(fw.lift); if (fw.lift < 1) rc = fw_fail(err, err_cap, 2, "%s:%d: lift is at least 1\n", fw.path, line); }
        else if (!strcmp(tok, "tie")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "first")) fw.tie = FW_TIE_FIRST;
            else if (v && !strcmp(v, "draw")) fw.tie = FW_TIE_DRAW;
            else if (v && !strcmp(v, "ask")) fw.tie = FW_TIE_ASK;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: tie first | draw | ask\n", fw.path, line);
        } else if (!strcmp(tok, "seed")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "observation")) fw.seed_session = 0;
            else if (v && !strcmp(v, "session")) fw.seed_session = 1;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: seed observation | session\n", fw.path, line);
        } else if (!strcmp(tok, "elect")) {
            char *nm; fw.nelect = 0;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                int k = -1; for (int i = 0; i < FW_E_KEYS; i++) if (!strcmp(nm, lp_election_key[i])) k = i;
                if (k < 0 || fw.nelect >= FW_E_KEYS) { rc = fw_fail(err, err_cap, 2, "%s:%d: elect KEY... (grounds continuity agree heads cooccur walks shape confidence shared lexical)\n", fw.path, line); goto done; }
                fw.elect[fw.nelect++] = k;
            }
            if (!fw.nelect) rc = fw_fail(err, err_cap, 2, "%s:%d: elect KEY...\n", fw.path, line);
        } else if (!strcmp(tok, "shape")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "frechet")) fw.shape = FW_FRECHET;
            else if (v && !strcmp(v, "dtw")) fw.shape = FW_DTW;
            else if (v && !strcmp(v, "outliers")) { fw.shape = FW_OUTLIERS; NUM(fw.shape_n); }
            else if (v && !strcmp(v, "edr")) { fw.shape = FW_EDR; NUM(fw.shape_n); }
            else rc = fw_fail(err, err_cap, 2, "%s:%d: shape frechet | outliers N | dtw | edr N\n", fw.path, line);
        } else if (!strcmp(tok, "take") && in == FW_PULL) {
            v = strtok(NULL, " \t\r\n");
            if (fw.ntake >= FW_TAKES) { rc = fw_fail(err, err_cap, 2, "%s:%d: more steps than a pull takes (%d)\n", fw.path, line, FW_TAKES); goto done; }
            int what = v && !strcmp(v, "chain") ? FW_TAKE_CHAIN : v && !strcmp(v, "fact") ? FW_TAKE_FACT : v && !strcmp(v, "segment") ? FW_TAKE_SEGMENT : v && !strcmp(v, "attestations") ? FW_TAKE_ATTESTATIONS : v && !strcmp(v, "constituents") ? FW_TAKE_CONSTITUENTS : -1;
            if (what < 0) { rc = fw_fail(err, err_cap, 2, "%s:%d: take fact | segment | attestations N | constituents N | chain N RELATION...\n", fw.path, line); goto done; }
            fw.take[fw.ntake].what = what;
            if (what == FW_TAKE_ATTESTATIONS || what == FW_TAKE_CONSTITUENTS || what == FW_TAKE_CHAIN) { NUM(nv); fw.take[fw.ntake].n = (int)nv; }
            else fw.take[fw.ntake].n = 1;
            fw.ntake++;
            if (what == FW_TAKE_CHAIN) {
                char *nm; fw.nalt = 1; memset(fw.nchain, 0, sizeof fw.nchain);
                while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                    if (!strcmp(nm, "|")) { if (fw.nalt < FW_ALTS) fw.nalt++; continue; }
                    int a_ = fw.nalt - 1;
                    if (fw.nchain[a_] < FW_CHAIN) snprintf(fw.chain[a_][fw.nchain[a_]++], 96, "%s", nm);
                }
                if (!fw.nchain[0]) rc = fw_fail(err, err_cap, 2, "%s:%d: take chain N RELATION...\n", fw.path, line);
            }
        } else if (!strcmp(tok, "lexicalization") && (in == FW_TRANSLATE || in == FW_PULL)) {
            int k_ = 0; char *nm;
            while (k_ < 4 && (nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') snprintf(fw.lexical[k_++], 96, "%s", nm);
            if (k_ != 4) rc = fw_fail(err, err_cap, 2, "%s:%d: lexicalization RECIPE THING LANGUAGE CONCEPT\n", fw.path, line);
        } else if (!strcmp(tok, "gloss") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_ || a_[0] == '#' || b_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: gloss RECIPE NAME\n", fw.path, line);
            else { snprintf(fw.gloss[0], 96, "%s", a_); snprintf(fw.gloss[1], 96, "%s", b_); }
        } else if (!strcmp(tok, "usages") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_ || a_[0] == '#' || b_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: usages RECIPE NAME\n", fw.path, line);
            else { snprintf(fw.usages[0], 96, "%s", a_); snprintf(fw.usages[1], 96, "%s", b_); }
        } else if (!strcmp(tok, "equivalent") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *nm; int k_ = 0;
            /* Reject declarations outside the firmware representation. A prefix
             * would change which languages resolve without an error. */
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (k_ >= FW_NAMES + 1 || strlen(nm) >= sizeof fw.equiv[0]) {
                    rc = fw_fail(err, err_cap, 2, "%s:%d: equivalent exceeds firmware name count or width\n", fw.path, line);
                    goto done;
                }
                strcpy(fw.equiv[k_++], nm);
            }
            if (k_ < 2) rc = fw_fail(err, err_cap, 2, "%s:%d: equivalent RECIPE NAME...\n", fw.path, line);
            else fw.nequiv = k_ - 1;
        } else if ((!strcmp(tok, "up") || !strcmp(tok, "language")) && in == FW_TRANSLATE) {
            rc = fw_fail(err, err_cap, 2, "%s:%d: %s: translate reads its way from the recipe's own declarations: lexicalization RECIPE THING LANGUAGE CONCEPT\n", fw.path, line, tok);
        } else if (!strcmp(tok, "activity") && in == FW_PULL) {
            rc = names_chk(fw.activity, &fw.nactivity, FW_CHAIN, fw.path, line, err, err_cap);
            if (!rc && fw.nactivity < 4)
                rc = fw_fail(err, err_cap, 2, "%s:%d: activity FORM SUPERCLASS MEMBERSHIP RELATION...\n", fw.path, line);
        } else if (!strcmp(tok, "up") && in == FW_PULL) {
            char *nm; fw.nup = 0;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (fw.nup >= FW_CHAIN) { rc = fw_fail(err, err_cap, 2, "%s:%d: more steps than a chain holds (%d)\n", fw.path, line, FW_CHAIN); goto done; }
                snprintf(fw.up[fw.nup++], 96, "%s", nm);
            }
            if (!fw.nup) rc = fw_fail(err, err_cap, 2, "%s:%d: up RELATION...\n", fw.path, line);
        } else if (!strcmp(tok, "gloss_predicate") && (in < 0 || in == FW_PULL || in == FW_TRANSLATE)) {
            rc = names_chk(fw.gloss_predicate, &fw.ngloss_predicate, FW_CHAIN * 2, fw.path, line, err, err_cap);
        } else if (!strcmp(tok, "sense_predicate") && (in < 0 || in == FW_PULL || in == FW_TRANSLATE)) {
            rc = names_chk(fw.sense_predicate, &fw.nsense_predicate, FW_CHAIN, fw.path, line, err, err_cap);
        } else if (!strcmp(tok, "language") && in == FW_PULL) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_) rc = fw_fail(err, err_cap, 2, "%s:%d: language HELD-BY SAYS\n", fw.path, line);
            else { snprintf(fw.language[0], 96, "%s", a_); snprintf(fw.language[1], 96, "%s", b_); }
        } else if (!strcmp(tok, "tier")) {
            char *a_ = strtok(NULL, " \t\r\n");
            if (!a_) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MIN [MAX]\n", fw.path, line);
            else {
                char *e1 = NULL; long lo = strtol(a_, &e1, 10);
                if (*e1 || lo < 0 || lo > 32767) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MIN must be 0..32767\n", fw.path, line);
                else {
                    fw.min_tier = (int)lo;
                    char *b_ = strtok(NULL, " \t\r\n");
                    if (b_ && b_[0] != '#') {
                        char *e2 = NULL; long hi = strtol(b_, &e2, 10);
                        if (*e2 || hi < lo || hi > 32767) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MAX must be >= MIN\n", fw.path, line);
                        else fw.max_tier = (int)hi;
                    }
                }
            }
        } else if (!strcmp(tok, "verifier")) {
            char *a_ = strtok(NULL, " \t\r\n");
            if (!a_ || a_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: verifier NAME\n", fw.path, line);
            else snprintf(fw.verifier, sizeof fw.verifier, "%s", a_);
        } else if (!strcmp(tok, "require") || !strcmp(tok, "forbid")) {
            int is_req = !strcmp(tok, "require");
            char *what = strtok(NULL, " \t\r\n"), *bk = strtok(NULL, " \t\r\n"), *val = strtok(NULL, " \t\r\n");
            if (!what || strcmp(what, "mask") || !bk || !val || val[0] == '#') {
                rc = fw_fail(err, err_cap, 2, "%s:%d: %s mask BANK VALUE\n", fw.path, line, tok);
            } else if (is_req) {
                if (fw.nrequire_mask >= FW_NAMES) rc = fw_fail(err, err_cap, 2, "%s:%d: too many require mask directives\n", fw.path, line);
                else { snprintf(fw.require_mask_bank[fw.nrequire_mask], 32, "%s", bk); snprintf(fw.require_mask_val[fw.nrequire_mask], 64, "%s", val); fw.nrequire_mask++; }
            } else {
                if (fw.nforbid_mask >= FW_NAMES) rc = fw_fail(err, err_cap, 2, "%s:%d: too many forbid mask directives\n", fw.path, line);
                else { snprintf(fw.forbid_mask_bank[fw.nforbid_mask], 32, "%s", bk); snprintf(fw.forbid_mask_val[fw.nforbid_mask], 64, "%s", val); fw.nforbid_mask++; }
            }
        } else if (!strcmp(tok, "default") || !strcmp(tok, "search") || !strcmp(tok, "variant") || !strcmp(tok, "eval")) {
            /* Modality law/search policy lines (e.g. unified chess.firmware) are parsed by their modality loader. */
        } else {
            rc = fw_fail(err, err_cap, 2, "%s:%d: %s is not a decision a firmware makes\n", file_path, line, tok);
        }
        #undef NUM
    }
done:
    fclose(f);
    #undef fw
    return rc;
}

static int firmware_parse(const char *path, int op, Firmware *out, char *err, size_t err_cap){
    Firmware *fw_heap = calloc(1, sizeof *fw_heap);
    if (!fw_heap) return fw_fail(err, err_cap, 1, "out of memory loading firmware\n");
    fw_heap->k = 2.0; fw_heap->lambda = 0.05; fw_heap->fan = op == FW_SEARCH ? 512 : 4096; fw_heap->hops = 8; fw_heap->emit = 32;
    fw_heap->top_within = 0; fw_heap->fact = 2.0; fw_heap->order_witness = 1; fw_heap->shape = FW_FRECHET;
    fw_heap->walks = 64; fw_heap->steps = 4; fw_heap->walk_fan = 512; fw_heap->nearest = 512; fw_heap->rounds = 2; fw_heap->breadth = 64;
    fw_heap->restart = 0.25; fw_heap->sure = 2.0; fw_heap->lift = 2.0; fw_heap->tie = FW_TIE_FIRST;
    fw_heap->ooda_rounds = 0; fw_heap->salience_floor = 0.0; fw_heap->multi_tier = 1; fw_heap->combine_clauses = 1;
    {
        static const int E[] = { FW_E_GROUNDS, FW_E_CONTINUITY, FW_E_AGREE, FW_E_HEADS, FW_E_COOCCUR, FW_E_WALKS, FW_E_SHAPE, FW_E_CONFIDENCE, FW_E_SHARED };
        memcpy(fw_heap->elect, E, sizeof E); fw_heap->nelect = (int)(sizeof E / sizeof E[0]);
    }
    const char *file = path && *path ? firmware_file(path) : firmware_path();
    if (strlen(file) >= sizeof fw_heap->path) {
        free(fw_heap);
        return fw_fail(err, err_cap, 1, "firmware path too long\n");
    }
    snprintf(fw_heap->path, sizeof fw_heap->path, "%s", file);
    if (!os_exists(fw_heap->path) && path && *path && !strchr(fw_heap->path, '/') && !strchr(fw_heap->path, '\\')) {
        const char *base = firmware_path();
        const char *slash = strrchr(base, '/'), *bslash = strrchr(base, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
        size_t prefix = slash ? (size_t)(slash + 1 - base) : 0;
        size_t plen = strlen(path);
        const char *ext = plen >= 9 && !strcmp(path + plen - 9, ".firmware") ? "" : ".firmware";
        if (prefix + plen + strlen(ext) >= sizeof fw_heap->path) {
            free(fw_heap);
            return fw_fail(err, err_cap, 1, "firmware path too long\n");
        }
        snprintf(fw_heap->path, sizeof fw_heap->path, "%.*s%s%s", (int)prefix, base, path, ext);
    }
    int rc = firmware_parse_file(fw_heap->path, op, fw_heap, 0, err, err_cap);
    if (rc) {
        free(fw_heap);
        return rc;
    }
    *out = *fw_heap;
    free(fw_heap);
    return 0;
}

Firmware firmware_for(const char *path, int op){
    Firmware fw; char err[1024] = "";
    int rc = firmware_parse(path, op, &fw, err, sizeof err);
    if (rc) { fputs(err, stderr); exit(rc); }
    refuse_named(&fw);
    return fw;
}

static int firmware_name_chk(lp_text *c, const Firmware *fw, const char *name, lp_id *out, char *err, size_t err_cap){
    const char *text = name;
    if (name[0] == '@') {
        const char *slash = strchr(name + 1, '/');
        if (!slash || slash == name + 1 || !slash[1])
            return fw_fail(err, err_cap, 2, "%s: invalid relation reference %s; use @RECIPE/FIELD\n", fw->path, name);
        Recipe *r; int nr = recipes_load_declarations(laplace_recipes(), &r); text = NULL;
        for (int i = 0; i < nr; i++) {
            if (!r[i].broken && strlen(r[i].name) == (size_t)(slash - name - 1)
                && !memcmp(r[i].name, name + 1, (size_t)(slash - name - 1))) {
                text = say_relation(&r[i], slash + 1);
                break;
            }
        }
        if (!text)
            return fw_fail(err, err_cap, 2, "%s: %s does not name a loaded recipe's declared relation\n", fw->path, name);
    }
    *out = entity_named(c, text, NULL, 0, NULL).id;
    return 0;
}

const char *firmware_internal_bank(const Firmware *fw, const lp_highway *hw, const lp_id *id){
    if (!hw || !fw->ninternal_bank) return NULL;
    const lp_bank *bank = lp_highway_bank_of(hw, id, NULL);
    if (!bank) return NULL;
    for (int i = 0; i < fw->ninternal_bank; i++)
        if (bank == lp_highway_bank(hw, fw->internal_bank[i])) return fw->internal_bank[i];
    return NULL;
}

int firmware_ids_checked(Firmware *fw, char *err, size_t err_cap){
    if (fw->id.ready) return 0;
    lp_text *c = lp_text_new(lp_tier0_map(NULL));
    if (!c) return fw_fail(err, err_cap, 1, "cannot open ICU's break iterators\n");
    #define NAMED(name) (entity_named(c, (name), NULL, 0, NULL).id)
    int rc = 0;
    if (fw->ninternal_bank || fw->nrequire_mask || fw->nforbid_mask) {
        const lp_highway *hw = lp_highway_map(NULL);
        for (int i = 0; i < fw->ninternal_bank; i++) {
            if (!hw || !lp_highway_bank(hw, fw->internal_bank[i])) {
                lp_text_free(c);
                return fw_fail(err, err_cap, 2, "%s: highway bank unavailable: %s\n", fw->path, fw->internal_bank[i]);
            }
        }
        lp_mask256_zero(&fw->id.require_mask_bits);
        lp_mask256_zero(&fw->id.forbid_mask_bits);
        for (int kind = 0; kind < 2; kind++) {
            int n = kind == 0 ? fw->nrequire_mask : fw->nforbid_mask;
            lp_mask256 *dst = kind == 0 ? &fw->id.require_mask_bits : &fw->id.forbid_mask_bits;
            for (int i = 0; i < n; i++) {
                const char *bn = kind == 0 ? fw->require_mask_bank[i] : fw->forbid_mask_bank[i];
                const char *vn = kind == 0 ? fw->require_mask_val[i] : fw->forbid_mask_val[i];
                const lp_bank *bk = hw ? lp_highway_bank(hw, bn) : NULL;
                if (!bk || !bk->list) {
                    lp_text_free(c);
                    return fw_fail(err, err_cap, 2, "%s: unknown mask bank: %s\n", fw->path, bn);
                }
                int32_t slot = -1;
                for (uint32_t s = 0; s < bk->list->count; s++) {
                    const char *id_str = lp_highway_identifier(hw, bk->list, s);
                    if (id_str && !strcmp(id_str, vn)) { slot = (int32_t)s; break; }
                }
                if (slot < 0 || !lp_mask256_put(dst, bk, (uint32_t)slot)) {
                    lp_text_free(c);
                    return fw_fail(err, err_cap, 2, "%s: unknown value %s in mask bank %s\n", fw->path, vn, bn);
                }
            }
        }
    }
    for (int i = 0; !rc && i < fw->nframe; i++)
        rc = firmware_name_chk(c, fw, fw->frame[i], &fw->id.frame[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nagreement; i++)
        rc = firmware_name_chk(c, fw, fw->agreement[i], &fw->agreement_ids[i], err, err_cap);
    for (int i = 0; i < fw->nrefuse_predicate; i++) fw->id.refuse[i] = NAMED(fw->refuse_predicate[i]);
    for (int i = 0; i < fw->nonly_predicate; i++) fw->id.only[i] = NAMED(fw->only_predicate[i]);
    for (int i = 0; i < fw->nrefuse_witness; i++) fw->id.refuse_witness[i] = NAMED(fw->refuse_witness[i]);
    for (int i=0;!rc && i<fw->nproperty;i+=2) {
        const lp_highway *hw=lp_highway_map(NULL);
        int slot=i/2;
        const char *spec=fw->property[i+1];
        fw->slot[slot].subjects=hw ? lp_highway_list(hw,fw->property[i]) : NULL;
        if (!fw->slot[slot].subjects)
            rc=fw_fail(err,err_cap,2,"%s: unknown property subject list %s\n",fw->path,fw->property[i]);
        else if (!strncmp(spec,"axis:",5)) {
            char *end=NULL;
            long pos=strtol(spec+5,&end,10);
            if (pos<2 || pos>=INT_MAX || !end || *end!=':' ||
                !(fw->slot[slot].axis=lp_highway_list(hw,end+1)))
                rc=fw_fail(err,err_cap,2,"%s: expected axis:POSITION:LIST, got %s\n",fw->path,spec);
            else fw->slot[slot].position=(size_t)pos;
        } else {
            fw->slot[slot].binary=!strncmp(spec,"value:",6);
            if (fw->slot[slot].binary) spec+=6;
            if (!*spec) rc=fw_fail(err,err_cap,2,"%s: empty property value\n",fw->path);
            else rc=firmware_name_chk(c,fw,spec,&fw->slot[slot].predicate,err,err_cap);
        }
    }
    for (int i = 0; !rc && i < fw->nlateral_relation; i++) rc = firmware_name_chk(c, fw, fw->lateral_relation[i], &fw->id.lateral[i], err, err_cap);
    for (int i = 0; i < fw->nnegate; i++) fw->id.negate[i] = NAMED(fw->negate[i]);
    for (int i = 0; !rc && i < fw->nnegate_relation; i++) rc = firmware_name_chk(c, fw, fw->negate_relation[i], &fw->id.negate_relation[i], err, err_cap);
    for (int i = 0; i < fw->nscope_stop; i++) fw->id.scope_stop[i] = NAMED(fw->scope_stop[i]);
    for (int i = 0; i < fw->nweigh; i++) fw->id.weigh[i] = NAMED(fw->weigh_name[i]);
    if (fw->role_by[0]) fw->id.role_by = NAMED(fw->role_by);
    for (int i = 0; i < fw->nrole; i++) fw->id.role[i] = NAMED(fw->role_name[i]);
    for (int a = 0; !rc && a < fw->nalt; a++)
        for (int i = 0; !rc && i < fw->nchain[a]; i++)
            rc = firmware_name_chk(c, fw, fw->chain[a][i], &fw->id.chain[a][i], err, err_cap);
    /* An explicit answer chain may navigate an internal bank, but may
     * not designate that same relation as its answer-producing step. */
    for (int a = 0; !rc && fw->ninternal_bank && a < fw->nalt; a++) {
        int last = fw->nchain[a] - 1;
        if (last < 0) continue;
        const lp_highway *hw = lp_highway_map(NULL);
        const char *name = firmware_internal_bank(fw, hw, &fw->id.chain[a][last]);
        if (name) rc = fw_fail(err, err_cap, 2, "%s: chain ends in internal bank %s\n", fw->path, name);
    }
    for (int i = 0; !rc && i < fw->nup; i++)
        rc = firmware_name_chk(c, fw, fw->up[i], &fw->id.up[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ngloss_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->gloss_predicate[i], &fw->id.gloss_rel[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nactivity; i++)
        rc = firmware_name_chk(c, fw, fw->activity[i], &fw->id.activity[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nsense_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->sense_predicate[i], &fw->id.sense_rel[i], err, err_cap);
    for (int i = 0; i < 2; i++) if (fw->language[i][0]) fw->id.language[i] = NAMED(fw->language[i]);
    if (fw->prevalence[0] && !fw->prevalence_pair) fw->id.prevalence = NAMED(fw->prevalence);
    #undef NAMED
    if (!rc) {
        size_t sz = 0; const void *bytes = lp_map_file(fw->path, 0, &sz);
        if (!bytes) rc = fw_fail(err, err_cap, 1, "%s: cannot map firmware bytes\n", fw->path);
        else {
            fw->id.image_id = lp_text_decompose(c, (const uint8_t *)bytes, sz, NULL, NULL).id;
            lp_unmap_file(bytes, sz);
        }
    }
    lp_text_free(c);
    if (!rc) fw->id.ready = 1;
    return rc;
}

const Firmware *firmware_ids(Firmware *fw){
    char err[1024] = "";
    int rc = firmware_ids_checked(fw, err, sizeof err);
    if (rc) { fputs(err, stderr); exit(rc); }
    return fw;
}

int firmware_load_checked(const char *path, int op, Firmware *out, char *err, size_t err_cap){
    if (!out) return 2;
    int rc = firmware_parse(path, op, out, err, err_cap);
    if (rc) return rc;
    rc = firmware_ids_checked(out, err, err_cap);
    if (rc) return rc;
    return 0;
}

static void binding_json(const char *name, const lp_id *id){
    char hex[33]; lp_id_hex(id, hex); fputs("{\"name\":", stdout); lp_fput_json(stdout, name);
    printf(",\"entity\":\"%s\"}", hex);
}

static void json_str_list(const char *key, char (*items)[96], int n){
    printf(",\"%s\":[", key);
    for (int i = 0; i < n; i++) {
        if (i) putchar(',');
        lp_fput_json(stdout, items[i]);
    }
    putchar(']');
}

int cmd_firmware(int argc, char **argv){
    const char *path = NULL, *operation = "pull";
    int want_json = 0;
    int a = opts(argc, argv, (const Opt[]){ { .flag="--firmware", .kind='s', .at=&path },
        { .flag="--operation", .kind='s', .at=&operation },
        { .flag="--json", .kind='b', .at=&want_json }, { 0 } });
    (void)want_json;
    int op = 0; while (op < FW_OPS && strcmp(OPS[op], operation)) op++;
    if (a != argc || op == FW_OPS) { fprintf(stderr, "usage: laplace firmware [--firmware FILE] [--operation hop|search|translate|follows|pull] [--json]\n"); return 2; }
    Firmware fw = firmware_for(path, op); tier0_open(NULL); firmware_ids(&fw);
    static const char *const SHAPES[] = { "frechet", "outliers", "dtw", "edr" };
    static const char *const TIES[] = { "first", "draw", "ask" };
    char fid[33]; lp_id_hex(&fw.id.image_id, fid);
    printf("{\"firmware_id\":\"%s\"", fid);
    if (want_json) { fputs(",\"path\":", stdout); lp_fput_json(stdout, fw.path); }
    fputs(",\"operation\":", stdout); lp_fput_json(stdout, operation);
    printf(",\"k\":%.17g,\"lambda\":%.17g,\"fan\":%d,\"hops\":%d,\"fact\":%.17g,\"emit\":%d,\"enough\":%.17g",
           fw.k, fw.lambda, fw.fan, fw.hops, fw.fact, fw.emit, fw.enough);
    printf(",\"top_within\":%.17g,\"order\":\"%s\",\"shape\":\"%s\",\"shape_n\":%.17g",
           fw.top_within, fw.order_witness ? "witness" : "standing",
           (fw.shape >= 0 && fw.shape < 4) ? SHAPES[fw.shape] : "frechet", fw.shape_n);
    printf(",\"walks\":%d,\"steps\":%d,\"walk_fan\":%d,\"nearest\":%d,\"rounds\":%d,\"breadth\":%d",
           fw.walks, fw.steps, fw.walk_fan, fw.nearest, fw.rounds, fw.breadth);
    printf(",\"restart\":%.17g,\"sure\":%.17g,\"lift\":%.17g,\"tie\":\"%s\",\"seed\":\"%s\"",
           fw.restart, fw.sure, fw.lift,
           (fw.tie >= 0 && fw.tie < 3) ? TIES[fw.tie] : "first",
           fw.seed_session ? "session" : "observation");
    printf(",\"ooda_rounds\":%d,\"salience_floor\":%.17g,\"multi_tier\":%s,\"combine_clauses\":%s",
           fw.ooda_rounds, fw.salience_floor,
           fw.multi_tier ? "true" : "false", fw.combine_clauses ? "true" : "false");
    fputs(",\"prevalence\":", stdout); lp_fput_json(stdout, fw.prevalence);
    fputs(",\"role_by\":", stdout); lp_fput_json(stdout, fw.role_by);
    fputs(",\"up\":[", stdout);
    for (int i=0; i<fw.nup; i++) { if (i) putchar(','); binding_json(fw.up[i], &fw.id.up[i]); }
    fputs("],\"chains\":[", stdout);
    for (int a_=0; a_<fw.nalt; a_++) { if (a_) putchar(','); putchar('[');
        for (int i=0; i<fw.nchain[a_]; i++) { if (i) putchar(','); binding_json(fw.chain[a_][i], &fw.id.chain[a_][i]); }
        putchar(']'); }
    fputs("],\"frames\":[", stdout);
    for (int i = 0; i < fw.nframe; i++) { if (i) putchar(','); lp_fput_json(stdout, fw.frame[i]); }
    fputs("],\"agreement\":[", stdout);
    for (int i = 0; i < fw.nagreement; i++) { if (i) putchar(','); lp_fput_json(stdout, fw.agreement[i]); }
    fputs("],\"elect\":[", stdout);
    for (int i = 0; i < fw.nelect; i++) { if (i) putchar(','); lp_fput_json(stdout, lp_election_key[fw.elect[i]]); }
    fputs("],\"internal_banks\":[", stdout);
    for (int i = 0; i < fw.ninternal_bank; i++) { if (i) putchar(','); lp_fput_json(stdout, fw.internal_bank[i]); }
    putchar(']');
    json_str_list("refuse_predicate", fw.refuse_predicate, fw.nrefuse_predicate);
    json_str_list("only_predicate", fw.only_predicate, fw.nonly_predicate);
    json_str_list("refuse_witness", fw.refuse_witness, fw.nrefuse_witness);
    json_str_list("property", fw.property, fw.nproperty);
    json_str_list("lateral_relation", fw.lateral_relation, fw.nlateral_relation);
    json_str_list("negate", fw.negate, fw.nnegate);
    json_str_list("negate_relation", fw.negate_relation, fw.nnegate_relation);
    json_str_list("scope_stop", fw.scope_stop, fw.nscope_stop);
    json_str_list("gloss_predicate", fw.gloss_predicate, fw.ngloss_predicate);
    json_str_list("sense_predicate", fw.sense_predicate, fw.nsense_predicate);
    json_str_list("activity", fw.activity, fw.nactivity);
    fputs(",\"weigh\":[", stdout);
    for (int i = 0; i < fw.nweigh; i++) {
        if (i) putchar(',');
        fputs("{\"name\":", stdout); lp_fput_json(stdout, fw.weigh_name[i]);
        printf(",\"weight\":%.17g}", fw.weigh[i]);
    }
    fputs("],\"roles\":[", stdout);
    for (int i = 0; i < fw.nrole; i++) {
        if (i) putchar(',');
        fputs("{\"name\":", stdout); lp_fput_json(stdout, fw.role_name[i]);
        printf(",\"weight\":%.17g}", fw.role[i]);
    }
    fputs("],\"require_mask\":[", stdout);
    for (int i = 0; i < fw.nrequire_mask; i++) {
        if (i) putchar(',');
        fputs("{\"bank\":", stdout); lp_fput_json(stdout, fw.require_mask_bank[i]);
        fputs(",\"value\":", stdout); lp_fput_json(stdout, fw.require_mask_val[i]); putchar('}');
    }
    fputs("],\"forbid_mask\":[", stdout);
    for (int i = 0; i < fw.nforbid_mask; i++) {
        if (i) putchar(',');
        fputs("{\"bank\":", stdout); lp_fput_json(stdout, fw.forbid_mask_bank[i]);
        fputs(",\"value\":", stdout); lp_fput_json(stdout, fw.forbid_mask_val[i]); putchar('}');
    }
    printf("],\"min_tier\":%d,\"max_tier\":%d,\"verifier\":", fw.min_tier, fw.max_tier);
    lp_fput_json(stdout, fw.verifier[0] ? fw.verifier : "none");
    puts("}"); return 0;
}

const char *const lp_election_key[FW_E_KEYS] = {
    "grounds", "continuity", "agree", "cooccur", "walks", "shape", "confidence", "shared", "heads", "lexical"
};

void firmware_say(const Firmware *fw, int op){
    printf("firmware   %s   for %s: k %g, lambda %g, fan %d, hops %d, top %s", fw->path, OPS[op], fw->k, fw->lambda, fw->fan, fw->hops, fw->top_within > 0 ? "within" : "always");
    if (fw->top_within > 0) printf(" %g", fw->top_within);
    if (fw->fact <= 1.0) printf(", a fact at trust %g", fw->fact);
    if (fw->nrefuse_predicate) { printf(", refuses"); for (int i = 0; i < fw->nrefuse_predicate; i++) printf(" %s", fw->refuse_predicate[i]); }
    if (fw->ninternal_bank) {
        printf(", internal banks");
        for (int i = 0; i < fw->ninternal_bank; i++) printf(" %s", fw->internal_bank[i]);
    }
    if (fw->nweigh) printf(", weighs %d kinds of strand", fw->nweigh);
    if (op == FW_PULL) {
        static const char *T[] = { "first", "draw", "ask" };
        printf(", rounds %d of breadth %d, walks %d of %d steps (fan %d), restart %g, sure %g, lift %g, a tie: %s, seed: %s, ooda %d, multitier %d, combine %d",
               fw->rounds, fw->breadth, fw->walks, fw->steps, fw->walk_fan, fw->restart, fw->sure, fw->lift, T[fw->tie],
               fw->seed_session ? "session" : "observation", fw->ooda_rounds, fw->multi_tier, fw->combine_clauses);
    }
    if (fw->nonly_predicate) { printf(", only the heads"); for (int i = 0; i < fw->nonly_predicate; i++) printf(" %s", fw->only_predicate[i]); }
    if (fw->nrefuse_witness) { printf(", refuses what is witnessed by"); for (int i = 0; i < fw->nrefuse_witness; i++) printf(" %s", fw->refuse_witness[i]); }
    printf("\n");
}
