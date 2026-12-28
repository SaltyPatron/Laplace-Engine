/* The internal image is installed with the Engine. A caller-selected
 * personality cannot replace it or issue its instructions. */
#include "internal_firmware.h"
#include "program_evidence.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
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

static int parse_env_int(const char *s, int lo, int *dst){
    if (!s || !*s) return 0;
    char *e=NULL; errno=0;
    long v=strtol(s,&e,10);
    if (errno || *e || v<lo || v>INT_MAX) return 0;
    *dst=(int)v;
    return 1;
}

static int parse_env_num(const char *s, double lo, double hi, double *dst){
    if (!s || !*s) return 0;
    char *e=NULL; errno=0;
    double v=strtod(s,&e);
    if (errno || *e || !isfinite(v) || v<lo || v>hi) return 0;
    *dst=v;
    return 1;
}

static const char *parse_envelope_line(const char *key, char **p, InternalCostEnvelope *env, unsigned *mask){
    if (!strcmp(key,"planner")) {
        const char *k; int any=0;
        while ((k=word(p))!=NULL) {
            const char *vs=word(p);
            double val=0.0;
            if (!vs) return "missing planner weight";
            if (!strcmp(k,"relax")) { if (!parse_env_num(vs,0.0,1e9,&val)) return "invalid planner relax"; env->planner_w_relax=val; *mask|=1u<<14; }
            else if (!strcmp(k,"intersect")) { if (!parse_env_num(vs,0.0,1e9,&val)) return "invalid planner intersect"; env->planner_w_intersect=val; *mask|=1u<<15; }
            else if (!strcmp(k,"extend")) { if (!parse_env_num(vs,0.0,1e9,&val)) return "invalid planner extend"; env->planner_w_extend=val; *mask|=1u<<16; }
            else if (!strcmp(k,"discriminate")) { if (!parse_env_num(vs,0.0,1e9,&val)) return "invalid planner discriminate"; env->planner_w_discriminate=val; *mask|=1u<<17; }
            else if (!strcmp(k,"emit")) { if (!parse_env_num(vs,0.0,1.0,&val)) return "invalid planner emit"; env->planner_emit_floor=val; *mask|=1u<<18; }
            else return "unknown planner envelope key";
            any=1;
        }
        return any ? NULL : "empty planner envelope";
    }
    const char *vs=word(p);
    if (!vs) return "missing envelope value";
    if (word(p)) return "unexpected envelope operand";
    if (!strcmp(key,"fan"))           { if (!parse_env_int(vs,1,&env->fan_pull))      return "invalid envelope fan";           *mask|=1u<<0; }
    else if (!strcmp(key,"hops"))     { if (!parse_env_int(vs,0,&env->hops))          return "invalid envelope hops";          *mask|=1u<<1; }
    else if (!strcmp(key,"emit"))     { if (!parse_env_int(vs,1,&env->emit))          return "invalid envelope emit";          *mask|=1u<<2; }
    else if (!strcmp(key,"rounds"))   { if (!parse_env_int(vs,1,&env->rounds))        return "invalid envelope rounds";        *mask|=1u<<3; }
    else if (!strcmp(key,"breadth"))  { if (!parse_env_int(vs,1,&env->breadth))       return "invalid envelope breadth";       *mask|=1u<<4; }
    else if (!strcmp(key,"walks"))    { if (!parse_env_int(vs,0,&env->walks))         return "invalid envelope walks";         *mask|=1u<<5; }
    else if (!strcmp(key,"steps"))    { if (!parse_env_int(vs,0,&env->steps))         return "invalid envelope steps";         *mask|=1u<<6; }
    else if (!strcmp(key,"restart"))  { if (!parse_env_num(vs,0.0,1.0,&env->restart)) return "invalid envelope restart";       *mask|=1u<<7; }
    else if (!strcmp(key,"window"))   { if (!parse_env_int(vs,1,&env->window))        return "invalid envelope window";        *mask|=1u<<8; }
    else if (!strcmp(key,"ooda"))     { if (!parse_env_int(vs,0,&env->ooda_rounds))   return "invalid envelope ooda";          *mask|=1u<<9; }
    else if (!strcmp(key,"hop_tax"))  { if (!parse_env_num(vs,0.0,1.0,&env->hop_tax)) return "invalid envelope hop_tax";       *mask|=1u<<10; }
    else if (!strcmp(key,"deduce_pivot"))  { if (!parse_env_int(vs,1,&env->deduce_pivot))  return "invalid envelope deduce_pivot";  *mask|=1u<<11; }
    else if (!strcmp(key,"deduce_anchor")) { if (!parse_env_int(vs,1,&env->deduce_anchor)) return "invalid envelope deduce_anchor"; *mask|=1u<<12; }
    else if (!strcmp(key,"deduce_limit"))  { if (!parse_env_int(vs,1,&env->deduce_limit))  return "invalid envelope deduce_limit";  *mask|=1u<<13; }
    else return "unknown envelope key";
    return NULL;
}

