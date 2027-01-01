/* The personality firmware: a pull's decisions, read from a file and never from the records. The knowledge is the
 * records; how they are navigated and how an answer is reached is the firmware, one for each human being
 * (Semantics: Personality firmware). What the file can say is described in firmware/program.firmware.
 *
 *   $LAPLACE_FIRMWARE, or --firmware FILE on a command: the firmware a pull runs under */
#include "query.h"
#include "blake3.h"
#include "internal_firmware.h"
#include "laplace/os.h"
#include "laplace/highway.h"
#include <stdarg.h>
#include <math.h>
#include <limits.h>
#include <errno.h>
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
    errno=0;
    double d_ = strtod(v, &e_);
    if (errno || *e_ || !isfinite(d_)) return fw_fail(err, err_cap, 2, "%s:%d: %s is not a number\n", path, line, v);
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

/* Each active include owns its stream and operation selection. Re-entering
 * an active file is a cycle. Including it again after it returns is valid.
 * Heap frames avoid making the C call stack a limit on program structure. */
typedef struct {
    FILE *stream;
    char *path;
    int line, op;
    size_t index;
    lp_buf bytes;
} FirmwareInput;

static void firmware_close_input(FirmwareInput *input){
    fclose(input->stream);
    lp_buf_free(&input->bytes);
    lp_free(input->path);
}

/* All three paths walk the same include stack. A fast signature guards
 * the resolved cache. Only ICU-decomposed file identities enter the image. */
