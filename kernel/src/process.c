// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu.h"
#include "cpui.h"
#include "mmu.h"
#include "paging.h"
#include "stdbool.h"
#include "stddef.h"
#include <stdatomic.h>
#include <stdint.h>
#include <snprintf.h>
#include <tasks.h>
#include <cpu.h>
#include "debug.h"
#include "synchro.h"


void insert_ready(cpu_core_t* cpu, task_control_block_t* t);

uint32_t process_counter = 1;

uint64_t process_bitmap[65536 / sizeof(uint64_t) / 8];

process_t** process_table_l1[256];

spinlock_t process_list_spinlock;
spinlock_t removal_list_spinlock;

int removal_counter = 0;
task_control_block_t* removal_list_head = NULL;
task_control_block_t* removal_list_tail = NULL;




static inline void proc_lock(void)    { spin_lock(&process_list_spinlock);}
static inline void proc_unlock(void){ spin_unlock(&process_list_spinlock);}
static inline void rem_lock(void)     {spin_lock(&removal_list_spinlock);}
static inline void rem_unlock(void){ spin_unlock(&removal_list_spinlock);}
static inline void rq_lock(cpu_core_t* c)   { spin_lock(&c->ready_spinlock); }
static inline void rq_unlock(cpu_core_t* c) { spin_unlock(&c->ready_spinlock); }


void     enqueue_dead_thread(task_control_block_t* t);
void     reap_dead_threads(int batch);
int      remove_from_ready(cpu_core_t* cpu, task_control_block_t* t);


static void space_get(process_t* p) {
    atomic_fetch_add_explicit(&p->mmu_table_refs, 1, memory_order_acq_rel);
}

static void space_put(process_t* p) {
    if (atomic_fetch_sub_explicit(&p->mmu_table_refs, 1, memory_order_acq_rel) == 1) {
        mmu_remove_top_table(p->mmu_top_table);
        kernel_free(p);
    }
}

void process_setptr(uint16_t pid, process_t* ptr){
    uint8_t pid_l1 = pid >> 8;
    if (process_table_l1[pid_l1] == NULL && ptr != NULL){
        process_table_l1[pid_l1] = kernel_zalloc(256 * sizeof(uintptr_t));
    } else if (process_table_l1[pid_l1] == NULL){
        return;
    }
    process_table_l1[pid_l1][pid & 0xff] = ptr;

    if (ptr == NULL){
        int c = 0;
        for (int x = 0; x < 256; x++){
            if (process_table_l1[pid_l1][x] != NULL){
                c++;
                break;
            }
        }
        if (c == 0){
            kernel_free(process_table_l1[pid_l1]);
            process_table_l1[pid_l1] = NULL;
        }
    }
}

process_t* process_getptr(uint16_t pid){
    uint8_t pid_l1 = pid >> 8;
    if (process_table_l1[pid_l1] == NULL){
        return NULL;
    }
    return process_table_l1[pid_l1][pid & 0xff];
}


void thread_setptr(uint32_t tid, task_control_block_t* ptr){
    process_t* proc = process_getptr(tid >> 16);
    if (proc == NULL) return;
    uint8_t tid_l1 = (tid >> 6) & 0x3f;
    uint8_t tid_l2 = tid & 0x3f;

    if (proc->threads_table_l1[tid_l1] == NULL && ptr != NULL){
        proc->threads_table_l1[tid_l1] = kernel_zalloc(64 * sizeof(uintptr_t));
    } else if (proc->threads_table_l1[tid_l1] == NULL) {
        return;
    }
    proc->threads_table_l1[tid_l1][tid_l2] = ptr;

    if (ptr == NULL){
        int c = 0;
        for (int x = 0; x < 64; x++){
            if (proc->threads_table_l1[tid_l1][x] != NULL){
                c++;
                break;
            }
        }
        if (c == 0){
            kernel_free(proc->threads_table_l1[tid_l1]);
            proc->threads_table_l1[tid_l1] = NULL;
        }
    }
}

task_control_block_t* thread_getptr(uint32_t tid){
    process_t* proc = process_getptr(tid >> 16);
    if (proc == NULL) return NULL;
    uint8_t tid_l1 = (tid >> 6) & 0x3f;
    uint8_t tid_l2 = tid & 0x3f;
    if (proc->threads_table_l1[tid_l1] == NULL){
        return NULL;
    }
    return proc->threads_table_l1[tid_l1][tid_l2];
}

