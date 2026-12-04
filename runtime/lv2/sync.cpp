// LV2 synchronisation objects. One kernel lock guards every object (like the real
// kernel's object table); each object waits on its own condition variable.
#include "lv2/lv2.h"

#include <chrono>
#include <thread>
#include <windows.h>

#include "core/ppu_thread.h"

namespace lv2 {

using clk = std::chrono::steady_clock;
static std::mutex g_k;

enum ObjType : u32 { T_MUTEX = 1, T_COND, T_SEMA, T_RWLOCK, T_EQUEUE, T_EPORT, T_EFLAG, T_TIMER, T_LWMUTEX, T_LWCOND };

struct Obj {
    u32 type;
    u64 name = 0;
    explicit Obj(u32 t) : type(t) {}
    virtual ~Obj() {}
};
struct MutexWaiter {
    u32 tid;
    bool granted = false;
};
struct Mutex : Obj {
    u32 owner = 0, count = 0;
    bool recursive = false;
    u32 cond_refs = 0;
    std::deque<MutexWaiter*> waiters;  // in arrival order; unlock hands the mutex to the front one
    std::condition_variable cv;
    using Obj::Obj;
};
struct CondWaiter {
    u32 tid;
    bool signaled = false;
    bool requeued = false;  // the signal queued it on the cond's mutex (lv2's behaviour)
    MutexWaiter mw{};       // its place there: granted = the mutex is ours
};
struct Cond : Obj {
    u32 mutex = 0;
    std::deque<CondWaiter*> waiters;  // in arrival order; a signal only wakes threads already waiting
    std::condition_variable cv;
    using Obj::Obj;
};
struct Sema : Obj {
    s32 val = 0, max = 0;
    std::condition_variable cv;
    using Obj::Obj;
};
struct RwLock : Obj {
    u32 readers = 0, writer = 0, wwait = 0;
    std::condition_variable cv;
    using Obj::Obj;
};
struct EQueue : Obj {
    u32 qtype = 1, size = 127;
    u64 key = 0;
    std::deque<Event> q;
    u32 waiters = 0;
    bool dead = false;
    std::condition_variable cv;
    using Obj::Obj;
};
struct EPort : Obj {
    u32 ptype = 1;
    u32 queue = 0;
    using Obj::Obj;
};
struct EFlag : Obj {
    u64 pattern = 0;
    u32 ftype = 0;
    u32 waiters = 0;
    u64 cancel_gen = 0;
    std::condition_variable cv;
    using Obj::Obj;
};
struct Timer : Obj {
    u32 state = 0;  // 0 stopped, 1 running
    u64 next = 0, period = 0;
    u32 queue = 0;
    u64 src = 0, d1 = 0, d2 = 0;
    using Obj::Obj;
};

static std::map<u32, std::unique_ptr<Obj>> g_objs;
static u32 g_counter[16];
static const u32 k_base[16] = {0, 0x85000000, 0x86000000, 0x96000000, 0x88000000, 0x8D000000,
                               0x0E000000, 0x98000000, 0x11000000, 0x95000000, 0x97000000};

// Ids stay inside their type's range: a 16-bit index, then a generation byte that changes each time
// the index wraps (GT6 creates and destroys semaphores and lwconds by the hundred thousand; an
// unbounded counter ran into the next type's range and replaced live objects there).
static u32 add(Obj* o) {
    u32 id;
    do {
        u32 n = ++g_counter[o->type];
        id = k_base[o->type] | ((n & 0xFFFF) << 8) | (((n >> 16) + 1) & 0xFF);
    } while ((id & 0xFFFF00) == 0 || (id & 0xFF) == 0 || g_objs.count(id));
    g_objs[id].reset(o);
    return id;
}
template <class T>
static T* get(u32 id, u32 type) {
    auto it = g_objs.find(id);
    if (it == g_objs.end() || it->second->type != type) return nullptr;
    return static_cast<T*>(it->second.get());
}

u32 cur_tid() {
    PPUThread* t = ppu_current();
    return t ? t->id : 0xFFFFFFFF;
}

// Wait on cv until pred() or timeout (us, 0 = forever). Returns false on timeout.
template <class P>
static bool wait_for(std::unique_lock<std::mutex>& lk, std::condition_variable& cv, u64 timeout, P pred) {
    if (!timeout) {
        cv.wait(lk, pred);
        return true;
    }
    return cv.wait_until(lk, clk::now() + std::chrono::microseconds(timeout), pred);
}

// ---- mutex ----------------------------------------------------------------------
static s32 mtx_create(u32* id, bool recursive, u64 name, u32 type) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = new Mutex(type);
    m->recursive = recursive;
    m->name = name;
    *id = add(m);
    return 0;
}
static s32 mtx_destroy(u32 id, u32 type) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(id, type);
    if (!m) return (s32)CELL_ESRCH;
    if (m->owner || m->cond_refs || !m->waiters.empty()) return (s32)CELL_EBUSY;
    g_objs.erase(id);
    return 0;
}
// Release a mutex whose count reached 0. Like the LV2 kernel, ownership passes straight to the
// first waiter, so a thread that unlocks and re-locks at once cannot starve the others.
static void mtx_release(Mutex* m) {
    if (m->waiters.empty()) {
        m->owner = 0;
        return;
    }
    MutexWaiter* w = m->waiters.front();
    m->waiters.pop_front();
    m->owner = w->tid;
    m->count = 1;
    w->granted = true;
    m->cv.notify_all();
}
// Take a free mutex or queue for it; on success the caller owns it with count 1.
static bool mtx_acquire(std::unique_lock<std::mutex>& lk, Mutex* m, u32 tid, u64 timeout) {
    if (m->owner == 0 && m->waiters.empty()) {
        m->owner = tid;
        m->count = 1;
        return true;
    }
    MutexWaiter w{tid};
    m->waiters.push_back(&w);
    if (wait_for(lk, m->cv, timeout, [&] { return w.granted; })) return true;
    m->waiters.erase(std::find(m->waiters.begin(), m->waiters.end(), &w));
    return false;
}
static s32 mtx_lock_locked(std::unique_lock<std::mutex>& lk, Mutex* m, u32 tid, u64 timeout) {
    if (m->owner == tid) {
        if (!m->recursive) return (s32)CELL_EDEADLK;
        m->count++;
        return 0;
    }
    return mtx_acquire(lk, m, tid, timeout) ? 0 : (s32)CELL_ETIMEDOUT;
}
static s32 mtx_lock(u32 id, u64 timeout, u32 type) {
    WaitMark wm(type == T_LWMUTEX ? "lwmutex " : "mutex ", id);
    std::unique_lock<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(id, type);
    if (!m) return (s32)CELL_ESRCH;
    return mtx_lock_locked(lk, m, cur_tid(), timeout);
}
static s32 mtx_trylock(u32 id, u32 type) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(id, type);
    if (!m) return (s32)CELL_ESRCH;
    u32 tid = cur_tid();
    if (m->owner == tid) {
        if (!m->recursive) return (s32)CELL_EDEADLK;
        m->count++;
        return 0;
    }
    if (m->owner) return (s32)CELL_EBUSY;
    m->owner = tid;
    m->count = 1;
    return 0;
}
static s32 mtx_unlock(u32 id, u32 type) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(id, type);
    if (!m) return (s32)CELL_ESRCH;
    if (m->owner != cur_tid()) return (s32)CELL_EPERM;
    if (--m->count == 0) mtx_release(m);
    return 0;
}

