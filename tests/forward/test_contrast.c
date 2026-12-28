#include "forward/test_common.h"
#include "forward/contrast.h"

static lp_id point(unsigned cp){
    lp_id id;
    lp_id_codepoint(cp,&id);
    return id;
}

typedef struct { const LpObservation *rows; Ids path; } Collected;
static void collect_span(void *ctx, size_t row, size_t first, size_t end){
    Collected *c=ctx;
    assert(first<end && end<=c->rows[row].n);
    for(size_t i=first;i<end;i++) lp_push(&c->path,c->rows[row].path[i]);
}

/* Exhaustively check the logic against all Boolean functions of three
 * inputs. Units exercise the operator only. Live evidence is checked separately. */
void test_contrast(void){
    lp_id path[8][5];
    LpObservation o[9];
    for(unsigned i=0;i<8;i++){
        for(unsigned j=0;j<3;j++) path[i][2*j]=point('0'+((i>>j)&1u));
        path[i][1]=point(0x2605); path[i][3]=point(0x2606);
        o[i]=(LpObservation){path[i],5,LP_ABSENT};
    }
    for(unsigned truth=0;truth<256;truth++){
        for(unsigned i=0;i<8;i++) o[i].evidence=(truth & (1u<<i))?LP_POSITIVE:LP_NEGATIVE;
        LpContrast r=lp_contrast(o,8);
        assert(r.complete && r.n==3 && r.observed==8 && r.combinations==8);
        /* For every outcome verify sufficiency, and a falsifying control
         * for dropping each retained condition, even on disjunctive grids. */
        for(size_t row=0;row<8;row++){
            size_t controls[3];
            assert(lp_contrast_reason(&r,o,8,row,controls));
            size_t mask=0;
            for(size_t j=0;j<3;j++) if(controls[j]!=SIZE_MAX) mask|=1u<<j;
            for(size_t i=0;i<8;i++) if(((i^row)&mask)==0) assert(o[i].evidence==o[row].evidence);
            for(size_t j=0;j<3;j++) if(controls[j]!=SIZE_MAX){
                assert(((controls[j]^row)&mask)==(1u<<j));
                assert(o[controls[j]].evidence!=o[row].evidence);
            }
        }
        unsigned required=0;
        if(!truth) assert(!r.wins && r.success==SIZE_MAX);
        else for(unsigned j=0;j<3;j++){
            const LpFactor *f=r.factors+j;
            bool need=true, enough=true;
            for(unsigned i=0;i<8;i++){
                bool same=((i^r.success)&(1u<<j))==0, wins=(truth&(1u<<i))!=0;
                if(wins && !same) need=false;
                if(!wins && same) enough=false;
            }
            assert((f->alternative==SIZE_MAX)==need && f->sufficient==enough);
            if(need){
                assert(f->control==(r.success^(1u<<j)));
                required|=1u<<j;
            }
        }
        bool joint=required!=0;
        for(unsigned i=0;i<8;i++)
            if(!((i^r.success)&required) && !(truth&(1u<<i))) joint=false;
        assert(r.jointly_sufficient==joint && !r.missing);
        lp_contrast_free(&r);
    }
    /* With only the baseline and one change at a time, the unknown
     * combination of the least explored alternatives is the first probe. */
    LpObservation single[]={o[0],o[1],o[2],o[4]};
    for(size_t i=0;i<4;i++) single[i].evidence=LP_NEGATIVE;
    LpContrast sparse=lp_contrast(single,4);
    assert(sparse.missing && sparse.n==3 && sparse.observed==4);
    for(size_t j=0;j<3;j++){
        const LpFactor *f=&sparse.factors[j];
        assert(sparse.missing[j]!=f->rows[0].value);
        assert(f->support[sparse.missing[j]].negative==1);
    }
    lp_contrast_free(&sparse);
    single[0].evidence=LP_SCORED;
    sparse=lp_contrast(single,4);
    assert(sparse.scored==1 && !sparse.conflicts && !sparse.missing && !sparse.complete);
    lp_contrast_free(&sparse);

    o[8]=o[0];
    LpContrast r=lp_contrast(o,9);
    assert(r.complete && r.observed==8 && r.wins==8);
    lp_contrast_free(&r);
    o[8].evidence=LP_NEGATIVE;
    r=lp_contrast(o,9);
    assert(!r.complete && r.conflicts==1 && !r.missing);
    assert(!lp_contrast_propose(&r,o,9,collect_span,NULL));
    lp_contrast_free(&r);
    o[0].evidence=LP_ABSENT;
    r=lp_contrast(o,8);
    assert(!r.complete && r.observed==7 && r.combinations==8);
    for(size_t j=0;j<3;j++) assert(r.missing && r.missing[j]==r.factors[j].rows[0].value);
    lp_contrast_free(&r);
    r=lp_contrast(o+1,7);
    assert(!r.complete && r.observed==7 && r.combinations==8);
    assert(r.missing);
    for(size_t i=0;i<7;i++){
        size_t j=0;
        while(j<3 && r.factors[j].rows[i].value==r.missing[j]) j++;
        assert(j<3);
    }
    lp_contrast_free(&r);

    /* A leading insertion and a three-valued substitution around an
     * invariant. A high enough product needs the insertion, but the
     * insertion alone is insufficient. */
    lp_id seq[6][3];
    for(unsigned i=0;i<6;i++){
        unsigned x=i/3, y=1+i%3;
        seq[i][0]=point(0x2605);
        seq[i][1]=point(0x2192);
        seq[i][2]=point('0'+y);
        o[i]=(LpObservation){seq[i]+1-x,2+x,x*y>=2?LP_POSITIVE:LP_NEGATIVE};
    }
    r=lp_contrast(o,6);
    assert(r.complete && r.n==2 && r.wins==2);
    assert(r.factors[0].levels==2 && r.factors[0].alternative==SIZE_MAX && !r.factors[0].sufficient);
    assert(r.factors[1].levels==3 && r.factors[1].alternative!=SIZE_MAX);
    assert(!lp_contrast_propose(&r,o,6,collect_span,NULL));
    lp_contrast_free(&r);
    for(size_t skip=0;skip<6;skip++){
        LpObservation known[5];
        size_t n=0;
        for(size_t i=0;i<6;i++) if(i!=skip) known[n++]=o[i];
        r=lp_contrast(known,n);
        Collected c={.rows=known};
        assert(!r.complete && r.missing && r.observed==5);
        assert(lp_contrast_propose(&r,known,n,collect_span,&c));
        assert(c.path.n==o[skip].n && !memcmp(c.path.v,o[skip].path,c.path.n*sizeof(lp_id)));
        lp_vec_free(&c.path);
        lp_contrast_free(&r);
    }
    r=lp_contrast(o,1);
    assert(!r.n && r.observed==1 && !r.wins);
    lp_contrast_free(&r);

    /* Two long, confounded paths cannot stand in for the entire product. */
    lp_id a[160], b[160];
    for(unsigned i=0;i<160;i++){
        a[i]=point(i%2?0x400+i:'A');
        b[i]=point(i%2?0x400+i:'B');
    }
    o[0]=(LpObservation){a,160,LP_NEGATIVE};
    o[1]=(LpObservation){b,160,LP_POSITIVE};
    r=lp_contrast(o,2);
    assert(r.n==80 && r.overflow && !r.complete && r.missing);
    lp_contrast_free(&r);
}
