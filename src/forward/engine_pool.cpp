/* Only admission and release hold the queue lock. No connection, query,
 * callback or decomposer is shared across concurrent leases. A free slot
 * may serve any class. Pick the next nonempty class in cyclic order and
 * serve waiters FIFO inside it. */
#include "engine_pool.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

struct Waiter {
    Waiter *next = nullptr;
    LpLanePool *pool;
    LpLaneClass kind;
    int lane = -1;
};

struct LpLanePool {
    LpEnginePoolStatus status{};
    bool closing = false;
};

/* The process keeps one reserved NodeTable arena per simultaneous worker.
 * Different Engine handles own distinct connections, histories and ICU
 * state, and lease an exclusive arena for the duration of the call. */
namespace {
struct Scheduler {
    std::mutex lock;
    std::condition_variable changed;
    struct Lease { LpLanePool *pool=nullptr; LpLaneClass kind=LP_INTERACTIVE; };
    std::vector<Lease> active;
    Waiter *head[LP_LANE_CLASSES]{};
    Waiter *tail[LP_LANE_CLASSES]{};
    unsigned next = 0;
    void remove(Waiter *w) {
        Waiter *prev = nullptr;
        for (auto *p = head[w->kind]; p; prev=p,p=p->next) {
            if (p != w) continue;
            if (prev) prev->next = p->next;
            else head[w->kind] = p->next;
            if (tail[w->kind] == w) tail[w->kind] = prev;
            --w->pool->status.waiting;
            break;
        }
    }
    void dispatch() {
        for (size_t i=0;i<active.size();++i) {
            if (active[i].pool) continue;
            for (unsigned j=0;j<LP_LANE_CLASSES;j++) {
                unsigned k=(next+j)%LP_LANE_CLASSES;
                Waiter *w=head[k];
                if (!w || w->pool->closing) continue;
                remove(w);
                next=(k+1)%LP_LANE_CLASSES;
                w->lane=static_cast<int>(i);
                active[i].pool=w->pool;
                active[i].kind=w->kind;
                auto &s=w->pool->status;
                ++s.active;
                ++s.by_class[k];
                ++s.leases;
                if (s.active>s.peak) s.peak=s.active;
                break;
            }
        }
    }
};
Scheduler queue;
}

LpLanePool *lp_pool_create(unsigned capacity) {
    try {
        std::lock_guard<std::mutex> guard(queue.lock);
        if (queue.active.empty()) queue.active.resize(capacity);
        if (queue.active.size()!=capacity) return nullptr;
        auto *p=new LpLanePool;
        p->status.capacity=capacity;
        return p;
    } catch (...) {return nullptr;}
}

int lp_pool_take(LpLanePool *p,LpLaneClass kind,LpEngineCancelled cancel,void *context) {
    if (cancel && cancel(context)) return -1;
    Waiter w{};
    w.pool=p; w.kind=kind;
    std::unique_lock<std::mutex> guard(queue.lock);
    if (p->closing) return -1;
    if (queue.tail[kind]) queue.tail[kind]->next=&w;
    else queue.head[kind]=&w;
    queue.tail[kind]=&w;
    ++p->status.waiting;
    queue.dispatch();
    while (w.lane<0) {
        bool cancelled=false;
        if (cancel) {
            guard.unlock();
            cancelled=cancel(context)!=0;
            guard.lock();
            if (w.lane>=0) break;
        }
        if (p->closing || cancelled) {
            queue.remove(&w);
            queue.dispatch();
            queue.changed.notify_all();
            return -1;
        }
        if (cancel) queue.changed.wait_for(guard,std::chrono::milliseconds(50));
        else queue.changed.wait(guard);
    }
    return w.lane;
}

void lp_pool_return(LpLanePool *p,int index) {
    std::lock_guard<std::mutex> guard(queue.lock);
    --p->status.active;
    --p->status.by_class[queue.active[index].kind];
    queue.active[index].pool=nullptr;
    queue.dispatch();
    queue.changed.notify_all();
}

void lp_pool_inspect(LpLanePool *p,LpEnginePoolStatus *out) {
    std::lock_guard<std::mutex> guard(queue.lock);
    *out=p->status;
}

void lp_pool_close(LpLanePool *p) {
    std::unique_lock<std::mutex> guard(queue.lock);
    p->closing=true;
    queue.changed.notify_all();
    queue.changed.wait(guard,[&]{return !p->status.active && !p->status.waiting;});
    delete p;
}