s32 mutex_create(u32* id, bool recursive, u64 name) { return mtx_create(id, recursive, name, T_MUTEX); }
s32 mutex_destroy(u32 id) { return mtx_destroy(id, T_MUTEX); }
s32 mutex_lock(u32 id, u64 timeout) { return mtx_lock(id, timeout, T_MUTEX); }
s32 mutex_trylock(u32 id) { return mtx_trylock(id, T_MUTEX); }
s32 mutex_unlock(u32 id) { return mtx_unlock(id, T_MUTEX); }
s32 lwmutex_create(u32* id, bool recursive) { return mtx_create(id, recursive, 0, T_LWMUTEX); }
s32 lwmutex_destroy(u32 id) { return mtx_destroy(id, T_LWMUTEX); }
s32 lwmutex_lock(u32 id, u64 timeout) { return mtx_lock(id, timeout, T_LWMUTEX); }
s32 lwmutex_trylock(u32 id) { return mtx_trylock(id, T_LWMUTEX); }
s32 lwmutex_unlock(u32 id) { return mtx_unlock(id, T_LWMUTEX); }

u32 mutex_owner(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(id, T_LWMUTEX);
    if (!m) m = get<Mutex>(id, T_MUTEX);
    return m ? m->owner : 0;
}

// ---- condition variable ------------------------------------------------------------
static s32 cnd_create(u32* id, u32 mutex_id, u64 name, u32 type, u32 mtype) {
    std::lock_guard<std::mutex> lk(g_k);
    Mutex* m = get<Mutex>(mutex_id, mtype);
    if (!m) return (s32)CELL_ESRCH;
    Cond* cv = new Cond(type);
    cv->mutex = mutex_id;
    cv->name = name;
    m->cond_refs++;
    *id = add(cv);
    return 0;
}
static s32 cnd_destroy(u32 id, u32 type, u32 mtype) {
    std::lock_guard<std::mutex> lk(g_k);
    Cond* cv = get<Cond>(id, type);
    if (!cv) return (s32)CELL_ESRCH;
    if (!cv->waiters.empty()) return (s32)CELL_EBUSY;
    if (Mutex* m = get<Mutex>(cv->mutex, mtype)) m->cond_refs--;
    g_objs.erase(id);
    return 0;
}
static s32 cnd_wait(u32 id, u64 timeout, u32 type, u32 mtype) {
    WaitMark wm(type == T_LWCOND ? "lwcond " : "cond ", id);
    std::unique_lock<std::mutex> lk(g_k);
    Cond* cv = get<Cond>(id, type);
    if (!cv) return (s32)CELL_ESRCH;
    Mutex* m = get<Mutex>(cv->mutex, mtype);
    u32 tid = cur_tid();
    if (!m || m->owner != tid) return (s32)CELL_EPERM;
    u32 saved = m->count;
    m->count = 0;
    mtx_release(m);
    CondWaiter w{tid};
    w.mw.tid = tid;
    cv->waiters.push_back(&w);
    bool ok = wait_for(lk, cv->cv, timeout, [&] { return w.signaled; });
    if (!ok) {
        for (auto it = cv->waiters.begin(); it != cv->waiters.end(); ++it)
            if (*it == &w) {
                cv->waiters.erase(it);
                break;
            }
        static int logged;
        if (logged++ < 20) LOGI("cond %08x: wait timed out (thread %08x, mutex owner %08x)", id, tid, m->owner);
    }
    // (signalled: the signal already queued us on the mutex, so wait for it to be handed over; a timeout queues now)
    if (ok && w.requeued) wait_for(lk, m->cv, 0, [&] { return w.mw.granted; });
    else mtx_acquire(lk, m, tid, 0);
    m->count = saved;
    return ok ? 0 : (s32)CELL_ETIMEDOUT;
}
static s32 cnd_signal(u32 id, u32 type, bool all, u32 to_thread = 0) {
    std::lock_guard<std::mutex> lk(g_k);
    Cond* cv = get<Cond>(id, type);
    if (!cv) return (s32)CELL_ESRCH;
    if (cv->waiters.empty()) return to_thread ? (s32)CELL_EPERM : 0;
    // A woken thread goes straight into the mutex's queue, as on lv2: the signaller (usually holding the mutex)
    // can't take it back before the woken thread has had it. GT6's frame pacing needs this: without it its vblank
    // thread sometimes re-took the lwmutex first and the main thread waited a whole extra vblank.
    Mutex* m = get<Mutex>(cv->mutex, type == T_LWCOND ? T_LWMUTEX : T_MUTEX);
    auto requeue = [&](CondWaiter* w) {
        w->signaled = true;
        if (!m) return;
        w->requeued = true;
        if (m->owner == 0 && m->waiters.empty()) {
            m->owner = w->tid;
            m->count = 1;
            w->mw.granted = true;
        } else {
            m->waiters.push_back(&w->mw);
        }
    };
    if (all) {
        for (CondWaiter* w : cv->waiters) requeue(w);
        cv->waiters.clear();
    } else if (to_thread) {
        bool found = false;
        for (auto it = cv->waiters.begin(); it != cv->waiters.end(); ++it)
            if ((*it)->tid == to_thread) {
                requeue(*it);
                cv->waiters.erase(it);
                found = true;
                break;
            }
        if (!found) return (s32)CELL_EPERM;
    } else {
        requeue(cv->waiters.front());
        cv->waiters.pop_front();
    }
    cv->cv.notify_all();
    return 0;
}