static int firmware_parse_file(const char *root, int op, Firmware *fw_heap, lp_text *text,
                               lp_id *signature, lp_id *image, char *err, size_t err_cap){
    #define fw (*fw_heap)
    lp_vec(FirmwareInput) sources={0};
    lp_vec(lp_id) signatures={0}, files={0};
    char *pending=lp_alloc(strlen(root)+1), *buf=NULL;
    memcpy(pending,root,strlen(root)+1);
    size_t capacity=0;
    int rc=0;
    while (!rc && (pending || sources.n)) {
        if (pending) {
            for (size_t i=0;i<sources.n;i++) if (!strcmp(sources.v[i].path,pending)) {
                rc=fw_fail(err,err_cap,2,"%s: firmware include cycle\n",pending);
                break;
            }
            if (rc) break;
            FILE *file=fopen(pending,"rb");
            if (!file) {
                rc=fw_fail(err,err_cap,1,"%s: cannot open firmware (LAPLACE_FIRMWARE names the firmware a pull runs under)\n",pending);
                break;
            }
            size_t at=signatures.n;
            lp_push(&signatures,((lp_id){{0}}));
            if (text) lp_push(&files,((lp_id){{0}}));
            lp_push(&sources,((FirmwareInput){.stream=file,.path=pending,.op=-1,.index=at}));
            pending=NULL;
        }
        FirmwareInput *source=sources.v+sources.n-1;
        const char *file_path=source->path;
        /* A record may contain many names. Splitting a line into fixed
         * buffers can turn the tail of a comment into a live directive. */
        ssize_t got=getline(&buf,&capacity,source->stream);
        if (got<0) {
            if (ferror(source->stream) || !feof(source->stream))
                rc=fw_fail(err,err_cap,1,"%s: firmware read failed\n",file_path);
            if (!rc) {
                blake3_hasher h;
                blake3_hasher_init(&h);
                if (source->bytes.n) blake3_hasher_update(&h,source->bytes.b,source->bytes.n);
                blake3_hasher_finalize(&h,signatures.v[source->index].b,sizeof(lp_id));
                if (text) files.v[source->index]=lp_text_decompose(text,source->bytes.b,source->bytes.n,NULL,NULL).id;
            }
            firmware_close_input(source);
            sources.n--;
            continue;
        }
        if (source->line==INT_MAX || memchr(buf,0,(size_t)got)) {
            rc=fw_fail(err,err_cap,2,"%s: invalid firmware record or line number out of range\n",file_path);
            break;
        }
        lp_buf_put(&source->bytes,buf,(size_t)got);
        int line=++source->line, in=source->op;
        char *c = buf; while (*c == ' ' || *c == '\t') c++;
        if (*c == '#' || *c == '\n' || *c == '\r' || !*c) continue;
        char *tok = strtok(c, " \t\r\n"); if (!tok) continue;
        if (!strcmp(tok, "include")) {
            char *inc = strtok(NULL, " \t\r\n");
            if (!inc || inc[0] == '#') {
                rc = fw_fail(err, err_cap, 2, "%s:%d: include FILE\n", file_path, line);
                break;
            }
            size_t prefix=0;
            if (!strchr(inc,'/') && !strchr(inc,'\\')) {
                const char *sl=strrchr(file_path,'/'), *bs=strrchr(file_path,'\\');
                if (bs && (!sl || bs>sl)) sl=bs;
                if (sl) prefix=(size_t)(sl+1-file_path);
            }
            size_t len=strlen(inc);
            if (len>=SIZE_MAX-prefix) {
                rc=fw_fail(err,err_cap,1,"%s:%d: include path length overflow\n",file_path,line);
                break;
            }
            pending=lp_alloc(prefix+len+1);
            memcpy(pending,file_path,prefix);
            memcpy(pending+prefix,inc,len+1);
            continue;
        }
        if (!fw_heap) continue;
        if (!strcmp(tok, "for")) {
            tok = strtok(NULL, " \t\r\n"); in = -2;
            for (int i = 0; tok && i < FW_OPS; i++) if (!strcmp(tok, OPS[i])) in = i;
            source->op=in;
            if (in == -2) rc = fw_fail(err, err_cap, 2, "%s:%d: %s is not an operation of the forward pass (hop, search, translate, follows, pull)\n", file_path, line, tok ? tok : "");
            continue;
        }
        if (in >= 0 && in != op) continue;
        char *v = NULL; double nv = 0.0;
        #define NUM(dst) do { rc = parse_number(file_path, line, tok, &nv, err, err_cap); if (rc) goto done; (dst) = nv; } while (0)
        /* The fixed fields are copied by value with Firmware. A prefix
         * could name a different relation, so reject before storing it. */
        #define FIELD(dst,src) do { \
            size_t size_ = strlen(src); \
            if (size_ >= sizeof(dst)) { \
                rc=fw_fail(err,err_cap,2,"%s:%d: %s exceeds firmware field width\n",file_path,line,tok); \
                goto done; \
            } \
            memcpy((dst),(src),size_+1); \
        } while (0)
        /* Counts address elements through int in the native reader. Reject
         * fractions and overflow before conversion, never round the policy. */
        #define COUNT(dst,minimum) do { \
            NUM(nv); \
            if (nv<(minimum) || nv>INT_MAX || nv!=(int)nv) { \
                rc=fw_fail(err,err_cap,2,"%s:%d: %s requires an integer in [%d,%d]\n",file_path,line,tok,minimum,INT_MAX); \
                goto done; \
            } \
            (dst)=(int)nv; \
        } while (0)
        if (!strcmp(tok, "k")) NUM(fw.k);
        else if (!strcmp(tok, "lambda") || !strcmp(tok, "hop_tax")) {
            NUM(fw.lambda);
            if (fw.lambda < 0 || fw.lambda > 1)
                rc = fw_fail(err, err_cap, 2, "%s:%d: %s must be in [0, 1]\n", file_path, line, tok);
            else {
                if (!fw.has_domain_penalty) fw.domain_penalty = fw.lambda;
                if (!fw.has_witness_decay) fw.witness_decay = fw.lambda;
            }
        }
        else if (!strcmp(tok, "domain_penalty")) {
            NUM(fw.domain_penalty);
            if (fw.domain_penalty < 0 || fw.domain_penalty > 1)
                rc = fw_fail(err, err_cap, 2, "%s:%d: domain_penalty must be in [0, 1]\n", file_path, line);
            else fw.has_domain_penalty = 1;
        }
        else if (!strcmp(tok, "witness_decay")) {
            NUM(fw.witness_decay);
            if (fw.witness_decay < 0)
                rc = fw_fail(err, err_cap, 2, "%s:%d: witness_decay must be >= 0\n", file_path, line);
            else fw.has_witness_decay = 1;
        }
        else if (!strcmp(tok, "confidence_floor")) {
            NUM(fw.confidence_floor);
            if (fw.confidence_floor < 0 || fw.confidence_floor > 1)
                rc = fw_fail(err, err_cap, 2, "%s:%d: confidence_floor must be in [0, 1]\n", file_path, line);
        }
        else if (!strcmp(tok, "fan")) COUNT(fw.fan,1);
        else if (!strcmp(tok, "hops")) COUNT(fw.hops,0);
        else if (!strcmp(tok, "fact")) NUM(fw.fact);
        else if (!strcmp(tok, "emit")) COUNT(fw.emit,1);
        else if (!strcmp(tok, "enough")) { NUM(fw.enough); if (fw.enough < 0 || fw.enough > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: enough is between 0 and 1\n", file_path, line); }
        else if (!strcmp(tok, "ooda")) COUNT(fw.ooda_rounds,0);
        else if (!strcmp(tok, "window")) COUNT(fw.window,1);
        else if (!strcmp(tok, "self")) {
            char *nm = strtok(NULL, "\r\n");
            if (nm) {
                while (*nm == ' ' || *nm == '\t') nm++;
                size_t ml = strlen(nm);
                while (ml && (nm[ml - 1] == ' ' || nm[ml - 1] == '\t')) nm[--ml] = 0;
                if (ml >= 2 && nm[0] == '"' && nm[ml - 1] == '"') { nm[ml - 1] = 0; nm++; }
            }
            if (!nm || !*nm || nm[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: self ENTITY\n", file_path, line);
            else FIELD(fw.self_name, nm);
        } else if (!strcmp(tok, "perspective")) {
            int k_ = 0; char *nm;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (k_ == 4) { rc = fw_fail(err, err_cap, 2, "%s:%d: perspective ATTR2 VAL2 ATTR1 VAL1\n", file_path, line); goto done; }
                FIELD(fw.perspective[k_++], nm);
            }
            if (k_ != 4) rc = fw_fail(err, err_cap, 2, "%s:%d: perspective ATTR2 VAL2 ATTR1 VAL1\n", file_path, line);
            else fw.nperspective = 4;
        }
        else if (!strcmp(tok, "salience")) { NUM(fw.salience_floor); if (fw.salience_floor < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: salience N (>= 0)\n", file_path, line); }
        else if (!strcmp(tok, "multitier")) rc = parse_toggle(file_path, line, tok, &fw.multi_tier, err, err_cap);
        else if (!strcmp(tok, "combine")) rc = parse_toggle(file_path, line, tok, &fw.combine_clauses, err, err_cap);
        else if (!strcmp(tok, "standalone_readings")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: %s requires for pull\n",file_path,line,tok);
            else rc=parse_toggle(file_path,line,tok,&fw.standalone_readings,err,err_cap);
        }
        else if (!strcmp(tok,"loss_inline_windows")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: %s requires for pull\n",file_path,line,tok);
            else rc=parse_toggle(file_path,line,tok,&fw.loss_inline_windows,err,err_cap);
        }
        else if (!strcmp(tok, "loss_claim_endpoints") || !strcmp(tok,"loss_windows")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: %s requires for pull\n",file_path,line,tok);
            else rc=parse_toggle(file_path,line,tok,!strcmp(tok,"loss_windows") ?
                                 &fw.loss_windows : &fw.loss_claim_endpoints,err,err_cap);
        }
        else if (!strcmp(tok, "loss_exclude_refused") || !strcmp(tok, "loss_exclude_internal")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: %s requires for pull\n",file_path,line,tok);
            else rc=parse_toggle(file_path,line,tok,!strcmp(tok,"loss_exclude_refused") ?
                                  &fw.loss_exclude_refused : &fw.loss_exclude_internal,err,err_cap);
        }
        else if (!strcmp(tok, "evidence_layers")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: evidence_layers requires for pull\n",file_path,line);
            else rc=parse_toggle(file_path,line,tok,&fw.evidence_layers,err,err_cap);
        }
        else if (!strcmp(tok, "top")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "always")) fw.top_within = 0;
            else if (v && !strcmp(v, "within")) NUM(fw.top_within);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: top always | within N\n", file_path, line);
        } else if (!strcmp(tok, "order")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "witness")) fw.order_witness = 1;
            else if (v && !strcmp(v, "standing")) fw.order_witness = 0;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: order witness | standing\n", file_path, line);
        } else if (!strcmp(tok, "prevalence")) {
            char *rest = strtok(NULL, "\r\n"); while (rest && (*rest == ' ' || *rest == '\t')) rest++;
            if (!rest || !*rest) rc = fw_fail(err, err_cap, 2, "%s:%d: prevalence RELATION\n", file_path, line);
            else {
                FIELD(fw.prevalence,rest);
                fw.prevalence_pair = !strcmp(rest, "pair");
                size_t L = strlen(fw.prevalence);
                while (L && (fw.prevalence[L - 1] == ' ' || fw.prevalence[L - 1] == '\t')) fw.prevalence[--L] = 0;
            }
        } else if (!strcmp(tok, "frames")) {
            if (in != FW_PULL || fw.nframe)
                rc = fw_fail(err, err_cap, 2, "%s:%d: frames requires one declaration under for pull\n", file_path, line);
            else {
                rc = names_chk(fw.frame, &fw.nframe, FB_COUNT, file_path, line, err, err_cap);
                if (!rc && fw.nframe != FB_COUNT && fw.nframe != FB_OCCURRENCE)
                    rc = fw_fail(err, err_cap, 2, "%s:%d: frames requires %d or %d vocabulary operands\n", file_path, line, FB_OCCURRENCE, FB_COUNT);
            }
        } else if (!strcmp(tok, "agreement")) {
            if (in != FW_PULL || !fw.nframe || fw.nagreement)
                rc = fw_fail(err, err_cap, 2, "%s:%d: declare agreement once after frames under for pull\n", file_path, line);
            else {
                rc = names_chk(fw.agreement, &fw.nagreement, FW_NAMES, file_path, line, err, err_cap);
                if (!rc && (!fw.nagreement || fw.nagreement%2))
                    rc = fw_fail(err, err_cap, 2, "%s:%d: agreement requires attribute and value pairs\n", file_path, line);
            }
        } else if (!strcmp(tok, "role_frame")) {
            if (in != FW_PULL || !fw.nframe || fw.nrole_frame)
                rc = fw_fail(err, err_cap, 2, "%s:%d: declare role_frame once after frames under for pull\n", file_path, line);
            else {
                rc = names_chk(fw.role_frame, &fw.nrole_frame, FW_NAMES, file_path, line, err, err_cap);
                if (!rc && (fw.nrole_frame < 5 || ((fw.nrole_frame - 3) % 2)))
                    rc = fw_fail(err, err_cap, 2, "%s:%d: role_frame requires 3 schema relations plus role/frame pairs\n", file_path, line);
            }
        } else if (!strcmp(tok, "role_predicate_class")) {
            if (in != FW_PULL || !fw.nrole_frame)
                rc = fw_fail(err, err_cap, 2, "%s:%d: declare role_predicate_class after role_frame under for pull\n", file_path, line);
            else {
                int before = fw.nrole_pred_class;
                rc = names_chk(fw.role_pred_class, &fw.nrole_pred_class, FW_NAMES, file_path, line, err, err_cap);
                if (!rc && fw.nrole_pred_class - before != 3)
                    rc = fw_fail(err, err_cap, 2, "%s:%d: role_predicate_class requires ROLE RELATION VALUE\n", file_path, line);
            }
        } else if (!strcmp(tok, "property")) {
            if (in!=FW_PULL) rc=fw_fail(err,err_cap,2,"%s:%d: property requires for pull\n",file_path,line);
            else {
                rc=names_chk(fw.property,&fw.nproperty,FW_PROP_NAMES,file_path,line,err,err_cap);
                if (!rc && fw.nproperty%2)
                    rc=fw_fail(err,err_cap,2,"%s:%d: property requires highway list and predicate pairs\n",file_path,line);
            }
        } else if (!strcmp(tok, "internal")) {
            v = strtok(NULL, " \t\r\n");
            if (in != FW_PULL || !v || strcmp(v, "bank"))
                rc = fw_fail(err, err_cap, 2, "%s:%d: expected internal bank NAME... under for pull\n", file_path, line);
            else rc = names_chk(fw.internal_bank, &fw.ninternal_bank, FW_NAMES, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "only")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "predicate")) rc = names_chk(fw.only_predicate, &fw.nonly_predicate, FW_NAMES, file_path, line, err, err_cap);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: only predicate NAME...\n", file_path, line);
        } else if (!strcmp(tok, "refuse")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "predicate")) rc = names_chk(fw.refuse_predicate, &fw.nrefuse_predicate, FW_NAMES, file_path, line, err, err_cap);
            else if (v && !strcmp(v, "witness")) rc = names_chk(fw.refuse_witness, &fw.nrefuse_witness, FW_NAMES, file_path, line, err, err_cap);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: refuse predicate NAME... | witness NAME...\n", file_path, line);
        } else if (!strcmp(tok, "lateral")) rc = names_chk(fw.lateral_relation, &fw.nlateral_relation, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "specialize")) rc = names_chk(fw.specialize_relation, &fw.nspecialize_relation, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "generalize")) rc = names_chk(fw.generalize_relation, &fw.ngeneralize_relation, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "attribute_predicate")) rc = names_chk(fw.attribute_predicate, &fw.nattribute_predicate, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok,"band") || !strcmp(tok,"read_selector")) {
            bool band=!strcmp(tok,"band");
            char key[sizeof fw.read_key[0]], ordinal[16];
            char *number=band ? strtok(NULL," \t\r\n") : NULL;
            char *name=strtok(NULL," \t\r\n");
            snprintf(ordinal,sizeof ordinal,"%d",fw.nbands+1);
            int start=fw.nread;
            if (band && (!number || strcmp(number,ordinal) || fw.nbands>=31))
                rc=fw_fail(err,err_cap,2,"%s:%d: expected successive band numbers 1..31\n",file_path,line);
            else if (!name || strpbrk(name,"/#\"") ||
                     (band ? snprintf(key,sizeof key,"g/%s/%s",ordinal,name)
                           : snprintf(key,sizeof key,"s/%s",name)) >= (int)sizeof key)
                rc=fw_fail(err,err_cap,2,"%s:%d: invalid reader section name\n",file_path,line);
            else {
                if (!band && strcmp(name,"label") && strcmp(name,"gloss") && strcmp(name,"locale") &&
                    strcmp(name,"descriptions") && strcmp(name,"lexical") &&
                    strcmp(name,"sense_link") && strcmp(name,"sense_gloss") && strcmp(name,"edition_gloss") &&
                    strcmp(name,"locale_seed") && strcmp(name,"locale_expand"))
                    rc=fw_fail(err,err_cap,2,"%s:%d: unknown read_selector %s\n",file_path,line,name);
                for (int i=0;!rc && i<start;i++) {
                    const char *prior=fw.read_key[i];
                    if (*prior==*key && !strcmp(strrchr(prior,'/')+1,name))
                        rc=fw_fail(err,err_cap,2,"%s:%d: repeated reader section %s\n",file_path,line,name);
                }
                if (!rc) rc=names_chk(fw.read_name,&fw.nread,FW_NAMES,file_path,line,err,err_cap);
                if (!rc && !band && (!strcmp(name,"locale") || !strcmp(name,"sense_link")) && fw.nread-start!=1)
                    rc=fw_fail(err,err_cap,2,"%s:%d: %s requires one predicate\n",file_path,line,name);
                if (!rc) {
                    for (int i=start;i<fw.nread;i++) strcpy(fw.read_key[i],key);
                    if (band) fw.nbands++;
                }
            }
        }
        else if (!strcmp(tok, "rivalry_prominence")) rc = names_chk(fw.rivalry_prominence, &fw.nrivalry_prominence, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "rivalry_exclusive")) rc = names_chk(fw.rivalry_exclusive, &fw.nrivalry_exclusive, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "taxonomic_equiv")) rc = names_chk(fw.taxonomic_equiv, &fw.ntaxonomic_equiv, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "taxonomic_isa")) rc = names_chk(fw.taxonomic_isa, &fw.ntaxonomic_isa, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "taxonomic_sub")) rc = names_chk(fw.taxonomic_sub, &fw.ntaxonomic_sub, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "negate")) rc = names_chk(fw.negate, &fw.nnegate, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "negate_relation")) rc = names_chk(fw.negate_relation, &fw.nnegate_relation, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "scope_stop")) rc = names_chk(fw.scope_stop, &fw.nscope_stop, FW_NAMES, file_path, line, err, err_cap);
        else if (!strcmp(tok, "weigh")) {
            double w; NUM(w);
            if (w < 0 || w > 1) { rc = fw_fail(err, err_cap, 2, "%s:%d: a weight is between 0 and 1\n", file_path, line); goto done; }
            int before = fw.nweigh;
            rc = names_chk(fw.weigh_name, &fw.nweigh, FW_WEIGHS, file_path, line, err, err_cap);
            if (!rc) {
                for (int wi = before; wi < fw.nweigh; wi++) fw.weigh[wi] = w;
            }
        } else if (!strcmp(tok, "role")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "by")) {
                v = strtok(NULL, " \t\r\n");
                if (!v) rc = fw_fail(err, err_cap, 2, "%s:%d: role by KIND\n", file_path, line);
                else FIELD(fw.role_by,v);
            } else {
                errno=0;
                char *e_ = NULL; double w = v ? strtod(v, &e_) : -1; char *nm;
                if (!v || errno || *e_ || !isfinite(w) || w < 0 || w > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: role by KIND | role N VALUE... (N between 0 and 1)\n", file_path, line);
                else while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                    if (fw.nrole >= FW_WEIGHS) { rc = fw_fail(err, err_cap, 2, "%s:%d: more roles than a firmware holds\n", file_path, line); goto done; }
                    FIELD(fw.role_name[fw.nrole],nm); fw.role[fw.nrole++] = w;
                }
            }
        } else if (!strcmp(tok, "walks")) COUNT(fw.walks,0);
        else if (!strcmp(tok, "rounds")) COUNT(fw.rounds,1);
        else if (!strcmp(tok, "breadth")) COUNT(fw.breadth,1);
        else if (!strcmp(tok, "nearest")) COUNT(fw.nearest,0);
        else if (!strcmp(tok, "walkfan")) COUNT(fw.walk_fan,1);
        else if (!strcmp(tok, "steps")) COUNT(fw.steps,0);
        else if (!strcmp(tok, "restart")) { NUM(fw.restart); if (fw.restart < 0 || fw.restart > 1) rc = fw_fail(err, err_cap, 2, "%s:%d: restart is between 0 and 1\n", file_path, line); }
        else if (!strcmp(tok, "sure")) { NUM(fw.sure); if (fw.sure < 0) rc = fw_fail(err, err_cap, 2, "%s:%d: sure N (standard errors)\n", file_path, line); }
        else if (!strcmp(tok, "lift")) { NUM(fw.lift); if (fw.lift < 1) rc = fw_fail(err, err_cap, 2, "%s:%d: lift is at least 1\n", file_path, line); }
        else if (!strcmp(tok, "tie")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "first")) fw.tie = FW_TIE_FIRST;
            else if (v && !strcmp(v, "draw")) fw.tie = FW_TIE_DRAW;
            else if (v && !strcmp(v, "ask")) fw.tie = FW_TIE_ASK;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: tie first | draw | ask\n", file_path, line);
        } else if (!strcmp(tok, "seed")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "observation")) fw.seed_session = 0;
            else if (v && !strcmp(v, "session")) fw.seed_session = 1;
            else rc = fw_fail(err, err_cap, 2, "%s:%d: seed observation | session\n", file_path, line);
        } else if (!strcmp(tok, "elect")) {
            char *nm; fw.nelect = 0;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                int k = -1; for (int i = 0; i < FW_E_KEYS; i++) if (!strcmp(nm, lp_election_key[i])) k = i;
                if (k < 0 || fw.nelect >= FW_E_KEYS) { rc = fw_fail(err, err_cap, 2, "%s:%d: elect KEY... (grounds continuity agree heads cooccur walks shape confidence shared lexical bindings)\n", file_path, line); goto done; }
                fw.elect[fw.nelect++] = k;
            }
            if (!fw.nelect) rc = fw_fail(err, err_cap, 2, "%s:%d: elect KEY...\n", file_path, line);
        } else if (!strcmp(tok, "shape")) {
            v = strtok(NULL, " \t\r\n");
            if (v && !strcmp(v, "frechet")) fw.shape = FW_FRECHET;
            else if (v && (!strcmp(v, "sub") || !strcmp(v, "frechet_sub"))) fw.shape = FW_FRECHET_SUB;
            else if (v && !strcmp(v, "hausdorff")) fw.shape = FW_HAUSDORFF;
            else if (v && !strcmp(v, "dtw")) fw.shape = FW_DTW;
            else if (v && !strcmp(v, "outliers")) { fw.shape = FW_OUTLIERS; NUM(fw.shape_n); }
            else if (v && !strcmp(v, "edr")) { fw.shape = FW_EDR; NUM(fw.shape_n); }
            else rc = fw_fail(err, err_cap, 2, "%s:%d: shape frechet | sub | outliers N | dtw | edr N | hausdorff\n", file_path, line);
        } else if (!strcmp(tok, "take") && in == FW_PULL) {
            v = strtok(NULL, " \t\r\n");
            if (fw.ntake >= FW_TAKES) { rc = fw_fail(err, err_cap, 2, "%s:%d: more steps than a pull takes (%d)\n", file_path, line, FW_TAKES); goto done; }
            int what = v && !strcmp(v, "chain") ? FW_TAKE_CHAIN : v && !strcmp(v, "fact") ? FW_TAKE_FACT : v && !strcmp(v, "segment") ? FW_TAKE_SEGMENT : v && !strcmp(v, "attestations") ? FW_TAKE_ATTESTATIONS : v && !strcmp(v, "constituents") ? FW_TAKE_CONSTITUENTS : -1;
            if (what < 0) { rc = fw_fail(err, err_cap, 2, "%s:%d: take fact | segment | attestations N | constituents N | chain N RELATION...\n", file_path, line); goto done; }
            fw.take[fw.ntake].what = what;
            if (what == FW_TAKE_ATTESTATIONS || what == FW_TAKE_CONSTITUENTS || what == FW_TAKE_CHAIN) COUNT(fw.take[fw.ntake].n,0);
            else fw.take[fw.ntake].n = 1;
            fw.ntake++;
            if (what == FW_TAKE_CHAIN) {
                char *nm; fw.nalt = 1; memset(fw.nchain, 0, sizeof fw.nchain);
                while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                    if (!strcmp(nm, "|")) {
                        if (!fw.nchain[fw.nalt-1] || fw.nalt>=FW_ALTS) {
                            rc=fw_fail(err,err_cap,2,"%s:%d: empty or excess chain alternative\n",file_path,line);
                            goto done;
                        }
                        fw.nalt++;
                        continue;
                    }
                    int a_ = fw.nalt - 1;
                    if (fw.nchain[a_]>=FW_CHAIN) {
                        rc=fw_fail(err,err_cap,2,"%s:%d: chain exceeds firmware representation\n",file_path,line);
                        goto done;
                    }
                    FIELD(fw.chain[a_][fw.nchain[a_]++],nm);
                }
                if (!fw.nchain[fw.nalt-1]) rc = fw_fail(err, err_cap, 2, "%s:%d: take chain N RELATION...\n", file_path, line);
            }
        } else if (!strcmp(tok, "lexicalization") && (in == FW_TRANSLATE || in == FW_PULL)) {
            int k_ = 0; char *nm;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (k_==4) { rc=fw_fail(err,err_cap,2,"%s:%d: excess lexicalization field\n",file_path,line); goto done; }
                FIELD(fw.lexical[k_++],nm);
            }
            if (k_ != 4) rc = fw_fail(err, err_cap, 2, "%s:%d: lexicalization RECIPE THING LANGUAGE CONCEPT\n", file_path, line);
        } else if (!strcmp(tok, "gloss") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_ || a_[0] == '#' || b_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: gloss RECIPE NAME\n", file_path, line);
            else { FIELD(fw.gloss[0],a_); FIELD(fw.gloss[1],b_); }
        } else if (!strcmp(tok, "usages") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_ || a_[0] == '#' || b_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: usages RECIPE NAME\n", file_path, line);
            else { FIELD(fw.usages[0],a_); FIELD(fw.usages[1],b_); }
        } else if (!strcmp(tok, "equivalent_keys") && (in == FW_TRANSLATE || in == FW_PULL)) {
            char *name=strtok(NULL," \t\r\n");
            char *extra=strtok(NULL," \t\r\n");
            if (!name || *name=='#' || strlen(name)>=sizeof fw.equivalent_keys || (extra && *extra!='#') || !fw.nequiv)
                rc=fw_fail(err,err_cap,2,"%s:%d: equivalent_keys NAMESPACE must follow equivalent\n",file_path,line);
            else strcpy(fw.equivalent_keys,name);
        } else if (!strcmp(tok, "equivalent") && (in == FW_TRANSLATE || in == FW_PULL)) {
            fw.equivalent_keys[0]=0;
            char *nm; int k_ = 0;
            /* Reject declarations outside the firmware representation. A prefix
             * would change which languages resolve without an error. */
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (k_ >= FW_NAMES + 1 || strlen(nm) >= sizeof fw.equiv[0]) {
                    rc = fw_fail(err, err_cap, 2, "%s:%d: equivalent exceeds firmware name count or width\n", file_path, line);
                    goto done;
                }
                strcpy(fw.equiv[k_++], nm);
            }
            if (k_ < 2) rc = fw_fail(err, err_cap, 2, "%s:%d: equivalent RECIPE NAME...\n", file_path, line);
            else fw.nequiv = k_ - 1;
        } else if ((!strcmp(tok, "up") || !strcmp(tok, "language")) && in == FW_TRANSLATE) {
            rc = fw_fail(err, err_cap, 2, "%s:%d: %s: translate reads its way from the recipe's own declarations: lexicalization RECIPE THING LANGUAGE CONCEPT\n", file_path, line, tok);
        } else if (!strcmp(tok, "activity") && in == FW_PULL) {
            rc = names_chk(fw.activity, &fw.nactivity, FW_CHAIN, file_path, line, err, err_cap);
            if (!rc && fw.nactivity < 4)
                rc = fw_fail(err, err_cap, 2, "%s:%d: activity FORM SUPERCLASS MEMBERSHIP RELATION...\n", file_path, line);
        } else if (!strcmp(tok, "up") && in == FW_PULL) {
            char *nm; fw.nup = 0;
            while ((nm = strtok(NULL, " \t\r\n")) && nm[0] != '#') {
                if (fw.nup >= FW_CHAIN) { rc = fw_fail(err, err_cap, 2, "%s:%d: more steps than a chain holds (%d)\n", file_path, line, FW_CHAIN); goto done; }
                FIELD(fw.up[fw.nup++],nm);
            }
            if (!fw.nup) rc = fw_fail(err, err_cap, 2, "%s:%d: up RELATION...\n", file_path, line);
        } else if (!strcmp(tok, "gloss_predicate") && (in < 0 || in == FW_PULL || in == FW_TRANSLATE)) {
            rc = names_chk(fw.gloss_predicate, &fw.ngloss_predicate, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "gloss_reading") && in == FW_PULL) {
            rc = names_chk(fw.gloss_reading, &fw.ngloss_reading, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "subclass_reading") && in == FW_PULL) {
            rc = names_chk(fw.subclass_reading, &fw.nsubclass_reading, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "copula_arc") && in == FW_PULL) {
            rc = names_chk(fw.copula_arc, &fw.ncopula_arc, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "catalog_type") && in == FW_PULL) {
            rc = names_chk(fw.catalog_type, &fw.ncatalog_type, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "catalog_start") && in == FW_PULL) {
            rc = names_chk(fw.catalog_start, &fw.ncatalog_start, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "observation_witness") && in == FW_PULL) {
            rc = names_chk(fw.observation_witness, &fw.nobservation_witness, FW_NAMES, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "catalog_end") && in == FW_PULL) {
            rc = names_chk(fw.catalog_end, &fw.ncatalog_end, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "subclass_link") && in == FW_PULL) {
            rc = names_chk(fw.subclass_link, &fw.nsubclass_link, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "translate_reading") && in == FW_PULL) {
            rc = names_chk(fw.translate_reading, &fw.ntranslate_reading, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "provenance_reading") && in == FW_PULL) {
            rc = names_chk(fw.provenance_reading, &fw.nprovenance_reading, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "label_reading") && in == FW_PULL) {
            rc = names_chk(fw.label_reading, &fw.nlabel_reading, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "provenance_predicate") && in == FW_PULL) {
            rc = names_chk(fw.provenance_predicate, &fw.nprovenance_predicate, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_sub") && in == FW_PULL) {
            rc = names_chk(fw.arith_sub, &fw.narith_sub, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_add") && in == FW_PULL) {
            rc = names_chk(fw.arith_add, &fw.narith_add, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_mul") && in == FW_PULL) {
            rc = names_chk(fw.arith_mul, &fw.narith_mul, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_currency") && in == FW_PULL) {
            rc = names_chk(fw.arith_currency, &fw.narith_currency, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_freq") && in == FW_PULL) {
            rc = names_chk(fw.arith_freq, &fw.narith_freq, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_hour") && in == FW_PULL) {
            rc = names_chk(fw.arith_hour, &fw.narith_hour, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "arith_ratio") && in == FW_PULL) {
            rc = names_chk(fw.arith_ratio, &fw.narith_ratio, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "transfer_acquire") && in == FW_PULL) {
            rc = names_chk(fw.transfer_acquire, &fw.ntransfer_acquire, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "transfer_release") && in == FW_PULL) {
            rc = names_chk(fw.transfer_release, &fw.ntransfer_release, FW_CHAIN * 2, file_path, line, err, err_cap);
        } else if (!strcmp(tok,"chess_concepts") && in==FW_PULL) {
            rc=names_chk(fw.chess_concepts,&fw.nchess_concepts,7,file_path,line,err,err_cap);
            if (!rc && fw.nchess_concepts!=7)
                rc=fw_fail(err,err_cap,2,"%s:%d: chess_concepts requires the six pieces and castling\n",file_path,line);
            for (int i=0;!rc && i<fw.nchess_concepts;i++)
                for (int j=0;j<i;j++) if (!strcmp(fw.chess_concepts[i],fw.chess_concepts[j]))
                    rc=fw_fail(err,err_cap,2,"%s:%d: repeated chess concept\n",file_path,line);
        } else if (!strcmp(tok,"chess_context") && in==FW_PULL) {
            rc=names_chk(fw.chess_context,&fw.nchess_context,FW_CHAIN,file_path,line,err,err_cap);
        } else if (!strcmp(tok,"chess_queenside") && in==FW_PULL) {
            rc=names_chk(fw.chess_queenside,&fw.nchess_queenside,FW_CHAIN,file_path,line,err,err_cap);
        } else if (!strcmp(tok,"chess_kingside") && in==FW_PULL) {
            rc=names_chk(fw.chess_kingside,&fw.nchess_kingside,FW_CHAIN,file_path,line,err,err_cap);
        } else if (!strcmp(tok, "polar_concepts") && in == FW_PULL) {
            rc = names_chk(fw.polar, &fw.npolar, 2, file_path, line, err, err_cap);
            if (!rc && (fw.npolar != 2 || !strcmp(fw.polar[0],fw.polar[1])))
                rc = fw_fail(err,err_cap,2,"%s:%d: polar_concepts needs distinct affirmative and negative concepts\n",file_path,line);
        } else if (!strcmp(tok,"polar_evidence") && in==FW_PULL) {
            rc=names_chk(fw.polar_evidence,&fw.npolar_evidence,4,file_path,line,err,err_cap);
            if (!rc && fw.npolar_evidence!=3 && fw.npolar_evidence!=4)
                rc=fw_fail(err,err_cap,2,"%s:%d: polar_evidence ATTR COMPARATIVE EXAMPLE_RELATION [SUPERLATIVE]\n",file_path,line);
        } else if (!strcmp(tok,"polar_terminals") && in==FW_PULL) {
            rc=names_chk(fw.polar_terminals,&fw.npolar_terminals,FW_CHAIN,file_path,line,err,err_cap);
            for (int i=0;!rc && i<fw.npolar_terminals;i++){
                size_t n=strlen(fw.polar_terminals[i]),at=0;
                uint32_t cp;
                if (!lp_utf8_next((const uint8_t *)fw.polar_terminals[i],n,&at,&cp) || at!=n)
                    rc=fw_fail(err,err_cap,2,"%s:%d: polar_terminals requires single codepoints\n",file_path,line);
            }
        } else if (!strcmp(tok,"kinship_gender") && in==FW_PULL) {
            rc=names_chk(fw.kinship_gender,&fw.nkinship_gender,3,file_path,line,err,err_cap);
            if (!rc && (fw.nkinship_gender!=3 || !strcmp(fw.kinship_gender[1],fw.kinship_gender[2])))
                rc=fw_fail(err,err_cap,2,"%s:%d: kinship_gender ATTR M_VALUE F_VALUE\n",file_path,line);
        } else if (!strcmp(tok,"genitive") && in==FW_PULL) {
            rc=names_chk(fw.genitive,&fw.ngenitive,3,file_path,line,err,err_cap);
            if (!rc && fw.ngenitive!=3)
                rc=fw_fail(err,err_cap,2,"%s:%d: genitive ATTR VALUE DEPENDENCY\n",file_path,line);
        } else if (!strcmp(tok, "possessive_feature") && in == FW_PULL) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_) rc = fw_fail(err, err_cap, 2, "%s:%d: possessive_feature ATTR VALUE\n", file_path, line);
            else { FIELD(fw.possessive_feature[0], a_); FIELD(fw.possessive_feature[1], b_); fw.npossessive_feature = 2; }
        } else if (!strcmp(tok, "article_feature") && in == FW_PULL) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_) rc = fw_fail(err, err_cap, 2, "%s:%d: article_feature ATTR VALUE\n", file_path, line);
            else { FIELD(fw.article_feature[0], a_); FIELD(fw.article_feature[1], b_); fw.narticle_feature = 2; }
        } else if (!strcmp(tok, "abbr_feature") && in == FW_PULL) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_) rc = fw_fail(err, err_cap, 2, "%s:%d: abbr_feature ATTR VALUE\n", file_path, line);
            else { FIELD(fw.abbr_feature[0], a_); FIELD(fw.abbr_feature[1], b_); fw.nabbr_feature = 2; }
        } else if (!strcmp(tok, "kinship") && in == FW_PULL) {
            char *c_ = strtok(NULL, " \t\r\n"), *w_ = strtok(NULL, " \t\r\n"),
                 *g_ = strtok(NULL, " \t\r\n"), *k_ = strtok(NULL, " \t\r\n");
            if (!c_ || !w_ || !g_ || !k_)
                rc = fw_fail(err, err_cap, 2, "%s:%d: kinship CILI WORD GENDER CANONICAL\n", file_path, line);
            else if (fw.nkinship >= 64)
                rc = fw_fail(err, err_cap, 2, "%s:%d: too many kinship declarations\n", file_path, line);
            else {
                int idx = fw.nkinship++;
                FIELD(fw.kinship[idx].concept, c_);
                FIELD(fw.kinship[idx].word, w_);
                fw.kinship[idx].gender = (!strcmp(g_, "M")) ? 1 : (!strcmp(g_, "F") ? 2 : 0);
                fw.kinship[idx].canonical = atoi(k_) != 0 ? 1 : 0;
            }
        } else if (!strcmp(tok, "sense_predicate") && (in < 0 || in == FW_PULL || in == FW_TRANSLATE)) {
            rc = names_chk(fw.sense_predicate, &fw.nsense_predicate, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "label_predicate") && in == FW_PULL) {
            rc = names_chk(fw.label_predicate, &fw.nlabel_predicate, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "response_predicate") && in == FW_PULL) {
            rc = names_chk(fw.response_predicate, &fw.nresponse_predicate, FW_CHAIN, file_path, line, err, err_cap);
        } else if (!strcmp(tok, "language") && in == FW_PULL) {
            char *a_ = strtok(NULL, " \t\r\n"), *b_ = strtok(NULL, " \t\r\n");
            if (!a_ || !b_) rc = fw_fail(err, err_cap, 2, "%s:%d: language HELD-BY SAYS\n", file_path, line);
            else { FIELD(fw.language[0],a_); FIELD(fw.language[1],b_); }
        } else if (!strcmp(tok, "tier")) {
            char *a_ = strtok(NULL, " \t\r\n");
            if (!a_) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MIN [MAX]\n", file_path, line);
            else {
                char *e1 = NULL; long lo = strtol(a_, &e1, 10);
                if (*e1 || lo < 0 || lo > 32767) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MIN must be 0..32767\n", file_path, line);
                else {
                    fw.min_tier = (int)lo;
                    char *b_ = strtok(NULL, " \t\r\n");
                    if (b_ && b_[0] != '#') {
                        char *e2 = NULL; long hi = strtol(b_, &e2, 10);
                        if (*e2 || hi < lo || hi > 32767) rc = fw_fail(err, err_cap, 2, "%s:%d: tier MAX must be >= MIN\n", file_path, line);
                        else fw.max_tier = (int)hi;
                    }
                }
            }
        } else if (!strcmp(tok, "verifier")) {
            char *a_ = strtok(NULL, " \t\r\n");
            if (!a_ || a_[0] == '#') rc = fw_fail(err, err_cap, 2, "%s:%d: verifier NAME\n", file_path, line);
            else FIELD(fw.verifier,a_);
        } else if (!strcmp(tok, "require") || !strcmp(tok, "forbid")) {
            int is_req = !strcmp(tok, "require");
            char *what = strtok(NULL, " \t\r\n"), *bk = strtok(NULL, " \t\r\n"), *val = strtok(NULL, " \t\r\n");
            if (!what || strcmp(what, "mask") || !bk || !val || val[0] == '#') {
                rc = fw_fail(err, err_cap, 2, "%s:%d: %s mask BANK VALUE\n", file_path, line, tok);
            } else if (is_req) {
                if (fw.nrequire_mask >= FW_NAMES) rc = fw_fail(err, err_cap, 2, "%s:%d: too many require mask directives\n", file_path, line);
                else { FIELD(fw.require_mask_bank[fw.nrequire_mask],bk); FIELD(fw.require_mask_val[fw.nrequire_mask],val); fw.nrequire_mask++; }
            } else {
                if (fw.nforbid_mask >= FW_NAMES) rc = fw_fail(err, err_cap, 2, "%s:%d: too many forbid mask directives\n", file_path, line);
                else { FIELD(fw.forbid_mask_bank[fw.nforbid_mask],bk); FIELD(fw.forbid_mask_val[fw.nforbid_mask],val); fw.nforbid_mask++; }
            }
        } else if (!strcmp(tok, "discovery_rounds")) {
            if(in!=FW_PULL || fw.discovery_rounds || fw.discover)
                rc=fw_fail(err,err_cap,2,"%s:%d: expected one discovery policy under for pull\n",file_path,line);
            else {
                COUNT(fw.discovery_rounds,1);
                char *extra=strtok(NULL," \t\r\n");
                if(extra && *extra!='#') rc=fw_fail(err,err_cap,2,"%s:%d: unexpected discovery argument\n",file_path,line);
            }
        } else if (!strcmp(tok, "discover")) {
            char *extra=strtok(NULL, " \t\r\n");
            bool paths=extra && !strcmp(extra,"children");
            if(paths) extra=strtok(NULL," \t\r\n");
            if(in!=FW_PULL || fw.discover || fw.discovery_rounds || (extra && *extra!='#'))
                rc=fw_fail(err,err_cap,2,"%s:%d: expected one discover [children] under for pull\n",file_path,line);
            else {fw.discover=1;fw.discover_paths=paths;}
        } else if (!strcmp(tok, "contrast")) {
            char *rel = strtok(NULL, " \t\r\n"), *obj = strtok(NULL, " \t\r\n"), *extra = strtok(NULL, " \t\r\n");
            bool controls=extra && !strcmp(extra,"controls");
            if(controls) extra=strtok(NULL," \t\r\n");
            if (in != FW_PULL || !rel || !obj || *obj == '#' || (extra && *extra != '#') || fw.contrast_relation[0])
                rc = fw_fail(err, err_cap, 2, "%s:%d: expected one contrast RELATION OBJECT [controls] under for pull\n", file_path, line);
            else { FIELD(fw.contrast_relation,rel); FIELD(fw.contrast_object,obj); fw.contrast_controls=controls; }
        } else if (!strcmp(tok, "declaration")) {
            char *binding = strtok(NULL, " \t\r\n"), *extra = strtok(NULL, " \t\r\n");
            if (in != FW_PULL || !binding || binding[0] != '@' || (extra && *extra != '#') || fw.declaration_relation[0])
                rc = fw_fail(err, err_cap, 2, "%s:%d: expected one declaration @RECIPE/FIELD under for pull\n", file_path, line);
            else FIELD(fw.declaration_relation, binding);
        } else if (!strcmp(tok, "operation")) {
            char *not_rel = strtok(NULL, " \t\r\n"), *def_rel = strtok(NULL, " \t\r\n");
            if (in != FW_PULL || !not_rel || !def_rel || not_rel[0] != '@' || def_rel[0] != '@')
                rc = fw_fail(err, err_cap, 2, "%s:%d: operation @RECIPE/NOTATION @RECIPE/DEFINITION under for pull\n", file_path, line);
            else { FIELD(fw.operation_notation, not_rel); FIELD(fw.operation_definition, def_rel); }
        } else if (!strcmp(tok, "novelty")) {
            double na = 0.0, nf = 0.0;
            NUM(na); NUM(nf);
            if (na < 0.0 || na > 1.0 || nf < 0.0 || nf > 1.0)
                rc = fw_fail(err, err_cap, 2, "%s:%d: novelty ANCHOR FLOOR must be in [0, 1]\n", file_path, line);
            else { fw.novelty_anchor = na; fw.novelty_floor = nf; }
        } else if (!strcmp(tok, "planner")) {
            char *key; int any = 0;
            while ((key = strtok(NULL, " \t\r\n")) && key[0] != '#') {
                double val = 0.0;
                rc = parse_number(file_path, line, key, &val, err, err_cap);
                if (rc) goto done;
                if (val < 0.0) { rc = fw_fail(err, err_cap, 2, "%s:%d: planner %s must be >= 0\n", file_path, line, key); goto done; }
                if (!strcmp(key, "relax")) fw.planner_w_relax = val;
                else if (!strcmp(key, "intersect")) fw.planner_w_intersect = val;
                else if (!strcmp(key, "extend")) fw.planner_w_extend = val;
                else if (!strcmp(key, "discriminate")) fw.planner_w_discriminate = val;
                else if (!strcmp(key, "emit")) {
                    if (val > 1.0) { rc = fw_fail(err, err_cap, 2, "%s:%d: planner emit must be in [0, 1]\n", file_path, line); goto done; }
                    fw.planner_emit_floor = val;
                } else {
                    rc = fw_fail(err, err_cap, 2, "%s:%d: unknown planner key %s (relax, intersect, extend, discriminate, emit)\n", file_path, line, key);
                    goto done;
                }
                any = 1;
            }
            if (!any) rc = fw_fail(err, err_cap, 2, "%s:%d: planner (relax|intersect|extend|discriminate|emit N)...\n", file_path, line);
        } else if (!strcmp(tok, "voice")) {
            char *kind = strtok(NULL, " \t\r\n");
            char *msg = strtok(NULL, "\r\n");
            if (msg) {
                while (*msg == ' ' || *msg == '\t') msg++;
                size_t ml = strlen(msg);
                while (ml && (msg[ml - 1] == ' ' || msg[ml - 1] == '\t')) msg[--ml] = 0;
                if (ml >= 2 && msg[0] == '"' && msg[ml - 1] == '"') { msg[ml - 1] = 0; msg++; }
            }
            if (!kind || !msg || !*msg)
                rc = fw_fail(err, err_cap, 2, "%s:%d: voice ambiguous|tie \"TEXT\"\n", file_path, line);
            else if (!strcmp(kind, "ambiguous")) FIELD(fw.ask_ambiguous, msg);
            else if (!strcmp(kind, "tie")) FIELD(fw.ask_tie, msg);
            else rc = fw_fail(err, err_cap, 2, "%s:%d: unknown voice kind %s (ambiguous, tie)\n", file_path, line, kind);
        } else if (!strcmp(tok, "default") || !strcmp(tok, "search") || !strcmp(tok, "variant") || !strcmp(tok, "eval")) {
            /* Modality law/search policy lines (e.g. unified chess.firmware) are parsed by their modality loader. */
        } else {
            rc = fw_fail(err, err_cap, 2, "%s:%d: %s is not a decision a firmware makes\n", file_path, line, tok);
        }
        #undef FIELD
        #undef COUNT
        #undef NUM
    }
