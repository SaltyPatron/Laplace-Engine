/* Read the source, file metadata and retained syntax entirely through the
 * native reader in a single database snapshot. Emit data, never execute paths.
 * This command supports the pathname/filename metadata contract for sources
 * of UTF-8 text, retained syntax and PDF files. */
#include "codecs.h"
#include "db/handle_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    lp_id file,content,syntax,metadata,os,path,name;
    lp_id meta[2],fields[2];
    int packaged;
} SourceFile;

typedef struct { lp_id pathname,filename,packaging,pdf; } SourceKeys;

static void die(const lp_id *id,const char *why){
    char hex[33];id_text(id,hex);fprintf(stderr,"render-source: %s: %s\n",hex,why);exit(1);
}
static void pair(Reader *r,const lp_id *id,lp_id fields[2]){
    if(reader_parts(r,id,NULL,0)!=2 || reader_parts(r,id,fields,2)!=2)die(id,"expected two fields");
}
static char *full(Reader *r,const lp_id *id){
    size_t n=0;char *s=reader_full_text(r,id,&n);
    if(!s || strlen(s)!=n)die(id,"missing source bytes or NUL in text");
    return s;
}
static lp_id label(Reader *r,const lp_id *id,const lp_id *expected){
    lp_id fields[2];pair(r,id,fields);
    if(!lp_id_eq(fields,expected))die(id,"unexpected file metadata label");
    return fields[1];
}
static int render_pdf(Reader *r,const lp_id *id,const lp_id *mime){
    lp_id parts[3];
    if(reader_parts(r,id,NULL,0)!=3 || reader_parts(r,id,parts,3)!=3 ||
       !lp_id_eq(parts,mime))return 0;
    LpCodecReader cr;
    lp_codec_reader_init(&cr,T0,r);
    uint64_t n=0;
    if(!lp_codec_decode_u64_cr(&cr,parts+1,&n) || !n || n>SIZE_MAX/2)die(id,"invalid PDF byte length");
    uint8_t *bytes=malloc((size_t)n);
    if(!bytes || !lp_codec_unpack_bytes(&cr,parts+2,(size_t)n,bytes))die(id,"invalid PDF byte trajectory");
    lp_codec_reader_close(&cr);
    static const char digits[]="0123456789abcdef";
    fputs("],\"hex\":\"",stdout);
    for(size_t i=0;i<n;i++){
        putchar(digits[bytes[i]>>4]);putchar(digits[bytes[i]&15]);
    }
    puts("\"}");free(bytes);return 1;
}
static void render(PGconn *pg,const lp_id *files,size_t n,size_t offset,const SourceKeys *keys){
    Reader *r=reader_new(pg);
    SourceFile *items=calloc(n,sizeof *items);if(!items){perror("render-source");exit(1);}
    Ids ids={0};
    reader_prefetch_direct(r,files,n);
    for(size_t i=0;i<n;i++){
        SourceFile *x=items+i;lp_id fields[2];x->file=files[i];
        pair(r,&x->file,fields);x->metadata=fields[0];x->syntax=x->content=fields[1];
        lp_push(&ids,x->metadata);
    }
    reader_prefetch_direct(r,ids.v,ids.n);ids.n=0;
    for(size_t i=0;i<n;i++){
        SourceFile *x=items+i;
        /* Curated sources may append their own metadata after the
         * pathname record and the original packaging. */
        if(reader_parts(r,&x->metadata,x->meta,2)!=2)die(&x->metadata,"incomplete file metadata");
        lp_push(&ids,x->meta[0]);lp_push(&ids,x->meta[1]);
    }
    reader_prefetch_direct(r,ids.v,ids.n);ids.n=0;
    for(size_t i=0;i<n;i++){
        SourceFile *x=items+i;lp_id fields[2];pair(r,x->meta+1,fields);
        x->packaged=lp_id_eq(fields,&keys->packaging);
        if(!x->packaged && !lp_id_eq(fields,&keys->filename))die(&x->metadata,"unsupported file metadata");
        if(x->packaged){x->syntax=fields[1];x->os=x->meta[0];}
        else x->os=x->metadata;
        pair(r,&x->os,x->fields);
        lp_push(&ids,x->fields[0]);lp_push(&ids,x->fields[1]);
    }
    reader_prefetch_direct(r,ids.v,ids.n);ids.n=0;
    for(size_t i=0;i<n;i++){
        SourceFile *x=items+i;
        x->path=label(r,x->fields,&keys->pathname);
        x->name=label(r,x->fields+1,&keys->filename);
        lp_push(&ids,x->path);lp_push(&ids,x->syntax);
    }
    lp_handle_prefetch(r,ids.v,ids.n);
    for(size_t i=0;i<n;i++){
        SourceFile *x=items+i;lp_id segments[256];size_t count=1;
        if(lp_id_eq(&x->path,&x->name))segments[0]=x->name;
        else{
            count=reader_parts(r,&x->path,NULL,0);
            if(count<2 || count>sizeof segments/sizeof *segments ||
               reader_parts(r,&x->path,segments,count)!=count ||
               !lp_id_eq(segments+count-1,&x->name))die(&x->path,"inconsistent pathname");
        }
        char fh[33],ch[33],sh[33];
        id_text(&x->file,fh);id_text(&x->content,ch);id_text(&x->syntax,sh);
        printf("{\"ordinal\":%zu,\"file\":\"%s\",\"content\":\"%s\",\"syntax\":\"%s\",\"packaged\":%s,\"path\":[",
               offset+i+1,fh,ch,sh,x->packaged?"true":"false");
        for(size_t j=0;j<count;j++){
            char *s=full(r,segments+j);if(j)putchar(',');lp_fput_json(stdout,s);free(s);
        }
        if(x->packaged && render_pdf(r,&x->syntax,&keys->pdf))continue;
        char *s=full(r,&x->syntax);
        fputs("],\"text\":",stdout);lp_fput_json(stdout,s);puts("}");free(s);
    }
    if(fflush(stdout) || ferror(stdout)){perror("render-source output");exit(1);}
    lp_vec_free(&ids);reader_free(r);free(items);
}
static size_t positive(const char *arg){
    if(!arg || !*arg || strspn(arg,"0123456789")!=strlen(arg))return 0;
    unsigned long long v=strtoull(arg,NULL,10);return v>=SIZE_MAX?0:(size_t)v;
}
int cmd_render_source(int argc,char **argv){
    const char *conn=laplace_db(),*first="1",*last=NULL,*window="256";
    int a=opts(argc,argv,(const Opt[]){{"-d",'s',&conn,0},{"--first",'s',&first,0},
         {"--last",'s',&last,0},{"--window",'s',&window,0},{0}});
    lp_id root,fields[2];size_t start=positive(first),step=positive(window);
    if(a+1!=argc || strlen(argv[a])!=32 || !id_parse(argv[a],&root) || !start || !step){
        fputs("usage: laplace render-source [-d conninfo] [--first N] [--last N] [--window N] SOURCE_ID\n",stderr);
        return 2;
    }
    tier0_open(NULL);PGconn *pg=db_read(conn);Reader *r=reader_new(pg);
    pair(r,&root,fields);
    size_t count=reader_parts(r,fields+1,NULL,0),end=last?positive(last):count;
    if(!count || end>count || start>end || count>SIZE_MAX/sizeof(lp_id))die(&root,"invalid source range");
    lp_id *files=malloc(count*sizeof *files);
    if(!files || reader_parts(r,fields+1,files,count)!=count)die(&root,"missing file collection");
    reader_free(r);
    lp_text *ctx=lp_text_new(T0);SourceKeys keys;
    if(!ctx || !lp_text_id(ctx,PDF_MEDIA_TYPE,sizeof PDF_MEDIA_TYPE-1,&keys.pdf) ||
       !lp_text_id(ctx,"pathname",sizeof "pathname"-1,&keys.pathname) ||
       !lp_text_id(ctx,"filename",sizeof "filename"-1,&keys.filename) ||
       !lp_text_id(ctx,"packaging",sizeof "packaging"-1,&keys.packaging))
        die(&root,"cannot identify file metadata keys");
    lp_text_free(ctx);
    for(size_t i=start-1;i<end;){
        size_t n=step<end-i?step:end-i;render(pg,files+i,n,i,&keys);i+=n;
    }
    free(files);PQfinish(pg);return 0;
}
