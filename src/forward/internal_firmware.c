/* The internal image is installed with the Engine. A caller-selected
 * personality cannot replace it or issue its instructions. */
#include "internal_firmware.h"
#include "program_evidence.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define HAS(op) (1u << LP_OP_##op)
enum { ALWAYS=1, UNRESOLVED=2, REACHABLE=4 };
typedef struct { const char *name; unsigned requires, guards; } Spec;
#define LP_SPEC(code,name,dep,cond) [LP_OP_##name]={#name,dep,cond},
static const Spec spec[]={LP_INTERNAL_OPS(LP_SPEC)};
#undef LP_SPEC

static const char *word(char **line){
    char *p=*line;
    p+=strspn(p," \t\r");
    if (!*p || *p=='#') return NULL;
    *line=p+strcspn(p," \t\r");
    if (**line) *(*line)++=0;
    return p;
}

int lp_internal_decode(const uint8_t *src,size_t n,InternalFirmware *out,char *err,size_t cap){
    *out=(InternalFirmware){0};
    if (!src || !n || n==SIZE_MAX || memchr(src,0,n)) {
        snprintf(err,cap,"internal firmware: empty or invalid image"); return 2;
    }
    char *bytes=lp_alloc(n+1);
    memcpy(bytes,src,n); bytes[n]=0;
    unsigned seen=0;
    size_t line=0;
    int version=0;
    const char *why=NULL;
    for (char *p=bytes,*next=NULL;p;p=next) {
        line++;
        next=strchr(p,'\n');
        if (next) *next++=0;
        const char *op=word(&p);
        if (!op) continue;
        const char *arg=word(&p);
        if (!arg) { why="missing operand"; break; }
        if (version && !strcmp(op,spec[LP_OP_APPLY].name)) {
            const char *notation=word(&p), *definition=word(&p);
            if (!notation || !definition || notation[0]!='@' || definition[0]!='@' ||
                strlen(notation)>=sizeof out->notation || strlen(definition)>=sizeof out->definition) {
                why="expected notation and definition relation references"; break;
            }
            strcpy(out->notation,notation);
            strcpy(out->definition,definition);
        }
        if (word(&p)) { why="unexpected operand"; break; }
        if (!version) {
            if (strcmp(op,"internal") || strcmp(arg,"1")) { why="expected internal 1"; break; }
            version=1;
            continue;
        }
        size_t k=1;
        for (;k<sizeof spec/sizeof *spec;k++)
            if (spec[k].name && !strcmp(op,spec[k].name)) break;
        if (k==sizeof spec/sizeof *spec) { why="unknown opcode"; break; }
        int cond=!strcmp(arg,"always")?ALWAYS:!strcmp(arg,"unresolved")?UNRESOLVED:
                 !strcmp(arg,"reachable")?REACHABLE:0;
        if (!(spec[k].guards & cond)) { why="invalid condition"; break; }
        if (k==LP_OP_APPLY && seen) { why="APPLY requires the original observation"; break; }
        if (seen & (1u<<k)) { why="duplicate operation"; break; }
        if ((seen & spec[k].requires)!=spec[k].requires) { why="missing input"; break; }
        if ((seen & HAS(ATTEND)) && !(spec[k].requires & HAS(ATTEND))) { why="expired posting input"; break; }
        if ((seen & HAS(COVER)) && (k==LP_OP_JOIN || k==LP_OP_REPLY || k==LP_OP_APPLY)) { why="coverage already computed"; break; }
        seen|=1u<<k;
        out->code[out->count++]=(InternalInstruction){(uint8_t)k,(uint8_t)cond};
        if (k==LP_OP_ATTEND) out->split=out->count;
    }
    lp_free(bytes);
    if (!why && !out->split) why="missing ATTEND";
    if (!why) return 0;
    snprintf(err,cap,"internal firmware line %zu: %s",line,why);
    *out=(InternalFirmware){0};
    return 2;
}

int lp_internal_load(lp_text *text,InternalFirmware *out,char *err,size_t cap){
    static const uint8_t src[]={
#include "internal_image.inc"
    };
    int rc=lp_internal_decode(src,sizeof src,out,err,cap);
    if (!rc) out->image=lp_text_decompose(text,src,sizeof src,NULL,NULL).id;
    return rc;
}

static int enabled(const InternalFirmware *image,int pc,int pending,int reachable,FILE *r){
    InternalInstruction ins=image->code[pc];
    int run=ins.guard==ALWAYS || (ins.guard==UNRESOLVED ? pending : reachable);
    if (r) fprintf(r,"{\"event\":\"instruction\",\"pc\":%d,\"opcode\":%d,\"op\":\"%s\",\"execute\":%s}\n",
                   pc,ins.op,spec[ins.op].name,run?"true":"false");
    return run;
}

FrameProjection lp_internal_prepare(const InternalFirmware *image,State *st,const LpForwardRequest *req){
    if (req->receipt_out) {
        char hex[33]; lp_id_hex(&image->image,hex);
        fprintf(req->receipt_out,"{\"event\":\"internal\",\"version\":1,\"image\":\"%s\"}\n",hex);
    }
    if (image->code[0].op==LP_OP_APPLY && enabled(image,0,!envelope_hit(st),0,req->receipt_out))
        return lp_program_apply(image,st,req);
    return (FrameProjection){.ordinal=-1};
}