#define LP_ENV_COMPLETE_MASK ((1u<<19)-1u)

int lp_internal_decode(const uint8_t *src,size_t n,InternalFirmware *out,char *err,size_t cap){
    *out=(InternalFirmware){0};
    if (!src || !n || n==SIZE_MAX || memchr(src,0,n)) {
        snprintf(err,cap,"internal firmware: empty or invalid image"); return 2;
    }
    char *bytes=lp_alloc(n+1);
    memcpy(bytes,src,n); bytes[n]=0;
    unsigned seen=0, env_mask=0;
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
        if (version && !strcmp(op,"envelope")) {
            if (seen) { why="envelope declarations must precede instructions"; break; }
            why=parse_envelope_line(arg,&p,&out->env,&env_mask);
            if (why) break;
            continue;
        }
        if (version && !strcmp(op,spec[LP_OP_APPLY].name)) {
            const char *notation=word(&p);
            if (notation) {
                const char *definition=word(&p);
                if (!definition || notation[0]!='@' || definition[0]!='@' ||
                    strlen(notation)>=sizeof out->notation || strlen(definition)>=sizeof out->definition) {
                    why="expected notation and definition relation references"; break;
                }
                strcpy(out->notation,notation);
                strcpy(out->definition,definition);
            }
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
        if (k==LP_OP_RESOLVE && seen) { why="RESOLVE must precede all other operations"; break; }
        if (k==LP_OP_APPLY && (seen & ~HAS(RESOLVE))) { why="APPLY requires the original observation"; break; }
        if (seen & (1u<<k)) { why="duplicate operation"; break; }
        if ((seen & spec[k].requires)!=spec[k].requires) { why="missing input"; break; }
        if ((seen & HAS(ATTEND)) && !(spec[k].requires & (HAS(ATTEND)|HAS(ORIENT)|HAS(ROUTE)|HAS(PROPOSE)|HAS(STEER)|HAS(SELECT)|HAS(REALIZE)))) {
            why="expired posting input"; break;
        }
        if ((seen & HAS(COVER)) && (k==LP_OP_JOIN || k==LP_OP_REPLY || k==LP_OP_APPLY)) { why="coverage already computed"; break; }
        seen|=1u<<k;
        out->code[out->count++]=(InternalInstruction){(uint8_t)k,(uint8_t)cond};
        if (k==LP_OP_ATTEND) out->split=out->count;
        if (k==LP_OP_EXPAND || k==LP_OP_WALK || k==LP_OP_CONTEXT || k==LP_OP_SPECTRUM)
            out->expand_end=out->count;
        if (k==LP_OP_PROPOSE) out->step_start=out->count-1;
        if (k==LP_OP_WITNESS) out->step_end=out->count-1;
    }
    lp_free(bytes);
    if (!why && env_mask && env_mask!=LP_ENV_COMPLETE_MASK) why="incomplete operational cost envelope";
    if (!why && env_mask==LP_ENV_COMPLETE_MASK) out->has_envelope=1;
    if (!why && !out->split) why="missing ATTEND";
    if (!why && out->expand_end<out->split) out->expand_end=out->split;
    if (!why && !out->step_start) out->step_start=out->count;
    if (!why && !out->step_end) out->step_end=out->count;
    if (!why) return 0;
    snprintf(err,cap,"internal firmware line %zu: %s",line,why);
    *out=(InternalFirmware){0};
    return 2;
}

static const uint8_t lp_shipped_internal_src[]={
#include "internal_image.inc"
};

int lp_internal_load(lp_text *text,InternalFirmware *out,char *err,size_t cap){
    int rc=lp_internal_decode(lp_shipped_internal_src,sizeof lp_shipped_internal_src,out,err,cap);
    if (!rc && !out->has_envelope) {
        snprintf(err,cap,"internal firmware: missing operational cost envelope");
        *out=(InternalFirmware){0};
        return 2;
    }
    if (!rc) out->image=lp_text_decompose(text,lp_shipped_internal_src,sizeof lp_shipped_internal_src,NULL,NULL).id;
    return rc;
}

