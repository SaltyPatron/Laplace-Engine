/* Sources, their recipes, and the decomposition they drive.
 *
 * A source is a directory of the recipes directory: a file named "source", and a recipe for each kind of file the
 * source comes in. The source file:
 *   name NAME
 *   witness NAME...               who testifies when this source attests, named as content
 *   lineage NAME...               the witness it derives from
 *   class NAME                    the witness's trust class, one the registry declares (Laplace-Native's
 *                                 manifest/trust_classes.toml): its prior is the trust the witness's claims play at.
 *                                 A trust written as a number is refused
 *   held REASON                   a source its keeper has not supplied yet: when it is absent, a plan says so, with the reason, and does not fail
 *   root PATH                     where the source is kept ($NAME from the environment; * for the newest of several).
 *                                 Several roots may be given: the first that exists is the source
 *   files PATTERN                 the files it is, when it is not everything under a root (several may be given); a
 *                                 directory a pattern names is every file under it
 *   ignore NAME                   files of this name found under what is walked (.gitignore) say, in gitignore's
 *                                 notation, which files beside and below them are not the source
 *   except PATTERN...             files under its root that are not the source
 *   zip ARCHIVE_PATTERN MEMBER_PATTERN    select matching record streams directly inside ZIP packages
 *   prefer NAME over NAME         use a preferred sibling file when it exists; otherwise read the fallback
 *   room N                        what it takes in the database, in times what its files hold, as it was measured
 *   called NAME                   the source's record, where its witness is named file by file: its trunk is
 *                                 [record, its files' trunks] (file.c)
 *   after SOURCE...               the sources it comes after. The order of all the sources is the file "order" in
 *                                 the recipes directory: their names, one on a line
 *   reads FORMAT...               its files are ordinary content, read as these formats
 * A recipe of a source takes the source's witness, lineage and trust unless it names its own.
 *
 * A recipe is configuration. There is one decomposer (structure.c) and one reading of what a file's parts are
 * (say.c); a recipe says which files it reads and what their parts are, and nothing in the code names a format or a
 * source. A recipe file:
 *   name NAME
 *   match GLOB...                 files it applies to, by file name; a GLOB with a directory in it (annotated/train-*)
 *                                 by the end of the path
 *   grammar text | NAME           UAX #29 text, or a tree-sitter grammar loaded from $LAPLACE_GRAMMARS
 *   format NAME                   the grammar and what each kind of its nodes is, kept once for every recipe of that
 *                                 format (recipes/formats/NAME.format)
 *   tier, names, part, ...        the file laid out in tiers, outermost first (structure.h)
 *   content, key, refer, type, metadata, omit, thing, value, attest, relate, pair, holds, itself, together,
 *   score, where, when, ...       what each named part of the file's tree is, and what the file attests (say.c)
 *   like RECIPE                   it reads as that recipe does, under its own name, witness, lineage and trust
 *   retain syntax [identifiers]   retain the parsed file, optionally keeping code keys inside leaves
 *   witness NAME...               the source's record, named as content: its trunk [record, its files' trunks] is the
 *                                 witness. In a recipe, the name its voices are composed under ({dir}: the directory the
 *                                 file is in; {name}: the file's own name, without what follows its last dot;
 *                                 {first NAME}: what the file first writes as NAME="...")
 *   lineage NAME...               the witness this one derives from, named as content: the source's, kept beside its
 *                                 trunk in witness (a recipe's own is said and not used)
 *   class NAME                    a trust class; the source's is its trunk's, and every claim it says plays at it
 * A recipe that says what a file's parts are is a curated source: what is recorded is the file's tree as its recipe
 * reads it, over its metadata tree, and what it attests. A recipe that says only a grammar records the file as its
 * syntax tree: each node the composition of its children with the bytes between them kept as text, so it recomposes
 * byte for byte. Leaves are text, decomposed by UAX #29. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "engine.h"
#include "structure.h"
#include "recipe_pair.h"
#include "source_errata.h"
#include "laplace/os.h"
#include <tree_sitter/api.h>
#include <omp.h>
#include <zlib.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <blake3.h>

int program_file_hash(const char *path, uint8_t out[32]){
    FILE *file = fopen(path, "rb"); if (!file) return 0;
    blake3_hasher hash; blake3_hasher_init(&hash); uint8_t bytes[32768]; size_t n;
    while ((n = fread(bytes, 1, sizeof bytes, file))) blake3_hasher_update(&hash, bytes, n);
    int valid = !ferror(file); fclose(file);
    if (valid) blake3_hasher_finalize(&hash, out, 32); return valid;
}
static void program_size(blake3_hasher *hash, uint64_t value){
    uint8_t bytes[8]; for (unsigned i = 0; i < 8; i++) bytes[i] = (uint8_t)(value >> (i * 8));
    blake3_hasher_update(hash, bytes, sizeof bytes);
}
static void program_text(blake3_hasher *hash, const char *text){
    size_t n = strlen(text); program_size(hash, n); blake3_hasher_update(hash, text, n);
}
/* A reading fingerprint is metadata, never an entity ID. Frame configuration
 * bytes before hashing them; no host path or ambiguous concatenation enters
 * the semantic program fingerprint. Include format lines in expansion order. */
void recipe_program_line(Recipe *recipe, const char *path, const char *line){
    if (!recipe->program_state) return;
    const char *name = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') name = p + 1;
    const char *begin = line; while (*begin == ' ' || *begin == '\t') begin++;
    const char *tail = begin; while (*tail && *tail != ' ' && *tail != '\t' && *tail != '\r' && *tail != '\n') tail++;
    size_t directive = (size_t)(tail - begin);
    /* These compiler directives consume the remaining bytes as a pattern;
     * native grammars also own their parameter syntax. Preserve those bytes
     * rather than treating significant spaces as token separators. */
    if (recipe->native || (directive == 4 && !memcmp(begin, "line", 4)) || (directive == 5 && !memcmp(begin, "about", 5))) {
        if (!directive) return;
        while (*tail == ' ' || *tail == '\t') tail++;
        size_t n = strcspn(tail, "\r\n"); blake3_hasher *hash = recipe->program_state;
        program_text(hash, name); program_size(hash, directive); blake3_hasher_update(hash, begin, directive);
        program_size(hash, n); blake3_hasher_update(hash, tail, n); return;
    }
    uint8_t canonical[4096]; size_t used = 0; int quoted = 0, space = 0;
    for (const char *p = line; *p; p++) {
        if (!quoted && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) { space = used != 0; continue; }
        if (used + (size_t)space >= sizeof canonical) { fputs("recipe contract line exceeds compiler input limit\n", stderr); abort(); }
        if (space) { canonical[used++] = ' '; space = 0; }
        canonical[used++] = (uint8_t)*p; if (*p == '"') quoted = !quoted;
    }
    if (!used) return;
    blake3_hasher *hash = recipe->program_state; program_text(hash, name);
    program_size(hash, used); blake3_hasher_update(hash, canonical, used);
}


/* A witness's trust is its class's prior (Sequence 6.5): the class is the only statement of it. A label the registry
 * does not declare, or a trust written as a number, stops the load: nothing is trusted by a figure someone typed. */
static double class_trust(const char *path, const char *label){
    const lp_trust_class *c = lp_trust_class_named(label);
    if (!c) { fprintf(stderr, "%s: class %s is not a trust class the registry declares (Laplace-Native/manifest/trust_classes.toml)\n", path, label ? label : "(none)"); exit(2); }
    return c->prior;
}
static void trust_by_number(const char *path, const char *directive){
    fprintf(stderr, "%s: %s: a witness's trust is its class's (class NAME, from Laplace-Native/manifest/trust_classes.toml), never a number\n", path, directive); exit(2);
}

/* ---- recipes */
int say_compile(Recipe *r);
static const TSLanguage *grammar_load(const char *name){
    return grammar_lang(grammar_id_for(name));
}
/* A path with $NAME read from the environment. Where the data is kept is the machine's to say (Laplace-Operations'
 * laplace.env: LAPLACE_DATA, LAPLACE_MODELS), never the code's: a variable the environment does not set, or sets
 * empty, resolves to nothing, and its name is given back (unset) so what needs the path can say so and stop. */
