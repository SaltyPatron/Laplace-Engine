/* A file in the DAG.
 *
 * A file has a trunk, with children for the file's metadata and for the file's content (Storage: Compositions). The
 * trunk, the metadata and the content are compositions like any other: an ID is the BLAKE3 hash of its constituents
 * (Storage: Identity), so a file's ID comes from what it is made of and from nothing else. The bytes of a file are
 * never hashed to name it.
 *
 *   file      [metadata, content]
 *   metadata  what is said of the file that is not its content, a tree of its own. M of its vertex says so
 *             (LP_SAID_METADATA): the OS's record of the file, as its recipes dispose of it, and what its recipe says
 *             is said of the file itself (say.c, file_record).
 *   content   the tree the file decomposes to: a text, a syntax tree, or the parts its recipe lays it out in.
 *
 * A file its recipe lays out has its trunk made where it is read (say.c); this closes any other file. Whether a file is
 * recorded is what deduplication already answers: its trunk is looked for, trunk to leaf (Storage: Ingestion). The
 * trunk is written last of everything a file is and attests, so a trunk that is recorded has all of it recorded. */
#include "engine.h"
#include "structure.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Compare the DAG's inverse with the still-live input buffer. This does not
 * reopen a source or allocate another complete copy of its bytes. */
static int matches_node(const lp_id *id, const uint8_t *bytes, size_t length, size_t *at){
    int64_t cp = lp_tier0_codepoint(T0, id);
    if (cp >= 0) {
        uint8_t encoded[4]; size_t n = lp_utf8_put((uint32_t)cp, encoded);
        if (*at > length || n > length - *at || memcmp(bytes + *at, encoded, n)) return 0;
        *at += n; return 1;
    }
    const Node *node = table_find(id); if (!node) return 0;
    for (uint32_t v = 0; v < node->nv; v++) {
        const Vtx *vertex = &VTX[node->voff + v];
        for (uint32_t run = 0; run < VRUN(vertex->m); run++)
            if (!matches_node(&vertex->id, bytes, length, at)) return 0;
    }
    return 1;
}
int file_matches_bytes(const lp_id *id, const uint8_t *bytes, size_t length){
    const lp_id absent={{0}};
    if (!length && lp_id_eq(id,&absent)) return 1;
    size_t at = 0; return matches_node(id, bytes, length, &at) && at == length;
}

typedef struct {
    const SInput *in;
    uint8_t buf[65536];
    size_t pos, len;
    int eof, failed;
} StreamVerify;

static int stream_fill_next(StreamVerify *s){
    if (s->failed || s->eof) return 0;
    size_t n = s->in->read(s->in->context, s->buf, sizeof s->buf);
    if (s->in->error && s->in->error(s->in->context)) { s->failed = 1; return 0; }
    if (!n) { s->eof = 1; return 0; }
    s->pos = 0; s->len = n;
    return 1;
}
static int stream_take(StreamVerify *s, const uint8_t *want, size_t n){
    while (n > 0) {
        if (s->pos == s->len && !stream_fill_next(s)) return 0;
        size_t avail = s->len - s->pos;
        size_t take = n < avail ? n : avail;
        if (memcmp(s->buf + s->pos, want, take)) return 0;
        s->pos += take;
        want += take;
        n -= take;
    }
    return 1;
}
static int matches_node_stream(const lp_id *id, StreamVerify *s){
    int64_t cp = lp_tier0_codepoint(T0, id);
    if (cp >= 0) {
        uint8_t encoded[4]; size_t n = lp_utf8_put((uint32_t)cp, encoded);
        return stream_take(s, encoded, n);
    }
    const Node *node = table_find(id); if (!node) return 0;
    for (uint32_t v = 0; v < node->nv; v++) {
        const Vtx *vertex = &VTX[node->voff + v];
        for (uint32_t run = 0; run < VRUN(vertex->m); run++)
            if (!matches_node_stream(&vertex->id, s)) return 0;
    }
    return 1;
}
int file_matches_input(const lp_id *id, const SInput *input){
    const lp_id absent={{0}};
    StreamVerify s = { .in = input };
    if (lp_id_eq(id, &absent)) return !stream_fill_next(&s) && !s.failed && s.eof;
    if (!matches_node_stream(id, &s)) return 0;
    if (s.pos < s.len) return 0;
    return !stream_fill_next(&s) && !s.failed && s.eof;
}

/* Online form of the recipe's content-defined blocks. The first 4096 parts
 * remain flat, exactly as blocks_of; larger sequences cut only where an ID
 * says to cut. No file/read/window size becomes an entity boundary. */
