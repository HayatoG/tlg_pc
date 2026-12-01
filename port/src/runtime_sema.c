/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order.
 *
 * Fast mode (on by default; TLG_SEMA_FAST=0 turns it off, read once): every semaphore has its own
 * lock and is found by its ID in a table read without a lock; a blocking wait uses its thread's
 * condition variable (made once per thread, destroyed when the thread ends). Without it one lock
 * serves every semaphore and each call walks the list of all of them. A deleted semaphore's memory
 * is kept in the fast mode: a thread that found it just before the delete still locks it.
 * From tabnul/the-last-guardian-definitive (f576775, reported there by thearturord, who found
 * about 25 ms per frame of game thread time waiting for the single lock). */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
typedef struct Waiter {
    int32_t need, result;
    int done;
    pthread_cond_t event;  /* the slow path's condition variable, made for this wait */
    pthread_cond_t *wake;  /* the condition variable a signal wakes (&event, or the waiting thread's own in the fast path) */
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    char name[32];
    Waiter *first;
    struct Sema *next;
    pthread_mutex_t mu; /* TLG_SEMA_FAST: guards count, waiters and deleted of this semaphore */
} Sema;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static Sema *registry;
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;
static Sema *find(uint32_t id) {
    for (Sema *s=registry;s;s=s->next) if (s->id==id) return s;
    return NULL;
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static int fast_mode(void) {
    static int mode=-1;
    int m=__atomic_load_n(&mode,__ATOMIC_RELAXED);
    if (m<0) {
        const char *e=getenv("TLG_SEMA_FAST");
        m=!(e && *e=='0');
        __atomic_store_n(&mode,m,__ATOMIC_RELAXED);
    }
    return m;
}
static int trace_waits(void) {
    static int trace=-1;
    int t=__atomic_load_n(&trace,__ATOMIC_RELAXED);
    if (t<0) { t=getenv("TLG_TRACE_SEMA")!=NULL; __atomic_store_n(&trace,t,__ATOMIC_RELAXED); }
    return t;
}
/* The fast path's table: IDs 1 to TABLE_PAGES*TABLE_PAGE-1 in pages made on demand under `lock` and never freed; a slot holds the
 * semaphore while it exists. Higher IDs are looked up in the list under `lock` (the semaphore itself is never freed in the fast path). */
#define TABLE_PAGE 1024u
#define TABLE_PAGES 1024u
static Sema **table[TABLE_PAGES];
static Sema *lookup_fast(uint32_t id) {
    if (id<TABLE_PAGE*TABLE_PAGES) {
        Sema **page=__atomic_load_n(&table[id/TABLE_PAGE],__ATOMIC_ACQUIRE);
        return page ? __atomic_load_n(&page[id%TABLE_PAGE],__ATOMIC_ACQUIRE) : NULL;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    pthread_mutex_unlock(&lock);
    return s;
}
/* under `lock` */
static void publish_fast(uint32_t id,Sema *s) {
    if (id>=TABLE_PAGE*TABLE_PAGES) return;
    Sema **page=table[id/TABLE_PAGE];
    if (!page) {
        page=calloc(TABLE_PAGE,sizeof(*page));
        if (!page) { fputs("STOP: semaphore table: out of memory\n",stderr); exit(21); }
        __atomic_store_n(&table[id/TABLE_PAGE],page,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&page[id%TABLE_PAGE],s,__ATOMIC_RELEASE);
}
/* The calling thread's condition variable. Nothing signals it after its wait returns (a signal
 * is sent under the semaphore's lock to a waiter still queued), so the thread's exit frees it. */
static pthread_key_t wake_key;
static pthread_once_t wake_once=PTHREAD_ONCE_INIT;
static void wake_free(void *p) { pthread_cond_destroy(p); free(p); }
static void wake_key_make(void) { host_check(pthread_key_create(&wake_key,wake_free)); }
static pthread_cond_t *thread_wake(void) {
    host_check(pthread_once(&wake_once,wake_key_make));
    pthread_cond_t *wake=pthread_getspecific(wake_key);
    if (!wake) {
        wake=malloc(sizeof(*wake));
        if (!wake) { fputs("STOP: semaphore wait: out of memory\n",stderr); exit(21); }
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(wake,&attr));
        host_check(pthread_condattr_destroy(&attr));
        host_check(pthread_setspecific(wake_key,wake));
    }
    return wake;
}
/* Detailed log mode: the first 64 timeouts, then one in a thousand. `n` is this timeout's number. */
static void verbose_timeout(const Sema *s,uint32_t id,const char *what,size_t n) {
    if (runtime_verbose() && (n<=64 || !(n%1000)))
        fprintf(stderr,"Verbose: semaphore %u (%s) %s, timeout #%zu\n",id,s->name,what,n);
}
static int32_t wait_count_fast(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    Sema *s=lookup_fast(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->mu);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED); }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) {
        result=ERR(60);
        verbose_timeout(s,id,"timed out at once (zero timeout)",__atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED));
    }
    else {
        /* Detailed log mode caps this trace at 2000 lines; TLG_TRACE_SEMA alone stays unlimited. */
        static unsigned verbose_waits;
        if (trace_waits() && (!runtime_verbose() || __atomic_add_fetch(&verbose_waits,1,__ATOMIC_RELAXED)<=2000))
            fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        Waiter w={.need=need};
        w.wake=thread_wake();
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(w.wake,&s->mu,&end) : pthread_cond_wait(w.wake,&s->mu);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1;
                verbose_timeout(s,id,"wait timed out",__atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED));
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        runtime_wait_end();
        result=w.result;
        if (!result) __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED);
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
    }
    pthread_mutex_unlock(&s->mu);
    return result;
}
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    pthread_mutex_lock(&lock);
    if (next_id==UINT32_MAX) { pthread_mutex_unlock(&lock); free(s); return ERR(28); }
    snprintf(s->name,sizeof(s->name),"%s",name);
    s->id=next_id++; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    host_check(pthread_mutex_init(&s->mu,NULL));
    s->next=registry; registry=s; *out=s->id; __atomic_add_fetch(&created,1,__ATOMIC_RELAXED);
    if (fast_mode()) publish_fast(s->id,s);
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    if (runtime_verbose()) printf("Verbose: semaphore id=%u name \"%s\" created (%zu so far)\n",s->id,s->name,created);
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    if (fast_mode()) return wait_count_fast(id,need,timeout,block,frame);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; ++acquired; }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) {
        result=ERR(60); ++timed_out;
        if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) timed out at once (zero timeout), timeout #%zu\n",id,s->name,timed_out);
    }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        static int trace_sema=-1;
        static unsigned verbose_waits;
        if (trace_sema<0) trace_sema=getenv("TLG_TRACE_SEMA")!=NULL;
        /* Detailed log mode caps this trace at 2000 lines; TLG_TRACE_SEMA alone stays unlimited. */
        if (trace_sema && (!runtime_verbose() || ++verbose_waits<=2000)) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        Waiter w={.need=need};
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
        w.wake=&w.event;
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(&w.event,&lock,&end) : pthread_cond_wait(&w.event,&lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; ++timed_out;
                if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) wait timed out after %u us, timeout #%zu\n",id,s->name,timeout ? *timeout : 0,timed_out);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        runtime_wait_end();
        result=w.result;
        if (!result) ++acquired;
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        host_check(pthread_cond_destroy(&w.event));
        if (!--s->active && s->deleted) free(s);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return wait_count(id,need,timeout,1,RUNTIME_GUEST_FRAME()); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0,0); }