const InternalCostEnvelope *lp_internal_envelope(void){
    static _Thread_local int ready = 0;
    static _Thread_local InternalCostEnvelope cached;
    if (!ready) {
        InternalFirmware img;
        char err[192]="";
        if (lp_internal_decode(lp_shipped_internal_src,sizeof lp_shipped_internal_src,&img,err,sizeof err)!=0 || !img.has_envelope) {
            fprintf(stderr,"laplace: invalid embedded internal firmware: %s\n",err[0]?err:"missing envelope");
            abort();
        }
        cached=img.env;
        ready=1;
    }
    return &cached;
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
    for (int pc=0;pc<image->split;pc++) {
        uint8_t op=image->code[pc].op;
        if (op==LP_OP_RESOLVE) {
            enabled(image,pc,!envelope_hit(st),0,req->receipt_out);
        } else if (op==LP_OP_APPLY) {
            if (enabled(image,pc,!envelope_hit(st),0,req->receipt_out)) {
                FrameProjection ap = lp_program_apply(image,st,req);
                if (ap.active) return ap;
                FrameProjection sf = lp_program_self_identity(st,req);
                if (sf.active) return sf;
                return ap;
            }
        } else break;
    }
    return (FrameProjection){.ordinal=-1};
}

void lp_internal_retrieve(const InternalFirmware *image,State *st,const LpForwardRequest *req,Field *fd,Retrieval *v){
    const Hold *rows=v->rows;
    int n=v->nrows;
    int joined=0,replied=0;
    v->plan.first=-1;
    int start=0;
    while (start<image->split && (image->code[start].op==LP_OP_RESOLVE || image->code[start].op==LP_OP_APPLY)) start++;
    for (int pc=start;pc<image->split;pc++) {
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
            if (!v->projection.active)
                v->projection=lp_program_epistemic(st,req,fd);
            break;
        case LP_OP_REPLY:
            replied=1;
            v->projection=lp_program_reply(st,v->history,fd,rows,n,v->keys,v->hub,req->receipt_out);
            break;
        case LP_OP_JOIN:
            joined=1;
            lp_program_join_claims(st,fd,rows,n,v->keys,v->hub);
            break;
        case LP_OP_COVER:
            v->unreachable=lp_unreachable_by_joint(st,fd);
            v->need_field=!v->projection.active && !bit_any(&v->unreachable);
            if (pending && v->need_field && joined && replied){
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
            if (!v->projection.active && !envelope_hit(st)) resolve_prompt_langs(st,fd);
            if (!v->projection.active && !envelope_hit(st)) lp_program_couple_concepts(st,fd,lp_highway_map(NULL));
            if (!v->projection.active && !envelope_hit(st)) lp_program_couple_labels(st,fd,lp_highway_map(NULL));
            if (!v->projection.active && !envelope_hit(st))
                v->projection=lp_program_polar(st,fd,lp_highway_map(NULL),req->receipt_out);
            lp_joint_finish(st,fd,&v->plan,1);
            break;
        default: st->path_error=1; return;
        }
    }
}

static int field_covers_open_anchors(State *st,const Field *fd){
    Bits req={0};
    double mean=lp_mean_composed_role(st);
    for (int i=0;i<st->nocc;i++){
        if (!st->composed[i] || !bit_test(&st->open,i) || st->polarity[i]<0) continue;
        if (lp_is_anchor_occ(st,i,mean)) bit_set(st->pool,&req,i);
    }
    int need=bit_count_and(&req,&req);
    if (need<=0) return 0;
    const lp_highway *hw=lp_highway_map(NULL);
    for (int z=0;z<fd->n;z++){
        const Cell *x=fd->c+z;
        if (x->layer==0 && !x->lateral_hop && !x->hub && x->onward!=ROUTE_PROPERTY &&
            x->lexical_conf>0.0 && bit_count_and(&x->lexical_support,&req)>0)
            return 0;
    }
    if (!lp_terminal_field(st,fd,&req)) return 0;
    for (int z=0;z<fd->n;z++){
        const Cell *x=fd->c+z;
        if (!x->has_r || x->lateral_hop || !(x->evidence_conf>0.0) ||
            !lp_terminal_admitted(st,x,x->evidence)) continue;
        if (!lp_program_is_realizable_answer_cell(st,hw,x)) continue;
        if (lp_program_is_lexical_tuple_id(st,hw,&x->id)) continue;
        Bits sup=x->direct_support;
        bit_intersect(st->pool,&sup,&x->evidence_support);
        if (bit_count_and(&sup,&req)>=need) return 1;
    }
    return 0;
}

