/* APPLY accepts only a complete closed expression. Bind each instruction
 * to its witnessed spelling and definition before executing any of them.
 * The input supplies the literals, never testimony about the result. */
#include "internal_firmware.h"
#include "math/operation.h"

FrameProjection lp_program_apply(const InternalFirmware *image,State *st,const LpForwardRequest *req){
    FrameProjection out={.ordinal=-1};
    if (!req->prompt_len || req->prompt_len>MATH_INPUT || memchr(req->prompt_text,0,req->prompt_len)) return out;
    char *text=lp_alloc(req->prompt_len+1);
    memcpy(text,req->prompt_text,req->prompt_len);
    text[req->prompt_len]=0;
    MathProgram *p=lp_alloc(sizeof *p);
    int parsed=math_compile_expression(p,text);
    lp_free(text);
    if (!parsed || p->count<2 || !p->nodes[p->result].notation) {
        lp_free(p); return out;
    }
    out.active=1;
    lp_id spelling,definition;
    char err[512];
    lp_idmap *claims=lp_idmap_new();
    const char *not_rel = st->fw->operation_notation[0] ? st->fw->operation_notation : image->notation;
    const char *def_rel = st->fw->operation_definition[0] ? st->fw->operation_definition : image->definition;
    if (!not_rel[0] || !def_rel[0] ||
        firmware_relation_id(st->c,st->fw->path,not_rel,&spelling,err,sizeof err) ||
        firmware_relation_id(st->c,st->fw->path,def_rel,&definition,err,sizeof err)) {
        out.reason="abstained: operation binding unavailable in loaded recipes";
        if (st->trace_out) fputs(err,st->trace_out);
        goto done;
    }
    for (int i=0;i<p->count;i++) {
        const MathNode *node=p->nodes+i;
        if (!node->notation) continue;
        MathBinding b=math_binding(st->c,node,spelling,definition);
        lp_id a[]={b.symbol,spelling,b.token}, d[]={b.symbol,definition,b.label};
        if (!head_read(st->fw,a,3) || !head_read(st->fw,d,3)) {
            out.reason="abstained: operation outside permitted evidence"; goto done;
        }
        lp_idmap_put(claims,&b.spelling,NULL);
        lp_idmap_put(claims,&b.name,NULL);
        if (req->receipt_out) {
            char op[33],token[33],name[33];
            lp_id_hex(&b.symbol,op); lp_id_hex(&b.spelling,token); lp_id_hex(&b.name,name);
            fprintf(req->receipt_out,"{\"event\":\"operation\",\"ordinal\":%d,\"symbol\":\"%s\",\"spelling\":\"%s\",\"definition\":\"%s\",\"a\":%d,\"b\":%d}\n",
                i,op,token,name,node->a,node->b);
        }
    }
    size_t count=lp_idmap_count(claims);
    const lp_id *ids=lp_idmap_keys(claims);
    double confidence=1.0;
    for (size_t start=0;start<count;) {
        size_t len=count-start;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        if (!require_probes(st,1)) { out.reason="truncated: operation evidence incomplete"; goto done; }
        lp_rating *ratings=lp_alloc(len*sizeof *ratings);
        uint8_t *has=lp_alloc(len);
        standings_of_ids(st->pg,ids+start,(int)len,st->witness_scope,st->nwitness_scope,st->witness_scoped,ratings,NULL,has);
        st->trips++; st->work.db_probes++;
        for (size_t j=0;j<len;j++) {
            if (has[j]) st->work.rows_scanned++;
            if (!has[j] || !(ratings[j].rating>LP_GLICKO_RATING))
                out.reason="abstained: operation lacks affirmative testimony in scope";
            else confidence=lp_cond_series(confidence,lp_confidence(ratings+j,st->fw->k));
        }
        lp_free(ratings); lp_free(has);
        if (out.reason) goto done;
        start+=len;
    }
    char result[MATH_RESULT]={0};
    if (!(confidence>0) || !math_run(p,0,NULL,result)) {
        out.reason="abstained: exact operation has no supported result";
        if (req->receipt_out && p->error) {
            fputs("{\"event\":\"operation_error\",\"reason\":",req->receipt_out);
            lp_fput_json(req->receipt_out,p->error); fputs("}\n",req->receipt_out);
        }
        goto done;
    }
    out.prior_length=strlen(result);
    out.proposal=(Prop){.kind=P_COMPUTED,.occ=-1,.agree=1,.conf=confidence};
    if (!lp_text_id(st->c,result,out.prior_length,&out.proposal.id) || !(out.prior_answer=strdup(result))) {
        out.reason="abstained: computed value could not be represented"; goto done;
    }
    bit_union(st->pool,&out.proposal.by[CH_STRAND],&st->open);
    for (size_t j=0;j<count;j++) lp_push(&out.operation_claims,ids[j]);
done:
    lp_idmap_free(claims);
    lp_free(p);
    return out;
}
