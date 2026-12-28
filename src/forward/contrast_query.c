/* Read-only contrast over attested states, in text or native path order. */
#include "experiment.h"
#include <stdio.h>
#include <stdlib.h>

int cmd_contrast(int argc, char **argv){
    const char *db=laplace_db(), *relation=NULL, *object=NULL, *selector=NULL;
    int paths=0;
    const char *subject_ids=NULL;
    int a=opts(argc,argv,(const Opt[]){
        {"-d",'s',&db,0},{"--relation",'s',&relation,0},{"--object",'s',&object,0},
        {"--paths",'b',&paths,0},{"--subject-ids",'s',&subject_ids,0},
        {"--witness-ids",'s',&selector,0},{0}
    });
    if(a<argc && !strcmp(argv[a],"--")) a++;
    else if(a<argc && argv[a][0]=='-'){
        fprintf(stderr,"contrast: unknown or incomplete option %s\n",argv[a]);
        return 2;
    }
    int ns=0;
    lp_id *scope=selector?lp_parse_id_selection(selector,&ns):NULL;
    bool direct=!relation && !object;
    int nsubjects=0;
    lp_id *subjects=subject_ids?lp_parse_id_selection(subject_ids,&nsubjects):NULL;
    if(!scope || (subject_ids && !subjects) || (direct && !subjects && a==argc) ||
       (!direct && (!relation || !*relation || !object || !*object)) ||
       (a<argc && (paths || subject_ids))){
        fputs("usage: laplace contrast [-d DB] --witness-ids ID,... [--relation R --object O] [--paths] [--subject-ids ID,... | FILE...]\n",stderr);
        free(subjects); free(scope);
        return 2;
    }
    tier0_open(NULL);
    LpExperiment x={.tx=lp_text_new(T0),.paths=paths,.direct=direct};
    int rc=2;
    if(!direct && (!lp_text_id(x.tx,relation,strlen(relation),&x.rel) ||
                   !lp_text_id(x.tx,object,strlen(object),&x.obj))){
        fputs("contrast: invalid relation or object\n",stderr);
    }else{
        PGconn *pg=db_read(db);
        bool loaded=lp_experiment_load(&x,pg,scope,ns,subjects,
                     subjects?(size_t)nsubjects:(size_t)(argc-a),a<argc?argv+a:NULL);
        PQfinish(pg);
        if(!loaded) fputs("contrast: cannot reconstruct the requested states losslessly in this projection\n",stderr);
        else{
            LpContrast result=lp_contrast(x.rows.v,x.rows.n);
            lp_buf out={0};
            lp_experiment_json(&out,&x,&result,relation,object);
            lp_buf_byte(&out,'\n');
            rc=fwrite(out.b,1,out.n,stdout)==out.n && !ferror(stdout)?0:2;
            lp_buf_free(&out);
            lp_contrast_free(&result);
        }
    }
    lp_experiment_free(&x);
    free(subjects); free(scope);
    return rc;
}