#define FILE_BLOCK 4096
typedef struct FileBlock {
    Ref *part; size_t n, cap; uint64_t total; int split, multiple;
    struct FileBlock *up;
} FileBlock;
struct FileAssembly { FileBlock content, metadata; Ref *roots; size_t capacity; uint64_t events; };
static int file_cut(const Ref *part){ uint64_t bits; memcpy(&bits, part->id.b + 8, 8); return !(bits & (FILE_BLOCK - 1)); }
static Ref file_block(Ref *part, size_t n){
    if (n == 1) { Ref x = part[0]; if (x.said != LP_SAID_TUPLE && x.said != LP_SAID_CLAIM && x.said != LP_SAID_RECORD && x.said != LP_SAID_HOLDS) x.said = 0; return x; }
    if (n > UINT32_MAX) { fputs("file content block exceeds the Native path cardinality\n", stderr); exit(2); }
    int records = 0; for (size_t i = 0; i < n; i++) records |= part[i].said == LP_SAID_RECORD || part[i].said == LP_SAID_HOLDS;
    Ref x = compose(part, (uint32_t)n, ref_above(part, n)); x.said = records ? LP_SAID_HOLDS : 0; return x;
}
static void file_block_push(FileBlock *block, Ref part);
static void file_block_emit(FileBlock *block, Ref *parts, size_t n){
    if (!block->up) { block->up = calloc(1, sizeof *block->up); if (!block->up) { perror("file block level"); exit(1); } }
    file_block_push(block->up, file_block(parts, n));
}
static void file_block_push(FileBlock *block, Ref part){
    if (block->n && !file_cut(&block->part[block->n - 1])) block->multiple = 1;
    if (block->n == block->cap) { block->cap = block->cap ? block->cap * 2 : 64; block->part = xrealloc(block->part, block->cap * sizeof *block->part); }
    block->part[block->n++] = part; block->total++;
    if (!block->split && block->total > FILE_BLOCK && block->multiple) {
        block->split = 1; size_t from = 0;
        for (size_t i = 0; i < block->n; i++) if (file_cut(&block->part[i])) { file_block_emit(block, block->part + from, i - from + 1); from = i + 1; }
        block->n -= from; memmove(block->part, block->part + from, block->n * sizeof *block->part);
    } else if (block->split && file_cut(&part)) { file_block_emit(block, block->part, block->n); block->n = 0; }
}
static Ref file_block_finish(FileBlock *block){
    if (!block->split) return block->total == 1 ? block->part[0] : file_block(block->part, block->n);
    if (block->n) { file_block_emit(block, block->part, block->n); block->n = 0; }
    return file_block_finish(block->up);
}
static void file_block_free(FileBlock *block){
    if (block->up) { file_block_free(block->up); free(block->up); }
    free(block->part);
}
/* Source spans and query keys share one Native iterator. The intervening
 * bytes remain ordinary text. A literal contributes no declaration claims. */
Ref syntax_identifiers(const uint8_t *src,size_t length){
    FileBlock parts={0};
    size_t begin,end=0,at=0;
    int status;
    while((status=lp_text_next_code_span(src,length,&begin,&end))>0){
        if(!begin && end==length)return string_ref(src,length);
        if(begin>at)file_block_push(&parts,string_ref(src+at,begin-at));
        file_block_push(&parts,string_ref(src+begin,end-begin));
        at=end;
    }
    if(status<0){fputs("invalid UTF-8 or byte range in retained code leaf\n",stderr);exit(2);}
    if(!at)return string_ref(src,length);
    if(at<length)file_block_push(&parts,string_ref(src+at,length-at));
    Ref result=file_block_finish(&parts);
    file_block_free(&parts);
    return result;
}