s32 cond_create(u32* id, u32 mutex_id, u64 name) { return cnd_create(id, mutex_id, name, T_COND, T_MUTEX); }
s32 cond_destroy(u32 id) { return cnd_destroy(id, T_COND, T_MUTEX); }
s32 cond_wait(u32 id, u64 timeout) { return cnd_wait(id, timeout, T_COND, T_MUTEX); }
s32 cond_signal(u32 id) { return cnd_signal(id, T_COND, false); }
s32 cond_signal_all(u32 id) { return cnd_signal(id, T_COND, true); }
s32 cond_signal_to(u32 id, u32 thread) { return cnd_signal(id, T_COND, false, thread); }
s32 lwcond_create(u32* id, u32 lwmutex_id) { return cnd_create(id, lwmutex_id, 0, T_LWCOND, T_LWMUTEX); }
s32 lwcond_destroy(u32 id) { return cnd_destroy(id, T_LWCOND, T_LWMUTEX); }
s32 lwcond_wait(u32 id, u64 timeout) { return cnd_wait(id, timeout, T_LWCOND, T_LWMUTEX); }
s32 lwcond_signal(u32 id) { return cnd_signal(id, T_LWCOND, false); }
s32 lwcond_signal_all(u32 id) { return cnd_signal(id, T_LWCOND, true); }

