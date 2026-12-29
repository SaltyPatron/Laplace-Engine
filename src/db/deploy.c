/* A database as a Laplace database: deployed, indexed, and looked at. The SQL is Laplace-postgres's; the engine runs
 * it, so there is one way to stand a database up and one place that says what it holds.
 *
 *   laplace deploy [-d conninfo]     the database if it is not there, extensions, content schema, semantics, its tier 0
 *   laplace index  [-d conninfo]     the indexes again, after one was dropped
 *   laplace status [-d conninfo]     what it holds */
#include "engine.h"
#include "chess_cache.h"
#include <errno.h>
#include <locale.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *conn_arg(int argc, char **argv){
    const char *c = laplace_db();
    for (int a = 1; a + 1 < argc; a++) if (!strcmp(argv[a], "-d")) c = argv[a + 1];
    return c;
}
static void timed_ok(double t, const char *what){
    printf("  %-52s %9.1f ms\n", what, (now() - t) * 1000);
    fflush(stdout);
}
static int run_sql(PGconn *pg, LpSqlId id, Args *a, const char *what){
    double t = now(); char err[512];
    int ok = db_exec_contract_try(pg, id, a, err, sizeof err) == 0;
    if (!ok) fprintf(stderr, "%s: %s\n", what, err); else timed_ok(t, what);
    return ok;
}
static PGresult *status_query(PGconn *pg, LpSqlId id){
    char err[512]; PGresult *r = db_call_try(pg, id, NULL, err, sizeof err);
    if (!r) {
        fprintf(stderr, "laplace status: %s\n", err);
        return NULL;
    }
    return r;
}
static char *dup_text_col(const PGresult *r, int col){
    return (PQntuples(r) && !PQgetisnull(r, 0, col)) ? strdup(col_str(r, 0, col)) : NULL;
}

/* The database the connection string names, made if the server does not have it: asked of the server's own
 * database, "postgres", by the same role over the same connection. */
static void database_made(const char *conninfo){
    char first[512] = "", admin_err[512] = "", db[256] = "";
    PGconn *pg = db_try_err(conninfo, first, sizeof first);
    if (pg) { PQfinish(pg); return; }
    pg = db_connect_admin(conninfo, "postgres", db, sizeof db, admin_err, sizeof admin_err);
    if (!pg) {
        if (!db[0] && strstr(admin_err, "names no database")) return;
        if (!db[0]) { fprintf(stderr, "%s\n", admin_err); exit(1); }
        fprintf(stderr, "cannot connect to %s: %scannot connect to postgres either: %s", db, first, admin_err);
        exit(1);
    }
    {   /* Only a database the server does not have is made: any other refusal (authentication, pg_hba, CONNECT
         * privilege, server down) is reported as it is. */
        Args a = {0}; arg_text(&a, db); char cerr[512];
        PGresult *r = db_call_try(pg, LP_SQL_DB_EXISTS, &a, cerr, sizeof cerr); args_free(&a);
        if (!r) { fprintf(stderr, "cannot check database %s: %s\n", db, cerr); PQfinish(pg); exit(1); }
        int exists = PQntuples(r) == 1; PQclear(r);
        if (exists) { fprintf(stderr, "cannot connect to %s, which exists: %s", db, first); PQfinish(pg); exit(1); }
    }
    printf("laplace deploy   the server has no database %s: making it\n", db);
    { double t = now(); if (db_ddl_create_db(pg, db) != 0) exit(1); timed_ok(t, "the database"); }
    PQfinish(pg);
}
/* Used only when --recreate is explicitly passed and persistent storage table DDL is incompatible with in-place
 * laplace.reconcile.sql update: ends active sessions, drops the database, and recreates it over the same role. */