static int32_t signal_fast(uint32_t id,int32_t count) {
    Sema *s=lookup_fast(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->mu);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; __atomic_add_fetch(&signaled,1,__ATOMIC_RELAXED);
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            host_check(pthread_cond_signal(w->wake));
        }
    }
    pthread_mutex_unlock(&s->mu);
    return result;
}
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    if (fast_mode()) return signal_fast(id,count);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; ++signaled;
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            host_check(pthread_cond_signal(w->wake));
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; w->done=1; ++count;
        host_check(pthread_cond_signal(w->wake));
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id);
        if (!s) return ERR(3);
        pthread_mutex_lock(&s->mu);
        int32_t result=0;
        if (s->deleted) result=ERR(3);
        else if (count>s->maximum) result=ERR(22);
        else {
            int32_t n=wake_all(s,ERR(85));
            if (waiters) *waiters=n;
            s->count=count<0 ? s->initial : count;
        }
        pthread_mutex_unlock(&s->mu);
        return result;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    pthread_mutex_lock(&lock);
    Sema **p=&registry;
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&lock); return ERR(3); }
    if (fast_mode()) {
        /* out of the list and the table first; a thread that found it before sees `deleted` under its lock; the memory is kept */
        Sema *s=*p; *p=s->next;
        publish_fast(id,NULL);
        const size_t count=__atomic_add_fetch(&deleted,1,__ATOMIC_RELAXED);
        if (runtime_verbose()) printf("Verbose: semaphore id=%u (%s) deleted, %zu deleted so far\n",id,s->name,count);
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&s->mu);
        s->deleted=1;
        wake_all(s,ERR(13));
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    Sema *s=*p; *p=s->next; s->deleted=1; ++deleted;
    if (runtime_verbose()) printf("Verbose: semaphore id=%u (%s) deleted, %zu deleted so far\n",id,s->name,deleted);
    wake_all(s,ERR(13));
    if (!s->active) free(s);
    pthread_mutex_unlock(&lock);
    return 0;
}
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id); unsigned n=0;
        if (!s) return 0;
        pthread_mutex_lock(&s->mu);
        if (!s->deleted) for (Waiter *w=s->first;w;w=w->next) ++n;
        pthread_mutex_unlock(&s->mu);
        return n;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id); unsigned n=0;
    if (s) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&lock);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#libkernel")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#libkernel")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#libkernel")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#libkernel")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#libkernel")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#libkernel")) return (uintptr_t)sem_delete;
    return 0;
}
void runtime_sema_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created,deleted,acquired,signaled,timed_out);
    pthread_mutex_unlock(&lock);
}