// ---- semaphore -----------------------------------------------------------------------
s32 sema_create(u32* id, s32 initial, s32 max, u64 name) {
    if (max <= 0 || initial < 0 || initial > max) return (s32)CELL_EINVAL;
    std::lock_guard<std::mutex> lk(g_k);
    Sema* s = new Sema(T_SEMA);
    s->val = initial;
    s->max = max;
    s->name = name;
    *id = add(s);
    return 0;
}
s32 sema_destroy(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    if (!get<Sema>(id, T_SEMA)) return (s32)CELL_ESRCH;
    g_objs.erase(id);
    return 0;
}
s32 sema_wait(u32 id, u64 timeout) {
    WaitMark wm("semaphore ", id);
    std::unique_lock<std::mutex> lk(g_k);
    Sema* s = get<Sema>(id, T_SEMA);
    if (!s) return (s32)CELL_ESRCH;
    if (!wait_for(lk, s->cv, timeout, [&] { return s->val > 0; })) return (s32)CELL_ETIMEDOUT;
    s->val--;
    return 0;
}
s32 sema_trywait(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    Sema* s = get<Sema>(id, T_SEMA);
    if (!s) return (s32)CELL_ESRCH;
    if (s->val <= 0) return (s32)CELL_EBUSY;
    s->val--;
    return 0;
}
s32 sema_post(u32 id, s32 count) {
    std::lock_guard<std::mutex> lk(g_k);
    Sema* s = get<Sema>(id, T_SEMA);
    if (!s) return (s32)CELL_ESRCH;
    if (count <= 0) return (s32)CELL_EINVAL;
    if ((s64)s->val + count > s->max) return (s32)CELL_EBUSY;
    s->val += count;
    if (count == 1) s->cv.notify_one();
    else s->cv.notify_all();
    return 0;
}
s32 sema_get_value(u32 id, s32* out) {
    std::lock_guard<std::mutex> lk(g_k);
    Sema* s = get<Sema>(id, T_SEMA);
    if (!s) return (s32)CELL_ESRCH;
    *out = s->val;
    return 0;
}