static void database_dropped(const char *conninfo){
    char admin_err[512] = "", db[256] = "";
    PGconn *pg = db_connect_admin(conninfo, "postgres", db, sizeof db, admin_err, sizeof admin_err);
    if (!pg) {
        if (!db[0] && strstr(admin_err, "names no database"))
            fputs("laplace deploy: the connection string names no database to make again\n", stderr);
        else if (!db[0])
            fprintf(stderr, "%s\n", admin_err);
        else
            fprintf(stderr, "cannot connect to postgres to make %s again: %s", db, admin_err);
        exit(1);
    }
    { double t = now(); if (db_ddl_drop_db(pg, db) != 0) exit(1); timed_ok(t, "the database, dropped"); }
    PQfinish(pg);
}
static int valid_version_token(const char *s){
    if(!s || !*s || strlen(s)>64) return 0;
    for(const char *p=s; *p; p++){
        if(*p=='/' || *p=='\\' || *p==':' || (*p=='.' && p[1]=='.')) return 0;
    }
    return 1;
}
static int prepare_laplace_transition(PGconn *pg, const char *installed, const char *avail, char *transition_path, size_t cap){
    transition_path[0]='\0';
    if(!valid_version_token(installed) || !valid_version_token(avail)) return 0;
    char cerr[512];
    PGresult *d=db_call_try(pg,LP_SQL_EXT_CONTROL_DIR,NULL,cerr,sizeof cerr);
    if(!d || PQntuples(d)!=1 || PQgetisnull(d,0,0)){ if(d) PQclear(d); return 0; }
    char dir[1024]; snprintf(dir,sizeof dir,"%s",col_str(d,0,0));
    PQclear(d);
    if(!*dir) return 0;
    char rec_path[1200];
    snprintf(rec_path,sizeof rec_path,"%s/laplace.reconcile.sql",dir);
    FILE *rf=fopen(rec_path,"rb");
    if(!rf) return 0;
    if(fseek(rf,0,SEEK_END)!=0){ fclose(rf); return 0; }
    long rlen=ftell(rf);
    if(rlen<=0 || rlen>16*1024*1024 || fseek(rf,0,SEEK_SET)!=0){ fclose(rf); return 0; }
    char *buf=malloc((size_t)rlen+1);
    if(!buf){ fclose(rf); return 0; }
    size_t got=fread(buf,1,(size_t)rlen,rf); fclose(rf);
    if(got!=(size_t)rlen){ free(buf); return 0; }
    buf[got]='\0';
    const char *tag=strstr(buf,"laplace-storage:");
    char stamp[64]="";
    if(tag){
        size_t i=0;
        const char *p=tag+strlen("laplace-storage:");
        while(i<sizeof(stamp)-1 && ((p[i]>='0'&&p[i]<='9')||(p[i]>='a'&&p[i]<='f')||(p[i]>='A'&&p[i]<='F'))){
            stamp[i]=p[i]; i++;
        }
        stamp[i]='\0';
        if(i>0){
            char full[80]; snprintf(full,sizeof full,"laplace-storage:%s",stamp);
            Args a={0}; arg_text(&a,full);
            PGresult *sc=db_call_try(pg,LP_SQL_EXT_STORAGE_COMPAT,&a,cerr,sizeof cerr);
            args_free(&a);
            int compat=sc && PQntuples(sc)==1 && !PQgetisnull(sc,0,0) && col_bool(sc,0,0);
            if(sc) PQclear(sc);
            if(!compat){ free(buf); return 0; }
        }
    }
    if(!*stamp){ free(buf); return 0; }
    if(snprintf(transition_path,cap,"%s/laplace--%s--%s.sql",dir,installed,avail)>=(int)cap){
        transition_path[0]='\0'; free(buf); return 0;
    }
    FILE *tf=fopen(transition_path,"wb");
    if(!tf){ transition_path[0]='\0'; free(buf); return 0; }
    size_t wrote=fwrite(buf,1,got,tf); fclose(tf); free(buf);
    if(wrote!=got){ remove(transition_path); transition_path[0]='\0'; return 0; }
    return 1;
}
/* A modular release owns its route image beside T0. A source-tree tool
 * without a packaged image must leave the extension's default in place. */
static int route_file(char path[4096]){
    const char *file=lp_perfcache_beside_tier0(NULL,".routes",path,4096);
    if(!file || file!=path || !*path || strlen(path)>=4095)return -1;
    FILE *in=fopen(path,"rb");
    if(in){fclose(in);return 1;}
    if(errno!=ENOENT || *os_config()->release){
        fprintf(stderr,"laplace: missing or unreadable release route image %s\n",path);
        return -1;
    }
    fprintf(stderr,"laplace: no client route image at %s, server binding retained\n",path);
    return 0;
}