static int path_expand(const char *in, char *out, size_t cap, char *unset, size_t ucap){
    size_t k = 0; int ok = 1;
    for (const char *c = in; *c && k + 1 < cap; ) {
        if (*c != '$') { out[k++] = *c++; continue; }
        char name[64]; size_t l = 0; c++; while ((*c == '_' || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) && l + 1 < sizeof name) name[l++] = *c++; name[l] = 0;
        const char *v = os_config_var(name);
        if (!v || !*v) { if (ok && unset) snprintf(unset, ucap, "%s", name); ok = 0; continue; }
        k += (size_t)snprintf(out + k, cap - k, "%s", v);
    }
    out[k < cap ? k : cap - 1] = 0;
    os_slashes(out);                                                       /* one separator, whatever the environment wrote */
    return ok;
}
/* A recipe's comment: # where a line begins or after a space, outside a name written between double quotes ("#ISO"). */
void comment_off(char *line){
    int q = 0; for (char *c = line; *c; c++) { if (*c == '"') q = !q; else if (*c == '#' && !q && (c == line || c[-1] == ' ' || c[-1] == '\t')) { *c = 0; return; } }
}
static void rest_of(char *into, size_t cap){ char *rest = strtok(NULL, "\r\n"); if (!rest) return; while (*rest == ' ' || *rest == '\t') rest++; snprintf(into, cap, "%s", rest); }
static const char *metadata_root;
const char *recipes_directory(void){ return metadata_root ? metadata_root : laplace_recipes(); }
static int recipe_file_has_like(const char *path){
    FILE *f = fopen(path, "r"); if (!f) return 0;
    char line[4096]; int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        comment_off(line);
        char *tok = strtok(line, " \t\r\n");
        if (tok && !strcmp(tok, "like") && strtok(NULL, " \t\r\n")) found = 1;
    }
    fclose(f);
    return found;
}
typedef struct {
    int parent;
    int has_body;
    int has_input;              /* 0: inherited, 1: input decode, 2: input length-prefix */
    int has_product;
    const InputDecoder *decoder;
    InputFrame input_frame;
    char product_name[64];
} RecipeOverlay;
static int recipe_apply_file(const char *path, Recipe *r, int metadata, int is_derived){
    FILE *f = fopen(path, "r"); if (!f) return 0;
    char line[4096];
    int seen_match = 0, seen_interp = 0, seen_input = 0, seen_product = 0;
    while (fgets(line, sizeof line, f)) {
        comment_off(line); recipe_program_line(r, path, line); char whole[4096]; snprintf(whole, sizeof whole, "%s", line);
        char *tok = strtok(line, " \t\r\n"); if (!tok) continue;
        if (!strcmp(tok, "name")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(r->name, sizeof r->name, "%s", tok); }
        else if (!strcmp(tok, "match")) {
            if (is_derived && !seen_match) { r->nmatch = 0; seen_match = 1; }
            while ((tok = strtok(NULL, " \t\r\n"))) {
                if (r->nmatch == (int)(sizeof r->match / sizeof r->match[0]) || strlen(tok) >= sizeof r->match[0]) {
                    fprintf(stderr, "%s: too many or overlong match patterns\n", path); fclose(f); return 0;
                }
                snprintf(r->match[r->nmatch++], sizeof r->match[0], "%s", tok);
            }
        }
        else if (!strcmp(tok, "interpreter")) {
            if (is_derived && !seen_interp) { r->ninterpreter = 0; seen_interp = 1; }
            while ((tok = strtok(NULL, " \t\r\n"))) {
                if (r->ninterpreter == (int)(sizeof r->interpreter / sizeof r->interpreter[0]) || strlen(tok) >= sizeof r->interpreter[0]) {
                    fprintf(stderr, "%s: too many or overlong interpreters\n", path); fclose(f); return 0;
                }
                snprintf(r->interpreter[r->ninterpreter++], sizeof r->interpreter[0], "%s", tok);
            }
        }
        else if (!strcmp(tok, "grammar")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(r->grammar, sizeof r->grammar, "%s", tok); r->native = native_grammar(r->grammar); }
        else if (!strcmp(tok, "class")) r->trust = class_trust(path, strtok(NULL, " \t\r\n"));
        else if (!strcmp(tok, "trust") || !strcmp(tok, "deviation")) trust_by_number(path, tok);
        else if (!strcmp(tok, "like")) { tok = strtok(NULL, " \t\r\n"); if (!is_derived && tok) snprintf(r->like, sizeof r->like, "%s", tok); }
        else if (!strcmp(tok, "witness")) rest_of(r->witness, sizeof r->witness);
        else if (!strcmp(tok, "lineage")) rest_of(r->lineage, sizeof r->lineage);
        else if (metadata == 1 && !strcmp(tok, "format")) {
            tok = strtok(NULL, " \t\r\n"); char fp[4096];
            if (!tok || strchr(tok, '/') || strchr(tok, '\\') || strstr(tok, "..")) { fclose(f); return 0; }
            snprintf(fp, sizeof fp, "%s/formats/%s.format", metadata_root, tok);
            FILE *format = fopen(fp, "r"); if (!format) { fprintf(stderr, "missing format: %s\n", fp); fclose(f); return 0; }
            char declaration[4096]; while (fgets(declaration, sizeof declaration, format)) {
                char key[64], value[128]; if (sscanf(declaration, "%63s %127s", key, value) == 2 && !strcmp(key, "grammar")) snprintf(r->grammar, sizeof r->grammar, "%s", value);
            }
            fclose(format);
        }
        else if (!strcmp(tok, "retain")) {
            const char *kind = strtok(NULL, " \t\r\n");
            const char *keys = strtok(NULL, " \t\r\n");
            if (!kind || strcmp(kind, "syntax") || (keys && strcmp(keys,"identifiers")) ||
                strtok(NULL, " \t\r\n") || r->retain_syntax) {
                fprintf(stderr, "%s: expected retain syntax [identifiers] once\n", path); fclose(f); return 0;
            }
            r->retain_syntax = 1;
            r->retain_identifiers = keys != NULL;
        }
        else if (!strcmp(tok, "product-format")) {
            char name[64], *argument = strtok(NULL, " \t\r\n");
            if (seen_product || !argument || strlen(argument) >= sizeof name || strtok(NULL, " \t\r\n")) { fclose(f); return 0; }
            seen_product = 1;
            snprintf(name, sizeof name, "%s", argument);
            if (!metadata && !recipe_product_format(r, name)) { fclose(f); return 0; }
        }
        else if (metadata == 1) continue;                               /* inventory needs no grammar, cache or database */
        else if (!strcmp(tok, "input")) {                              /* input decode NAME (any grammar) or length-prefix ENCODING */
            if (metadata == 2) continue;
            char *kind = strtok(NULL, " \t\r\n"), *name = strtok(NULL, " \t\r\n");
            int conflict = seen_input || (!is_derived && (r->decoder != NULL || r->input_frame.width != 0));
            if (kind && !strcmp(kind, "decode")) {
                const InputDecoder *decoder = name ? input_decoder(name) : NULL;
                if (!decoder || conflict || strtok(NULL, " \t\r\n")) {
                    fprintf(stderr, "%s: input decode NAME (once; a decoder the engine holds: grammars.c)\n", path);
                    fclose(f); return 0;
                }
                seen_input = 1;
                r->decoder = decoder;
                memset(&r->input_frame, 0, sizeof r->input_frame);
            } else if (!r->native && kind && !strcmp(kind, "length-prefix") && name) {
                InputFrame frame;
                if (strtok(NULL, " \t\r\n") || conflict || !input_frame_encoding(&frame, name)) {
                    fprintf(stderr, "%s: input length-prefix u8|u16le|u16be|u32le|u32be|u64le|u64be (once)\n", path);
                    fclose(f); return 0;
                }
                seen_input = 1;
                r->input_frame = frame;
                r->decoder = NULL;
            } else {
                fprintf(stderr, "%s: input decode NAME%s\n", path, r->native ? "" : " | length-prefix ENCODING");
                fclose(f); return 0;
            }
        }
        else { int sv = r->native ? r->native->says(r, path, tok)           /* a line of the native grammar the recipe names */
                              : say_says(r, path, tok);                     /* the file's layout and the disposition of its parts */
            if (sv > 0 && !r->native) say_mentions(r, whole);              /* its words: a part named in none is left open */
            if (!sv) fprintf(stderr, "%s: \"%s\" is not something a recipe says\n", path, tok);
            if (sv <= 0) { fclose(f); return 0; } }
    }
    fclose(f);
    return 1;
}
static int recipe_finalize(const char *path, Recipe *r, int metadata){
    if (metadata || r->like[0]) return 1;
    if (r->retain_syntax && (r->native || !say_lays(r) || r->input_frame.width)) {
        fprintf(stderr, "%s: retain syntax requires a whole document with a record grammar\n", path); return 0;
    }
    if (r->input_frame.width && (r->native || !say_lays(r))) {
        fprintf(stderr, "%s: a framed input requires an explicit generic format or tier layout\n", path); return 0;
    }
    /* PGN grammar-only recipes record packaging bytes via formats/pgn.format;
     * non-PGN native grammars own binary/DAG reading unconditionally. */
    if (r->native && !r->native_recipe && !strcmp(r->native->name, "pgn")) r->native = NULL;
    if (r->native) return r->native->done(r, path);                          /* a native grammar reads its files itself */
    if (say_lays(r)) {                                                       /* configured: a grammar named gives the tree, else the layout's tiers do */
        if (r->grammar[0] && strcmp(r->grammar, "layout")) { r->lang = grammar_load(r->grammar); if (!r->lang) return 0; } else snprintf(r->grammar, sizeof r->grammar, "layout");
        r->curated = 1;
        if (!say_compile(r)) { fprintf(stderr, "%s: unresolved compiled grammar rules\n", path); return 0; }
        return 1; }
    if (r->say && !say_only_disposes(r)) { fprintf(stderr, "%s: it says what parts are, but lays out no tree for them to be parts of (tier, format or node)\n", path); return 0; }
    if (r->say && !say_compile(r)) { fprintf(stderr, "%s: unresolved compiled metadata rules\n", path); return 0; }
    if (!r->grammar[0]) snprintf(r->grammar, sizeof r->grammar, "text");
    if (strcmp(r->grammar, "text")) { r->lang = grammar_load(r->grammar); if (!r->lang) return 0; }
    return 1;
}
static int recipe_parse(const char *path, Recipe *r, int metadata){
    memset(r, 0, sizeof *r);
    blake3_hasher program; blake3_hasher_init(&program); r->program_state = &program;
    if (!recipe_apply_file(path, r, metadata, 0)) { r->program_state = NULL; return 0; }
    blake3_hasher_finalize(&program, r->program_hash, sizeof r->program_hash); r->program_state = NULL;
    return recipe_finalize(path, r, metadata);
}
static int recipe_parse_overlay(const char *path, Recipe *r, RecipeOverlay *ov, int metadata){
    FILE *f = fopen(path, "r"); if (!f) return 0;
    memset(r, 0, sizeof *r); memset(ov, 0, sizeof *ov); ov->parent = -1;
    char line[4096];
    blake3_hasher program; blake3_hasher_init(&program); r->program_state = &program;
    while (fgets(line, sizeof line, f)) {
        comment_off(line); recipe_program_line(r, path, line);
        char *tok = strtok(line, " \t\r\n"); if (!tok) continue;
        if (!strcmp(tok, "name")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(r->name, sizeof r->name, "%s", tok); }
        else if (!strcmp(tok, "match")) while ((tok = strtok(NULL, " \t\r\n"))) {
            if (r->nmatch == (int)(sizeof r->match / sizeof r->match[0]) || strlen(tok) >= sizeof r->match[0]) {
                fprintf(stderr, "%s: too many or overlong match patterns\n", path); fclose(f); r->program_state = NULL; return 0;
            }
            snprintf(r->match[r->nmatch++], sizeof r->match[0], "%s", tok);
        }
        else if (!strcmp(tok, "interpreter")) while ((tok = strtok(NULL, " \t\r\n"))) {
            if (r->ninterpreter == (int)(sizeof r->interpreter / sizeof r->interpreter[0]) || strlen(tok) >= sizeof r->interpreter[0]) {
                fprintf(stderr, "%s: too many or overlong interpreters\n", path); fclose(f); r->program_state = NULL; return 0;
            }
            snprintf(r->interpreter[r->ninterpreter++], sizeof r->interpreter[0], "%s", tok);
        }
        else if (!strcmp(tok, "class")) r->trust = class_trust(path, strtok(NULL, " \t\r\n"));
        else if (!strcmp(tok, "trust") || !strcmp(tok, "deviation")) trust_by_number(path, tok);
        else if (!strcmp(tok, "like")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(r->like, sizeof r->like, "%s", tok); }
        else if (!strcmp(tok, "witness")) rest_of(r->witness, sizeof r->witness);
        else if (!strcmp(tok, "lineage")) rest_of(r->lineage, sizeof r->lineage);
        else if (!strcmp(tok, "product-format")) {
            char *argument = strtok(NULL, " \t\r\n");
            if (ov->has_product || !argument || strlen(argument) >= sizeof ov->product_name || strtok(NULL, " \t\r\n")) {
                fclose(f); r->program_state = NULL; return 0;
            }
            ov->has_product = 1;
            snprintf(ov->product_name, sizeof ov->product_name, "%s", argument);
        }
        else if (!strcmp(tok, "input")) {
            if (metadata == 1 || metadata == 2) continue;
            char *kind = strtok(NULL, " \t\r\n"), *name = strtok(NULL, " \t\r\n");
            if (kind && !strcmp(kind, "decode")) {
                const InputDecoder *decoder = name ? input_decoder(name) : NULL;
                if (!decoder || ov->has_input || strtok(NULL, " \t\r\n")) {
                    fprintf(stderr, "%s: input decode NAME (once; a decoder the engine holds: grammars.c)\n", path);
                    fclose(f); r->program_state = NULL; return 0;
                }
                ov->has_input = 1;
                ov->decoder = decoder;
            } else if (kind && !strcmp(kind, "length-prefix") && name) {
                InputFrame frame;
                if (strtok(NULL, " \t\r\n") || ov->has_input || !input_frame_encoding(&frame, name)) {
                    fprintf(stderr, "%s: input length-prefix u8|u16le|u16be|u32le|u32be|u64le|u64be (once)\n", path);
                    fclose(f); r->program_state = NULL; return 0;
                }
                ov->has_input = 2;
                ov->input_frame = frame;
            } else {
                fprintf(stderr, "%s: input decode NAME | length-prefix ENCODING\n", path);
                fclose(f); r->program_state = NULL; return 0;
            }
        }
        else ov->has_body = 1;
    }
    fclose(f);
    blake3_hasher_finalize(&program, r->program_hash, sizeof r->program_hash); r->program_state = NULL;
    return 1;
}
static Source *sources; static int nsources;
static int source_parse(const char *path, Source *s, int metadata){
    FILE *f = fopen(path, "r"); if (!f) return 0;
    memset(s, 0, sizeof *s); char line[4096];
    int had_root = 0, had_files = 0;
    while (fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#'); if (h && (h == line || h[-1] == ' ' || h[-1] == '\t')) *h = 0;
        char *tok = strtok(line, " \t\r\n"); if (!tok) continue;
        if (!strcmp(tok, "name")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(s->name, sizeof s->name, "%s", tok); }
        else if (!strcmp(tok, "aliases")) while ((tok = strtok(NULL, " \t\r\n"))) {
            if (s->naliases == 8 || strlen(tok) >= 64) { fprintf(stderr, "%s: too many or overlong aliases\n", path); fclose(f); return 0; }
            snprintf(s->aliases[s->naliases++], 64, "%s", tok);
        }
        else if (!strcmp(tok, "category")) {
            tok = strtok(NULL, " \t\r\n");
            if (!tok || strlen(tok) >= sizeof s->category || strtok(NULL, " \t\r\n")) {
                fprintf(stderr, "%s: category expects one short slug\n", path); fclose(f); return 0;
            }
            for (const char *p = tok; *p; p++) if (!(*p >= 'a' && *p <= 'z') && !isdigit((unsigned char)*p) && *p != '-') {
                fprintf(stderr, "%s: invalid category slug %s\n", path, tok); fclose(f); return 0;
            }
            snprintf(s->category, sizeof s->category, "%s", tok);
        }
        else if (!strcmp(tok, "foundation")) s->foundation = 1;
        else if (!strcmp(tok, "opt-in")) s->opt_in = 1;
        else if (!strcmp(tok, "quarantine")) {
            tok = strtok(NULL, " \t\r\n");
            if (!tok || strtok(NULL, " \t\r\n")) { fprintf(stderr, "%s: quarantine expects one ppm integer (1..100000)\n", path); fclose(f); return 0; }
            char *end = NULL; unsigned long v = strtoul(tok, &end, 10);
            if (!end || *end || v < 1 || v > 100000) { fprintf(stderr, "%s: quarantine ppm out of range (1..100000): %s\n", path, tok); fclose(f); return 0; }
            s->quarantine_ppm = (uint32_t)v;
        }
        else if (!strcmp(tok, "witness")) rest_of(s->witness, sizeof s->witness);
        else if (!strcmp(tok, "lineage")) rest_of(s->lineage, sizeof s->lineage);
        else if (!strcmp(tok, "class")) s->trust = class_trust(path, strtok(NULL, " \t\r\n"));
        else if (!strcmp(tok, "trust") || !strcmp(tok, "deviation")) trust_by_number(path, tok);
        else if (!strcmp(tok, "root")) { tok = strtok(NULL, " \t\r\n"); if (tok && s->nroot < 8) {
            had_root = 1;
            if (metadata) snprintf(s->root[s->nroot++], 512, "%s", tok);
            else if (!path_expand(tok, s->root[s->nroot++], 512, s->unset, sizeof s->unset)) s->nroot--; } }
        else if (!strcmp(tok, "files")) { tok = strtok(NULL, " \t\r\n"); if (tok && s->nfiles < 16) {
            had_files = 1;
            if (metadata) snprintf(s->files[s->nfiles++], 512, "%s", tok);
            else if (!path_expand(tok, s->files[s->nfiles++], 512, s->unset, sizeof s->unset)) s->nfiles--; } }
        else if (!strcmp(tok, "room")) { tok = strtok(NULL, " \t\r\n"); if (tok) s->room = atof(tok); }
        else if (!strcmp(tok, "zip")) {
            const char *pattern = strtok(NULL, " \t\r\n");
            const char *members = strtok(NULL, " \t\r\n");
            if (s->zip_pattern[0] || !pattern || !members || strtok(NULL, " \t\r\n") ||
                strlen(pattern) >= sizeof s->zip_pattern || strlen(members) >= sizeof s->zip_members) {
                fprintf(stderr, "%s: expected zip ARCHIVE_PATTERN MEMBER_PATTERN once\n", path);
                fclose(f); return 0;
            }
            strcpy(s->zip_pattern, pattern);
            strcpy(s->zip_members, members);
        }
        else if (!strcmp(tok, "supersede")) s->supersede = 1;
        else if (!strcmp(tok, "sniff")) s->sniff = 1;                       /* a file no pattern matches is read by what it holds */               /* its newest whole reading is what it says: the earlier ones go */
        else if (!strcmp(tok, "tier0")) s->tier0 = 1;                       /* it records every codepoint, tier 0, as its ingest's first act */
        else if (!strcmp(tok, "held")) rest_of(s->held, sizeof s->held);
        else if (!strcmp(tok, "called")) { char *v = strtok(NULL, "\r\n"); while (v && (*v == ' ' || *v == '\t')) v++; if (v) snprintf(s->called, sizeof s->called, "%s", v); }
        else if (!strcmp(tok, "witness-language")) rest_of(s->witness_lang, sizeof s->witness_lang);
        else if (!strcmp(tok, "after")) while ((tok = strtok(NULL, " \t\r\n")) && s->nafter < 16) snprintf(s->after[s->nafter++], 64, "%s", tok);
        else if (!strcmp(tok,"erratum")) {
            if (!source_add_erratum(s,strtok(NULL,"\r\n"))) {
                fprintf(stderr,"%s: expected a unique erratum FILE BLAKE3-128 ORIGINAL|REPLACEMENT\n",path);
                fclose(f); return 0;
            }
        }
        else if (!strcmp(tok, "except")) while ((tok = strtok(NULL, " \t\r\n")) && s->nexcept < 64) snprintf(s->except[s->nexcept++], 128, "%s", tok);
        else if (!strcmp(tok,"prefer")) {
            char *preferred=strtok(NULL," \t\r\n"), *over=strtok(NULL," \t\r\n"), *fallback=strtok(NULL," \t\r\n");
            int valid=s->nprefer<8 && preferred && over && fallback && !strcmp(over,"over") &&
                !strtok(NULL," \t\r\n") && strlen(preferred)<128 && strlen(fallback)<128 &&
                !strpbrk(preferred,"/\\*?[") && !strpbrk(fallback,"/\\*?[") && strcmp(preferred,fallback) &&
                strcmp(preferred,".") && strcmp(preferred,"..") && strcmp(fallback,".") && strcmp(fallback,"..");
            for(int i=0;valid && i<s->nprefer;i++) if(!strcmp(s->prefer[i].fallback,fallback)) valid=0;
            if(!valid){fprintf(stderr,"%s: prefer SIBLING_NAME over FALLBACK_NAME (distinct filenames, one preference per fallback, at most 8)\n",path);fclose(f);return 0;}
            snprintf(s->prefer[s->nprefer].preferred,128,"%s",preferred);
            snprintf(s->prefer[s->nprefer++].fallback,128,"%s",fallback);
        }
        else if (!strcmp(tok, "ignore")) { tok = strtok(NULL, " \t\r\n"); if (tok) snprintf(s->ignore, sizeof s->ignore, "%s", tok); }
        else if (!strcmp(tok, "reads")) while ((tok = strtok(NULL, " \t\r\n")) && s->nreads < 32) snprintf(s->reads[s->nreads++], 64, "%s", tok);
        else { fprintf(stderr, "%s: \"%s\" is not something a source says\n", path, tok); fclose(f); return 0; }
    }
    fclose(f);
    for(int i=0;i<s->nprefer;i++) {
        const char *next=s->prefer[i].preferred;
        for(int step=0;step<s->nprefer;step++) {
            if(!strcmp(next,s->prefer[i].fallback)){fprintf(stderr,"%s: cyclic source file preference\n",path);return 0;}
            int j=0;while(j<s->nprefer && strcmp(s->prefer[j].fallback,next))j++;
            if(j==s->nprefer)break;
            next=s->prefer[j].preferred;
        }
    }
    if (s->foundation && s->opt_in) { fprintf(stderr, "%s: a source cannot be both foundation and opt-in\n", path); return 0; }
    if (metadata) return s->name[0] != 0;
    /* Fallback roots/files declarations only fail when every entry in a declared group failed to expand. */
    if ((!had_root || s->nroot > 0) && (!had_files || s->nfiles > 0)) s->unset[0] = 0;
    if (s->unset[0]) { s->nroot = s->nfiles = 0; return s->name[0] != 0; }   /* a root it names is not set: it is at none, and says why (source_unset) */
    /* Where the source is, which its files' pathnames are from (file_metadata.c within_source): its root, when it names
     * one. The first root that is there; of a pattern, the newest directory: an archive or a checksum kept beside the
     * directory it was opened into matches the pattern too, and is not where the source is. Its files entries say
     * which files under it it is, never where it is: a first entry taken as the place left every file under a sibling
     * entry, and every file of a pattern entry, named by the host's directories above the source. */
    for (int i = 0; i < s->nroot && !s->found[0]; i++) {
        os_list g; os_glob(s->root[i], &g);
        for (size_t j = g.n; j > 0; j--) if (os_is_dir(g.item[j - 1]) && !s->nfound++) snprintf(s->found, sizeof s->found, "%s", g.item[j - 1]);
        os_list_free(&g);
    }
    /* A source that names no root is where its first files entry is, when anything is there: that directory, or the
     * directory above it (a file), or of a pattern the directory above its first wildcard. */
    if (!s->nroot && s->nfiles) {
        os_list g; os_glob(s->files[0], &g);
        if (g.n) {
            char at[sizeof s->found]; snprintf(at, sizeof at, "%s", s->files[0]);
            char *wild = strpbrk(at, "*?[");
            if (wild) *wild = 0;
            if (wild || !os_is_dir(at)) { char *cut = NULL; for (char *q = at; *q; q++) if (*q == '/' || *q == '\\') cut = q; if (cut) *cut = 0; else at[0] = 0; }
            size_t l = strlen(at); while (l > 1 && (at[l - 1] == '/' || at[l - 1] == '\\')) at[--l] = 0;
            if (at[0]) snprintf(s->found, sizeof s->found, "%s", at);
        }
        os_list_free(&g);
    }
    return s->name[0] != 0;
}
static int by_name(const void *a, const void *b){ return strcmp(*(char *const *)a, *(char *const *)b); }
static int recipes_in(const char *dir, int source, Recipe **out, RecipeOverlay **ov_out, int n, int metadata){
    os_list ls; if (os_list_dir(dir, &ls)) { perror(dir); return n; }
    char **names = ls.item; int nn = (int)ls.n;
    lp_sort(names, (size_t)nn, sizeof(char *), by_name);
    for (int i = 0; i < nn; i++) {
        size_t l = strlen(names[i]); char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (l >= 8 && !strcmp(names[i] + l - 7, ".recipe")) {
            *out = xrealloc(*out, sizeof(Recipe) * (size_t)(n + 1));
            *ov_out = xrealloc(*ov_out, sizeof(RecipeOverlay) * (size_t)(n + 1));
            Recipe *r = &(*out)[n]; RecipeOverlay *ov = &(*ov_out)[n];
            memset(ov, 0, sizeof *ov); ov->parent = -1;
            int ok = recipe_file_has_like(p) ? recipe_parse_overlay(p, r, ov, metadata) : recipe_parse(p, r, metadata);
            if (!ok) { r->broken = 1; r->curated = 0; r->lang = NULL; r->like[0] = 0; if (!r->name[0]) snprintf(r->name, sizeof r->name, "%.*s", (int)(l - 7 < 63 ? l - 7 : 63), names[i]); }
            snprintf(r->file, sizeof r->file, "%s", p);
            r->source = source;
            if (source >= 0) { const Source *s = &sources[source];
                if (!r->witness[0]) snprintf(r->witness, sizeof r->witness, "%s", s->witness);
                if (!r->lineage[0]) snprintf(r->lineage, sizeof r->lineage, "%s", s->lineage);
                if (r->trust == 0.0) r->trust = s->trust; }
            n++;
        }
        else if (source < 0 && names[i][0] != '.') {                           /* a source: a directory with a source file */
            char sp[2100]; snprintf(sp, sizeof sp, "%s/source", p);
            if (!os_exists(sp)) { free(names[i]); continue; }
            sources = xrealloc(sources, sizeof(Source) * (size_t)(nsources + 1));
            if (!source_parse(sp, &sources[nsources], metadata)) { fprintf(stderr, "source %s does not load\n", sp); exit(2); }
            n = recipes_in(p, nsources++, out, ov_out, n, metadata);
        }
        free(names[i]);
    }
    free(names); return n;
}
/* Sources in the order they go in. The file "order" in the recipes directory names them, one on a line, in the
 * order that grows what is known: what everything is written in, then languages, concepts, words, what is said
 * between them, and only then whole sentences and texts. A source still comes after every source it names
 * (after ...), and one the file does not name comes after those it does. */
