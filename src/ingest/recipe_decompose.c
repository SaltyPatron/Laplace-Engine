#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "engine.h"
#include "structure_internal.h"
#include "zip_input.h"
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
static Ctx *ctx_here(void){ return CTX[omp_get_thread_num()]; }
static const TSLanguage *grammar_load(const char *name){ return grammar_lang(grammar_id_for(name)); }
/* ---- strings to entities, decomposed once per thread: a string map from the text to its entity, emptied with the table */
typedef struct { lp_strmap *m; uint64_t epoch; } SCache;
static __thread SCache sc;
static uint64_t strings_epoch;                                           /* raised when the node table is emptied: what was remembered is of the table before */
void strings_forget(void){ __atomic_add_fetch(&strings_epoch, 1, __ATOMIC_RELAXED); }
void strings_clear_local(void){ lp_strmap_free(sc.m); sc=(SCache){0}; }
Ref string_ref(const uint8_t *s, size_t n){
    if (!sc.m || sc.epoch != strings_epoch) { lp_strmap_free(sc.m); sc.m = lp_strmap_sized(sizeof(Ref)); sc.epoch = strings_epoch; }
    bool fresh; Ref *r = lp_strmap_get(sc.m, s, n, &fresh);
    if (fresh) *r = text_ref(ctx_here(), s, n);
    return *r;
}

/* ---- syntax tree -> content, directly as the cursor ascends. Only the active
 * ancestor frames and their already composed children live in the arena. No
 * projected DOM, copied TSNode array per node, or depth-dependent text fallback.
 * Gaps and unnamed punctuation are retained so PostgreSQL can realize every byte. */
enum { AST_PARALLEL_BYTES = 4u << 20 };
typedef struct AstFrame {
    struct AstFrame *parent;
    Ref *children;
    size_t mark;
    uint32_t end, at, count;
    TSSymbol symbol;
    const GRule *rule, *joining;
    uint32_t join_start;
} AstFrame;

/* Bind a capture to the subtree already composed for the very same Tree-sitter
 * node. Node handles expire with this parse. Only Ref values enter the DAG. */
typedef struct {
    GW grammar;
    lp_strmap *captures;
    int shared, identifiers;
    omp_lock_t lock;
} SyntaxReader;

/* A recipe's joined text runs go to the same UAX #29 reader as a text
 * file. Delimiters and nested syntax end a run. Intervening gaps belong
 * to that run, including all original line endings and separators. */
static Ref syntax_text(const uint8_t *start, size_t full, int trim, const SyntaxReader *reader){
    size_t size = full;
    const uint8_t *body = trim ? trimmed_span(start, &size) : start;
    int keys = reader && reader->identifiers;
    if (!size || size == full) return keys ? syntax_identifiers(start, full) : string_ref(start, full);
    Ref pieces[3]; uint32_t n = 0;
    if (body != start) pieces[n++] = string_ref(start, body - start);
    pieces[n++] = keys ? syntax_identifiers(body, size) : string_ref(body, size);
    if (body + size != start + full) pieces[n++] = string_ref(body + size, start + full - (body + size));
    return compose(pieces, n, ref_above(pieces, n));
}

static void finish_run(AstFrame *frame, const uint8_t *src, const SyntaxReader *reader){
    if (!frame->joining) return;
    frame->children[frame->count++] = syntax_text(src + frame->join_start, frame->at - frame->join_start,
                                                frame->joining->trim || reader->grammar.l->g.trim,reader);
    frame->joining = NULL;
}

/* A run may span a sibling boundary. Its parent owns this reduction. */
static int owns_runs(const SyntaxReader *reader, TSSymbol symbol){
    if (!reader) return 0;
    const GMap *g = &reader->grammar.l->g;
    for (int i = 0; i < g->n; ++i) {
        const GRule *r = &g->rule[i];
        if (r->what == G_TEXT && r->join && (!r->compiled.parent_sym || r->compiled.parent_sym == symbol)) return 1;
    }
    return 0;
}

typedef struct { uint64_t jobs; unsigned char pad[64-sizeof(uint64_t)]; } SyntaxLane;
static Ref ast_cursor(TSNode root, const uint8_t *src, uint32_t lo, uint32_t hi,
                      SyntaxReader *reader, TSFieldId field, TSSymbol parent, SyntaxLane *lanes);

/* Large sibling sets use a bounded vector of pending descriptors. The
 * parent is composed once from the ordered children and every original
 * gap. No work boundary becomes a vertex. */