void file_stream_begin(File *file){
    file->assembly = calloc(1, sizeof *file->assembly); if (!file->assembly) { perror("file assembly"); exit(1); }
    file->partial = file->laid = 1; Ref os;
    if (file_os(file->recipe, file, &os)) file_block_push(&file->assembly->metadata, os);
}
void file_stream_add(File *file, const Ref *things, size_t n, const Ref *metadata, size_t nm, uint64_t events){
    for (size_t i = 0; i < n; i++) file_block_push(&file->assembly->content, things[i]);
    for (size_t i = 0; i < nm; i++) { Ref x = metadata[i]; x.said = LP_SAID_TUPLE; file_block_push(&file->assembly->metadata, x); }
    file->assembly->events += events;
}
const Ref *file_stream_roots(File *file, size_t *count){
    struct FileAssembly *assembly = file->assembly; size_t n = 0;
    for (int side = 0; side < 2; side++) for (FileBlock *block = side ? &assembly->metadata : &assembly->content; block; block = block->up) {
        if (block->n > SIZE_MAX - n) { fputs("file assembly root overflow\n", stderr); exit(1); }
        if (n + block->n > assembly->capacity) { assembly->capacity = n + block->n + 1024; assembly->roots = xrealloc(assembly->roots, assembly->capacity * sizeof *assembly->roots); }
        if (block->n) memcpy(assembly->roots + n, block->part, block->n * sizeof *block->part);
        n += block->n;
    }
    *count = n; return assembly->roots;
}
void file_stream_finish(File *file){
    if (file->quarantined && !file_quarantine_allowed(file, file->quarantined + file->quarantined_unknown)) {
        file->incomplete += file->quarantined;
        file->quarantined = 0;
    }
    struct FileAssembly *assembly = file->assembly;
    Ref metadata = {0}; int has_metadata = assembly->metadata.total != 0;
    if (has_metadata) metadata = file_block_finish(&assembly->metadata);
    if (assembly->content.total) {
        Ref content = file_block_finish(&assembly->content);
        if (content.said != LP_SAID_HOLDS && content.said != LP_SAID_RECORD) content.said = 0;
        if (has_metadata && !file->incomplete && !file->invalid) {
            Ref parts[2] = {said_metadata(metadata), content}; file->file = compose(parts, 2, ref_above(parts, 2));
            file->file.said = 0; file->file.outcome = 0; file->file.position = 0; file->file.spare = 0;
        } else if(!has_metadata) file->file = content;
        file->has_file = !file->incomplete && !file->invalid; file->trunk = content;
    } else if (assembly->events && has_metadata) { file->file = metadata; file->file.said = 0; file->has_file = 0; }
    file->partial = 0; file_block_free(&assembly->content); file_block_free(&assembly->metadata);
    free(assembly->roots); free(assembly); file->assembly = NULL;
}


static Ref recs_of(Ref *r, size_t n){
    if (n == 1) return r[0];
    if (n <= 64) { Ref x = compose(r, (uint32_t)n, ref_above(r, n)); x.said = LP_SAID_HOLDS; return x; }
    size_t m = (n + 63) / 64; Ref *up = malloc(m * sizeof *up);
    for (size_t i = 0; i < m; i++) { size_t a = i * 64, k = n - a < 64 ? n - a : 64; up[i] = recs_of(r + a, k); }
    Ref out = recs_of(up, m); free(up); return out;
}

Ref file_packaging(const File *f){
    Ref original[2] = {string_ref((const uint8_t *)"packaging", 9), f->packaging};
    return said_tuple(compose(original, 2, ref_above(original, 2)));
}

/* The file is whole: its trunk, over its metadata, its content, and any records its structure attests. */
void file_close(File *f){
    if (f->quarantined && !file_quarantine_allowed(f, f->quarantined + f->quarantined_unknown)) {
        f->incomplete += f->quarantined;
        f->quarantined = 0;
    }
    if(f->incomplete || f->invalid){f->has_file=0;return;}
    if (f->laid) return;
    Ref os; int has_os = file_os(f->recipe, f, &os);                       /* the OS's record of it, one node (say.c) */
    if (!has_os && !f->nsaid) { f->file = f->trunk; f->file.said = 0; f->has_file = 1; return; }
    Ref part[3]; uint32_t np = 0;
    if (f->has_packaging) {
        Ref metadata[2]; uint32_t count = 0;
        if (has_os) metadata[count++] = os;
        const lp_id absent={{0}};
        if (!lp_id_eq(&f->packaging.id,&absent)) {
            metadata[count++] = file_packaging(f);
        }
        part[np++] = said_metadata(compose(metadata, count, ref_above(metadata, count)));
    } else if (has_os) part[np++] = said_metadata(os);
    const lp_id absent={{0}};
    if (!f->has_packaging || !lp_id_eq(&f->trunk.id,&absent)) { part[np] = f->trunk; part[np++].said = 0; }
    if (f->nsaid) { part[np++] = recs_of(f->said, f->nsaid); free(f->said); f->said = NULL; f->nsaid = 0; }
    f->file = compose(part, np, ref_above(part, np)); f->file.said = 0; f->has_file = 1;
    if (!f->source) f->witness = f->file;
}

/* A source's trunk: [its record, its files' trunks in the order of their paths]. The record is the source file's
 * witness, or its called line where the witness is named file by file. Its ID follows from its constituents and is
 * looked for like any other. A user's prompt has none: it has its turn, session and user. */