static char order_dir[4096];
static void sources_order(const char *directory,Recipe *recipes,int count){
    int n = nsources ? nsources : 1;
    Source *o = malloc(sizeof(Source) * (size_t)n); int *at = malloc(sizeof(int) * (size_t)n), *done = calloc((size_t)n, sizeof(int)), *rank = malloc(sizeof(int) * (size_t)n), k = 0;
    for (int i = 0; i < nsources; i++) rank[i] = 1 << 20;
    { char p[4200], line[256]; snprintf(p, sizeof p, "%s/order", directory); FILE *f = fopen(p, "r"); int r = 0;
      while (f && fgets(line, sizeof line, f)) { char *c = line; while (*c == ' ' || *c == '\t') c++; if (*c == '#' || *c == '\n' || !*c) continue;
          char *e = c; while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++; *e = 0;
          int j = 0; while (j < nsources && strcmp(sources[j].name, c)) j++;
          if (j == nsources) { fprintf(stderr, "%s names %s, which is not a source\n", p, c); exit(2); }
          if (rank[j] != 1 << 20) { fprintf(stderr, "%s repeats source %s\n", p, c); exit(2); }
          rank[j] = r++; }
      if (f) fclose(f); }
    while (k < nsources) {
        int best = -1;
        for (int i = 0; i < nsources; i++) {
            if (done[i]) continue; int ready = 1;
            for (int a = 0; a < sources[i].nafter && ready; a++) { int j = 0; while (j < nsources && strcmp(sources[j].name, sources[i].after[a])) j++;
                if (j == nsources) { fprintf(stderr, "source %s comes after %s, which is not a source\n", sources[i].name, sources[i].after[a]); exit(2); }
                ready = done[j]; }
            if (ready && (best < 0 || rank[i] < rank[best])) best = i;
        }
        if (best < 0) { fprintf(stderr, "sources come after one another in a circle\n"); exit(2); }
        at[best] = k; o[k++] = sources[best]; done[best] = 1;
    }
    memcpy(sources, o, sizeof(Source) * (size_t)nsources); free(o); free(done); free(rank);
    for (int i = 0; i < count; i++) if (recipes[i].source >= 0) recipes[i].source = at[recipes[i].source];
    free(at);
}
Recipe *recipes_now; int nrecipes_now;
int source_named(const Source *s, const char *name){
    for (int a = -1; a < s->naliases; a++) {
        const unsigned char *p = (const unsigned char *)(a < 0 ? s->name : s->aliases[a]);
        const unsigned char *q = (const unsigned char *)name;
        while (*p && *q && tolower(*p) == tolower(*q)) { p++; q++; }
        if (!*p && !*q) return 1;
    }
    return 0;
}
typedef struct { size_t *offsets; const size_t *children; } RecipeDependencies;
static int recipe_dependency(void *context,size_t node,size_t *cursor,size_t *child,size_t *distance){
    const RecipeDependencies *graph=context;size_t begin=graph->offsets[node],end=graph->offsets[node+1];
    if(*cursor==end-begin)return 1;
    *child=graph->children[begin+(*cursor)++];*distance=1;return 0;
}
/* Compile foreign recipe references once. Native groups logical cycles; its
 * component order puts every external provider before its consumers. The
 * existing source continuation solver retains declaration order inside a
 * cyclic group. This graph schedules files, never canonical content nodes. */
