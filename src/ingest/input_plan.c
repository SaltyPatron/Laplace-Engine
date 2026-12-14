#define _GNU_SOURCE
#include "ingest_internal.h"
#include "zip_input.h"

typedef struct {
    File *files;
    int count, capacity;
    const Source *source;
    Recipe *recipes;
    int nrecipes;
    lp_strmap *members;
} Inputs;

static void reject(const char *path, const char *reason){
    fprintf(stderr, "%s: %s\n", path, reason);
    exit(2);
}

static File *append(Inputs *inputs, const char *path){
    if (inputs->count == inputs->capacity) {
        if (inputs->capacity > INT_MAX/2) reject(path, "too many inputs");
        inputs->capacity *= 2;
        inputs->files = xrealloc(inputs->files, sizeof(File) * (size_t)inputs->capacity);
    }
    File *file = &inputs->files[inputs->count];
    *file = (File){.path=path, .order=(uint32_t)inputs->count, .source=inputs->source};
    inputs->count++;
    file->recipe = recipe_select(inputs->recipes, inputs->nrecipes, path, file->source, &file->coverage);
    if (file->recipe)
        file->trust = file->source && file->recipe->source < 0 ? file->source->trust : file->recipe->trust;
    else file->skipped = 1;
    return file;
}

static void add_member(void *context, ZipMember *member){
    Inputs *inputs = context;
    size_t length = strlen(member->archive) + strlen(member->name) + 3;
    if (length > 4096) reject(member->archive, "ZIP member path exceeds the input path limit");
    char *path = malloc(length);
    if (!path) reject(member->archive, "cannot allocate ZIP path");
    snprintf(path, length, "%s!/%s", member->archive, member->name);
    bool fresh;
    lp_strmap_put(inputs->members, path, length-1, &fresh);
    if (!fresh) reject(path, "duplicate ZIP member");
    File *file = append(inputs, path);
    file->zip = member;
    if (file->coverage == RECIPE_OMITTED) return;
    if (!file->recipe) reject(path, "ZIP member has no matching recipe");
    if (file->recipe->decoder || !recipe_record_streamable(file->recipe) ||
        say_has_highway(file->recipe) || !source_called(file->source) ||
        strstr(file->source->lineage, "{first "))
        reject(path, "ZIP members require a streaming record recipe and declared witness");
}

static int equal_bytes(const ZipMember *member, const char *loose){
    ZipStream *zip = zip_stream_open(member);
    FILE *other = fopen(loose, "rb");
    if (!other) reject(loose, "cannot open duplicate input");
    uint8_t a[32768], b[32768];
    int same = 1;
    for (;;) {
        size_t n = zip_stream_read(zip, a, sizeof a);
        if (fread(b, 1, n, other) != n || memcmp(a, b, n)) { same = 0; break; }
        if (!n) break;
    }
    if (fgetc(other) != EOF || ferror(other)) same = 0;
    if (fclose(other)) same = 0;
    return zip_stream_close(zip) && same;
}

/* Group only after the file array is complete. Both the preflight and
 * publication check use the same pair key as the reference resolver. */
typedef struct { const File *loose[2], *packed[2]; } Sides;

static lp_strmap *group_pairs(const File *files, int count){
    lp_strmap *groups = lp_strmap_sized(sizeof(Sides));
    for (int i = 0; i < count; i++) {
        const File *file = &files[i];
        PairBinding pair;
        if (file->skipped || !file->source || !file->source->zip_pattern[0] ||
            !lp_say_pair_binding(file->recipe, file->path, &pair)) continue;
        char key[512];
        int n = snprintf(key, sizeof key, "%s/%s/%s", file->source->name, file->recipe->name, pair.pair);
        if (n < 0 || (size_t)n >= sizeof key) reject(file->path, "pair key too long");
        bool fresh;
        Sides *sides = lp_strmap_get(groups, key, (size_t)n, &fresh);
        if (fresh) *sides = (Sides){0};
        const File **slot = (file->zip ? sides->packed : sides->loose) + (pair.role == PAIR_ROLE_PARTNER);
        if (*slot) reject(file->path, "duplicate alignment side in the same representation");
        *slot = file;
    }
    return groups;
}