static Ref ast_parallel(TSNode root, const uint8_t *src, uint32_t lo, uint32_t hi,
                        uint32_t count, SyntaxReader *reader, SyntaxLane *lanes){
    size_t mark=scratch_mark();
    size_t bytes=sizeof(TSNode)+sizeof(Ref)+(reader?sizeof(TSFieldId):0);
    size_t capacity=lp_record_window_bytes()/bytes;
    if(!capacity)capacity=1;
    if(capacity>count)capacity=count;
    TSNode *nodes=scratch_alloc(capacity*sizeof *nodes);
    TSFieldId *fields=reader?scratch_alloc(capacity*sizeof *fields):NULL;
    Ref *values=scratch_alloc(capacity*sizeof *values);
    Ref *children=scratch_alloc(sizeof *children*(2*(size_t)count+1));
    TSTreeCursor *cursor=lp_tls_cursor(root);
    if(!cursor){fputs("syntax composition: cursor pool exhausted\n",stderr);abort();}
    TSSymbol parent=ts_node_symbol(root);
    int more=ts_tree_cursor_goto_first_child(cursor);
    uint32_t at=lo,visited=0;
    size_t used=0;
    while(more){
        uint32_t found=0;
        do{
            if(fields)fields[found]=ts_tree_cursor_current_field_id(cursor);
            nodes[found++]=ts_tree_cursor_current_node(cursor);
            more=ts_tree_cursor_goto_next_sibling(cursor);
        }while(more && found<capacity);
        if(found>count-visited){fputs("syntax composition: excess children\n",stderr);exit(2);}
        visited+=found;
        #pragma omp taskloop num_tasks(omp_get_num_threads()*8)
        for(uint32_t i=0;i<found;i++){
            uint32_t start=ts_node_start_byte(nodes[i]),end=ts_node_end_byte(nodes[i]);
            if(end>start){
                values[i]=ast_cursor(nodes[i],src,start,end,reader,fields?fields[i]:0,parent,lanes);
                if(lanes)lanes[omp_get_thread_num()].jobs++;
            }
        }
        for(uint32_t i=0;i<found;i++){
            uint32_t start=ts_node_start_byte(nodes[i]),end=ts_node_end_byte(nodes[i]);
            if(start>at)children[used++]=string_ref(src+at,start-at);
            if(end>start)children[used++]=values[i];
            if(end>at)at=end;
        }
    }
    lp_tls_cursor_release(cursor);
    if(hi>at)children[used++]=string_ref(src+at,hi-at);
    if(visited!=count || used>UINT32_MAX){fputs("syntax composition: invalid child count\n",stderr);exit(2);}
    Ref result=compose(children,(uint32_t)used,ref_above(children,(uint32_t)used));
    scratch_restore(mark);
    return result;
}