// ---- rwlock ---------------------------------------------------------------------------
s32 rwlock_create(u32* id, u64 name) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = new RwLock(T_RWLOCK);
    r->name = name;
    *id = add(r);
    return 0;
}
s32 rwlock_destroy(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (r->readers || r->writer) return (s32)CELL_EBUSY;
    g_objs.erase(id);
    return 0;
}
s32 rwlock_rlock(u32 id, u64 timeout) {
    WaitMark wm("rwlock(r) ", id);
    std::unique_lock<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (r->writer == cur_tid()) return (s32)CELL_EDEADLK;
    if (!wait_for(lk, r->cv, timeout, [&] { return !r->writer && !r->wwait; })) return (s32)CELL_ETIMEDOUT;
    r->readers++;
    return 0;
}
s32 rwlock_tryrlock(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (r->writer || r->wwait) return (s32)CELL_EBUSY;
    r->readers++;
    return 0;
}
s32 rwlock_runlock(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (!r->readers) return (s32)CELL_EPERM;
    if (--r->readers == 0) r->cv.notify_all();
    return 0;
}
s32 rwlock_wlock(u32 id, u64 timeout) {
    WaitMark wm("rwlock(w) ", id);
    std::unique_lock<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    u32 tid = cur_tid();
    if (r->writer == tid) return (s32)CELL_EDEADLK;
    r->wwait++;
    bool ok = wait_for(lk, r->cv, timeout, [&] { return !r->writer && !r->readers; });
    r->wwait--;
    if (!ok) {
        r->cv.notify_all();
        return (s32)CELL_ETIMEDOUT;
    }
    r->writer = tid;
    return 0;
}
s32 rwlock_trywlock(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (r->writer || r->readers) return (s32)CELL_EBUSY;
    r->writer = cur_tid();
    return 0;
}
s32 rwlock_wunlock(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    RwLock* r = get<RwLock>(id, T_RWLOCK);
    if (!r) return (s32)CELL_ESRCH;
    if (r->writer != cur_tid()) return (s32)CELL_EPERM;
    r->writer = 0;
    r->cv.notify_all();
    return 0;
}

// ---- event queue / port ------------------------------------------------------------------
s32 equeue_create(u32* id, u32 type, u64 key, u32 size, u64 name) {
    if (size == 0 || size > 127) return (s32)CELL_EINVAL;
    std::lock_guard<std::mutex> lk(g_k);
    EQueue* q = new EQueue(T_EQUEUE);
    q->qtype = type;
    q->key = key;
    q->size = size;
    q->name = name;
    *id = add(q);
    return 0;
}
s32 equeue_destroy(u32 id, u32 mode) {
    std::lock_guard<std::mutex> lk(g_k);
    EQueue* q = get<EQueue>(id, T_EQUEUE);
    if (!q) return (s32)CELL_ESRCH;
    if (q->waiters && !(mode & 1)) return (s32)CELL_EBUSY;
    q->dead = true;
    q->cv.notify_all();
    if (q->waiters) {
        // waiters still reference the object; leave it in place but unreachable by id
        g_objs[id].release();
    }
    g_objs.erase(id);
    return 0;
}
u32 equeue_find_by_key(u64 key) {
    std::lock_guard<std::mutex> lk(g_k);
    for (auto& kv : g_objs)
        if (kv.second->type == T_EQUEUE && static_cast<EQueue*>(kv.second.get())->key == key) return kv.first;
    return 0;
}
bool equeue_exists(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    return get<EQueue>(id, T_EQUEUE) != nullptr;
}
s32 equeue_receive(u32 id, Event* ev, u64 timeout) {
    WaitMark wm("event queue ", id);
    std::unique_lock<std::mutex> lk(g_k);
    EQueue* q = get<EQueue>(id, T_EQUEUE);
    if (!q) return (s32)CELL_ESRCH;
    q->waiters++;
    bool ok = wait_for(lk, q->cv, timeout, [&] { return q->dead || !q->q.empty(); });
    q->waiters--;
    if (q->dead) return (s32)CELL_ECANCELED;
    if (!ok) return (s32)CELL_ETIMEDOUT;
    *ev = q->q.front();
    q->q.pop_front();
    return 0;
}
s32 equeue_tryreceive(u32 id, Event* evs, u32 max, u32* count) {
    std::lock_guard<std::mutex> lk(g_k);
    EQueue* q = get<EQueue>(id, T_EQUEUE);
    if (!q) return (s32)CELL_ESRCH;
    u32 n = 0;
    while (n < max && !q->q.empty()) {
        evs[n++] = q->q.front();
        q->q.pop_front();
    }
    *count = n;
    return 0;
}
s32 equeue_drain(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    EQueue* q = get<EQueue>(id, T_EQUEUE);
    if (!q) return (s32)CELL_ESRCH;
    q->q.clear();
    return 0;
}
static s32 equeue_push_locked(u32 id, const Event& ev) {
    EQueue* q = get<EQueue>(id, T_EQUEUE);
    if (!q) return (s32)CELL_ESRCH;
    if (q->q.size() >= q->size) return (s32)CELL_EBUSY;
    q->q.push_back(ev);
    q->cv.notify_one();
    return 0;
}
s32 equeue_push(u32 id, const Event& ev) {
    std::lock_guard<std::mutex> lk(g_k);
    return equeue_push_locked(id, ev);
}