done:
    if (!rc) {
        lp_id_compose(signatures.v,signatures.n,signature);
        if (text) lp_id_compose(files.v,files.n,image);
    }
    lp_vec_free(&files);
    lp_vec_free(&signatures);
    while (sources.n) firmware_close_input(&sources.v[--sources.n]);
    lp_vec_free(&sources);
    lp_free(pending);
    free(buf);
    #undef fw
    return rc;
}

int firmware_source_image(const Firmware *fw, lp_text *text, lp_id *image, char *err, size_t err_cap){
    lp_id sig;
    int rc=firmware_parse_file(fw->path,FW_PULL,NULL,text,&sig,image,err,err_cap);
    if (rc) return rc;
    if (!lp_id_eq(&sig,&fw->source_signature))
        return fw_fail(err,err_cap,1,"%s: firmware source changed during resolution\n",fw->path);
    return 0;
}

static int firmware_parse(const char *path, int op, Firmware *out, char *err, size_t err_cap){
    Firmware *fw_heap = calloc(1, sizeof *fw_heap);
    if (!fw_heap) return fw_fail(err, err_cap, 1, "out of memory loading firmware\n");
    const InternalCostEnvelope *env = lp_internal_envelope();
    fw_heap->k = 2.0;
    fw_heap->lambda = env->hop_tax;
    fw_heap->domain_penalty = env->hop_tax;
    fw_heap->witness_decay = env->hop_tax;
    fw_heap->confidence_floor = 0.0;
    /* Hop and translation rank complete sets. Only an explicit positive fan
     * projects a page. Pull and follows seed operational bounds from internal.firmware. */
    fw_heap->fan = (op == FW_PULL || op == FW_FOLLOWS) ? env->fan_pull : 0;
    fw_heap->hops = env->hops; fw_heap->emit = env->emit;
    fw_heap->top_within = 0; fw_heap->fact = 2.0; fw_heap->order_witness = 1; fw_heap->shape = FW_FRECHET;
    fw_heap->walks = env->walks; fw_heap->steps = env->steps; fw_heap->walk_fan = 0; fw_heap->nearest = -1;
    fw_heap->rounds = env->rounds; fw_heap->breadth = env->breadth;
    fw_heap->restart = env->restart; fw_heap->sure = 2.0; fw_heap->lift = 2.0; fw_heap->tie = FW_TIE_FIRST;
    fw_heap->ooda_rounds = env->ooda_rounds; fw_heap->salience_floor = 0.0; fw_heap->multi_tier = 1; fw_heap->combine_clauses = 1;
    fw_heap->window = env->window;
    fw_heap->novelty_anchor = 0.25; fw_heap->novelty_floor = 1e-4;
    fw_heap->planner_w_relax = env->planner_w_relax; fw_heap->planner_w_intersect = env->planner_w_intersect;
    fw_heap->planner_w_extend = env->planner_w_extend; fw_heap->planner_w_discriminate = env->planner_w_discriminate;
    fw_heap->planner_emit_floor = env->planner_emit_floor;
    snprintf(fw_heap->ask_ambiguous, sizeof fw_heap->ask_ambiguous,
             "Multiple interpretations match the prompt; please specify the intended sense.");
    snprintf(fw_heap->ask_tie, sizeof fw_heap->ask_tie,
             "Multiple equally supported readings found (%%s vs %%s); which did you intend?");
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
    int rc = firmware_parse_file(fw_heap->path,op,fw_heap,NULL,&fw_heap->source_signature,NULL,err,err_cap);
    if (!rc && fw_heap->loss_inline_windows && !fw_heap->loss_windows)
        rc=fw_fail(err,err_cap,2,"%s: loss_inline_windows requires loss_windows\n",fw_heap->path);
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


int firmware_load_checked(const char *path, int op, Firmware *out, char *err, size_t err_cap){
    if (!out) return 2;
    int rc = firmware_parse(path, op, out, err, err_cap);
    if (rc) return rc;
    rc = firmware_ids_checked(out, err, err_cap);
    if (rc) return rc;
    return 0;
}

int firmware_take_count(const Firmware *fw, int what, int fallback){
    if (!fw) return fallback;
    int found = -1;
    for (int i = 0; i < fw->ntake; i++) {
        if (fw->take[i].what == what) found = fw->take[i].n;
    }
    return found >= 0 ? found : fallback;
}