int32_t process_create(){
    proc_lock();
    int32_t pid = -1;
    for (uint16_t x = 0; x < sizeof(process_bitmap) / sizeof(uint64_t); x++){
        if (process_bitmap[x] != 0xFFFFFFFFFFFFFFFF){
            int bit_index = __builtin_ctzll(~process_bitmap[x]);
            pid = (x * 64) + bit_index;
            process_bitmap[x] |= (1ULL << bit_index);
            break;
        }
    }
    if (pid == -1){ proc_unlock(); return -1; }

    process_t* addr = kernel_zalloc(sizeof(process_t));
    if (addr == NULL) {
        process_bitmap[pid / 64] &= ~(1ULL << (pid % 64));
        proc_unlock();
        return -1;
    }

    addr->mmu_top_table = mmu_create_top_table();

    addr->pid = pid;
    atomic_init(&addr->mmu_table_refs, 1);
    addr->is_dying = false;
    
    process_setptr(pid, addr);

    process_counter++;

    proc_unlock();
    return addr->pid;
}


uint64_t thread_create(uint16_t pid, uint8_t* entry_point, uint8_t* stack_pointer, uint8_t priority){
    if (priority >= MAX_PRIORITY){
        return 0;
    }
    proc_lock();

    process_t* cur_proc = process_getptr(pid);
    if (cur_proc == NULL) { proc_unlock(); return 0; }
    if (cur_proc->is_dying) { proc_unlock(); return 0; }


    task_control_block_t* addr = NULL;

    uint32_t ltid = 0;
    bool found = false;
    for (uint16_t x = 0; x < sizeof(cur_proc->threads_bitmap) / sizeof(uint64_t); x++){
        if (cur_proc->threads_bitmap[x] != 0xFFFFFFFFFFFFFFFF){
            int bit_index = __builtin_ctzll(~cur_proc->threads_bitmap[x]);
            ltid = (x * 64) + bit_index;
            cur_proc->threads_bitmap[x] |= (1ULL << bit_index);
            found = true;
            break;
        }
    }
    if (!found) {
        proc_unlock();
        return 0; 
    } else {
        addr = kernel_zalloc(sizeof(task_control_block_t));
        if (addr == NULL) { proc_unlock(); return 0; } 
    }

    cur_proc->thread_counter++;

    addr->tid = ((uint32_t)pid << 16) | ltid;
    addr->process = cur_proc;
    addr->affinity = -1;
    addr->kernel_SP = alloc_kernel_stack();
    addr->initial_kernel_SP = addr->kernel_SP;
    addr->user_SP = (uint64_t)stack_pointer;
    addr->user_IP = (uint64_t)entry_point;
    addr->state = THREAD_READY;
    addr->wait_for_tick = 0;
    addr->base_priority = priority;
    addr->current_priority = priority;
    addr->inherited_priority = 0;
    addr->quantum_remaining = QUANTUM_TICKS;

    thread_setptr(addr->tid, addr);
    space_get(cur_proc);
    prepare_stack(addr);


    task_control_block_t* current = get_thread_info_ptr();
    int target_cpu = (current->affinity == -1) ? current->cpu_id : current->affinity;

    addr->cpu_id = target_cpu;
    
    rq_lock(cpu_list[target_cpu]);
    insert_ready(cpu_list[target_cpu], addr);
    rq_unlock(cpu_list[target_cpu]);
    

    proc_unlock();
    return addr->tid;
}

task_control_block_t* thread_idle_create(uint32_t cpu_id){

    task_control_block_t* idle = kernel_zalloc(sizeof(task_control_block_t));



    process_bitmap[0] |= 1;
    idle->tid = 0;

    idle->process = NULL;

    idle->cpu_id = cpu_id;
    idle->affinity = cpu_id;

    idle->kernel_SP = alloc_kernel_stack();
    idle->initial_kernel_SP = idle->kernel_SP;
    idle->user_SP = 0;
    idle->user_IP = 0;
    idle->state = THREAD_IDLE;
    idle->base_priority = 0;
    idle->current_priority = 0;
    idle->inherited_priority = 0;
    idle->quantum_remaining = QUANTUM_TICKS;

    cpu_list[cpu_id]->current_thread = idle;
    cpu_list[cpu_id]->idle_thread = idle;
    cpu_list[cpu_id]->prev_slot = NULL;
    cpu_list[cpu_id]->held_space = NULL;  
    return idle;
    //after this use set_thread_info_ptr on every core to set idle thread as current
}