static Ref ast_cursor(TSNode root, const uint8_t *src, uint32_t lo, uint32_t hi,
                      SyntaxReader *reader, TSFieldId root_field, TSSymbol root_parent, SyntaxLane *lanes){
    TSTreeCursor *cursor = lp_tls_cursor(root);
    if (!cursor) { fputs("syntax composition: cursor pool exhausted\n", stderr); abort(); }
    AstFrame *frame = NULL;
    uint32_t start = lo, end = hi;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(cursor);
        uint32_t count = ts_node_child_count(node);
        const GRule *rule = reader && ts_node_is_named(node) ?
            rule_at(&reader->grammar, node, frame ? ts_tree_cursor_current_field_id(cursor) : root_field,
                    frame ? frame->symbol : root_parent) : NULL;
        int joining = frame && !count && rule && rule->what == G_TEXT && rule->join && !rule->compiled.inner;
        if (frame && frame->joining && (!joining || rule != frame->joining)) finish_run(frame, src, reader);
        if (frame && !frame->joining && start > frame->at) frame->children[frame->count++] = string_ref(src + frame->at, start - frame->at);
        Ref result;
        int present = end > start;
        if (joining) {
            if (!frame->joining) { frame->join_start = start; frame->joining = rule; }
            present = 0; /* emitted once at the end of the run */
        } else if (present && count && !file_table && end - start > AST_PARALLEL_BYTES && count >= 16 && !owns_runs(reader, ts_node_symbol(node))) {
            result = ast_parallel(node, src, start, end, count, reader, lanes);
        } else if (present && count) {
            size_t mark = scratch_mark();
            AstFrame *next = scratch_alloc(sizeof *next);
            next->children = scratch_alloc(sizeof(Ref) * (2 * (size_t)count + 1));
            next->symbol = ts_node_symbol(node); next->rule = rule; next->joining = NULL;
            next->parent = frame; next->mark = mark; next->at = start; next->end = end; next->count = 0;
            frame = next;
            ts_tree_cursor_goto_first_child(cursor);
            node = ts_tree_cursor_current_node(cursor);
            start = ts_node_start_byte(node); end = ts_node_end_byte(node);
            continue;
        } else if (present || !frame) {
            result = syntax_text(src + start, end - start, rule && rule->what == G_TEXT && (rule->trim || reader->grammar.l->g.trim),reader);
            present = 1;
        }
        for (;;) {
            if (present && rule && rule->capture[0]) {
                bool fresh;
                if (reader->shared) omp_set_lock(&reader->lock);
                Ref *slot = lp_strmap_get(reader->captures, &node.id, sizeof node.id, &fresh);
                *slot = result;
                if (reader->shared) omp_unset_lock(&reader->lock);
            }
            if (!frame) { lp_tls_cursor_release(cursor); return result; }
            if (present) frame->children[frame->count++] = result;
            if (end > frame->at) frame->at = end;
            if (ts_tree_cursor_goto_next_sibling(cursor)) {
                node = ts_tree_cursor_current_node(cursor);
                start = ts_node_start_byte(node); end = ts_node_end_byte(node);
                break;
            }
            ts_tree_cursor_goto_parent(cursor);
            node = ts_tree_cursor_current_node(cursor);
            rule = frame->rule;
            finish_run(frame, src, reader);
            if (frame->end > frame->at) frame->children[frame->count++] = string_ref(src + frame->at, frame->end - frame->at);
            result = compose(frame->children, frame->count, ref_above(frame->children, frame->count));
            end = frame->end;
            AstFrame *parent = frame->parent;
            size_t mark = frame->mark;
            scratch_restore(mark);
            frame = parent; present = 1;
        }
    }
}

/* A taskloop reached from the sequential document reader otherwise
 * executes on the initial thread. Enter one team around the tree walk,
 * reusing the caller's team if files are already being read in parallel. */
static Ref ast_root(File *file, TSNode root, const uint8_t *src, uint32_t length, SyntaxReader *reader){
    if(length<=AST_PARALLEL_BYTES || file_table || omp_in_parallel())
        return ast_cursor(root,src,0,length,reader,0,0,NULL);
    Ref result={0};
    int capacity=omp_get_max_threads();
    SyntaxLane *lanes=calloc(capacity,sizeof *lanes);
    if(!lanes){fputs("syntax composition: cannot allocate reader counters\n",stderr);exit(2);}
    #pragma omp parallel
    {
        const File *previous=table_reading_file(file);
        /* Publish every reader context before the first task can run. */
        #pragma omp barrier
        #pragma omp single
        { result=ast_cursor(root,src,0,length,reader,0,0,lanes); }
        table_reading_file(previous);
    }
    int workers=0;
    uint64_t jobs=0;
    for(int i=0;i<capacity;i++){
        jobs+=lanes[i].jobs;
        workers+=lanes[i].jobs!=0;
    }
    free(lanes);
    fprintf(stderr,"syntax composition: %llu child subtrees on %d workers (%u bytes)\n",
            (unsigned long long)jobs,workers,length);
    return result;
}

/* A grammar may produce witnessed records and the original syntax in one parse.
 * Verify the inverse before the record reader releases its buffer. */
int file_retain_syntax(File *f, const TSTree *tree, const uint8_t *bytes, size_t length,
                       const Layout *layout, lp_strmap *captures){
    if (!tree || length > UINT32_MAX || f->has_packaging) return 0;
    GInput input = {.src=bytes, .length=(uint32_t)length, .range.end_byte=(uint32_t)length};
    SyntaxReader reader = {.grammar={.l=layout, .src=bytes, .input=&input}, .captures=captures};
    reader.shared = length > AST_PARALLEL_BYTES;
    reader.identifiers = f->recipe && f->recipe->retain_identifiers;
    if (reader.shared) omp_init_lock(&reader.lock);
    f->packaging = ast_root(f, ts_tree_root_node(tree), bytes, (uint32_t)length, &reader);
    if (reader.shared) omp_destroy_lock(&reader.lock);
    if (!file_matches_bytes(&f->packaging.id, bytes, length)) return 0;
    f->has_packaging = 1;
    return 1;
}