static int routes_match(PGconn *pg,const char *file,int local,FILE *report){
    const lp_perfcache *image=lp_perfcache_map(file);
    if(!image || strcmp(image->module,"pull-routes-v2") ||
       !lp_perfcache_bound(image,lp_tier0_map(NULL))){
        fprintf(stderr,"laplace: invalid or stale route image %s\n",file);
        return 0;
    }
    uint8_t fp[32];
    char hex[65],err[512]={0};
    lp_perfcache_fingerprint(image,fp);
    lp_hex(fp,sizeof fp,hex);
    PGresult *r=db_call_try(pg,LP_SQL_ROUTE_IMAGE,NULL,err,sizeof err);
    int valid=r && PQntuples(r)==1 && !PQgetisnull(r,0,0) && !PQgetisnull(r,0,1);
    int ok=valid && (!local || !strcmp(file,col_str(r,0,0))) && !strcmp(hex,col_str(r,0,1));
    if(valid)fprintf(report,"routes     %s\n           %s\n           %s\n",col_str(r,0,0),
                    col_str(r,0,1),ok?"the same as this engine's":"DIFFERS from the Engine release");
    if(!ok)fprintf(stderr,"laplace: server routes mismatch for %s, expected %s (%s)\n",
                   file,hex,*err?err:"check cache paths and firmware");
    PQclear(r);
    return ok;
}