void enqueue_dead_thread(task_control_block_t* thread) {
    rem_lock();
    
    thread->next = NULL;
    if (removal_list_tail == NULL) {
        removal_list_head = thread;
        removal_list_tail = thread;
    } else {
        removal_list_tail->next = thread;
        removal_list_tail = thread;
    }
    removal_counter++;
    rem_unlock(); 
}

void reap_dead_threads(int batch) {
    task_control_block_t* list = NULL;
    rem_lock();
    while (removal_list_head && batch-- > 0) {
        task_control_block_t* t = removal_list_head;
        removal_list_head = t->next;
        if (!removal_list_head) removal_list_tail = NULL;
        t->next = list; list = t;
        removal_counter--;
    }
    rem_unlock();

    while (list) {
        task_control_block_t* n = list->next;
        process_t* p = list->process;
        if (list->initial_kernel_SP) free_kernel_stack(list->initial_kernel_SP);
        kernel_free(list);
        if (p) space_put(p);
        list = n;
    }
}


int remove_from_ready(cpu_core_t* cpu, task_control_block_t* t) {
    uint32_t mask = cpu->ready_summary;
    while (mask) {
        int prio = __builtin_ctz(mask);
        mask &= ~(1u << prio);
        task_control_block_t* cur = cpu->ready_head[prio];
        task_control_block_t* prev = NULL;
        while (cur) {
            if (cur == t) {
                if (prev) prev->next = cur->next;
                else      cpu->ready_head[prio] = cur->next;
                if (cpu->ready_tail[prio] == cur) cpu->ready_tail[prio] = prev;
                if (!cpu->ready_head[prio]) cpu->ready_summary &= ~(1u << prio);
                cpu->ready_count--;
                cur->next = NULL;
                return 0;
            }
            prev = cur; cur = cur->next;
        }
    }
    return -1;
}


static void switch_space(task_control_block_t* next) {
    cpu_core_t* cpu = get_current_cpu();
    process_t* want = next->process;
    if (want && cpu->held_space != want) {
        space_get(want);
        mmu_set_top_table(want->mmu_top_table);
        process_t* old = cpu->held_space;
        cpu->held_space = want;
        if (old) space_put(old);
    }
}

static void dispatch(task_control_block_t* next) {
    logk("HELLO SCHED!");

    set_thread_info_ptr(next);
    switch_space(next);
    start_timer(10000);
    userspace_jmp(next);
    __builtin_unreachable();
}

static void thread_kill(task_control_block_t* t) {
    process_t* p = t->process;
    uint32_t ltid = t->tid & 0xFFFF;

    p->threads_bitmap[ltid / 64] &= ~(1ULL << (ltid % 64));
    p->thread_counter--;
    thread_setptr(t->tid, NULL);

    cpu_core_t* c = cpu_list[t->cpu_id];
    if (c == NULL) { t->state = THREAD_DEAD; return; }

    rq_lock(c);
    bool running = (t->state == THREAD_RUNNING);

    if (c && c->prev_slot == t) c->prev_slot = NULL;
    if (!running) remove_from_ready(c, t);

    t->state = THREAD_DEAD;
    rq_unlock(c);

    // ipc_thread_teardown(t):

    if (!running) enqueue_dead_thread(t);
}


static void exit_if_dead(void) {
    if (get_thread_info_ptr()->state == THREAD_DEAD) {
        dispatch(schedule());
        __builtin_unreachable();
    }
}

intptr_t thread_remove(uint32_t tid) {
    if (tid == 0) return -1;
    task_control_block_t* self = get_thread_info_ptr();

    proc_lock();
    task_control_block_t* t = thread_getptr(tid);
    if (!t)                      { proc_unlock(); return -2; }
    if (t->state == THREAD_DEAD) { proc_unlock(); return -4; }

    process_t* owner = self->process;
    if (t->process != owner &&
        !(owner && (owner->rights & (PROC_REMOVE_RIGHT | PROC_DRIVER_RIGHT)))) {
        proc_unlock(); return -3;
    }

    process_t* p = t->process;
    thread_kill(t);
    bool last = (p->thread_counter == 0 && !p->is_dying);
    proc_unlock();

    if (last) process_kill(p->pid);
    exit_if_dead();
    return 0;
}