static void recipe_dependencies(Recipe *recipes,size_t count){
    if(!count)return;
    lp_strmap *names=lp_strmap_sized(sizeof(size_t));lp_vec(size_t) children={0};
    size_t *offsets=calloc(count+1,sizeof *offsets),*components=malloc(count*sizeof *components);
    size_t *heads=malloc(count*sizeof *heads),*next=malloc(count*sizeof *next);
    if(!offsets || !components || !heads || !next){perror("recipe dependency graph");exit(2);}
    for(size_t i=0;i<count;i++){
        bool fresh;size_t *index=lp_strmap_get(names,recipes[i].name,strlen(recipes[i].name),&fresh);
        if(fresh)*index=i;
    }
    for(size_t i=0;i<count;i++){
        offsets[i]=children.n;const char *name;
        for(int k=0;(name=say_refers(recipes+i,k));k++){
            int64_t found=lp_strmap_find(names,name,strlen(name));
            if(found>=0)lp_push(&children,*(size_t *)lp_strmap_at(names,(size_t)found));
        }
    }
    offsets[count]=children.n;lp_strmap_free(names);
    RecipeDependencies graph={offsets,children.v};size_t groups;
    if(!lp_graph_components(count,recipe_dependency,&graph,components,&groups)){
        perror("recipe dependency graph");exit(2);
    }
    for(size_t i=0;i<groups;i++)heads[i]=SIZE_MAX;
    for(size_t i=0;i<count;i++){next[i]=heads[components[i]];heads[components[i]]=i;}
    for(size_t group=0;group<groups;group++){
        size_t level=0;
        for(size_t i=heads[group];i!=SIZE_MAX;i=next[i])for(size_t edge=offsets[i];edge<offsets[i+1];edge++){
            size_t child=children.v[edge];
            if(components[child]!=group && level<=recipes[child].dependency_level)level=recipes[child].dependency_level+1;
        }
        for(size_t i=heads[group];i!=SIZE_MAX;i=next[i])recipes[i].dependency_level=level;
    }
    free(offsets);free(components);free(heads);free(next);lp_vec_free(&children);
}
/* Metadata deliberately omits relation bodies. Keep catalog and executable
 * views distinct even when a single Engine serves both requests. */