int cmd_deploy(int argc, char **argv){
    int configure_cache=0,prepare_only=0,recreate=0;const char *schema=NULL;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"-d") && i+1<argc){i++;continue;}
        if(!strcmp(argv[i],"--schema") && i+1<argc){schema=argv[++i];continue;}
        if(!strcmp(argv[i],"--configure-server-cache")){configure_cache=1;continue;}
        if(!strcmp(argv[i],"--prepare")){prepare_only=1;continue;}
        if(!strcmp(argv[i],"--recreate")){recreate=1;continue;}
        fputs("usage: laplace deploy [-d conninfo] [--schema name] [--configure-server-cache | --prepare] [--recreate]\n",stderr);return 2;
    }
    if(prepare_only && configure_cache){
        fputs("--prepare preserves server cache bindings; it cannot configure them\n",stderr);return 2;
    }
    if(recreate){
        char first[512] = "";
        PGconn *chk = db_try_err(conn_arg(argc, argv), first, sizeof first);
        if (chk) {
            PQfinish(chk);
            printf("laplace deploy   making database again (--recreate)\n");
            fflush(stdout);
            database_dropped(conn_arg(argc, argv));
        }
        recreate = 0;
    }
    database_made(conn_arg(argc, argv));
    PGconn *pg = db_connect(conn_arg(argc, argv)); tier0_open(NULL);
    printf("laplace deploy   %s\n", PQdb(pg));
    if(schema){
        char cerr[512];
        PGresult *r=db_call_try(pg,LP_SQL_EXT_INSTALLED_INFO,NULL,cerr,sizeof cerr);
        if(!r){fprintf(stderr,"extension namespace: %s\n",cerr);PQfinish(pg);return 1;}
        if(!PQgetisnull(r,0,0) && strcmp(col_str(r,0,0),schema)){
            fprintf(stderr,"laplace is installed in schema %s; --schema does not move an existing installation\n",col_str(r,0,0));
            PQclear(r);PQfinish(pg);return 1;
        }
        if(!*schema || strlen(schema)>(size_t)col_i32(r,0,1)){
            fputs("extension namespace exceeds PostgreSQL's identifier length or is empty\n",stderr);PQclear(r);PQfinish(pg);return 2;
        }
        PQclear(r);
        double t=now();
        if(db_ddl_create_schema(pg,schema)!=0){PQfinish(pg);return 1;}
        timed_ok(t,"Native namespace");
    }
    { double t=now(); if(db_ddl_create_postgis(pg)!=0){PQfinish(pg);return 1;} timed_ok(t,"extension postgis"); }
    /* Reading a server-local file may be forbidden to a remote role. Make
     * that distinction before opening the publication transaction. The host
     * installer must always be able to identify its intended generation. */
    char module[1024]="";
    {
        char cerr[512]="";
        PGresult *m=db_call_try(pg,LP_SQL_EXT_MODULE_PATH,NULL,cerr,sizeof cerr);
        if (m && PQntuples(m)==1 && !PQgetisnull(m,0,0)) {
            if (PQgetlength(m,0,0)>=(int)sizeof module) {
                fputs("extension module path exceeds deployment buffer\n",stderr);
                PQclear(m);PQfinish(pg);return 1;
            }
            snprintf(module,sizeof module,"%s",col_str(m,0,0));
        }
        PQclear(m);
        if (!*module) {
            fprintf(stderr,"laplace deploy: unable to identify the server module (%s)\n",
                    *cerr?cerr:"missing module_pathname");
            if (configure_cache) { PQfinish(pg);return 1; }
            fputs("Verifying catalog consistency only. Server module identity is unverified.\n",stderr);
        }
    }
    /* An error closes the connection and rolls back the entire change. */
    if (!run_sql(pg,LP_SQL_TX_BEGIN,NULL,"extension deployment")) {PQfinish(pg);return 1;}
    { double t=now(); if(db_ddl_create_laplace(pg,schema?schema:"public")!=0){PQfinish(pg);return 1;} timed_ok(t,"extension laplace"); }
    {   /* Reconcile replaceable API/operation objects in place when storage DDL matches; recreate only with --recreate. */
        char cerr[512];
        PGresult *v = db_call_try(pg, LP_SQL_EXT_VERSIONS, NULL, cerr, sizeof cerr);
        if (!v || PQntuples(v) != 1) { fprintf(stderr, "laplace extension version: %s\n", v ? "not found" : cerr); PQclear(v); PQfinish(pg); return 1; }
        if (strcmp(col_str(v, 0, 0), col_str(v, 0, 1))) {
            char installed[128], avail[128];
            snprintf(installed,sizeof installed,"%s",col_str(v,0,0));
            snprintf(avail,sizeof avail,"%s",col_str(v,0,1));
            PQclear(v);
            int can_update=0;
            PGresult *up=db_call_try(pg,LP_SQL_EXT_UPDATE_PATH,NULL,cerr,sizeof cerr);
            if(up && PQntuples(up)==1 && !PQgetisnull(up,0,0) && col_i32(up,0,0)>0) can_update=1;
            if(up) PQclear(up);
            char transition_path[1400]="";
            if(!can_update) can_update=prepare_laplace_transition(pg,installed,avail,transition_path,sizeof transition_path);
            if(can_update){
                double t=now();
                int rc=db_ddl_update_laplace(pg,avail);
                if(transition_path[0]) remove(transition_path);
                if(rc!=0){ PQfinish(pg); return 1; }
                timed_ok(t,"extension laplace updated in place");
            }else if(recreate){
                printf("laplace deploy   %s holds laplace %s and the installed extension is %s: making it again (--recreate)\n",
                       PQdb(pg), installed, avail);
                PQfinish(pg); fflush(stdout);
                database_dropped(conn_arg(argc, argv));
                return cmd_deploy(argc, argv);
            }else{
                fprintf(stderr, "laplace deploy: %s carries incompatible storage schema %s (installed extension is %s); run deploy drop or --recreate to recreate deliberately\n",
                        PQdb(pg), installed, avail);
                PQfinish(pg);
                return 1;
            }
        } else {
            char installed[128];
            snprintf(installed, sizeof installed, "%s", col_str(v, 0, 0));
            PQclear(v);
            Args a = {0}; arg_text(&a, "laplace-storage:__check__");
            PGresult *sc = db_call_try(pg, LP_SQL_EXT_STORAGE_COMPAT, &a, cerr, sizeof cerr);
            args_free(&a);
            int compat = sc && PQntuples(sc) == 1 && !PQgetisnull(sc, 0, 0) && col_bool(sc, 0, 0);
            if (sc) PQclear(sc);
            if (!compat) {
                fprintf(stderr, "laplace deploy: %s carries incompatible storage schema (%s); run deploy --recreate to recreate deliberately\n",
                        PQdb(pg), installed);
                PQfinish(pg);
                return 1;
            }
        }
    }
    if (*module) {
        double t=now();
        if (db_ddl_install_restore_bindings(pg,module)!=0) {PQfinish(pg);return 1;}
        timed_ok(t,"the installed module generation");
    }
    if (!run_sql(pg, LP_SQL_RESTORE_FUNCTION_BINDINGS, NULL, "matching Native implementation bindings")) { PQfinish(pg); return 1; }
    if (!run_sql(pg, LP_SQL_SCHEMA_INDEXES, NULL, "every index, made where one is missing")) { PQfinish(pg); return 1; }
    {
        Args a={0}; arg_text(&a,module);
        char cerr[512]="";
        PGresult *r=db_call_try(pg,LP_SQL_EXT_ACTIVE_BINDINGS,&a,cerr,sizeof cerr);
        args_free(&a);
        if (!r || PQntuples(r)!=1 || PQgetisnull(r,0,3) || !col_bool(r,0,3)) {
            fprintf(stderr,"laplace deploy: extension version or C bindings disagree with the requested installation (%s)\n",
                    r?"catalog mismatch":cerr);
            PQclear(r);PQfinish(pg);return 1;
        }
        printf("  verified laplace %s, %s, %lld C functions\n",col_str(r,0,0),col_str(r,0,1),(long long)col_i64(r,0,2));
        PQclear(r);
    }
    /* Only a host installer may select server-local cache paths. A remote
     * extension install/upgrade preserves the server's existing configuration. */
    if(configure_cache){
        char routes[4096];
        int have_routes=route_file(routes);
        if(have_routes<0){PQfinish(pg);return 1;}
        const char *names[]={"laplace.tier0","laplace.flags","laplace.highway","laplace.chess","laplace.routes"};
        const char *paths[]={lp_tier0_path(),lp_flags_path(),lp_highway_path(),chess_cache_path(),routes};
        size_t count=sizeof names/sizeof *names;
        if(!have_routes)count--;
        for(size_t i=0;i<count;i++){
            double t=now();
            if(db_ddl_alter_db_setting(pg,PQdb(pg),names[i],paths[i],1)!=0){PQfinish(pg);return 1;}
            if(have_routes){
                /* Use the new paths now as well. A bad image or a denied
                 * server file read must roll back the whole deployment. */
                Args a={0};arg_text(&a,names[i]);arg_text(&a,paths[i]);
                char err[512]={0};
                PGresult *set=db_call_try(pg,LP_SQL_SET_CONFIG_LOCAL,&a,err,sizeof err);
                args_free(&a);
                if(!set){fprintf(stderr,"%s: %s\n",names[i],err);PQfinish(pg);return 1;}
                PQclear(set);
            }
            timed_ok(t,names[i]);
        }
        if(have_routes && !routes_match(pg,routes,1,stdout)){PQfinish(pg);return 1;}
    }
    if(!run_sql(pg,LP_SQL_TX_COMMIT,NULL,"publish verified extension")){PQfinish(pg);return 1;}
    PQfinish(pg);
    if(prepare_only){
        puts("Database schema prepared; runtime activation and compatibility readback remain required.");
        return 0;
    }
    return cmd_status(argc, argv);
}