const char *source_called(const Source *s){ return s->witness[0] && !strchr(s->witness, '{') ? s->witness : s->called[0] ? s->called : NULL; }
int source_has_witness_template(const Source *s){ return s && s->witness[0] && strchr(s->witness, '{') != NULL; }
void source_named_for(const char *tpl, const char *path, char *out, size_t cap){
    if (!cap) return;
    out[0] = 0;
    if (!tpl) return;
    const char *base = path ? path : "";
    for (const char *q = base; *q; q++) if (*q == '/' || *q == '\\') base = q + 1;
    const char *pr = strstr(tpl, "{prefix ");
    if (pr) {
        const char *pe = strchr(pr, '}');
        if (pe && pe > pr + 8) {
            size_t sl = (size_t)(pe - (pr + 8));
            char sep[32];
            if (sl >= sizeof sep) sl = sizeof sep - 1;
            memcpy(sep, pr + 8, sl); sep[sl] = 0;
            const char *hit = sl ? strstr(base, sep) : NULL;
            if (!hit || hit == base) { out[0] = 0; return; }
            snprintf(out, cap, "%.*s%.*s%s", (int)(pr - tpl), tpl, (int)(hit - base), base, pe + 1);
            return;
        }
    }
    const char *nm = strstr(tpl, "{name}");
    if (nm) {
        const char *d = strrchr(base, '.'); size_t l = d && d > base ? (size_t)(d - base) : strlen(base);
        snprintf(out, cap, "%.*s%.*s%s", (int)(nm - tpl), tpl, (int)l, base, nm + 6);
        return;
    }
    const char *at = strstr(tpl, "{dir}");
    if (!at) { snprintf(out, cap, "%s", tpl); return; }
    const char *e = NULL;
    if (path) for (const char *q = path; *q; q++) if (*q == '/' || *q == '\\') e = q;
    const char *s = e;
    while (s && s > path && s[-1] != '/' && s[-1] != '\\') s--;
    snprintf(out, cap, "%.*s%.*s%s", (int)(at - tpl), tpl, e ? (int)(e - s) : 0, e ? s : "", at + 5);
}
static Ref source_member(Ref file){
    if (file.said != LP_SAID_HOLDS && file.said != LP_SAID_RECORD) {
        file.said = 0; file.outcome = 0; file.position = 0; file.spare = 0;
    }
    return file;
}
static __thread const File *by_path_of;
static int by_path(const void *a, const void *b){ return strcmp(by_path_of[*(const int *)a].path, by_path_of[*(const int *)b].path); }
int source_trunk(const Source *s, const File *files, int nfiles, Ref *out){
    const char *what = source_called(s); if (!what) return 0;
    int *at = malloc(sizeof(int) * (size_t)(nfiles ? nfiles : 1)), n = 0;
    for (int i = 0; i < nfiles; i++) if (files[i].source == s && files[i].has_file && !files[i].skipped) at[n++] = i;
    if (!n) { free(at); return 0; }
    by_path_of = files; lp_sort(at, (size_t)n, sizeof(int), by_path);
    Ref *t = malloc(sizeof(Ref) * (size_t)n);
    for (int k = 0; k < n; k++) t[k] = source_member(files[at[k]].file);
    /* A singleton collapses to the file itself. Its occurrence in the
     * source can be the only assertion edge for a metadata-free record. */
    Ref content = compose(t, (uint32_t)n, ref_above(t, (uint64_t)n));
    Ref two[2] = { said_metadata(text_ref(CTX[0], (const uint8_t *)what, strlen(what))), content };
    *out = compose(two, 2, ref_above(two, 2)); out->said = 0; free(t); free(at); return 1;
}
typedef struct { char group[256]; int file_idx; } GroupFile;
static const File *by_group_files;
static int by_group_and_path(const void *a, const void *b){
    const GroupFile *x = a, *y = b;
    int c = strcmp(x->group, y->group);
    return c ? c : strcmp(by_group_files[x->file_idx].path, by_group_files[y->file_idx].path);
}
int source_group_trunks(const Source *s, const File *files, int nfiles,
                        SourceGroup **groups_out, size_t *ngroups_out, Ref *parent_out){
    *groups_out = NULL; *ngroups_out = 0;
    const char *what = source_called(s);
    if (!what || !source_has_witness_template(s)) return 0;
    GroupFile *gf = malloc(sizeof *gf * (size_t)(nfiles ? nfiles : 1));
    int n = 0;
    for (int i = 0; i < nfiles; i++) {
        if (files[i].source != s || !files[i].has_file || files[i].skipped) continue;
        source_named_for(s->witness, files[i].path, gf[n].group, sizeof gf[n].group);
        if (!gf[n].group[0]) {
            fprintf(stderr, "source %s: empty witness group name for %s\n", s->name, files[i].path);
            free(gf); return -1;
        }
        gf[n].file_idx = i;
        n++;
    }
    if (!n) { free(gf); return 0; }
    by_group_files = files;
    lp_sort(gf, (size_t)n, sizeof *gf, by_group_and_path);

    size_t ng = 0, gcap = 64;
    SourceGroup *groups = calloc(gcap, sizeof *groups);
    Ref *gtrunks = malloc(gcap * sizeof *gtrunks);
    Ref *lang_claims = malloc(gcap * sizeof *lang_claims);
    size_t nlang_claims = 0;
    Ref *t = malloc(sizeof(Ref) * (size_t)n);
    Ref lang_rel = s->witness_lang[0] ? text_ref(CTX[0], (const uint8_t *)"language", 8) : (Ref){0};
    lang_rel.said = 0;

    for (int lo = 0; lo < n; ) {
        int hi = lo + 1;
        while (hi < n && !strcmp(gf[hi].group, gf[lo].group)) hi++;
        size_t cnt = (size_t)(hi - lo);
        for (size_t k = 0; k < cnt; k++) t[k] = source_member(files[gf[lo + (int)k].file_idx].file);
        Ref content = compose(t, (uint32_t)cnt, ref_above(t, cnt));
        Ref two[2] = { said_metadata(text_ref(CTX[0], (const uint8_t *)gf[lo].group, strlen(gf[lo].group))), content };
        Ref gtrunk = compose(two, 2, ref_above(two, 2));
        gtrunk.said = 0;

        if (ng == gcap) {
            gcap *= 2;
            groups = xrealloc(groups, gcap * sizeof *groups);
            gtrunks = xrealloc(gtrunks, gcap * sizeof *gtrunks);
            lang_claims = xrealloc(lang_claims, gcap * sizeof *lang_claims);
        }
        SourceGroup g = {0};
        snprintf(g.name, sizeof g.name, "%s", gf[lo].group);
        g.trunk = gtrunk;

        if (s->witness_lang[0]) {
            char lang[64] = {0}, next_lang[64] = {0};
            for (int k = lo; k < hi; k++) {
                source_named_for(s->witness_lang, files[gf[k].file_idx].path, next_lang, sizeof next_lang);
                if (!next_lang[0]) continue;
                if (!lang[0]) snprintf(lang, sizeof lang, "%s", next_lang);
                else if (strcmp(lang, next_lang)) {
                    fprintf(stderr, "source %s: witness group %s mixes languages '%s' and '%s'\n",
                            s->name, g.name, lang, next_lang);
                    free(t); free(lang_claims); free(gtrunks); free(groups); free(gf);
                    return -1;
                }
            }
            if (lang[0]) {
                int has = 0;
                Ref lref = HW ? highway_typed("language", (const uint8_t *)lang, strlen(lang), &has) : (Ref){0};
                if (has != 1) lref = text_ref(CTX[0], (const uint8_t *)lang, strlen(lang));
                lref.said = 0;
                Ref subj = gtrunk; subj.said = 0;
                Ref triple[3] = { subj, lang_rel, lref };
                Ref claim = compose(triple, 3, ref_above(triple, 3));
                claim.said = LP_SAID_CLAIM;
                Node *cn = table_find(&claim.id);
                if (cn) cn->kind |= (uint8_t)(1u << LP_KIND_CLAIM);
                g.lang_claim = claim;
                g.has_lang = 1;
                lang_claims[nlang_claims++] = claim;
            }
        }
        groups[ng] = g;
        gtrunks[ng] = gtrunk;
        ng++;
        lo = hi;
    }

    Ref gcontent = compose(gtrunks, (uint32_t)ng, ref_above(gtrunks, ng));
    gcontent.said = 0;
    Ref pparts[3] = { said_metadata(text_ref(CTX[0], (const uint8_t *)what, strlen(what))), gcontent };
    uint32_t np = 2;
    if (nlang_claims > 0) pparts[np++] = recs_of(lang_claims, nlang_claims);
    *parent_out = compose(pparts, np, ref_above(pparts, np));
    parent_out->said = 0;

    free(t); free(lang_claims); free(gtrunks); free(gf);
    *groups_out = groups;
    *ngroups_out = ng;
    return 1;
}
