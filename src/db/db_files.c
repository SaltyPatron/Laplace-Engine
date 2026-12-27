/* Concurrent whole-file publication. Each reader keeps its own node arena
 * through COMMIT. Only a connection with its private stage pair is leased.
 * The controller drains the group before crossing a source dependency. */
#include "db_internal.h"
#include <threads.h>

typedef struct { int active,peak; double begin,elapsed; } Interval;
struct FileLoaders {
    mtx_t mutex;
    cnd_t available;
    int count,idle;
    Loader **free;
    Interval phase[FILE_PHASE_COUNT];
    Loader pool[];
};

static void check_sync(int err){
    if(err!=thrd_success){fprintf(stderr,"file publication synchronization failed (%d)\n",err);exit(1);}
}

/* Time the union of occupied intervals. Summing worker seconds would
 * overstate wall time whenever two backends were making progress. */
static void measure(Interval *p,int entering){
    if(entering){
        if(!p->active++)p->begin=now();
        if(p->active>p->peak)p->peak=p->active;
    }else if(!--p->active)p->elapsed+=now()-p->begin;
}
void file_phase(FileLoaders *team,FilePhase phase,int entering){
    if(!team)return;
    check_sync(mtx_lock(&team->mutex));
    measure(&team->phase[phase],entering);
    check_sync(mtx_unlock(&team->mutex));
}

FileLoaders *file_loaders_begin(int readers){
    int count=readers<writer.ncopy?readers:writer.ncopy;
    if(!writer.direct_pending || !count){fputs("independent file stages unavailable\n",stderr);exit(1);}
    FileLoaders *team=calloc(1,sizeof *team+count*sizeof *team->pool);
    if(!team){perror("file writer group");exit(1);}
    team->free=calloc(count,sizeof *team->free);
    if(!team->free){perror("file writer slots");exit(1);}
    check_sync(mtx_init(&team->mutex,mtx_plain));
    check_sync(cnd_init(&team->available));
    team->count=team->idle=count;
    for(int i=0;i<count;i++){
        Loader *p=&team->pool[i];
        p->team=team;
        p->conninfo=writer.conninfo;
        p->copy=writer.copy+i;p->ncopy=1;
        p->entity=writer.entity+i;p->path=writer.path+i;
        p->direct_pending=1;p->window_index=writer.window_index;
        memcpy(p->pending,writer.pending,sizeof p->pending);
        memcpy(p->pending_part,writer.pending_part,sizeof p->pending_part);
        p->known=lp_idmap_sized(sizeof(Published));
        p->known_budget=writer.known_budget/(unsigned)count;
        team->free[count-i-1]=p;
    }
    return team;
}

int load_reader_file(FileLoaders *team,File *file,LoadStats *delta){
    Fold fold={.series=lp_strmap_sized(sizeof(Series))};
    fold_events(&fold,file,1);
    check_sync(mtx_lock(&team->mutex));
    if(!team->idle){
        measure(&team->phase[FILE_WAIT],1);
        do check_sync(cnd_wait(&team->available,&team->mutex));while(!team->idle);
        measure(&team->phase[FILE_WAIT],0);
    }
    Loader *pool=team->free[--team->idle];
    check_sync(mtx_unlock(&team->mutex));
    int status=db_write_file(pool,&fold,file,delta);
    lp_strmap_free(fold.series);lp_vec_free(&fold.dirty);
    check_sync(mtx_lock(&team->mutex));
    team->free[team->idle++]=pool;
    check_sync(cnd_signal(&team->available));
    check_sync(mtx_unlock(&team->mutex));
    return status;
}

/* Called by the journal owner after the file's last structural commit. */
void load_collect_file(LoadStats *total,const LoadStats *d){
    total->checked+=d->checked;total->found+=d->found;
    total->rounds+=d->rounds;total->cached+=d->cached;
    total->presence_calls+=d->presence_calls;
    total->mask_probes+=d->mask_probes;total->mask_hits+=d->mask_hits;
    total->known+=d->known;total->new_nodes+=d->new_nodes;
    total->ent_rows+=d->ent_rows;total->phy_rows+=d->phy_rows;
    total->staged+=d->staged;total->publish_waves+=d->publish_waves;
    total->merge_calls+=d->merge_calls;
    if(d->max_merge_rows>total->max_merge_rows)total->max_merge_rows=d->max_merge_rows;
    if(d->max_merge_bytes>total->max_merge_bytes)total->max_merge_bytes=d->max_merge_bytes;
    total->inline_files++;
}

void file_loaders_end(FileLoaders *team,LoadStats *total){
    if(team->idle!=team->count){fputs("file publication still active\n",stderr);exit(1);}
    for(int i=0;i<team->count;i++){
        Loader *p=team->pool+i;
        for(size_t b=0;b<sizeof p->pending_bucket_rows/sizeof *p->pending_bucket_rows;b++)
            writer.pending_bucket_rows[b]+=p->pending_bucket_rows[b];
        writer.series_changed|=p->series_changed;
        if(p->touched_partitions.n)lp_db_collect_indexes(&p->touched_partitions);
        lp_vec_free(&p->touched_partitions);
        lp_idmap_free(p->known);
    }
    Interval *ph=team->phase;
    total->t_pool_wait+=ph[FILE_WAIT].elapsed;
    total->t_dedup+=ph[FILE_DEDUP].elapsed;
    total->t_prepare+=ph[FILE_PREPARE].elapsed;
    total->t_sem+=ph[FILE_OBSERVE].elapsed;
    total->t_copy+=ph[FILE_PERSIST].elapsed;
    total->t_transfer+=ph[FILE_TRANSFER].elapsed;
    total->t_publish+=ph[FILE_MERGE].elapsed;
    unsigned peak=ph[FILE_MERGE].peak;
    if(peak>total->publish_lanes)total->publish_lanes=peak;
    if(peak>total->file_merge_peak)total->file_merge_peak=peak;
    if(peak)lp_db_drain_hot_gin(total);
    cnd_destroy(&team->available);
    mtx_destroy(&team->mutex);
    free(team->free);free(team);
}