typedef struct { Recipe *recipes; Source *items; int count, size; char directory[4096]; } Catalog;
static Catalog catalog;
static Recipe *recipes_decl; static int nrecipes_decl; static char recipes_decl_dir[4096];
static int recipes_load_mode(const char *dir, Recipe **out, int metadata){
    if (metadata == 1 && catalog.recipes && !strcmp(dir,catalog.directory)) {
        *out=catalog.recipes;
        return catalog.count;
    }
    if (metadata != 1 && recipes_now) { *out = recipes_now; return nrecipes_now; }
    if (metadata == 2 && recipes_decl && !strcmp(recipes_decl_dir, dir)) { *out = recipes_decl; return nrecipes_decl; }
    const char *saved_root=metadata_root;
    metadata_root = dir;
    Source *saved_sources = NULL; int saved_nsources = 0;
    if (metadata) { saved_sources = sources; saved_nsources = nsources; sources = NULL; nsources = 0; }
    Recipe *r = NULL; RecipeOverlay *ov = NULL; int n = recipes_in(dir, -1, &r, &ov, 0, metadata);
    /* A recipe reads like one that may itself read like another (twic-validated-games -> twic-games -> chess-com-games):
     * each is resolved once what it names is, in rounds, whatever order the files load in. One left after a round that
     * resolved nothing is in a cycle. */
    for (int progress = 1; progress; ) {
    progress = 0;
    for (int i = 0; i < n; i++) if (r[i].like[0]) {                          /* it reads as another recipe does */
        int j = 0; while (j < n && strcmp(r[j].name, r[i].like)) j++;
        if (j == n || r[j].broken) { fprintf(stderr, "recipe %s reads like %s, which %s\n", r[i].name, r[i].like, j == n ? "is not a recipe" : "did not load"); r[i].broken = 1; r[i].like[0] = 0; progress = 1; continue; }
        if (r[j].like[0]) continue;                                            /* what it reads like is not resolved yet */
        progress = 1;
        ov[i].parent = j;
        Recipe me = r[i];
        if (!ov[i].has_body) {
            r[i] = r[j];
            snprintf(r[i].file, sizeof r[i].file, "%s", me.file);
            blake3_hasher program; blake3_hasher_init(&program);
            blake3_hasher_update(&program, r[j].program_hash, sizeof r[j].program_hash);
            blake3_hasher_update(&program, me.program_hash, sizeof me.program_hash);
            blake3_hasher_finalize(&program, r[i].program_hash, sizeof r[i].program_hash);
            snprintf(r[i].name, sizeof r[i].name, "%s", me.name);
            if (me.nmatch) { memcpy(r[i].match, me.match, sizeof me.match); r[i].nmatch = me.nmatch; }
            if (me.ninterpreter) { memcpy(r[i].interpreter, me.interpreter, sizeof me.interpreter); r[i].ninterpreter = me.ninterpreter; }
            r[i].source = me.source;
            memcpy(r[i].witness, me.witness, sizeof me.witness);
            memcpy(r[i].lineage, me.lineage, sizeof me.lineage);
            r[i].trust = me.trust;
            r[i].like[0] = 0;
            if (!metadata) {
                if (ov[i].has_input == 1) {
                    r[i].decoder = ov[i].decoder;
                    memset(&r[i].input_frame, 0, sizeof r[i].input_frame);
                } else if (ov[i].has_input == 2) {
                    if (r[i].native || !say_lays(&r[i])) {
                        fprintf(stderr, "%s: a framed input requires an explicit generic format or tier layout\n", me.file);
                        r[i].broken = 1; continue;
                    }
                    r[i].input_frame = ov[i].input_frame;
                    r[i].decoder = NULL;
                }
                if (ov[i].has_product && !recipe_product_format(&r[i], ov[i].product_name)) {
                    r[i].broken = 1; continue;
                }
            }
        } else {
            int chain[32], depth = 0;
            for (int cur = i; cur >= 0 && depth < 32; cur = ov[cur].parent) chain[depth++] = cur;
            Recipe built; memset(&built, 0, sizeof built);
            blake3_hasher program; blake3_hasher_init(&program); built.program_state = &program;
            int ok = 1;
            for (int d = depth - 1; d >= 0 && ok; d--) {
                ok = recipe_apply_file(r[chain[d]].file, &built, metadata, d < depth - 1);
            }
            blake3_hasher_finalize(&program, built.program_hash, sizeof built.program_hash); built.program_state = NULL;
            built.like[0] = 0;
            if (ok) ok = recipe_finalize(me.file, &built, metadata);
            snprintf(built.file, sizeof built.file, "%s", me.file);
            snprintf(built.name, sizeof built.name, "%s", me.name);
            built.source = me.source;
            memcpy(built.witness, me.witness, sizeof me.witness);
            memcpy(built.lineage, me.lineage, sizeof me.lineage);
            built.trust = me.trust;
            if (!ok) { built.broken = 1; built.curated = 0; built.lang = NULL; }
            r[i] = built;
        }
    }
    }
    free(ov);
    for (int i = 0; i < n; i++) if (r[i].like[0]) {
        fprintf(stderr, "recipe %s reads like %s, in a cycle of recipes each reading like another\n", r[i].name, r[i].like);
        r[i].broken = 1; r[i].like[0] = 0;
    }
    /* A recipe outside any source that names no class stays at 0: no witness, content only (Sequence 9.4, 6.5).
     * A witness's trust is its class's prior, never a default figure. */
    for (int i = 0; i < nsources; i++) for (int a = -1; a < sources[i].naliases; a++) {
        const char *name = a < 0 ? sources[i].name : sources[i].aliases[a];
        for (const char *p = name; *p; p++) if (!(*p >= 'a' && *p <= 'z') && !isdigit((unsigned char)*p) && *p != '-') {
            fprintf(stderr, "source %s has invalid name or alias %s\n", sources[i].name, name); exit(2);
        }
        for (int j = 0; j < i; j++) if (source_named(&sources[j], name)) {
            fprintf(stderr, "source name or alias %s is shared by %s and %s\n", name, sources[j].name, sources[i].name); exit(2);
        }
        for (int b = -1; b < a; b++) if (!strcmp(name, b < 0 ? sources[i].name : sources[i].aliases[b])) {
            fprintf(stderr, "source %s repeats name or alias %s\n", sources[i].name, name); exit(2);
        }
    }
    /* Status, prerequisite checks and withdrawal resolve a source by the
     * first constituent of its trunk. A shared upstream lineage belongs
     * in lineage, never in two indistinguishable source selectors. */
    for (int i=0;i<nsources;i++) {
        const char *record=source_called(sources+i);
        if (!record) continue;
        for (int j=0;j<i;j++) {
            const char *prior=source_called(sources+j);
            if (prior && !strcmp(record,prior)) {
                fprintf(stderr,"source record '%s' is shared by %s and %s\n",record,sources[j].name,sources[i].name);
                exit(2);
            }
        }
    }
    recipe_dependencies(r,(size_t)n);
    if(metadata)metadata_root=saved_root;
    if(metadata==1){
        sources_order(dir,r,n);
        catalog.recipes=r; catalog.count=n;
        catalog.items=sources; catalog.size=nsources;
        snprintf(catalog.directory,sizeof catalog.directory,"%s",dir);
        sources=saved_sources; nsources=saved_nsources;
        *out=r;
        return n;
    }
    if (metadata == 2) {
        for (int i=0;i<nsources;i++) source_free_errata(&sources[i]);
        free(sources); sources = saved_sources; nsources = saved_nsources;
        recipes_decl = r; nrecipes_decl = n; snprintf(recipes_decl_dir, sizeof recipes_decl_dir, "%s", dir);
        *out = r; return n;
    }
    recipes_now = r; nrecipes_now = n; snprintf(order_dir, sizeof order_dir, "%s", dir); sources_order(dir,r,n);
    *out = r; return n;
}
static pthread_mutex_t decl_mu = PTHREAD_MUTEX_INITIALIZER;
static int load_view(const char *dir,Recipe **out,int mode,Catalog *view){
    pthread_mutex_lock(&decl_mu);
    int count=recipes_load_mode(dir,out,mode);
    if(view)*view=catalog;
    pthread_mutex_unlock(&decl_mu);
    return count;
}
int recipes_load(const char *dir, Recipe **out){ return load_view(dir,out,0,NULL); }
int recipes_load_declarations(const char *dir, Recipe **out){ return load_view(dir,out,2,NULL); }