void lp_internal_expand(const InternalFirmware *image,State *st,const LpForwardRequest *req,Field *fd,int pending,int times){
    double layers=0,walk=0,ctx=0;
    st->npos=st->nocc;
    int covered=pending && field_covers_open_anchors(st,fd);
    for (int pc=image->split;pc<image->expand_end;pc++) {
        uint8_t op=image->code[pc].op;
        int op_pending=pending && !envelope_hit(st) && (op!=LP_OP_EXPAND || !covered);
        if (!enabled(image,pc,op_pending,0,req->receipt_out)) continue;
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

void lp_internal_plan(const InternalFirmware *image,PlanState *ps,int pending,FILE *receipt_out){
    for (int pc=image->expand_end;pc<image->step_start;pc++) {
        uint8_t op=image->code[pc].op;
        int reach=(op==LP_OP_SCAN) ? lp_stage_scan_reachable(ps) : 1;
        if (!enabled(image,pc,pending,reach,receipt_out)) continue;
        switch (op) {
        case LP_OP_ORIENT: lp_stage_orient(ps); break;
        case LP_OP_ROUTE:  lp_stage_route(ps);  break;
        case LP_OP_SCAN:   lp_stage_scan(ps);   break;
        default: return;
        }
    }
}

void lp_internal_report_skipped(const InternalFirmware *image, FILE *receipt_out){
    if (!receipt_out) return;
    for (int pc = image->split; pc < image->step_start; pc++)
        fprintf(receipt_out, "{\"event\":\"instruction\",\"pc\":%d,\"opcode\":%d,\"op\":\"%s\",\"execute\":false}\n",
                pc, image->code[pc].op, spec[image->code[pc].op].name);
}

void lp_internal_report_executed(const InternalFirmware *image, FILE *receipt_out,
                                 int ran_expand, int ran_walk, int ran_ctx, int ran_spec,
                                 int ran_orient, int ran_route, int ran_scan){
    if (!receipt_out) return;
    for (int pc = image->split; pc < image->step_start; pc++) {
        uint8_t op = image->code[pc].op;
        int ran = (op == LP_OP_EXPAND) ? ran_expand :
                  (op == LP_OP_WALK) ? ran_walk :
                  (op == LP_OP_CONTEXT) ? ran_ctx :
                  (op == LP_OP_SPECTRUM) ? ran_spec :
                  (op == LP_OP_ORIENT) ? ran_orient :
                  (op == LP_OP_ROUTE) ? ran_route :
                  (op == LP_OP_SCAN) ? ran_scan : 0;
        fprintf(receipt_out, "{\"event\":\"instruction\",\"pc\":%d,\"opcode\":%d,\"op\":\"%s\",\"execute\":%s}\n",
                pc, op, spec[op].name, ran ? "true" : "false");
    }
}

int lp_internal_step(const InternalFirmware *image,StepState *ss,FILE *receipt_out){
    for (int pc=image->step_start;pc<image->step_end;pc++) {
        uint8_t op=image->code[pc].op;
        int pend=(op==LP_OP_RECOUPLE) ? lp_stage_recouple_pending(ss) : 1;
        if (!enabled(image,pc,pend,1,receipt_out)) continue;
        switch (op) {
        case LP_OP_PROPOSE:  if (!lp_stage_propose(ss)) return 0; break;
        case LP_OP_STEER:    if (!lp_stage_steer(ss))   return 0; break;
        case LP_OP_SELECT:   if (!lp_stage_select(ss))  return 0; break;
        case LP_OP_REALIZE: {
            int rc=lp_stage_realize(ss);
            if (rc==0) return 0;
            if (rc==2) return 1;
            break;
        }
        case LP_OP_RECOUPLE: lp_stage_recouple(ss); break;
        default: return 0;
        }
    }
    return 1;
}

int lp_internal_witness(const InternalFirmware *image,WitnessState *ws,int pending,int reachable,FILE *receipt_out){
    for (int pc=image->step_end;pc<image->count;pc++) {
        if (image->code[pc].op!=LP_OP_WITNESS) continue;
        if (!enabled(image,pc,pending,reachable,receipt_out)) return 0;
        return lp_stage_witness(ws);
    }
    return 0;
}