/* ---- what a text writes for what it cannot write plainly: XML references resolved */
size_t xml_unescape(const uint8_t *s, size_t n, uint8_t *o){
    size_t k = 0;
    for (size_t i = 0; i < n; ) {
        if (s[i] != '&') { o[k++] = s[i++]; continue; }
        size_t j = i + 1; while (j < n && s[j] != ';' && j - i < 12) j++;
        if (j >= n || s[j] != ';') { o[k++] = s[i++]; continue; }
        const char *e = (const char *)s + i + 1; size_t el = j - i - 1; uint32_t cp = 0; int ok = 1;
        if (el == 2 && !memcmp(e, "lt", 2)) cp = '<'; else if (el == 2 && !memcmp(e, "gt", 2)) cp = '>';
        else if (el == 3 && !memcmp(e, "amp", 3)) cp = '&'; else if (el == 4 && !memcmp(e, "apos", 4)) cp = '\''; else if (el == 4 && !memcmp(e, "quot", 4)) cp = '"';
        else if (el > 1 && e[0] == '#') cp = (uint32_t)((e[1] == 'x' || e[1] == 'X') ? strtoul(e + 2, NULL, 16) : strtoul(e + 1, NULL, 10));
        else ok = 0;
        if (!ok || cp >= LP_NCP) { o[k++] = s[i++]; continue; }
        k += lp_utf8_put(cp, o + k);
        i = j + 1;
    }
    return k;
}
void ev_push(Events *e, const Event *x){                         /* by address: a copy per call, in a loop, is stack that is never given back */
    /* From 64, doubling. Every file keeps its list until its batch is written, and a list begun at 65,536 events was
     * 4.7 MB a file however few it held: untouched pages cost nothing on Linux, but Windows charges them to the
     * commit limit, and PropBank's 7,568 files held 32 GB of it (FrameNet's 14,930 ran out: realloc: Not enough
     * space, 2026-10-06). */
    if (e->n == e->cap) { e->cap = e->cap ? e->cap * 2 : 64; e->e = xrealloc(e->e, e->cap * sizeof(Event)); }
    e->e[e->n++] = *x;
}

/* ---- one file */
typedef struct { FILE *plain; ZipStream *zip; gzFile compressed; const InputDecoder *decoder; void *decoded; File *file; const char *path; int failed;
                 uint8_t *corrected; size_t position, length; } RecipeInput;