intptr_t process_kill(uint16_t pid) {
    if (pid == 0) return -1;

    proc_lock();
    process_t* p = process_getptr(pid);
    if (!p) { proc_unlock(); return -2; }

    process_t* cur = get_thread_info_ptr()->process;
    if (p != cur && !(cur && (cur->rights & (PROC_REMOVE_RIGHT | PROC_DRIVER_RIGHT)))) {
        proc_unlock(); return -3;
    }
    if (p->is_dying) { proc_unlock(); return 0; }
    p->is_dying = true;

    for (;;) {
        uint32_t w = 0;
        while (w < 64 && p->threads_bitmap[w] == 0) w++;
        if (w == 64) break;
        uint32_t ltid = w * 64 + __builtin_ctzll(p->threads_bitmap[w]);
        task_control_block_t* t = thread_getptr(((uint32_t)pid << 16) | ltid);
        if (!t) { p->threads_bitmap[w] &= ~(1ULL << (ltid % 64)); continue; }
        thread_kill(t);
    }

    process_setptr(pid, NULL);
    process_bitmap[pid / 64] &= ~(1ULL << (pid % 64));
    process_counter--;
    proc_unlock();

    // ipc_process_teardown(p);


    if (atomic_load_explicit(&p->mmu_table_refs, memory_order_acquire) == 1)
        mmu_cleanup_userspace_top_table(p->mmu_top_table);

    space_put(p);
    exit_if_dead();
    return 0;
}


uint64_t process_getrights(uint16_t pid){
    proc_lock();
    process_t* ptr = process_getptr(pid);
    uint64_t r = (ptr == NULL) ? PROC_ERR_RIGHT : ptr->rights;
    proc_unlock();
    return r;
}

int64_t process_setrights(uint16_t pid, uint64_t rights){
    proc_lock(); 
    process_t* cur = get_thread_info_ptr()->process;
    if (cur == NULL || !(cur->rights & PROC_PROCLOCADER_RIGHT)) {
        proc_unlock(); return -1;
    }

    process_t* ptr = process_getptr(pid);
    if (ptr == NULL) { proc_unlock(); return -1; }
    ptr->rights = rights;
    proc_unlock();
    return 0;
}

int64_t process_ki_setrights(uint16_t pid, uint64_t rights){
    proc_lock();
    process_t* ptr = process_getptr(pid);
    if (ptr == NULL) { proc_unlock(); return -1; }
    ptr->rights = rights;
    proc_unlock();
    return 0;
}

uint32_t thread_gettid(){
    return get_thread_info_ptr()->tid;
}

uint16_t process_getpid(void){
    process_t* p = get_thread_info_ptr()->process;
    return p ? p->pid : 0;
}



int64_t thread_setaffinity(uint32_t tid, int64_t affinity){
    proc_lock();
    task_control_block_t* current_thread = thread_getptr(tid);

    if (current_thread == NULL){
        proc_unlock();
        return -2;
    }
    current_thread->affinity = affinity;
    proc_unlock();
    return 0;
}


int64_t thread_getaffinity(uint32_t tid){
    proc_lock();
    task_control_block_t* current_thread = thread_getptr(tid);

    if (current_thread == NULL){
        proc_unlock();
        return -2;
    }
    proc_unlock();
    return current_thread->affinity;
}

thread_state_t thread_getstate(uint32_t tid){
    proc_lock();  
    task_control_block_t* current_thread = thread_getptr(tid);

    if (current_thread == NULL){
        proc_unlock();
        return THREAD_NOT_EXISTS;
    }
    proc_unlock();
    return current_thread->state;
}


task_control_block_t* pick_next_thread(cpu_core_t* cpu) {
    if (cpu->ready_summary == 0) {
        return NULL;
    }


    int highestPrio = 31 - __builtin_clz(cpu->ready_summary);

    task_control_block_t* t = cpu->ready_head[highestPrio];

    cpu->ready_head[highestPrio] = t->next;
    if (cpu->ready_head[highestPrio] == NULL) {
        cpu->ready_tail[highestPrio] = NULL;
        cpu->ready_summary &= ~(1 << highestPrio);
    }

    cpu->ready_count--;
    return t;
}