static char decl_index_dir[4096];
static lp_strmap *decl_files;
static lp_strmap *decl_cache;

static void decl_read_name(const char *path, const char *filename, char *out, size_t cap){
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[4096];
        while (fgets(line, sizeof line, f)) {
            comment_off(line);
            char *tok = strtok(line, " \t\r\n");
            if (!tok) continue;
            if (!strcmp(tok, "name")) {
                tok = strtok(NULL, " \t\r\n");
                if (tok) snprintf(out, cap, "%s", tok);
                break;
            }
        }
        fclose(f);
    }
    if (!out[0]) {
        size_t l = strlen(filename);
        size_t stem = l > 7 ? l - 7 : l;
        if (stem >= cap) stem = cap - 1;
        memcpy(out, filename, stem);
        out[stem] = 0;
    }
}

static void decl_index_in(const char *dir, int in_source, lp_strmap *files){
    os_list ls; if (os_list_dir(dir, &ls)) return;
    char **names = ls.item; int nn = (int)ls.n;
    lp_sort(names, (size_t)nn, sizeof(char *), by_name);
    for (int i = 0; i < nn; i++) {
        size_t l = strlen(names[i]); char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (l >= 8 && !strcmp(names[i] + l - 7, ".recipe")) {
            char rname[64];
            decl_read_name(p, names[i], rname, sizeof rname);
            if (rname[0]) {
                bool fresh = false;
                char **slot = lp_strmap_get(files, rname, strlen(rname), &fresh);
                if (fresh) *slot = strdup(p);
            }
        } else if (!in_source && names[i][0] != '.') {
            char sp[2100]; snprintf(sp, sizeof sp, "%s/source", p);
            if (os_exists(sp)) decl_index_in(p, 1, files);
        }
        free(names[i]);
    }
    free(names);
}

static const Recipe *decl_resolve_locked(const char *dir, const char *name, int depth){
    if (!name || !*name || depth >= 32) return NULL;
    Recipe **cached = lp_strmap_lookup(decl_cache, name, strlen(name));
    if (cached) return (*cached && !(*cached)->broken) ? *cached : NULL;
    char **pathp = lp_strmap_lookup(decl_files, name, strlen(name));
    if (!pathp || !*pathp) return NULL;
    const char *path = *pathp;

    Recipe *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    RecipeOverlay ov; memset(&ov, 0, sizeof ov); ov.parent = -1;
    const char *prev_root = metadata_root;
    metadata_root = dir;
    int ok = recipe_file_has_like(path) ? recipe_parse_overlay(path, r, &ov, 2) : recipe_parse(path, r, 2);
    snprintf(r->file, sizeof r->file, "%s", path);
    if (!ok) {
        r->broken = 1; r->like[0] = 0;
    } else if (r->like[0]) {
        const char *chain_paths[32]; int cdepth = 0;
        chain_paths[cdepth++] = path;
        char cur_like[64]; snprintf(cur_like, sizeof cur_like, "%s", r->like);
        const Recipe *parent = NULL;
        if (!ov.has_body) {
            parent = decl_resolve_locked(dir, cur_like, depth + 1);
            if (!parent) { r->broken = 1; r->like[0] = 0; }
            else {
                Recipe me = *r;
                *r = *parent;
                snprintf(r->file, sizeof r->file, "%s", me.file);
                snprintf(r->name, sizeof r->name, "%s", me.name);
                r->like[0] = 0;
            }
        } else {
            int chain_ok = 1;
            while (cur_like[0]) {
                if (cdepth >= 32) { chain_ok = 0; break; }
                char **pp = lp_strmap_lookup(decl_files, cur_like, strlen(cur_like));
                if (!pp || !*pp) { chain_ok = 0; break; }
                for (int k = 0; k < cdepth; k++) if (!strcmp(chain_paths[k], *pp)) { chain_ok = 0; break; }
                if (!chain_ok) break;
                chain_paths[cdepth++] = *pp;
                Recipe tmp; RecipeOverlay tov; memset(&tov, 0, sizeof tov); tov.parent = -1;
                if (recipe_file_has_like(*pp)) {
                    if (!recipe_parse_overlay(*pp, &tmp, &tov, 2)) { chain_ok = 0; break; }
                    snprintf(cur_like, sizeof cur_like, "%s", tmp.like);
                } else {
                    cur_like[0] = 0;
                }
            }
            if (!chain_ok) {
                r->broken = 1; r->like[0] = 0;
            } else {
                Recipe me = *r;
                Recipe built; memset(&built, 0, sizeof built);
                blake3_hasher program; blake3_hasher_init(&program); built.program_state = &program;
                int bok = 1;
                for (int d = cdepth - 1; d >= 0 && bok; d--)
                    bok = recipe_apply_file(chain_paths[d], &built, 2, d < cdepth - 1);
                blake3_hasher_finalize(&program, built.program_hash, sizeof built.program_hash); built.program_state = NULL;
                built.like[0] = 0;
                if (bok) bok = recipe_finalize(me.file, &built, 2);
                snprintf(built.file, sizeof built.file, "%s", me.file);
                snprintf(built.name, sizeof built.name, "%s", me.name);
                if (!bok) { built.broken = 1; built.curated = 0; built.lang = NULL; }
                *r = built;
            }
        }
    }
    metadata_root = prev_root;
    bool fresh = false;
    Recipe **slot = lp_strmap_get(decl_cache, name, strlen(name), &fresh);
    *slot = r;
    return r->broken ? NULL : r;
}

