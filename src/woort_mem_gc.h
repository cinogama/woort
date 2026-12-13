#pragma once

/*
woort_mem_gc.h
Concurrent mark-sweep garbage collector engine.
*/

#include "woort_mem_unit.h"
#include "woort_mem_page.h"
#include "woort_mem_mpsc.h"
#include "woort_mem_thread_context.h"
#include "woort_spin.h"
#include "woort_vector.h"
#include "woort_hashmap.h"
#include "woort_threads.h"
#include "woort_atomic.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum woort_MemWorkerThresholdState_t
{
    WOORT_MEM_WORKER_THRESHOLD_PENDING,
    WOORT_MEM_WORKER_THRESHOLD_PARALLEL_MARK,
    WOORT_MEM_WORKER_THRESHOLD_FINAL_MARK,
    WOORT_MEM_WORKER_THRESHOLD_SWEEP,

} woort_MemWorkerThresholdState_t;

struct woort_MemGC_t;

typedef struct woort_MemGCWorker_t
{
    struct woort_MemGC_t*    m_gc_ctx;

    woort_MemMpscGrayQueue_t m_gray_queue;

    woort_Spinlock_t          m_local_work_spin_for_root;
    woort_Vector_t            m_local_work;
    woort_AtomicUInt8_t       m_is_draining;
    woort_MemUnitHead_t*     m_drain_buf[WOORT_MEM_GRAY_QUEUE_CAPACITY];

    /* OPTIONAL */ woort_MemPageHead_t* m_sweep_page_list;
    size_t                  m_alive_memory_size_counter;

    woort_Thread_t*           m_gc_worker_thread;
    uint64_t                m_worker_thread_id;

} woort_MemGCWorker_t;

typedef struct woort_MemGC_t
{
    size_t              m_gc_worker_count;
    woort_AtomicUInt64_t  m_gc_assigned_thread_idx;
    woort_AtomicUInt8_t   m_shutdown;
    woort_AtomicUInt8_t   m_worker_shutdown;

    void                (*m_gc_callback_at_begin)(void);
    void                (*m_gc_callback_at_stop_marking)(void);
    void                (*m_gc_callback_after_final_mark)(void);
    void                (*m_user_mark_callback)(void*);
    void                (*m_user_free_callback)(void*);
    void                (*m_main_entry_callback)(void);
    void                (*m_worker_entry_callback)(void);

    woort_MemWorkerThresholdState_t m_gc_worker_threshold_launch_state;
    size_t              m_gc_worker_threshold_finish_counter;
    woort_Mutex_t*        m_gc_worker_threshold_mx;
    woort_ConditionVariable_t* m_gc_worker_threshold_cv;

    woort_MemGCWorker_t* m_gc_worker_threads;
    woort_Thread_t*       m_gc_main_thread;

    woort_AtomicUInt8_t   m_force_trigger_gc;
    woort_Mutex_t*        m_trigger_mx;
    woort_ConditionVariable_t* m_trigger_cv;
    woort_AtomicUInt64_t  m_gc_cycle_count;

    woort_Spinlock_t      m_root_gc_unit_set_mx;
    woort_HashMap_t       m_root_gc_unit_set;

    woort_AtomicUInt64_t  m_new_allocated_size_since_last_gc;

} woort_MemGC_t;

extern woort_MemGC_t* g_woort_mem_gc;

WOORT_NODISCARD woort_MemGC_t* _woort_mem_gc_create(
    size_t worker_count,
    void (*callback_for_marking_root)(void),
    void (*callback_stop_marking)(void),
    void (*callback_after_final_mark)(void),
    void (*user_mark_callback)(void*),
    void (*user_free_callback)(void*),
    void (*main_entry_callback)(void),
    void (*worker_entry_callback)(void));
void _woort_mem_gc_destroy(woort_MemGC_t* self);

void _woort_mem_gc_trigger_gc(woort_MemGC_t* self, bool async);

void _woort_mem_gc_register_root_unit_head(
    woort_MemGC_t* self, const woort_MemUnitHead_t* unit_head);
void _woort_mem_gc_unregister_root_unit_head(
    woort_MemGC_t* self, const woort_MemUnitHead_t* unit_head);

void _woort_mem_gc_mark_root_unit_to_gray(
    woort_MemGC_t* self, woort_MemUnitHead_t* unit_head);
WOORT_NODISCARD woort_MemGCWorker_t* _woort_mem_gc_fetch_thread_worker(woort_MemGC_t* self);

/* GCWorker methods */
void _woort_mem_gcworker_mark_unit_to_gray(
    woort_MemGCWorker_t* self, woort_MemUnitHead_t* unit_head);