int cmd_index(int argc, char **argv){
    PGconn *pg = db_connect(conn_arg(argc, argv));
    printf("laplace index   %s\n", PQdb(pg));
    int ok = run_sql(pg,LP_SQL_SCHEMA_INDEXES,NULL,"every index, made where one is missing") &&
        run_sql(pg,LP_SQL_ANALYZE_SUBSTRATE,NULL,"Native statistics");
    PQfinish(pg); return !ok;
}

int lp_query_joins(PGconn *,FILE *,int,char **);
int lp_query_status(PGconn *leased,FILE *report,int argc,char **argv){
    if(leased && argc==2 && !strcmp(argv[1],"--joins"))return lp_query_joins(leased,report,argc,argv);
    int compatible=1;
    PGconn *pg=leased?leased:db_connect(conn_arg(argc, argv)); if(!leased)setlocale(LC_NUMERIC, "en_US.UTF-8");
    PGresult *meta = status_query(pg, LP_SQL_STATUS_META);
    if(!meta){if(!leased)PQfinish(pg);return 1;}
    char *ver = dup_text_col(meta, 0), *isa = dup_text_col(meta, 1),
         *t0 = dup_text_col(meta, 2), *fp = dup_text_col(meta, 3),
         *size = dup_text_col(meta, 4), *srv = dup_text_col(meta, 5),
         *hw = dup_text_col(meta, 6), *hfp = dup_text_col(meta, 7),
         *ch = dup_text_col(meta, 8), *cfp = dup_text_col(meta, 9);
    PQclear(meta);
    fprintf(report,"\ndatabase   %s, %s\nserver     %s\nextension  laplace %s; %s\n", PQdb(pg), size ? size : "?", srv ? srv : "?", ver ? ver : "(not installed)", isa ? isa : "");
    fprintf(report,"tier 0     %s\n           %s\n", t0 && *t0 ? t0 : "(the extension's default)", fp ? fp : "(fingerprint unavailable)");
    const lp_tier0_record *mine = lp_tier0_map(NULL);
    if (mine && !T0) T0 = mine;   /* the process's tier 0: the chess cache below is bound to it, never to none */
    if (mine && fp) { uint8_t h[32]; char hex[65]; lp_tier0_fingerprint(mine, h); lp_hex(h, 32, hex);
                      int differs=strcmp(hex,fp);compatible&=!differs;
                      fprintf(report,"           %s\n", differs ? "DIFFERS from this engine's tier 0: the two would give the same content different coordinates" : "the same as this engine's"); }
    else {fputs("laplace status: client or database Tier-0 cache is unavailable\n",stderr);compatible=0;}
    { const lp_highway *h = lp_highway_map(NULL);
      fprintf(report,"highway    %s\n           %s\n", hw && *hw ? hw : "(the extension's default)", hfp ? hfp : "(not generated: laplace highway)");
      if (h && hfp) { uint8_t b[32]; char hex[65]; lp_highway_fingerprint(h, b); lp_hex(b, 32, hex);
                      int differs=strcmp(hex,hfp);compatible&=!differs;
                      fprintf(report,"           %s\n", differs ? "DIFFERS from this engine's highway: the two would give a type different slots" : "the same as this engine's"); }
      free(hw); free(hfp); }
    { const lp_perfcache *c = T0 ? chess_cache() : NULL;   /* without a tier 0 there is nothing to bind it to */
      fprintf(report,"chess      %s\n           %s\n", ch && *ch ? ch : "(the extension's default)", cfp ? cfp : "(not generated: laplace chess)");
      if (c && cfp) { uint8_t b[32]; char hex[65]; lp_perfcache_fingerprint(c, b); lp_hex(b, 32, hex);
                      int differs=strcmp(hex,cfp);compatible&=!differs;
                      fprintf(report,"           %s\n", differs ? "DIFFERS from this engine's chess perf-cache: the two hold other positions or another vocabulary" : "the same as this engine's"); }
      free(ch); free(cfp); }

    {
        char routes[4096];
        int have_routes=route_file(routes);
        if(have_routes<0 || (have_routes && !routes_match(pg,routes,0,report)))compatible=0;
    }
    /* the tier is a column, not a partition: counted from a 1% sample of the rows, the size from the partitions */
    PGresult *r = status_query(pg, LP_SQL_STATUS_TIER_SAMPLE);
    if(!r){compatible=0;goto cleanup;}
    fprintf(report,"\nentities, by tier (from a 1%% sample)\n");
    for (int i = 0; i < PQntuples(r); i++) fprintf(report,"  tier %-3d %'16lld\n", (int)col_i16(r, i, 0), (long long)col_i64(r, i, 1));
    PQclear(r);
    r = status_query(pg, LP_SQL_STATUS_ENTITY_PHYSICALITY);
    if(!r){compatible=0;goto cleanup;}
    if (PQntuples(r)) {
        if(PQgetisnull(r,0,0) || col_i64(r,0,0)<0) fprintf(report,"  entities and paths %14s   %s\n","not counted yet",col_str(r,0,1));
        else fprintf(report,"  entities and paths %'14lld rows   %s\n",(long long)col_i64(r,0,0),col_str(r,0,1));
    }
    PQclear(r);
    /* the witnesses (each a source's trunk) and the standings, the partitions of a table summed: a partition the planner
     * has not counted yet (reltuples -1) makes the sum not counted */
    r = status_query(pg, LP_SQL_STATUS_PARTITIONS);
    if(!r){compatible=0;goto cleanup;}
    fprintf(report,"\nsemantics\n");
    for (int i = 0; i < PQntuples(r); i++) {
        int64_t rows = col_i64(r, i, 1);
        if (rows < 0) fprintf(report,"  %-24s %16s   %s\n", col_str(r, i, 0), "not counted yet", col_str(r, i, 2));
        else fprintf(report,"  %-24s %'16lld   %s\n", col_str(r, i, 0), (long long)rows, col_str(r, i, 2));
    }
    PQclear(r);
    r = status_query(pg, LP_SQL_STATUS_INDEXES);
    if(!r){compatible=0;goto cleanup;}
    if (PQntuples(r)) fprintf(report,"\nindexes    container (GIN) %lld, 4D (GiST) %lld, of %lld on entity and physicality\n",
        (long long)col_i64(r, 0, 0), (long long)col_i64(r, 0, 1), (long long)col_i64(r, 0, 2));
    PQclear(r);
cleanup:
    free(ver); free(isa); free(t0); free(fp); free(size); free(srv); if(!leased)PQfinish(pg);
    return !compatible;
}
int cmd_status(int argc,char **argv){return lp_query_status(NULL,stdout,argc,argv);}

