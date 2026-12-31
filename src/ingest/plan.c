#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ingest_internal.h"
#include "zip_input.h"
#include "laplace/os.h"
#include <unistd.h>

/* A dependency has a distinct mark: publication may skip it if a witness
 * is already registered. Planning always accounts for the entire selection. */
void plan_dependencies(const Source *sources,int n,int *want){
    for(int k=n-1;k>=0;k--)if(want[k]){
        for(int x=0;x<sources[k].nafter;x++)
            for(int j=0;j<k;j++)
                if(!want[j] && !strcmp(sources[j].name,sources[k].after[x]))want[j]=2;
    }
}

void report_coverage(FILE *report,const File *files,int nfiles,int uncovered){
    if (uncovered) {                                                                  /* what no recipe covers yet, by extension */
        typedef struct { char ext[16]; int n; } Ext; Ext ex[512]; int ne = 0;
        for (int i = 0; i < nfiles; i++) if (files[i].coverage == RECIPE_UNCOVERED) {
            const char *d = strrchr(files[i].path, '.'), *sl = strrchr(files[i].path, '/'); char e[16] = "(none)";
            if (d && (!sl || d > sl) && strlen(d) < sizeof e) snprintf(e, sizeof e, "%s", d);
            int k = 0; while (k < ne && strcmp(ex[k].ext, e)) k++; if (k == ne && ne < 512) { snprintf(ex[ne].ext, 16, "%s", e); ex[ne++].n = 0; } if (k < ne) ex[k].n++;
        }
        for (int x = 0; x < ne; x++) for (int y = x + 1; y < ne; y++) if (ex[y].n > ex[x].n) { Ext tmp = ex[x]; ex[x] = ex[y]; ex[y] = tmp; }
        fprintf(report,"files no recipe covers yet: %d of %d:", uncovered, nfiles);
        for (int k = 0; k < ne && k < 40; k++) fprintf(report," %s %d", ex[k].ext, ex[k].n); fprintf(report,"\n");
        fprintf(report,"recipe coverage is partial: %d unsupported files were not admitted\n",uncovered);
    }
}

int report_inputs(FILE *report,int from,Recipe *recipes,int nrecipes){
    char error[1024]={0};
    int count=0,uncovered=0;
    if(npaths<=from){fprintf(report,"no files\n");return 2;}
    File *files=try_ingest_inputs(from,recipes,nrecipes,&count,1,error,sizeof error);
    if(!files){fprintf(report,"%s\n",error);return 2;}
    int *totals=calloc((size_t)nrecipes+1,sizeof *totals);
    if(!totals){release_inputs(files,count);return 2;}
    for(int i=0;i<count;i++){
        const File *file=files+i;
        if(file->recipe)totals[file->recipe-recipes]++;
        if(file->skipped || file->zip){
            const char *kind=!file->skipped?"member":file->coverage==RECIPE_OMITTED?"omitted":"uncovered";
            uncovered+=file->skipped && file->coverage==RECIPE_UNCOVERED;
            fprintf(report,"%s\t",kind);
            write_tsv_escaped(report,(const uint8_t *)file->path,strlen(file->path));
            fputc('\n',report);
        }
    }
    report_coverage(report,files,count,uncovered);
    for(int k=0;k<nrecipes;k++)
        if(totals[k])fprintf(report,"  %-24s %d files\n",recipes[k].name,totals[k]);
    free(totals);release_inputs(files,count);
    return ferror(report)?2:0;
}

static int inspect(FILE *report,const Source *source,const char *path,Recipe *rec,int nrec){
    if(recipes_broken(rec,nrec,source)){fprintf(report,"invalid recipe selection\n");return 2;}
    int from=npaths;
    const Source *previous=walking;
    walking=source;
    if(!path)source_walk(source);
    else if(os_is_dir(path))walk_dir(path);
    else add_path(path);
    walking=previous;
    int result=report_inputs(report,from,rec,nrec);
    while(npaths>from){--npaths;free(paths[npaths]);paths[npaths]=NULL;path_of[npaths]=NULL;}
    return result;
}

/* File enumeration uses the ingest walker's ignore stack. Serialize just
 * this local operation and release the collected paths after each source. */
static pthread_mutex_t planning=PTHREAD_MUTEX_INITIALIZER;
int lp_query_plan(PGconn *pg,FILE *report,int argc,char **argv){
    (void)pg;
    if(argc<2 || argc>3 || strcmp(argv[1],"--plan"))return 2;
    const char *name=argc==3?argv[2]:NULL;
    int result=0,n=0;
    pthread_mutex_lock(&planning);
    Recipe *rec=NULL;
    int nr=recipes_load(laplace_recipes(),&rec);
    Source *src=sources_loaded(&n);
    int *want=calloc((size_t)n+1,sizeof *want);
    if(!want || nr<=0){result=2;goto finish;}
    bool named=false;
    for(int i=0;i<n;i++){
        if(name && source_named(src+i,name)){want[i]=1;named=true;}
        if(!name && !src[i].opt_in)want[i]=1;
    }
    if(name && !named){
        char resolved[4096];
        struct stat st;
        if(stat(name,&st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || !realpath(name,resolved)){
            fprintf(report,"Not a declared source or accessible input: %s\n",name);
            result=2;goto finish;
        }
        const Source *owner=NULL;
        for(int i=0;i<n;i++){
            size_t len=strlen(src[i].found);
            if(len && !strncmp(resolved,src[i].found,len) && (!resolved[len] || resolved[len]=='/')){
                owner=src+i;break;
            }
        }
        result=inspect(report,owner,name,rec,nr);
        goto finish;
    }
    if(named)plan_dependencies(src,n,want);
    for(int i=0;i<n;i++){
        if(!want[i])continue;
        Source *s=src+i;
        fprintf(report,"%s\n",s->name);
        int assigned=s->nreads;
        for(int k=0;k<nr;k++)assigned+=rec[k].source==i;
        if(!assigned){fprintf(report,"  no recipe reads this source\n");continue;}
        if(*s->unset || !*s->found){
            fprintf(report,"  unavailable: %s\n",*s->unset?s->unset:*s->held?s->held:"absent on disk");
            if(!*s->held || *s->unset)result=1;
            continue;
        }
        int rc=inspect(report,s,NULL,rec,nr);
        if(rc)result=rc;
    }
finish:
    free(want);
    pthread_mutex_unlock(&planning);
    return result;
}