static void reconcile(File *files, int count, int plan){
    lp_strmap *groups = group_pairs(files, count);
    for (size_t i = 0; i < lp_strmap_count(groups); i++) {
        const Sides *s = lp_strmap_at(groups, i);
        if (!!s->loose[0] != !!s->loose[1] || !!s->packed[0] != !!s->packed[1])
            reject(lp_strmap_key(groups, i, NULL), "incomplete alignment pair");
        if (!s->packed[0]) continue;
        if (strcmp(s->packed[0]->zip->archive, s->packed[1]->zip->archive))
            reject(s->packed[0]->path, "alignment sides belong to different archives");
        for (int k = 0; k < 2; k++) {
            const File *z = s->packed[k], *f = s->loose[k];
            if (!z->zip->size) reject(z->path, "empty alignment side");
            if (!f) continue;
            struct stat st;
            if (stat(f->path, &st) || (uint64_t)st.st_size != z->zip->size ||
                (!plan && !equal_bytes(z->zip, f->path)))
                reject(f->path, "loose and archived alignment sides differ");
            File *duplicate = files + z->order;
            duplicate->skipped = 1;
            duplicate->coverage = RECIPE_OMITTED;
            duplicate->recipe = NULL;
        }
    }
    lp_strmap_free(groups);
}

int aligned_inputs(const File *files, int count){
    lp_strmap *groups = group_pairs(files, count);
    int ok = 1;
    for (size_t i = 0; i < lp_strmap_count(groups); i++) {
        const Sides *s = lp_strmap_at(groups, i);
        const File *const *f = s->packed[0] ? s->packed : s->loose;
        if (!f[0] || !f[1] || !f[0]->records || f[0]->records != f[1]->records) {
            fprintf(stderr, "%s: unequal or empty alignment record counts\n", lp_strmap_key(groups, i, NULL));
            ok = 0;
        }
    }
    lp_strmap_free(groups);
    return ok;
}

File *ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan){
    Inputs in = {.capacity=npaths-first+1, .recipes=recipes, .nrecipes=nrecipes};
    in.files = calloc((size_t)in.capacity, sizeof *in.files);
    if (!in.files) reject("input inventory", "out of memory");
    int paired = 0;
    for (int i = first; i < npaths; i++) {
        const Source *source = in.source = path_of[i];
        const char *path = paths[i], *base = strrchr(path, '/');
        if (source && source->zip_pattern[0]) {
            paired = 1;
            if (!os_fnmatch(source->zip_pattern, base ? base+1 : path)) {
                RecipeCoverage coverage;
                recipe_select(recipes, nrecipes, path, source, &coverage);
                if (coverage != RECIPE_OMITTED) {
                    if (!in.members) in.members = lp_strmap_sized(1);
                    zip_visit(path, source->zip_members, add_member, &in);
                    continue;
                }
            }
        }
        append(&in, path);
    }
    if (in.members) lp_strmap_free(in.members);
    if (paired) reconcile(in.files, in.count, plan);
    *count = in.count;
    return in.files;
}

uint64_t input_bytes(const File *file){
    if (file->known || file->skipped) return 0;
    if (file->zip) return file->zip->size;
    struct stat st;
    if (stat(file->path, &st)) return 0;
    size_t n = strlen(file->path);
    return (uint64_t)st.st_size * (n > 3 && !strcmp(file->path+n-3, ".gz") ? 8 : 1);
}

void release_inputs(File *files, int count){
    for (int i = 0; i < count; i++) if (files[i].zip) {
        free((void *)files[i].path);
        free(files[i].zip);
    }
    free(files);
}
