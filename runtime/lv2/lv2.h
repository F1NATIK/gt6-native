// LV2 kernel objects (synchronisation, events, timers, memory) shared by the syscall
// table and the HLE libraries (sysPrxForUser implements lwmutex/lwcond on top of these).
#pragma once
#include "core/common.h"

#include <condition_variable>
#include <deque>
#include <map>
#include <memory>

namespace lv2 {

// Timeouts are in microseconds; 0 means wait forever.
s32 mutex_create(u32* id, bool recursive, u64 name);
s32 mutex_destroy(u32 id);
s32 mutex_lock(u32 id, u64 timeout);
s32 mutex_trylock(u32 id);
s32 mutex_unlock(u32 id);

s32 cond_create(u32* id, u32 mutex_id, u64 name);
s32 cond_destroy(u32 id);
s32 cond_wait(u32 id, u64 timeout);
s32 cond_signal(u32 id);
s32 cond_signal_all(u32 id);
s32 cond_signal_to(u32 id, u32 thread);

s32 sema_create(u32* id, s32 initial, s32 max, u64 name);
s32 sema_destroy(u32 id);
s32 sema_wait(u32 id, u64 timeout);
s32 sema_trywait(u32 id);
s32 sema_post(u32 id, s32 count);
s32 sema_get_value(u32 id, s32* out);

s32 rwlock_create(u32* id, u64 name);
s32 rwlock_destroy(u32 id);
s32 rwlock_rlock(u32 id, u64 timeout);
s32 rwlock_tryrlock(u32 id);
s32 rwlock_runlock(u32 id);
s32 rwlock_wlock(u32 id, u64 timeout);
s32 rwlock_trywlock(u32 id);
s32 rwlock_wunlock(u32 id);

struct Event {
    u64 source, data1, data2, data3;
};
s32 equeue_create(u32* id, u32 type, u64 key, u32 size, u64 name);
s32 equeue_destroy(u32 id, u32 mode);
s32 equeue_receive(u32 id, Event* ev, u64 timeout);
s32 equeue_tryreceive(u32 id, Event* evs, u32 max, u32* count);
s32 equeue_drain(u32 id);
s32 equeue_push(u32 id, const Event& ev);  // kernel-side send
bool equeue_exists(u32 id);
u32 equeue_find_by_key(u64 key);  // 0 if none

s32 eport_create(u32* id, u32 type, u64 name);
s32 eport_destroy(u32 id);
s32 eport_connect(u32 port, u32 queue);
s32 eport_disconnect(u32 port);
s32 eport_send(u32 port, u64 d1, u64 d2, u64 d3);

s32 eflag_create(u32* id, u64 init, u32 type, u64 name);
s32 eflag_destroy(u32 id);
s32 eflag_wait(u32 id, u64 bitptn, u32 mode, u64* result, u64 timeout);
s32 eflag_trywait(u32 id, u64 bitptn, u32 mode, u64* result);
s32 eflag_set(u32 id, u64 bitptn);
s32 eflag_clear(u32 id, u64 bitptn);
s32 eflag_cancel(u32 id, u32* num);
s32 eflag_get(u32 id, u64* flags);

s32 timer_create(u32* id);
s32 timer_destroy(u32 id);
s32 timer_start(u32 id, u64 base_time, u64 period);
s32 timer_stop(u32 id);
s32 timer_connect(u32 id, u32 queue, u64 name, u64 d1, u64 d2);
s32 timer_disconnect(u32 id);
s32 timer_get_info(u32 id, u64* next, u64* period, u32* state);

void usleep(u64 us);
u64 time_now_us();  // sys_time_get_system_time

// lightweight mutex / condition used by sysPrxForUser (backed by the same primitives)
s32 lwmutex_create(u32* id, bool recursive);
s32 lwmutex_destroy(u32 id);
s32 lwmutex_lock(u32 id, u64 timeout);
s32 lwmutex_trylock(u32 id);
s32 lwmutex_unlock(u32 id);
u32 mutex_owner(u32 id);  // owning thread of a mutex/lwmutex (0 = free), for diagnostics
s32 lwcond_create(u32* id, u32 lwmutex_id);
s32 lwcond_destroy(u32 id);
s32 lwcond_wait(u32 id, u64 timeout);
s32 lwcond_signal(u32 id);
s32 lwcond_signal_all(u32 id);

u32 cur_tid();

}  // namespace lv2