s32 eport_create(u32* id, u32 type, u64 name) {
    std::lock_guard<std::mutex> lk(g_k);
    EPort* p = new EPort(T_EPORT);
    p->ptype = type;
    p->name = name;
    *id = add(p);
    if (!name) p->name = ((u64)0x01000500 << 32) | *id;
    return 0;
}
s32 eport_destroy(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    EPort* p = get<EPort>(id, T_EPORT);
    if (!p) return (s32)CELL_ESRCH;
    if (p->queue) return (s32)CELL_EISCONN;
    g_objs.erase(id);
    return 0;
}
s32 eport_connect(u32 port, u32 queue) {
    std::lock_guard<std::mutex> lk(g_k);
    EPort* p = get<EPort>(port, T_EPORT);
    if (!p || !get<EQueue>(queue, T_EQUEUE)) return (s32)CELL_ESRCH;
    if (p->queue) return (s32)CELL_EISCONN;
    p->queue = queue;
    return 0;
}
s32 eport_disconnect(u32 port) {
    std::lock_guard<std::mutex> lk(g_k);
    EPort* p = get<EPort>(port, T_EPORT);
    if (!p) return (s32)CELL_ESRCH;
    if (!p->queue) return (s32)CELL_ENOTCONN;
    p->queue = 0;
    return 0;
}
s32 eport_send(u32 port, u64 d1, u64 d2, u64 d3) {
    std::lock_guard<std::mutex> lk(g_k);
    EPort* p = get<EPort>(port, T_EPORT);
    if (!p) return (s32)CELL_ESRCH;
    if (!p->queue) return (s32)CELL_ENOTCONN;
    return equeue_push_locked(p->queue, Event{p->name, d1, d2, d3});
}

// ---- event flag --------------------------------------------------------------------------
s32 eflag_create(u32* id, u64 init, u32 type, u64 name) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = new EFlag(T_EFLAG);
    f->pattern = init;
    f->ftype = type;
    f->name = name;
    *id = add(f);
    return 0;
}
s32 eflag_destroy(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    if (f->waiters) return (s32)CELL_EBUSY;
    g_objs.erase(id);
    return 0;
}
static bool eflag_match(EFlag* f, u64 bitptn, u32 mode) {
    if (mode & 0x02) return (f->pattern & bitptn) != 0;  // OR
    return (f->pattern & bitptn) == bitptn;              // AND
}
static void eflag_consume(EFlag* f, u64 bitptn, u32 mode) {
    if (mode & 0x20) f->pattern = 0;            // CLEAR_ALL
    else if (mode & 0x10) f->pattern &= ~bitptn;  // CLEAR
}
s32 eflag_wait(u32 id, u64 bitptn, u32 mode, u64* result, u64 timeout) {
    WaitMark wm("event flag ", id);
    std::unique_lock<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    u64 gen = f->cancel_gen;
    f->waiters++;
    bool ok = wait_for(lk, f->cv, timeout, [&] { return f->cancel_gen != gen || eflag_match(f, bitptn, mode); });
    f->waiters--;
    if (result) *result = f->pattern;
    if (f->cancel_gen != gen) return (s32)CELL_ECANCELED;
    if (!ok) return (s32)CELL_ETIMEDOUT;
    eflag_consume(f, bitptn, mode);
    return 0;
}
s32 eflag_trywait(u32 id, u64 bitptn, u32 mode, u64* result) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    if (result) *result = f->pattern;
    if (!eflag_match(f, bitptn, mode)) return (s32)CELL_EBUSY;
    eflag_consume(f, bitptn, mode);
    return 0;
}
s32 eflag_set(u32 id, u64 bitptn) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    f->pattern |= bitptn;
    f->cv.notify_all();
    return 0;
}
s32 eflag_clear(u32 id, u64 bitptn) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    f->pattern &= bitptn;
    return 0;
}
s32 eflag_cancel(u32 id, u32* num) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    if (num) *num = f->waiters;
    f->cancel_gen++;
    f->cv.notify_all();
    return 0;
}
s32 eflag_get(u32 id, u64* flags) {
    std::lock_guard<std::mutex> lk(g_k);
    EFlag* f = get<EFlag>(id, T_EFLAG);
    if (!f) return (s32)CELL_ESRCH;
    *flags = f->pattern;
    return 0;
}