/* laplace sources: the sources there are recipes for, in the order they go in, where each is, and whether it is in. */
int lp_query_sources(PGconn *leased,FILE *report,int argc,char **argv){
    if (argc == 2 && !strcmp(argv[1], "--catalog")) return recipes_catalog(laplace_recipes(), report, 1);
    PGconn *pg=leased?leased:db_connect(conn_arg(argc, argv)); if(!leased)tier0_open(NULL); lp_text *tx = lp_text_new(T0);
    Recipe *rec = NULL; int nrec = recipes_load(laplace_recipes(), &rec), n; Source *s = sources_loaded(&n);
    fprintf(report,"%-4s %-28s %-8s %-9s %s\n", "", "source", "recipes", "in", "kept at");
    /* a source is in when a witness is its trunk: [its record, its files' trunks], its record the source's name */
    lp_idmap *records = lp_idmap_new();
    PGresult *rows=db_call(pg,LP_SQL_WITNESS_TRUST_ALL,NULL);
    if(!rows){lp_idmap_free(records);lp_text_free(tx);if(!leased)PQfinish(pg);return 1;}
    Reader *rd=reader_new(pg);
    RegisteredWitness *registered=reader_witness_records(rd,rows);
    for (int j=0;j<PQntuples(rows);j++)
        if (registered[j].has_record) lp_idmap_put(records,&registered[j].record,NULL);
    lp_free(registered);
    PQclear(rows);
    reader_free(rd);
    for (int i = 0; i < n; i++) {
        int mine = 0, in = 0;
        for (int k = 0; k < nrec; k++) mine += rec[k].source == i;
        const char *called = source_called(&s[i]);
        if (called) { lp_id w = lp_text_decompose(tx, (const uint8_t *)called, strlen(called), NULL, NULL).id; in = lp_idmap_find(records, &w) >= 0; }
        char where[1200]; if (s[i].unset[0]) snprintf(where, sizeof where, "($%s is not set)", s[i].unset); else snprintf(where, sizeof where, "%s", s[i].found[0] ? s[i].found : "(not at any of its roots)");
        fprintf(report,"%-4d %-28s %-8d %-9s %s\n", i + 1, s[i].name, mine, in ? "yes" : "no", where);
        if (s[i].nafter) { fprintf(report,"     %-28s after", ""); for (int a = 0; a < s[i].nafter; a++) fprintf(report," %s", s[i].after[a]); fprintf(report,"\n"); }
    }
    lp_idmap_free(records); lp_text_free(tx); if(!leased)PQfinish(pg);
    return 0;
}
int cmd_sources(int argc,char **argv){return lp_query_sources(NULL,stdout,argc,argv);}