const Recipe *recipe_load_declaration(const char *dir, const char *name){
    if (!dir || !*dir || !name || !*name) return NULL;
    pthread_mutex_lock(&decl_mu);
    if (recipes_now && !strcmp(order_dir, dir)) {
        for (int i = 0; i < nrecipes_now; i++)
            if (!recipes_now[i].broken && !strcmp(recipes_now[i].name, name)) {
                pthread_mutex_unlock(&decl_mu);
                return &recipes_now[i];
            }
        pthread_mutex_unlock(&decl_mu);
        return NULL;
    }
    if (recipes_decl && !strcmp(recipes_decl_dir, dir)) {
        for (int i = 0; i < nrecipes_decl; i++)
            if (!recipes_decl[i].broken && !strcmp(recipes_decl[i].name, name)) {
                pthread_mutex_unlock(&decl_mu);
                return &recipes_decl[i];
            }
        pthread_mutex_unlock(&decl_mu);
        return NULL;
    }
    if (!decl_files || strcmp(decl_index_dir, dir)) {
        if (decl_files) {
            for (size_t i = 0; i < lp_strmap_count(decl_files); i++) free(*(char **)lp_strmap_at(decl_files, i));
            lp_strmap_free(decl_files);
        }
        if (decl_cache) {
            for (size_t i = 0; i < lp_strmap_count(decl_cache); i++) free(*(Recipe **)lp_strmap_at(decl_cache, i));
            lp_strmap_free(decl_cache);
        }
        decl_files = lp_strmap_sized(sizeof(char *));
        decl_cache = lp_strmap_sized(sizeof(Recipe *));
        snprintf(decl_index_dir, sizeof decl_index_dir, "%s", dir);
        decl_index_in(dir, 0, decl_files);
    }
    const Recipe *res = decl_resolve_locked(dir, name, 0);
    pthread_mutex_unlock(&decl_mu);
    return res;
}
static void catalog_strings(FILE *out, const char *base, size_t stride, int n){
    fputc('[', out); for (int i = 0; i < n; i++) { if (i) fputc(',', out); lp_fput_json(out, base + stride * (size_t)i); } fputc(']', out);
}
static void catalog_recipe(FILE *out, const Recipe *r){
    fputs("{\"name\":", out); lp_fput_json(out, r->name);
    fputs(",\"grammar\":", out); lp_fput_json(out, r->grammar);
    fputs(",\"like\":", out); lp_fput_json(out, r->like);
    fputs(",\"match\":", out); catalog_strings(out, (const char *)r->match, sizeof r->match[0], r->nmatch); fputc('}', out);
}
int recipes_catalog(const char *dir, FILE *out, int json){
    char order[4096]; snprintf(order, sizeof order, "%s/order", dir);
    if (!os_exists(order)) { fprintf(stderr, "recipe estate has no order declaration: %s\n", dir); return 2; }
    Catalog view; Recipe *r = NULL; int n = load_view(dir, &r, 1, &view);
    if (!view.size) { fputs("recipe estate contains no sources\n", stderr); return 2; }
    for (int i = 0; i < n; i++) if (r[i].broken) { fprintf(stderr, "catalog recipe metadata did not load: %s\n", r[i].file); return 2; }
    if (!json) { for (int i = 0; i < view.size; i++) fprintf(out, "%s\n", view.items[i].name); return ferror(out) ? 1 : 0; }
    fputs("{\"sources\":[", out);
    for (int i = 0; i < view.size; i++) {
        const Source *s = &view.items[i]; if (i) fputc(',', out);
        fputs("{\"name\":", out); lp_fput_json(out, s->name);
        fputs(",\"aliases\":", out); catalog_strings(out, (const char *)s->aliases, sizeof s->aliases[0], s->naliases);
        fputs(",\"category\":", out); lp_fput_json(out, s->category);
        fputs(",\"foundation\":", out); fputs(s->foundation ? "true" : "false", out);
        fputs(",\"opt_in\":", out); fputs(s->opt_in ? "true" : "false", out);
        fputs(",\"witness\":", out); lp_fput_json(out, s->witness);
        fputs(",\"lineage\":", out); lp_fput_json(out, s->lineage);
        fputs(",\"held\":", out); lp_fput_json(out, s->held);
        fputs(",\"roots\":", out); catalog_strings(out, (const char *)s->root, sizeof s->root[0], s->nroot);
        fputs(",\"files\":", out); catalog_strings(out, (const char *)s->files, sizeof s->files[0], s->nfiles);
        if (s->zip_pattern[0]) {
            fputs(",\"zip\":{\"archive\":",out); lp_fput_json(out,s->zip_pattern);
            fputs(",\"members\":",out); lp_fput_json(out,s->zip_members); fputc('}',out);
        }
        fputs(",\"after\":", out); catalog_strings(out, (const char *)s->after, sizeof s->after[0], s->nafter);
        fputs(",\"reads\":", out); catalog_strings(out, (const char *)s->reads, sizeof s->reads[0], s->nreads);
        fputs(",\"recipes\":[", out); int first = 1;
        for (int k = 0; k < n; k++) if (r[k].source == i) { if (!first) fputc(',', out); catalog_recipe(out, &r[k]); first = 0; }
        fputs("]}", out);
    }
    fputs("],\"formats\":[", out); int first = 1;
    for (int k = 0; k < n; k++) if (r[k].source < 0) { if (!first) fputc(',', out); catalog_recipe(out, &r[k]); first = 0; }
    fputs("]}\n", out); return ferror(out) ? 1 : 0;
}
int recipes_categories(const char *dir, FILE *out){
    char order[4096]; snprintf(order, sizeof order, "%s/order", dir);
    if (!os_exists(order)) { fprintf(stderr, "recipe estate has no order declaration: %s\n", dir); return 2; }
    Catalog view; Recipe *r = NULL; int n = load_view(dir, &r, 1, &view);
    if (!view.size) { fputs("recipe estate contains no sources\n", stderr); return 2; }
    for (int i = 0; i < n; i++) if (r[i].broken) { fprintf(stderr, "catalog recipe metadata did not load: %s\n", r[i].file); return 2; }
    lp_strmap *seen=lp_strmap_sized(sizeof(char));
    for (int i = 0; i < view.size; i++) {
        const char *category=view.items[i].category;
        if (!category[0]) continue;
        bool fresh;
        lp_strmap_get(seen,category,strlen(category),&fresh);
        if (fresh) fprintf(out,"%s\n",category);
    }
    lp_strmap_free(seen);
    return ferror(out) ? 1 : 0;
}
Source *sources_loaded(int *n){ *n = nsources; return sources; }
int source_runtime_init(Source *s,const char *witness,const char *class_label,const char *lineage,const char *root){
    const lp_trust_class *trust=class_label ? lp_trust_class_named(class_label) : NULL;
    if(!trust || !witness || !*witness || strlen(witness)>=sizeof s->witness || strpbrk(witness,"{\r\n") ||
       (lineage && (strlen(lineage)>=sizeof s->lineage || strpbrk(lineage,"\r\n"))) ||
       !root || strlen(root)>=sizeof s->found)return 0;
    memset(s,0,sizeof *s);
    snprintf(s->name, sizeof s->name, "witness"); s->runtime = 1;
    snprintf(s->witness, sizeof s->witness, "%s", witness);
    if (lineage) snprintf(s->lineage, sizeof s->lineage, "%s", lineage);
    s->trust = trust->prior;
    snprintf(s->found, sizeof s->found, "%s", root);
    return 1;
}
const Source *source_runtime(const char *witness, const char *class_label, const char *lineage, const char *root){
    sources = xrealloc(sources, sizeof(Source) * (size_t)(nsources + 1)); Source *s = &sources[nsources++];
    if(!source_runtime_init(s,witness,class_label,lineage,root)){
        /* Keep the shared initializer non-fatal for pooled callers. The CLI
         * can diagnose a missing registry entry exactly as recipe loading does. */
        if (!class_label) { fputs("witness: missing trust class\n",stderr);exit(2); }
        (void)class_trust("witness",class_label);
        fputs("witness: invalid name, lineage or root\n",stderr);exit(2);
    }
    return s;
}
static int reads(const Source *s, const Recipe *r){ if (s->runtime) return 1; for (int i = 0; i < s->nreads; i++) if (!strcmp(s->reads[i], r->name)) return 1; return 0; }
static int under_source_root(const Source *s, const char *path){
    if (!s->found[0]) return 0;
    size_t fl = strlen(s->found);
    if (strncmp(path, s->found, fl) != 0) return 0;
    return path[fl] == 0 || path[fl] == '/' || path[fl] == '\\';
}
static Recipe *by_recipe_name(Recipe *r, int n, const char *name){
    for (int i = 0; i < n; i++) if (r[i].source < 0 && !r[i].broken && !strcmp(r[i].name, name)) return &r[i];
    return NULL;
}
/* The command a script's #! line runs, as the kernel reads the line: the interpreter's path, or through env
 * (#!/usr/bin/env [-S] [NAME=VALUE...] COMMAND) the command env runs; its name is the path's last component. 0: the
 * line names none. */