void lp_internal_retrieve(const InternalFirmware *image,State *st,const LpForwardRequest *req,Field *fd,Retrieval *v){
    const Hold *rows=v->rows;
    int n=v->nrows;
    int joined=0,replied=0;
    v->plan.first=-1;
    for (int pc=image->code[0].op==LP_OP_APPLY;pc<image->split;pc++) {
        int pending=!v->projection.active && !envelope_hit(st);
        if (!enabled(image,pc,pending,pending && v->need_field,req->receipt_out)) continue;
        switch (image->code[pc].op) {
        case LP_OP_COUPLE:
            couple_ingest_holds(st,fd,rows,n,v->hub,lp_idmap_keys(v->keys),v->sequence,v->nkeys,v->positions,R_CLAIM);
            break;
        case LP_OP_BIND:
            if (!v->history->current)
                v->projection=lp_program_observation(st,rows,n,req->receipt_out);
            if (!v->projection.active)
                v->projection=lp_program_frames(st,v->history,st->stored_count!=0,req->receipt_out);
            break;
        case LP_OP_REPLY:
            replied=1;
            v->projection=lp_program_reply(st,v->history,fd,rows,n,v->keys,req->receipt_out);
            break;
        case LP_OP_JOIN:
            joined=1;
            lp_program_join_claims(st,fd,rows,n,v->keys);
            break;
        case LP_OP_COVER:
            v->unreachable=lp_unreachable_by_joint(st,fd);
            v->need_field=!v->projection.active && !bit_any(&v->unreachable);
            if (pending && v->need_field && joined && replied && !req->nwatch){
                lp_joint_plan(st,fd,v->keys,v->hub,rows,n,&v->plan);
                if (v->plan.impossible) v->need_field=0;
            }
            break;
        case LP_OP_INTERSECT: {
            double t=now();
            lp_program_couple_joint_anchors(st,fd,v->keys,v->hub,rows,n);
            if (lp_program_cli_times && st->trace_out)
                fprintf(st->trace_out,"[TIME] joint coupling=%0.1fms\n",(now()-t)*1000.0);
            break;
        }
        case LP_OP_CURVE:
            if (st->nocc>=2 && st->fw->nearest>0) {
                int *positions=lp_alloc((size_t)st->nocc*sizeof *positions);
                for (int i=0;i<st->nocc;i++) positions[i]=i;
                v->nnear=shape_near(st,st->occ,st->nocc,positions,rows,n,&v->near);
                lp_free(positions);
            }
            break;
        case LP_OP_SCAN_COVERAGE:
            if (st->nocc>1) v->scan_coverage=lp_scan_claim_coverage(st,v->keys,v->hub,rows,n);
            break;
        case LP_OP_ATTEND:
            lp_program_receipt_watch(req,st,fd,"couple",0,rows,n,NULL,0);
            for (int i=0;i<st->nocc;i++) {
                Cell *x=cell_find(fd,&st->occ[i]);
                if (x) x->force=0.0;
            }
            contextual_salience_lift(st,fd);
            if (!envelope_hit(st)) resolve_prompt_langs(st,fd);
            lp_joint_finish(st,fd,&v->plan,1);
            break;
        default: st->path_error=1; return;
        }
    }
}

void lp_internal_expand(const InternalFirmware *image,State *st,const LpForwardRequest *req,Field *fd,int pending,int times){
    double layers=0,walk=0,ctx=0;
    st->npos=st->nocc;
    for (int pc=image->split;pc<image->count;pc++) {
        if (!enabled(image,pc,pending && !envelope_hit(st),0,req->receipt_out)) continue;
        double t=now();
        switch (image->code[pc].op) {
        case LP_OP_EXPAND:
            for (int round=1;round<st->fw->rounds && !envelope_hit(st);round++) {
                lp_idmap *heads=lp_idmap_sized(sizeof(HeadStat));
                int fresh=layer_round(st,fd,round,heads);
                lp_program_receipt_watch(req,st,fd,"layer",round,NULL,0,NULL,0);
                if (st->trace_out) heads_say(st,heads,"heads");
                lp_idmap_free(heads);
                if (!fresh) break;
            }
            layers=now()-t;
            break;
        case LP_OP_WALK:
            if (st->fw->walks>0 && st->fw->steps>0) lp_program_walk(st,0,st->nocc);
            walk=now()-t;
            break;
        case LP_OP_CONTEXT:
            context(st,0,st->nocc);
            ctx=now()-t;
            break;
        case LP_OP_SPECTRUM:
            lp_spectral_field_build(st,fd);
            break;
        default: st->path_error=1; return;
        }
    }
    if (times && st->trace_out)
        fprintf(st->trace_out,"[TIME] layers=%.1fms walk=%.1fms context=%.1fms\n",layers*1000,walk*1000,ctx*1000);
}