void insert_ready(cpu_core_t* cpu, task_control_block_t* t) {
    int prio = t->current_priority;
    cpu->ready_summary |= (1 << prio);
    t->next = NULL;
    if (cpu->ready_tail[prio] == NULL) {
        cpu->ready_head[prio] = t;
        cpu->ready_tail[prio] = t;
    } else {
        cpu->ready_tail[prio]->next = t;
        cpu->ready_tail[prio] = t;
    }
    t->state = THREAD_READY;
    cpu->ready_count++;
}



task_control_block_t* try_steal_work(cpu_core_t* cpu) {
    uint32_t my_id = cpu->cpu_id;

    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (cpu_list[i] == NULL) continue;
        if (i == my_id) continue;

        cpu_core_t* victim = cpu_list[i];

        if (victim->ready_count <= 1) continue;
        if (victim->ready_summary == 0) continue;

        if (!spin_trylock(&victim->ready_spinlock)) continue; 
        if (victim->ready_summary == 0) {
            spin_unlock(&victim->ready_spinlock);
            continue;
        }

        int prio = 31 - __builtin_clz(victim->ready_summary);

        task_control_block_t* stolen = victim->ready_head[prio];
        task_control_block_t* prev = NULL;

        while (stolen != NULL) {
            if (stolen->affinity == -1) {

                if (prev == NULL) {
                    victim->ready_head[prio] = stolen->next;
                } else {
                    prev->next = stolen->next;
                }

                if (victim->ready_head[prio] == NULL) {
                    victim->ready_tail[prio] = NULL;
                    victim->ready_summary &= ~(1 << prio);
                }

                victim->ready_count--;
                spin_unlock(&victim->ready_spinlock);
                return stolen;
            }


            prev = stolen;
            stolen = stolen->next;
        }
        spin_unlock(&victim->ready_spinlock);
    }

    return NULL;
}

task_control_block_t* schedule(void) {
    task_control_block_t* current = get_thread_info_ptr();
    cpu_core_t* cpu = get_current_cpu();

    rq_lock(cpu);
    task_control_block_t* prev = cpu->prev_slot;
    if (prev) {
        cpu->prev_slot = NULL;
        if (prev->state == THREAD_DEAD) {
            enqueue_dead_thread(prev);
        } else {
           insert_ready(cpu, prev);
        }
    }
    rq_unlock(cpu);

    reap_dead_threads(8);


    for (;;) {
        rq_lock(cpu);
        task_control_block_t* next = pick_next_thread(cpu);
        if (!next) next = try_steal_work(cpu);

        if (next && next->state == THREAD_DEAD) {
            rq_unlock(cpu);
            enqueue_dead_thread(next);
            continue;
        }
        if (!next && current->state == THREAD_RUNNING && current->process)
            next = current;

        if (next && next->state != THREAD_IDLE) {
            if (next != current) {
                if (current->state == THREAD_RUNNING) current->state = THREAD_READY;
                if (current->state == THREAD_READY || current->state == THREAD_DEAD) {
                    current->cpu_id = cpu->cpu_id;
                    cpu->prev_slot = current;
                }
                next->cpu_id = cpu->cpu_id;
                cpu->current_thread = next;
            }
            next->state = THREAD_RUNNING;
            rq_unlock(cpu);;
            return next;
        }
        rq_unlock(cpu);
        reap_dead_threads(8);
    }
}

void start_sched(void){
    task_control_block_t* current = get_thread_info_ptr();

    if (current->process != NULL) {
        current->quantum_remaining--;
        if (current->quantum_remaining <= 0) {
            if (current->current_priority > current->base_priority &&
                current->inherited_priority == 0) current->current_priority--;
            current->quantum_remaining = QUANTUM_TICKS;
        }
    }

    dispatch(schedule());
    __builtin_unreachable();
}

task_control_block_t* sched_handler(void){
    task_control_block_t* current = get_thread_info_ptr();

    if (current->process != NULL) {
        current->quantum_remaining--;
        if (current->quantum_remaining <= 0) {
            if (current->current_priority > current->base_priority &&
                current->inherited_priority == 0) current->current_priority--;
            current->quantum_remaining = QUANTUM_TICKS;
        }
    }

    task_control_block_t* next = schedule();

    logk("HELLO SCHED!");

    set_thread_info_ptr(next);
    switch_space(next);
    start_timer(10000);
    return next;
}