static int shebang_command(const uint8_t *line, size_t n, char *out, size_t cap){
    char word[8][256]; int nw = 0; size_t i = 2;
    while (nw < 8) {
        while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i >= n || line[i] == '\r') break;
        size_t s = i; while (i < n && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') i++;
        snprintf(word[nw++], sizeof word[0], "%.*s", (int)(i - s < sizeof word[0] - 1 ? i - s : sizeof word[0] - 1), (const char *)line + s); }
    if (!nw) return 0;
    const char *cmd = word[0], *base = strrchr(cmd, '/'); base = base ? base + 1 : cmd;
    if (!strcmp(base, "env")) {                                             /* env: its options and assignments, then the command */
        int k = 1; while (k < nw && (word[k][0] == '-' || strchr(word[k], '='))) k++;
        if (k >= nw) return 0;
        cmd = word[k]; base = strrchr(cmd, '/'); base = base ? base + 1 : cmd; }
    snprintf(out, cap, "%s", base); return out[0] != 0;
}
/* The recipe that declares the interpreter a script's #! line runs: of those the source reads (its own first), or
 * any generic recipe when there is no source. */
static Recipe *interpreted_by(Recipe *r, int n, const char *command, const Source *of){
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < n; i++) {
        if (r[i].broken) continue;
        if (of && !of->runtime) { int own = r[i].source >= 0 && &sources[r[i].source] == of; if (pass == 0 ? !own : !(r[i].source < 0 && reads(of, &r[i]))) continue; }
        else if (pass == 1 || r[i].source >= 0) continue;
        for (int k = 0; k < r[i].ninterpreter; k++) if (!strcmp(r[i].interpreter[k], command)) return &r[i]; }
    return NULL;
}
static Recipe *sniff_generic_recipe(Recipe *r, int n, const char *path, const Source *of){
    FILE *fp = fopen(path, "rb"); if (!fp) return NULL;
    uint8_t buf[4096]; size_t m = fread(buf, 1, sizeof buf, fp); fclose(fp);
    if (!m) return by_recipe_name(r, n, "text");
    for (size_t i = 0; i < m; i++) if (buf[i] == 0) return NULL;             /* binary file with NUL bytes */
    size_t i = 0; if (m >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) i = 3;
    while (i < m && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) i++;
    if (i < m) {
        if (m - i >= 2 && buf[i] == '#' && buf[i + 1] == '!') {             /* a script names its interpreter: the recipe that declares it */
            const uint8_t *eol = memchr(buf + i, '\n', m - i); size_t l = eol ? (size_t)(eol - (buf + i)) : m - i; char command[256];
            if (shebang_command(buf + i, l, command, sizeof command)) { Recipe *by = interpreted_by(r, n, command, of); if (by) return by; }
        }
        if (buf[i] == '{' || buf[i] == '[') return by_recipe_name(r, n, "json");
        if (m - i >= 5 && !strncasecmp((const char *)buf + i, "<?xml", 5)) return by_recipe_name(r, n, "xml");
        if (m - i >= 9 && !strncasecmp((const char *)buf + i, "<!doctype", 9)) return by_recipe_name(r, n, "html");
        if (m - i >= 5 && !strncasecmp((const char *)buf + i, "<html", 5)) return by_recipe_name(r, n, "html");
    }
    return by_recipe_name(r, n, "text");
}
Recipe *recipe_select(Recipe *r, int n, const char *path, const Source *of, RecipeCoverage *coverage){
    if (coverage) *coverage=RECIPE_UNCOVERED;
    const char *b0 = strrchr(path, '/'); b0 = b0 ? b0 + 1 : path;
    char base[1024]; snprintf(base, sizeof base, "%s", b0);
    size_t bl = strlen(base); if (bl > 3 && !strcmp(base + bl - 3, ".gz")) base[bl - 3] = 0;   /* matched by what it holds */
    if (!of) for (int s = 0; s < nsources; s++) if (under_source_root(&sources[s], path)) { of = &sources[s]; break; }
    Recipe *best = NULL; size_t best_lit = 0;                              /* the most specific pattern wins */
    for (int i = 0; of && i < of->nexcept; i++) if (!os_fnmatch(of->except[i], path)) {
        if (coverage) *coverage=RECIPE_OMITTED;
        return NULL;
    }
    for(int i=0;of && i<of->nprefer;i++) if(!strcmp(b0,of->prefer[i].fallback)) {
        const char *next=of->prefer[i].preferred;
        for(int step=0;step<of->nprefer;step++) {
            char preferred[4096]; size_t directory=(size_t)(b0-path);
            int size=snprintf(preferred,sizeof preferred,"%.*s%s",(int)directory,path,next);
            if(size<0 || (size_t)size>=sizeof preferred){fprintf(stderr,"source preference path exceeds Native path limit: %s\n",path);exit(2);}
            if(os_exists(preferred) && !os_is_dir(preferred)) {
                if(coverage)*coverage=RECIPE_OMITTED;
                return NULL;
            }
            int j=0;while(j<of->nprefer && strcmp(of->prefer[j].fallback,next))j++;
            if(j==of->nprefer)break;
            next=of->prefer[j].preferred;
        }
    }
    /* A source reads what its recipes target: its own recipes and the generic ones it names in reads. Nothing else
     * in its download (renderings, packaging, documentation) is part of it. */
    for (int i = 0; i < n; i++) {
        if (r[i].broken) continue;
        if (of) { if (!(r[i].source >= 0 && &sources[r[i].source] == of) && !(r[i].source < 0 && reads(of, &r[i]))) continue; }
        else if (r[i].source >= 0) continue;                               /* user file outside any seeded corpus root: generic recipes only */
        for (int j = 0; j < r[i].nmatch; j++) {
            if (strchr(r[i].match[j], '/')) {                               /* a pattern with a directory in it: matched against the end of the path */
                char pat[300], whole[1024]; snprintf(pat, sizeof pat, "*/%s", r[i].match[j]); snprintf(whole, sizeof whole, "%s", path);
                size_t wl = strlen(whole); if (wl > 3 && !strcmp(whole + wl - 3, ".gz")) whole[wl - 3] = 0;
                if (os_fnmatch(pat, whole)) continue; }
            else if (os_fnmatch(r[i].match[j], base)) continue;
            if (!lp_say_pair_match(&r[i], path)) continue;
            size_t lit = 0; for (const char *c = r[i].match[j]; *c; c++) lit += !strchr("*?[]", *c);
            if (!best || lit > best_lit) { best = &r[i]; best_lit = lit; }
        }
    }
    if (!best && (!of || of->runtime)) best = sniff_generic_recipe(r, n, path, NULL);
    else if (!best && of->sniff) {                                          /* what it holds, through what the source reads */
        Recipe *held = sniff_generic_recipe(r, n, path, of);               /* NULL: binary, no text recipe reads it */
        if (held && held->source < 0 && !reads(of, held)) { Recipe *text = by_recipe_name(r, n, "text"); held = text && reads(of, text) ? text : NULL; }
        best = held;
    }
    if (best && !best->curated && best->grammar[0] && strcmp(best->grammar, "text") != 0 && !best->lang) {
        best->lang = grammar_load(best->grammar);
        if (!best->lang) { fprintf(stderr, "recipe %s: required grammar %s is unavailable for %s\n", best->name, best->grammar, path); exit(2); }
    }
    if (coverage && best) *coverage=RECIPE_COVERED;
    return best;
}
Recipe *recipe_for(Recipe *r, int n, const char *path, const Source *of){
    return recipe_select(r,n,path,of,NULL);
}

/* A recipe that did not load stops the source it belongs to, so its files are never read as something else; it stops
 * no other source. */
int recipes_broken(const Recipe *r, int n, const Source *of){
    int k = 0;
    for (int i = 0; i < n; i++) { if (!r[i].broken) continue;
        int its = of ? ((r[i].source >= 0 && &sources[r[i].source] == of) || (r[i].source < 0 && reads(of, &r[i]))) : r[i].source < 0;
        if (its) { fprintf(stderr, "recipe %s did not load: %s is not read without it\n", r[i].file, of ? of->name : "a file"); k++; } }
    return k;
}