static size_t recipe_input_read(void *context, uint8_t *out, size_t capacity){
    RecipeInput *input = context; size_t n;
    if (input->corrected) {
        n=input->length-input->position;
        if (n>capacity) n=capacity;
        if (n) memcpy(out,input->corrected+input->position,n);
        input->position+=n;
        return n;
    }
    if (input->zip) n = zip_stream_read(input->zip, out, capacity);
    else if (input->decoded) n = input->decoder->read(input->decoded, out, capacity);
    else if (input->compressed) {
        unsigned take = capacity > INT_MAX ? INT_MAX : (unsigned)capacity;
        int got = gzread(input->compressed, out, take);
        if (got < 0) { input->failed = 1; return 0; }
        n = (size_t)got;
        if (input->file) {
            z_off_t off = gzoffset(input->compressed);
            if (off > 0 && (uint64_t)off > input->file->gz_bytes)
                input->file->gz_bytes = (uint64_t)off;
        }
    } else n = fread(out, 1, capacity, input->plain);
    if (input->file) input->file->bytes += n;
    return n;
}
static int recipe_input_error(void *context){
    RecipeInput *input = context;
    if (input->corrected) return input->failed;
    if (input->zip) input->failed = zip_stream_error(input->zip);
    else if (input->decoded) { if (input->decoder->error(input->decoded)) input->failed = 1; }
    else if (input->compressed) {
        int status; const char *message = gzerror(input->compressed, &status);
        if (status != Z_OK && status != Z_STREAM_END) {
            fprintf(stderr, "%s: %s\n", input->path, message); input->failed = 1;
        }
    } else if (ferror(input->plain)) { perror(input->path); input->failed = 1; }
    return input->failed;
}
static int open_recipe_reader(const Recipe *r, const char *path, File *f, RecipeInput *reader){
    memset(reader, 0, sizeof *reader); reader->file = f; reader->path = path;
    const SourceErratum *edit=f ? source_erratum(f) : NULL;
    if (edit) {
        reader->corrected=source_correct_input(edit,f,&reader->length);
        return reader->corrected != NULL;
    }
    size_t length = strlen(path);
    if (f && f->zip) {
        reader->zip = zip_stream_open(f->zip);
        return reader->zip != NULL;
    }
    if (r && r->decoder) {
        reader->decoder = r->decoder;
        reader->decoded = r->decoder->open(path);
        return reader->decoded != NULL;
    }
    if (length > 3 && !strcmp(path + length - 3, ".gz")) {
        reader->compressed = gzopen(path, "rb");
        if (reader->compressed) gzbuffer(reader->compressed, 1 << 20);
        return reader->compressed != NULL;
    }
    reader->plain = fopen(path, "rb");
    return reader->plain != NULL;
}
static int close_recipe_reader(RecipeInput *reader){
    if (reader->corrected) {
        free(reader->corrected);
        return !reader->failed && reader->position==reader->length;
    }
    if (reader->zip) { if (!zip_stream_close(reader->zip)) reader->failed = 1; }
    else if (reader->decoded) { if (reader->decoder->error(reader->decoded)) reader->failed = 1; reader->decoder->close(reader->decoded); }
    else if (reader->compressed) { if (gzclose(reader->compressed) != Z_OK) reader->failed = 1; }
    else if (reader->plain && fclose(reader->plain)) reader->failed = 1;
    return !reader->failed;
}
/* Bounded chunked stream reader over plain, gzipped, or decoded input (never uses fseek/SEEK_END). */
static uint8_t *read_stream_all(RecipeInput *reader, size_t *out_n){
    size_t cap = 65536, k = 0; uint8_t *b = malloc(cap); if (!b) { perror("stream input"); exit(1); }
    for (;;) {
        if (k == cap) {
            if (cap > SIZE_MAX / 2) { free(b); return NULL; }
            cap *= 2; b = xrealloc(b, cap);
        }
        size_t got = recipe_input_read(reader, b + k, cap - k);
        if (recipe_input_error(reader)) { free(b); return NULL; }
        if (!got) break;
        k += got;
    }
    if (k == cap) b = xrealloc(b, k + 1);
    *out_n = k;
    return b;
}
static uint8_t *read_recipe_input(const Recipe *recipe, const char *path, size_t *length){
    if (recipe && recipe->input_frame.width) return input_frame_read(&recipe->input_frame, path, length);
    RecipeInput reader;
    if (!open_recipe_reader(recipe, path, NULL, &reader)) return NULL;
    uint8_t *b = read_stream_all(&reader, length);
    if (!close_recipe_reader(&reader) || !b) { free(b); return NULL; }
    return b;
}
/* A witness's name, with {dir}, {name}, {prefix SEP}, or {first ATTR}. */
static void named_for(const char *name, const char *path, const uint8_t *src, size_t n, char *out, size_t cap){
    const char *fa = strstr(name, "{first ");
    if (fa) {                                                              /* what the file first writes as NAME="..." */
        const char *fe = strchr(fa, '}'); char key[72]; int kl = snprintf(key, sizeof key, " %.*s=\"", fe ? (int)(fe - fa - 7) : 0, fa + 7);
        const uint8_t *v = (fe && src) ? memmem(src, n, key, (size_t)kl) : NULL, *q = v ? memchr(v + kl, '"', n - (size_t)(v + kl - src)) : NULL;
        uint8_t val[400]; size_t vl = 0; if (q && (size_t)(q - v - kl) < 200) vl = xml_unescape(v + kl, (size_t)(q - v - kl), val);
        snprintf(out, cap, "%.*s%.*s%s", (int)(fa - name), name, (int)vl, (const char *)val, fe ? fe + 1 : ""); return;
    }
    source_named_for(name, path, out, cap);
}
/* A file read for the highway: what its recipe says of its types (laplace highway). */
void highway_file(Ctx *c, File *f, Hw *hw){
    const Recipe *r = f->recipe;
    const SourceErratum *edit=source_erratum(f);
    size_t n; uint8_t *src0 = edit ? source_correct_input(edit,f,&n) : read_recipe_input(r, f->path, &n);
    if (!src0) {
        if (f->read_error) { fprintf(stderr,"%s: %s\n",f->path,f->read_error); exit(2); }
        perror(f->path); return;
    }
    uint8_t *src = src0;
    if (r && r->input_frame.width) f->at = r->input_frame.width;
    if (n >= 3 && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF) { src += 3; n -= 3; }
    char w[512]; named_for(r->witness[0] ? r->witness : r->name, f->path, src, n, w, sizeof w); f->witness = text_ref(c, (const uint8_t *)w, strlen(w));
    say_highway(r, f, src, n, hw); free(src0);
}
int reads_in_stretches(const Recipe *r, char *boundary){
    if (!r || !r->curated || r->retain_syntax) return 0;
    int b = say_stretches(r); if (!b) return 0; *boundary = (char)b; return 1;      /* by its outermost tier */
}
int recipe_record_streamable(const Recipe *recipe){
    return recipe && !recipe->input_frame.width && recipe->curated && (recipe->native ? recipe->native->input != NULL : say_record_streamable(recipe));
}
static int recipe_accepts_stream(const Recipe *recipe){
    return recipe && !recipe->input_frame.width && recipe->curated && (recipe->native ? recipe->native->input != NULL : say_input_compiled(recipe));
}
static int is_path_only_template(const char *tpl){
    if (!tpl) return 1;
    const char *p = strchr(tpl, '{');
    if (!p) return 1;
    return !strncmp(p, "{dir}", 5) || !strncmp(p, "{name}", 6) || !strncmp(p, "{prefix ", 8);
}
static void decompose_input(Ctx *c, File *f){
    const Recipe *r = f->recipe;
    const SourceErratum *edit=source_erratum(f);
    size_t path_len=strlen(f->path);
    int plain=!edit && !f->zip && !(r && (r->decoder || r->input_frame.width)) &&
        !(path_len > 3 && !strcmp(f->path + path_len - 3, ".gz"));
    const char *witness_tpl = r ? (f->source ? (f->source->witness[0] ? f->source->witness : source_called(f->source)) : r->witness[0] ? r->witness : r->name) : NULL;
    const char *lineage_tpl = r ? (f->source ? f->source->lineage : r->lineage) : NULL;
    if (recipe_accepts_stream(r) && witness_tpl && !strstr(witness_tpl, "{first ") && (!lineage_tpl || !strstr(lineage_tpl, "{first "))) {
        if (recipe_record_streamable(r) && (!is_path_only_template(witness_tpl) || (lineage_tpl && strchr(lineage_tpl, '{')))) {
            file_read_failed(f,"streaming records require declared source and lineage without content witness templates"); return;
        }
        char w[512], l[512];
        named_for(witness_tpl, f->path, NULL, 0, w, sizeof w);
        f->witness = text_ref(c, (const uint8_t *)w, strlen(w)); f->trunk = f->witness;
        if (lineage_tpl && lineage_tpl[0]) {
            named_for(lineage_tpl, f->path, NULL, 0, l, sizeof l);
            if (l[0]) { f->lineage = text_ref(c, (const uint8_t *)l, strlen(l)); f->has_lineage = 1; }
        }
        /* A compiled whole-document grammar needs stable original offsets.
         * Retain the source's witness and lineage even on the mapped path. */
        if (plain && !r->native && !recipe_record_streamable(r) && input_bytes(f)>0) {
            size_t length=0;
            const uint8_t *mapped=lp_map_file(f->path,0,&length);
            if (!mapped) { file_read_failed(f,"input mapping failed"); return; }
            f->bytes=length;
            SInput view={.view=mapped, .length=length};
            attest_input(r,f,&view);
            lp_unmap_file(mapped,length);
            if (!f->read_error) f->exact=1;
            return;
        }
        RecipeInput reader;
        f->bytes=0;
        if (!open_recipe_reader(r, f->path, f, &reader)) {
            if (!f->read_error) { perror(f->path); file_read_failed(f,"input open failed"); }
            return;
        }
        SInput input = {.context=&reader, .read=recipe_input_read, .error=recipe_input_error};
        if (r->native) r->native->input(r, f, &input); else attest_input(r, f, &input);
        if (!close_recipe_reader(&reader)) file_read_failed(f,"input did not close cleanly");
        if (!f->read_error) f->exact = 1;
        return;
    }
    /* A whole-document grammar needs stable offsets, but it need not copy
     * a plain file into a second, growing heap buffer and then reopen it. */
    if (plain && input_bytes(f) > 0) {
        size_t length=0;
        const uint8_t *mapped=lp_map_file(f->path,0,&length);
        if (!mapped) { file_read_failed(f,"input mapping failed"); return; }
        f->bytes=length;
        decompose_bytes(c,f,mapped,length,1);
        if (!f->read_error)
            f->exact = r && r->curated ? 1 :
                file_matches_bytes(f->has_packaging ? &f->packaging.id : &f->trunk.id,mapped,length);
        lp_unmap_file(mapped,length);
        return;
    }
    size_t n; uint8_t *src0 = edit ? source_correct_input(edit,f,&n) : read_recipe_input(r, f->path, &n);
    if (!src0) {
        if (!f->read_error) { perror(f->path); file_read_failed(f,"input read failed"); }
        return;
    }
    if (r && r->input_frame.width) f->at = r->input_frame.width;
    if (!edit) f->bytes = (uint64_t)n + (r ? r->input_frame.width : 0);
    decompose_bytes(c, f, src0, n, 1);
    if (f->recipe && f->recipe->curated) {
        if (!f->read_error) f->exact = 1;
        free(src0);
    } else {
        f->exact = file_matches_bytes(f->has_packaging ? &f->packaging.id : &f->trunk.id, src0, n);
        free(src0);
    }
}
void decompose_file(Ctx *c, File *f){
    const File *previous = table_reading_file(f);
    decompose_input(c, f);
    table_reading_file(previous);
}
typedef struct { uint8_t *bytes; size_t length, capacity; int boundary; } ProductText;
static void product_append(ProductText *text, const void *bytes, size_t length){
    if (length > SIZE_MAX - text->length) { fputs("product text exceeds address space\n", stderr); exit(2); }
    size_t needed = text->length + length;
    if (needed > text->capacity) {
        size_t capacity = needed > SIZE_MAX/2 ? needed : needed*2;
        text->bytes = xrealloc(text->bytes, capacity); text->capacity = capacity;
    }
    if (length) memcpy(text->bytes + text->length, bytes, length);
    text->length = needed;
}
static int product_text(void *sink, int event, const SField *field){
    ProductText *text = sink;
    if (event == S_OPEN || event == S_CLOSE) { if (text->length) text->boundary = 1; }
    else if (event == S_FIELD && field->kind == S_TEXT && field->value_length) {
        if (text->boundary && text->length && text->bytes[text->length - 1] != '\n') product_append(text, "\n", 1);
        text->boundary = 0; product_append(text, field->value, field->value_length);
    }
    return S_VISIT_OK;
}
void decompose_bytes(Ctx *c, File *f, const uint8_t *src, size_t n, int first){
    const Recipe *r = f->recipe;
    if (r && r->curated) {
        if (!r->retain_syntax && first && n >= 3 && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF) { src += 3; n -= 3; }
        if (first) {                                                         /* the witness, named as content */
            char w[512], l[512]; named_for(r->witness[0] ? r->witness : r->name, f->path, src, n, w, sizeof w); named_for(r->lineage, f->path, src, n, l, sizeof l);
            f->witness = text_ref(c, (const uint8_t *)w, strlen(w)); f->trunk = f->witness;
            if (l[0]) { f->lineage = text_ref(c, (const uint8_t *)l, strlen(l)); f->has_lineage = 1; } }
        if (r->native) { r->native->read(r, f, src, n); return; }           /* the native grammar the recipe names */
        attest_layout(r, f, src, n); return; }
    if (!r || !r->lang) { f->trunk = text_ref(c, src, n); return; }        /* text: UAX #29 */
    if (n > UINT32_MAX) { fprintf(stderr, "%s: Tree-sitter input exceeds its 32-bit byte range\n", f->path); exit(2); }
    uint16_t gid = grammar_id_for_language(r->lang);
    TSParser *ps = gid > 0 ? lp_tls_parser(gid) : NULL;
    if (!ps) { fprintf(stderr, "%s: cannot obtain the registered Tree-sitter parser\n", f->path); exit(2); }
    TSTree *t = ts_parser_parse_string(ps, NULL, (const char *)src, (uint32_t)n);
    if (!t) { fprintf(stderr, "%s: Tree-sitter could not parse the input\n", f->path); exit(2); }
    TSNode root = ts_tree_root_node(t);
    f->trunk = ast_root(f, root, src, (uint32_t)n, NULL);
    if (r->product) {
        ProductText product = {0};
        if (!s_cursor(r->product, root, src, n, product_text, &product)) { fprintf(stderr, "%s: product projection failed\n", f->path); exit(2); }
        f->packaging = f->trunk; f->has_packaging = 1;
        f->trunk = text_ref(c, product.bytes, product.length);
        free(product.bytes);
    }
    ts_tree_delete(t);
}