// ---- timers --------------------------------------------------------------------------------
static std::condition_variable g_timer_cv;
static bool g_timer_thread_started;
static std::map<u32, Timer*> g_timers;  // by id, the order they fire in; g_objs holds all the other objects too

static void timer_thread() {
    std::unique_lock<std::mutex> lk(g_k);
    for (;;) {
        u64 now = time_now_us(), soonest = ~0ull;
        for (auto& kv : g_timers) {
            Timer* t = kv.second;
            if (!t->state) continue;
            if (t->next <= now) {
                if (t->queue) equeue_push_locked(t->queue, Event{t->src, t->d1, t->d2, t->next});
                if (t->period) t->next += t->period;
                else t->state = 0;
            }
            if (t->state) soonest = std::min(soonest, t->next);
        }
        if (soonest == ~0ull) g_timer_cv.wait(lk);
        else if (soonest > now) g_timer_cv.wait_for(lk, std::chrono::microseconds(soonest - now));
    }
}

s32 timer_create(u32* id) {
    std::lock_guard<std::mutex> lk(g_k);
    if (!g_timer_thread_started) {
        g_timer_thread_started = true;
        std::thread(timer_thread).detach();
    }
    Timer* t = new Timer(T_TIMER);
    *id = add(t);
    g_timers[*id] = t;
    return 0;
}
s32 timer_destroy(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t) return (s32)CELL_ESRCH;
    if (t->queue) return (s32)CELL_EISCONN;
    g_timers.erase(id);
    g_objs.erase(id);
    return 0;
}
s32 timer_start(u32 id, u64 base_time, u64 period) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t) return (s32)CELL_ESRCH;
    if (t->state) return (s32)CELL_EBUSY;
    if (!t->queue) return (s32)CELL_EPERM;
    u64 now = time_now_us();
    t->next = base_time ? base_time : now + period;
    if (!base_time && !period) return (s32)CELL_EINVAL;
    t->period = period;
    t->state = 1;
    g_timer_cv.notify_all();
    return 0;
}
s32 timer_stop(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t) return (s32)CELL_ESRCH;
    t->state = 0;
    return 0;
}
s32 timer_connect(u32 id, u32 queue, u64 name, u64 d1, u64 d2) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t || !get<EQueue>(queue, T_EQUEUE)) return (s32)CELL_ESRCH;
    if (t->queue) return (s32)CELL_EISCONN;
    t->queue = queue;
    t->src = name ? name : (((u64)0x01000500 << 32) | id);
    t->d1 = d1;
    t->d2 = d2;
    return 0;
}
s32 timer_disconnect(u32 id) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t) return (s32)CELL_ESRCH;
    if (!t->queue) return (s32)CELL_ENOTCONN;
    t->queue = 0;
    t->state = 0;
    return 0;
}
s32 timer_get_info(u32 id, u64* next, u64* period, u32* state) {
    std::lock_guard<std::mutex> lk(g_k);
    Timer* t = get<Timer>(id, T_TIMER);
    if (!t) return (s32)CELL_ESRCH;
    *next = t->next;
    *period = t->period;
    *state = t->state;
    return 0;
}

void usleep(u64 us) {
    WaitMark wm("sleep us ", (u32)us);
    if (!us) {
        SwitchToThread();
        return;
    }
    u64 end = time_now_us() + us;
    if (us > 1500) Sleep((DWORD)((us - 1000) / 1000));
    while (time_now_us() < end) SwitchToThread();
}

u64 time_now_us() { return host_time_us() + 1000000; }

}  // namespace lv2
