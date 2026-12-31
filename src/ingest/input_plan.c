#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ingest_internal.h"
#include "zip_input.h"

typedef struct {
    File *files;
    int count, capacity;
    const Source *source;
    Recipe *recipes;
    int nrecipes;
    lp_strmap *members;
    char *error;
    size_t error_capacity;
} Inputs;

static bool reject(char *error,size_t capacity,const char *path,const char *reason){
    snprintf(error,capacity,"%s: %s",path,reason);
    return false;
}

static File *append(Inputs *inputs, const char *path){
    if (inputs->count == inputs->capacity) {
        if (inputs->capacity > INT_MAX/2) {
            reject(inputs->error,inputs->error_capacity,path,"too many inputs");
            return NULL;
        }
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

static bool add_member(void *context, ZipMember *member){
    Inputs *inputs = context;
    size_t length = strlen(member->archive) + strlen(member->name) + 3;
    char *path = length <= 4096 ? malloc(length) : NULL;
    if (!path) {
        reject(inputs->error,inputs->error_capacity,member->archive,
               length>4096 ? "ZIP member path exceeds the input path limit" : "cannot allocate ZIP path");
        free(member);
        return false;
    }
    snprintf(path, length, "%s!/%s", member->archive, member->name);
    bool fresh;
    lp_strmap_put(inputs->members, path, length-1, &fresh);
    File *file = fresh ? append(inputs, path) : NULL;
    if (!file) {
        if (!fresh) reject(inputs->error,inputs->error_capacity,path,"duplicate ZIP member");
        free(path);free(member);
        return false;
    }
    file->zip = member;
    if (file->coverage == RECIPE_OMITTED) return true;
    if (!file->recipe) return reject(inputs->error,inputs->error_capacity,path, "ZIP member has no matching recipe");
    if (file->recipe->decoder || !recipe_record_streamable(file->recipe) ||
        say_has_highway(file->recipe) || !source_called(file->source) ||
        strstr(file->source->lineage, "{first "))
        return reject(inputs->error,inputs->error_capacity,path, "ZIP members require a streaming record recipe and declared witness");
    return true;
}

static int equal_bytes(const ZipMember *member, const char *loose){
    ZipStream *zip = zip_stream_open(member);
    FILE *other = fopen(loose, "rb");
    if (!other) { zip_stream_close(zip);return 0; }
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

static lp_strmap *group_pairs(const File *files, int count, char *error, size_t cap){
    lp_strmap *groups = lp_strmap_sized(sizeof(Sides));
    for (int i = 0; i < count; i++) {
        const File *file = &files[i];
        PairBinding pair;
        if (file->skipped || !file->source || !file->source->zip_pattern[0] ||
            !lp_say_pair_binding(file->recipe, file->path, &pair)) continue;
        char key[512];
        int n = snprintf(key, sizeof key, "%s/%s/%s", file->source->name, file->recipe->name, pair.pair);
        if (n < 0 || (size_t)n >= sizeof key) { reject(error,cap,file->path, "pair key too long");lp_strmap_free(groups);return NULL; }
        bool fresh;
        Sides *sides = lp_strmap_get(groups, key, (size_t)n, &fresh);
        if (fresh) *sides = (Sides){0};
        const File **slot = (file->zip ? sides->packed : sides->loose) + (pair.role == PAIR_ROLE_PARTNER);
        if (*slot) { reject(error,cap,file->path, "duplicate alignment side in the same representation");lp_strmap_free(groups);return NULL; }
        *slot = file;
    }
    return groups;
}

static bool reconcile(File *files, int count, int plan, char *error, size_t cap){
    lp_strmap *groups = group_pairs(files, count, error, cap);
    if(!groups)return false;
    for (size_t i = 0; i < lp_strmap_count(groups); i++) {
        const Sides *s = lp_strmap_at(groups, i);
        if (!!s->loose[0] != !!s->loose[1] || !!s->packed[0] != !!s->packed[1])
            { reject(error,cap,lp_strmap_key(groups, i, NULL), "incomplete alignment pair");lp_strmap_free(groups);return false; }
        if (!s->packed[0]) continue;
        if (strcmp(s->packed[0]->zip->archive, s->packed[1]->zip->archive))
            { reject(error,cap,s->packed[0]->path, "alignment sides belong to different archives");lp_strmap_free(groups);return false; }
        for (int k = 0; k < 2; k++) {
            const File *z = s->packed[k], *f = s->loose[k];
            if (!z->zip->size) { reject(error,cap,z->path, "empty alignment side");lp_strmap_free(groups);return false; }
            if (!f) continue;
            struct stat st;
            if (stat(f->path, &st) || (uint64_t)st.st_size != z->zip->size ||
                (!plan && !equal_bytes(z->zip, f->path)))
                { reject(error,cap,f->path, "loose and archived alignment sides differ");lp_strmap_free(groups);return false; }
            File *duplicate = files + z->order;
            duplicate->skipped = 1;
            duplicate->coverage = RECIPE_OMITTED;
            duplicate->recipe = NULL;
        }
    }
    lp_strmap_free(groups);
    return true;
}

int aligned_inputs(const File *files, int count){
    char error[512];
    lp_strmap *groups = group_pairs(files, count, error, sizeof error);
    if(!groups){fprintf(stderr,"%s\n",error);return 0;}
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

File *try_ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan, char *error, size_t capacity){
    Inputs in = {.error=error,.error_capacity=capacity,.capacity=npaths-first+1, .recipes=recipes, .nrecipes=nrecipes};
    in.files = calloc((size_t)in.capacity, sizeof *in.files);
    if (!in.files) {reject(error,capacity,"input inventory","out of memory");return NULL;}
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
                    if(!zip_visit(path,source->zip_members,add_member,&in,error,capacity))goto failed;
                    continue;
                }
            }
        }
        if(!append(&in,path))goto failed;
    }
    if (in.members) lp_strmap_free(in.members);
    in.members=NULL;
    if (paired && !reconcile(in.files, in.count, plan,error,capacity))goto failed;
    *count = in.count;
    return in.files;
failed:
    if(in.members)lp_strmap_free(in.members);
    release_inputs(in.files,in.count);
    return NULL;
}

File *ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan){
    char error[1024]={0};
    File *files=try_ingest_inputs(first,recipes,nrecipes,count,plan,error,sizeof error);
    if(!files){fprintf(stderr,"%s\n",error);exit(2);}
    return files;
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
