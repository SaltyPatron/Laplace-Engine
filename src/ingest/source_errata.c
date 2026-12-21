/* Only the parser sees the corrected buffer. The source file and the byte
 * volume reported to the journal always refer to the publisher's input. */
#include "source_errata.h"
#include <blake3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct SourceErratum {
    SourceErratum *next;
    lp_id digest;
    const char *name, *before, *after;
    char storage[];
};

int source_add_erratum(Source *s, char *spec){
    if (!spec) return 0;
    SourceErratum *e=xrealloc(NULL,sizeof *e+strlen(spec)+1);
    strcpy(e->storage,spec);
    char *name=strtok(e->storage," \t");
    char *hash=strtok(NULL," \t");
    char *before=strtok(NULL,"\r\n");
    while (before && (*before==' ' || *before=='\t')) before++;
    char *after=before ? strchr(before,'|') : NULL;
    if (!name || strpbrk(name,"/\\*?[]") || !hash || strlen(hash)!=32 ||
        !lp_id_unhex(hash,&e->digest) || !after || after==before ||
        !after[1] || strchr(after+1,'|')) { free(e); return 0; }
    *after++=0;
    if (!strcmp(before,after)) { free(e); return 0; }
    for (SourceErratum *p=s->errata;p;p=p->next)
        if (!strcmp(name,p->name)) { free(e); return 0; }
    e->name=name; e->before=before; e->after=after;
    e->next=s->errata; s->errata=e;
    return 1;
}

void source_free_errata(Source *s){
    while (s->errata) {
        SourceErratum *e=s->errata;
        s->errata=e->next;
        free(e);
    }
}

const SourceErratum *source_erratum(const File *file){
    if (!file->source || !file->source->errata) return NULL;
    const char *name=file->path;
    for (const char *p=name;*p;p++) if (*p=='/' || *p=='\\') name=p+1;
    for (const SourceErratum *e=file->source->errata;e;e=e->next)
        if (!strcmp(name,e->name)) return e;
    return NULL;
}

uint8_t *source_correct_input(const SourceErratum *e, File *file, size_t *length){
    const Recipe *r=file->recipe;
    if (!r || !r->curated || r->native || r->retain_syntax || r->input_frame.width ||
        r->decoder || file->zip) {
        file_read_failed(file,"erratum requires a plain curated record input");
        return NULL;
    }
    size_t n=0;
    const uint8_t *raw=lp_map_file(file->path,0,&n);
    if (!raw) { file_read_failed(file,"cannot open declared erratum input"); return NULL; }
    blake3_hasher h;
    lp_id actual;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h,raw,n);
    blake3_hasher_finalize(&h,actual.b,sizeof actual.b);
    size_t old=strlen(e->before), replacement=strlen(e->after), offset=SIZE_MAX;
    uint8_t *result=NULL;
    if (!lp_id_eq(&actual,&e->digest)) {
        file_read_failed(file,"upstream bytes changed, review source erratum"); goto done;
    }
    for (size_t i=0;old<=n-i;i++) {
        if (memcmp(raw+i,e->before,old)) continue;
        if (offset!=SIZE_MAX) { file_read_failed(file,"ambiguous source erratum"); goto done; }
        offset=i;
    }
    if (offset==SIZE_MAX || n-old>SIZE_MAX-replacement-1) {
        file_read_failed(file,"source erratum does not match"); goto done;
    }
    *length=n-old+replacement;
    result=xrealloc(NULL,*length+1);
    memcpy(result,raw,offset);
    memcpy(result+offset,e->after,replacement);
    memcpy(result+offset+replacement,raw+offset+old,n-offset-old);
    result[*length]=0;
    file->bytes=n;
    char hex[33]; lp_id_hex(&actual,hex);
    fprintf(stderr,"source erratum: %s BLAKE3-128 %s, byte %zu, %zu bytes replaced by %zu for parsing\n",
            file->path,hex,offset,old,replacement);
done:
    lp_unmap_file(raw,n);
    return result;
}