/* ---- laplace tree: a file's syntax tree as its recipe's grammar reads it, for writing recipes
 *   laplace tree [-r recipes] [-s source | -g grammar] [-n nodes] file */
static void tree_print(TSTreeCursor *cur, const uint8_t *src, int depth, long *left){
    do {
        if (*left <= 0) return;
        TSNode nd = ts_tree_cursor_current_node(cur); const char *field = ts_tree_cursor_current_field_name(cur);
        uint32_t a = ts_node_start_byte(nd), b = ts_node_end_byte(nd);
        if (ts_node_is_named(nd) || ts_node_is_missing(nd) || ts_node_is_error(nd) || ts_node_child_count(nd)) {
            (*left)--; printf("%*s", depth * 2, ""); if (field) printf("%s: ", field);
            printf("(%s%s) [%u, %u]", ts_node_is_missing(nd) ? "MISSING " : "", ts_node_type(nd), a, b);
            if (ts_node_has_error(nd) && !ts_node_is_error(nd) && !ts_node_is_missing(nd)) printf(" contains errors");
            if (!ts_node_child_count(nd)) { printf("  "); fwrite(src + a, 1, b - a > 60 ? 60 : b - a, stdout); if (b - a > 60) printf("\xE2\x80\xA6"); }
            putchar('\n');
        }
        if (ts_tree_cursor_goto_first_child(cur)) { tree_print(cur, src, depth + 1, left); ts_tree_cursor_goto_parent(cur); }
    } while (ts_tree_cursor_goto_next_sibling(cur));
}
int cmd_tree(int argc, char **argv){
    const char *rdir = laplace_recipes(), *grammar = NULL, *source = NULL; long long nodes_opt = 400;
    int a = opts(argc, argv, (const Opt[]){ { "-r", 's', &rdir, 0 }, { "-s", 's', &source, 0 }, { "-g", 's', &grammar, 0 }, { "-n", 'l', &nodes_opt, 0 }, { 0 } });
    long nodes = (long)nodes_opt;
    if (a + 1 != argc || (source && grammar)) { fprintf(stderr, "usage: laplace tree [-r recipes] [-s source | -g grammar] [-n nodes] file\n"); return 2; }
    const TSLanguage *lang = NULL; const Recipe *selected = NULL;
    if (grammar) lang = grammar_load(grammar);
    else {
        Recipe *rec = NULL; int n = recipes_load(rdir, &rec);
        const Source *of = NULL;
        if (source) {
            int count;
            Source *all = sources_loaded(&count);
            for (int i=0; i<count; i++) if (source_named(all+i, source)) { of=all+i; break; }
            if (!of) { fprintf(stderr, "%s is not a source\n", source); return 2; }
        }
        selected = recipe_for(rec, n, argv[a], of);
        if (selected) {
            lang = selected->lang;
            printf("recipe %s, grammar %s\n", selected->name, selected->grammar);
        }
    }
    if (!lang) { fprintf(stderr, "no tree-sitter grammar reads %s (name one with -g)\n", argv[a]); return 1; }
    size_t n; uint8_t *src = read_recipe_input(selected, argv[a], &n); if (!src) { perror(argv[a]); return 1; }
    if (n > UINT32_MAX) { fprintf(stderr, "%s: Tree-sitter input exceeds its 32-bit byte range\n", argv[a]); free(src); return 1; }
    if (selected && selected->input_frame.width) printf("input section: offset %u, bytes %zu\n", selected->input_frame.width, n);
    TSParser *ps = ts_parser_new(); ts_parser_set_language(ps, lang);
    TSTree *t = ts_parser_parse_string(ps, NULL, (const char *)src, (uint32_t)n);
    TSNode root = ts_tree_root_node(t); int malformed = ts_node_has_error(root);
    TSTreeCursor cur = ts_tree_cursor_new(root);
    tree_print(&cur, src, 0, &nodes);
    if (nodes <= 0) printf("\xE2\x80\xA6 (more: -n)\n");
    ts_tree_cursor_delete(&cur); ts_tree_delete(t); ts_parser_delete(ps); free(src);
    return malformed ? 1 : 0;
}
