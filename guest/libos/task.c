/* task.c : per-cpu preemptive scheduler with spawn, exec, await, and notes.
 *
 * Every vcpu runs its own copy of the scheduler loop (sched_start) on its boot
 * stack, finding its private state through arch_get_percpu. A single run queue
 * and the task table are shared across cpus and guarded by one spinlock, so a
 * ready task runs on whichever cpu reaches it first. That is the whole of the
 * load balancing: push ready tasks onto the shared queue, let idle cpus pull.
 *
 * A task hands control back by switching to its cpu's saved scheduler context.
 * The crucial SMP rule is that a task is never placed on the run queue until
 * its stack pointer is saved: task_yield and task_exec only mark the outgoing
 * task READY and switch away, and the scheduler enqueues it afterwards, once
 * the switch has stored its sp. Otherwise another cpu could dequeue and resume
 * a task whose context was still being written.
 *
 * When a cpu finds the queue empty it blocks in the host (smp_idle) until some
 * cpu with new work wakes it (smp_wake_all). When the queue is empty and no cpu
 * is running a task, the system has quiesced: the discovering cpu sets the
 * shutdown flag and wakes the others so every scheduler loop returns.
 *
 * A task that exits becomes a zombie holding its exit status until a parent
 * awaits it; the stack is freed as soon as the task is gone, the slot when the
 * status is collected.
 */
#include "task.h"
#include "boot.h"

#include <stdint.h>

#include "arch.h"
#include "jotun_abi.h"
#include "mem.h"
#include "print.h"
#include "string.h"

#define MAX_TASKS   TASK_MAX
#define MAX_CPUS    8
/* Program loading runs on the init task's stack (linux_elf_run through the
 * 9P walk into the loader), and measured ~8.1 KiB deep — an 8 KiB stack left
 * only ~80 bytes of margin, so a small frame growth corrupted the heap below
 * the stack instead of faulting cleanly. Keep several times that headroom;
 * remeasure (stack watermark) before shrinking. */
#define TASK_STACK  32768
#define NO_PARENT   (-1)

enum task_state {
    TASK_FREE,
    TASK_READY,
    TASK_RUNNING,
    TASK_BLOCKED,       /* parked on an event, not runnable until woken */
    TASK_ZOMBIE,        /* exited, awaiting reap */
};

struct task {
    int                 id;
    int                 parent;
    const char          *name;
    enum task_state     state;
    task_fn             fn;
    void                *sp;        /* saved stack pointer when not running */
    unsigned char       *stack;     /* kmalloc'd base, freed at exit */
    struct task         *qnext;     /* ready-queue link */
    int                 parked;     /* BLOCKED and its sp is saved: safe to wake */
    int                 wake_pending; /* a wake arrived before the task parked */
    char                status[STATUS_MAX];
    char                notes[NNOTES][NOTE_MAX];
    int                 note_head;
    int                 note_tail;
    void                *proc;        /* opaque per-process state for the hook */
    uint32_t            affinity;     /* bit per cpu this task may run on */
};

/* Called with t->proc before the scheduler runs a task that has one, so a
 * subsystem can switch the active address space into that process. */
static void (*resume_hook)(void *proc);
static void (*idle_hook)(void);
void task_set_idle_hook(void (*fn)(void)) { idle_hook = fn; }
static int spawn_common(const char *name, task_fn fn, void *proc,
                        const void *fpstate);

/* Per-cpu state, reached through arch_get_percpu. self lets a caller that
 * holds a struct percpu * recover the pointer the arch register hands back. */
struct percpu {
    void                *lproc;     /* offset 0: read by asm (%gs:0) */
    uint64_t            vmspace;    /* offset 8: cur_vmspace (%gs:8) */
    uint64_t            scratch;    /* offset 16: x86_64 SYSCALL r15 scratch (%gs:16) */
    struct percpu       *self;      /* offset 24: arch_get_percpu() (%gs:24) */
    int                 id;
    struct task         *cur;       /* running task on this cpu, or NULL */
    void                *sched_sp;  /* this cpu's scheduler context */
    unsigned char       *reap;      /* an exec'd task's old stack, freed by
                                       this cpu's scheduler after the switch */
};

static struct percpu cpus[MAX_CPUS];

static struct task tasks[MAX_TASKS];
static struct task *runq_head;
static struct task *runq_tail;
static volatile int runq_lock;      /* guards runq + tasks table + counters */
static int running_count;           /* tasks currently executing on some cpu */
static int blocked_count;           /* tasks parked on an event */
static volatile int shutdown;       /* set once the system has quiesced */

/* Event hooks, called on an event interrupt and on idle-wake. Each subsystem
 * (net, draw) registers one to ready its own parked tasks. */
#define MAX_HOOKS 4
static void (*event_hooks[MAX_HOOKS])(void);
static int nhooks;

static volatile int hook_lock;

static void
run_event_hooks(void)
{
    unsigned long f = arch_irq_save();
    if (__atomic_exchange_n(&hook_lock, 1, __ATOMIC_ACQUIRE)) {
        arch_irq_restore(f);
        return;
    }
    for (int i = 0; i < nhooks; i++)
        event_hooks[i]();
    __atomic_store_n(&hook_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(f);
}

static struct percpu *
this_cpu(void)
{
    return arch_get_percpu();
}

/* Acquire the scheduler lock with interrupts masked. Masking on this cpu is
 * what keeps a tick from re-entering the scheduler and spinning on a lock this
 * same cpu already holds. */
static unsigned long
lock_irq(void)
{
    unsigned long f = arch_irq_save();
    while (__atomic_exchange_n(&runq_lock, 1, __ATOMIC_ACQUIRE))
        arch_cpu_relax();
    return f;
}

static void
unlock_irq(unsigned long f)
{
    __atomic_store_n(&runq_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(f);
}

/* Block this cpu in the host until another cpu wakes it. A store to the idle
 * doorbell is an MMIO exit the host parks the vcpu thread on. */
static void
smp_idle(void)
{
#ifdef __x86_64__
    extern void x86_smp_idle_enter(void);
    extern void x86_smp_idle_exit(void);
    x86_smp_idle_enter();
#endif
    *(volatile uint32_t *)JOTUN_IDLE_DOORBELL = 0;
#ifdef __x86_64__
    x86_smp_idle_exit();
#endif
}

/* Wake every idle cpu so each rechecks the run queue (new work, or shutdown). */
static void
smp_wake_all(void)
{
    *(volatile uint32_t *)JOTUN_WAKE_DOORBELL = JOTUN_WAKE_ALL;
}

/* Run-queue helpers. The caller holds runq_lock. */
static void
enqueue(struct task *t)
{
    t->qnext = NULL;
    if (runq_tail)
        runq_tail->qnext = t;
    else
        runq_head = t;
    runq_tail = t;
}

/* Whether t may run on this cpu. */
static int
allowed(const struct task *t, int cpu)
{
    return (t->affinity >> cpu) & 1;
}

/* Take the first queued task that may run on cpu, or NULL. */
static struct task *
dequeue(int cpu)
{
    struct task *prev = NULL;
    struct task *t = runq_head;

    while (t && !allowed(t, cpu)) {
        prev = t;
        t = t->qnext;
    }
    if (!t)
        return NULL;
    if (prev)
        prev->qnext = t->qnext;
    else
        runq_head = t->qnext;
    if (runq_tail == t)
        runq_tail = prev;
    t->qnext = NULL;
    return t;
}

void
cpu_init(unsigned long id)
{
    struct percpu *pc = &cpus[id];

    pc->self = pc;
    pc->id = (int)id;
    pc->cur = NULL;
    pc->sched_sp = NULL;
    pc->reap = NULL;
    arch_set_percpu(pc);
}

int
task_is_blocked(int id)
{
    return id >= 0 && id < MAX_TASKS && tasks[id].state == TASK_BLOCKED;
}

int
task_ncpu(void)
{
    int n = 0;

    for (int i = 0; i < MAX_CPUS; i++)
        n += cpus[i].self != NULL;
    return n;
}

static uint32_t
online_mask(void)
{
    uint32_t m = 0;

    for (int i = 0; i < MAX_CPUS; i++)
        if (cpus[i].self)
            m |= 1u << i;
    return m;
}

int
task_cpu(void)
{
    return this_cpu()->id;
}

uint64_t
task_affinity(int id)
{
    return tasks[id].affinity & online_mask();
}

int
task_set_affinity(int id, uint64_t mask)
{
    uint32_t m = (uint32_t)mask & online_mask();
    if (!m)
        return -1;
    unsigned long f = lock_irq();
    tasks[id].affinity = m;
    unlock_irq(f);
    smp_wake_all();     /* if it is queued, a cpu it may now use could be idle */
    return 0;
}

/* First code to run on a new task's stack. The scheduler sets cur before
 * switching in, so cur->fn is this task's function. If the function returns,
 * the task exits with success. */
static void
task_trampoline(void)
{
    this_cpu()->cur->fn();
    task_exits(NULL);
}

int
task_spawn(const char *name, task_fn fn)
{
    return spawn_common(name, fn, NULL, NULL);
}

static int
spawn_common(const char *name, task_fn fn, void *proc, const void *fpstate)
{
    int id = -1;
    unsigned long f = lock_irq();

    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->state != TASK_FREE)
            continue;

        unsigned char *stack = kmalloc(TASK_STACK);
        if (!stack)
            break;          /* table had room but the heap did not */

        t->id = i;
        t->parent = this_cpu()->cur ? this_cpu()->cur->id : NO_PARENT;
        t->name = name;
        t->fn = fn;
        t->stack = stack;
        t->sp = stack_init_fp(stack, TASK_STACK, task_trampoline, fpstate);
        t->status[0] = '\0';
        t->note_head = t->note_tail = 0;
        t->parked = 0;
        t->wake_pending = 0;
        t->proc = proc;
        t->affinity = this_cpu()->cur ? this_cpu()->cur->affinity : ~0u;
        t->state = TASK_READY;
        enqueue(t);
        id = i;
        break;
    }
    unlock_irq(f);

    if (id >= 0)
        smp_wake_all();     /* new work: rouse any cpu sitting idle */
    return id;
}

int
task_spawn_proc(const char *name, task_fn fn, void *proc)
{
    return spawn_common(name, fn, proc, NULL);
}

int
task_spawn_proc_fp(const char *name, task_fn fn, void *proc,
                   const void *fpstate)
{
    return spawn_common(name, fn, proc, fpstate);
}

void
task_set_proc(void *proc)
{
    unsigned long f = lock_irq();
    this_cpu()->cur->proc = proc;
    unlock_irq(f);
}

void
task_set_resume_hook(void (*fn)(void *proc))
{
    resume_hook = fn;
}

int
task_exec(task_fn fn)
{
    /* Allocate the fresh stack before touching scheduler state: we are running
     * on the current stack and cannot lay the new program over our own live
     * frame. kmalloc may block on the heap lock, so do it outside the switch. */
    unsigned char *stack = kmalloc(TASK_STACK);
    if (!stack)
        return -1;

    arch_irq_disable();             /* same-cpu guard; does not return */
    struct percpu *pc = this_cpu();
    struct task *t = pc->cur;

    pc->reap = t->stack;            /* scheduler frees the old stack after we go */
    t->fn = fn;
    t->stack = stack;
    t->sp = stack_init(stack, TASK_STACK, task_trampoline);
    t->status[0] = '\0';
    t->parked = 0;
    t->wake_pending = 0;
    t->state = TASK_READY;
    /* Discard this context. The scheduler re-enqueues t (now READY with a
     * fresh sp) and frees pc->reap once the switch has left this stack. */
    ctx_switch(NULL, pc->sched_sp);
    for (;;)
        ;       /* not reached */
}

void
sched_start(void)
{
    struct percpu *pc = this_cpu();

    for (;;) {
        /* Run the event hooks once per timer tick even while tasks are runnable,
         * not only when the queue drains to idle. A task that busy-waits by
         * yielding (poll, epoll_wait, wait4) keeps the queue non-empty and stays
         * in ring 0, where timer interrupts do not fire, so without this a hook
         * that readies a parked task (a timed sleep reaching its deadline, an
         * interval timer) would never run and the sleeper would starve behind
         * the spinner. Gated on the tick so it costs one scan per tick, not one
         * per context switch. */
        static uint64_t last_hook_tick;
        uint64_t tick = boot_timer_ticks();
        uint64_t prev = __atomic_load_n(&last_hook_tick, __ATOMIC_RELAXED);
        if (tick != prev &&
            __atomic_compare_exchange_n(&last_hook_tick, &prev, tick, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            run_event_hooks();
        }

        unsigned long f = lock_irq();
        if (shutdown) {
            unlock_irq(f);
            return;
        }

        struct task *t = dequeue(pc->id);
        if (!t) {
            if (!runq_head && running_count == 0 && blocked_count == 0) {
                /* Queue empty, nothing running, nothing parked: the system
                 * has quiesced. Signal every cpu to leave its scheduler. */
                shutdown = 1;
                unlock_irq(f);
                smp_wake_all();
                return;
            }
            unlock_irq(f);
            /* Either another cpu is busy and will queue work, or every task is
             * parked and a waker (another task, or a host event) will ready
             * one. Block until a wake doorbell rouses us, then recheck. */
            smp_idle();
            /* A device event may be what woke us; let the hooks ready their
             * parked tasks before we look at the queue again. */
            run_event_hooks();
            continue;
        }

        t->state = TASK_RUNNING;
        running_count++;
        pc->cur = t;
        unlock_irq(f);

        /* Switch the active address space into this process (if it is one)
         * before running it, so its private user window and trapframe are live.
         * The hook touches only shared kernel mappings, so it is safe under
         * whatever CR3 the previous task left. */
        if (t->proc && resume_hook)
            resume_hook(t->proc);

        /* Save this cpu's scheduler context and run the task. Control returns
         * here, on the same cpu, when the task yields, exec's, or exits. */
        ctx_switch(&pc->sched_sp, t->sp);

        struct task *done = pc->cur;
        pc->cur = NULL;
        if (done->proc && idle_hook)
            idle_hook();
        unsigned char *free1 = NULL, *free2 = NULL;
        int elsewhere = 0;      /* requeued, but not for this cpu */

        f = lock_irq();
        running_count--;
        if (done->state == TASK_READY) {
            /* Yielded or exec'd. Its sp is saved now, so it is safe to let
             * another cpu pick it up. */
            enqueue(done);
            elsewhere = !allowed(done, pc->id);
        } else if (done->state == TASK_BLOCKED) {
            /* Parked on an event. Its sp is saved now, so a wake may re-queue
             * it. If a wake raced in before it parked, honour that instead of
             * parking. */
            if (done->wake_pending) {
                done->wake_pending = 0;
                done->state = TASK_READY;
                enqueue(done);
                elsewhere = !allowed(done, pc->id);
            } else {
                done->parked = 1;
                blocked_count++;
            }
        } else if (done->state == TASK_ZOMBIE && done->stack) {
            /* Exited: free the stack, leave status and slot for a reaper. */
            free1 = done->stack;
            done->stack = NULL;
        }
        if (pc->reap) {
            free2 = pc->reap;
            pc->reap = NULL;
        }
        unlock_irq(f);
        if (elsewhere)
            smp_wake_all();     /* the cpu it may use could be idle */

        /* Free outside the lock: kfree takes the heap lock, and the ordering
         * is always scheduler-lock-then-heap-lock elsewhere, never the
         * reverse. Releasing first keeps that invariant simple. */
        if (free1)
            kfree(free1);
        if (free2)
            kfree(free2);
    }
}

void
task_yield(void)
{
    unsigned long f = arch_irq_save();
    struct percpu *pc = this_cpu();

    pc->cur->state = TASK_READY;
    /* Do not enqueue here: another cpu could dequeue and resume this task
     * before ctx_switch finishes saving its sp. The scheduler enqueues it on
     * the way back, when the sp is safely stored. */
    ctx_switch(&pc->cur->sp, pc->sched_sp);
    arch_irq_restore(f);
}

void
task_block(void)
{
    unsigned long f = arch_irq_save();
    struct percpu *pc = this_cpu();

    /* A wake that arrived while we were still running (before parking) cancels
     * the block: consume it and stay runnable. */
    if (pc->cur->wake_pending) {
        pc->cur->wake_pending = 0;
        arch_irq_restore(f);
        return;
    }
    pc->cur->state = TASK_BLOCKED;
    /* Like yield, do not touch the run queue here. The scheduler parks the
     * task after the switch saves its sp; only then can a wake re-queue it. */
    ctx_switch(&pc->cur->sp, pc->sched_sp);
    arch_irq_restore(f);
}

void
task_wake(int id)
{
    if (id < 0 || id >= MAX_TASKS)
        return;

    unsigned long f = lock_irq();
    struct task *t = &tasks[id];
    if (t->state == TASK_BLOCKED && t->parked) {
        /* Parked and sp saved: safe to make runnable now. */
        t->parked = 0;
        t->state = TASK_READY;
        blocked_count--;
        enqueue(t);
    } else {
        /* Blocked but not yet parked, or not blocked yet: record the wake so
         * task_block (or the scheduler's park step) honours it and does not
         * sleep through it. */
        t->wake_pending = 1;
    }
    unlock_irq(f);

    smp_wake_all();     /* a newly runnable task: rouse any idle cpu */
}

int
task_self(void)
{
    return this_cpu()->cur->id;
}

void
task_add_event_hook(void (*fn)(void))
{
    if (nhooks < MAX_HOOKS)
        event_hooks[nhooks++] = fn;
}

/* Called from the event ISR with the privilege level the interrupt came from
 * (3 = a Linux process in user mode, 0 = the libOS kernel). Run the device
 * hooks (net and draw waiters) on every tick, then preempt only when a Linux
 * user thread was running.
 *
 * The kernel stays cooperative on purpose: it runs with interrupts masked
 * throughout (IF clear from stack_init, and nothing in ring 0 runs sti), so the
 * event vector is delivered only while a Linux thread is in user mode. The cpl
 * check is belt-and-suspenders for that: were a tick ever taken in ring 0,
 * rescheduling from it could re-enter the non-reentrant scheduler or a context
 * switch, so it just runs the device hooks and returns. A tick taken in ring 3
 * preempts that user thread safely: its interrupt frame is on the thread's own
 * kernel stack (the per-thread TSS.rsp0 set by the resume hook), and no kernel
 * critical section is in flight. */
void
irq_event(unsigned cpl)
{
    run_event_hooks();
    if (cpl != 3)
        return;
    struct percpu *pc = this_cpu();
    if (pc->cur)
        task_yield();
}

void
task_exits(const char *status)
{
    arch_irq_disable();             /* does not return, so no restore */
    struct percpu *pc = this_cpu();

    strlcpy(pc->cur->status, status, STATUS_MAX);
    pc->cur->state = TASK_ZOMBIE;
    /* Nothing to save: this context is finished, so pass NULL as oldsp. */
    ctx_switch(NULL, pc->sched_sp);
    for (;;)
        ;       /* not reached */
}

int
task_await(char *buf, int nbuf)
{
    int myid = this_cpu()->cur->id;

    for (;;) {
        int live = 0;
        unsigned long f = lock_irq();

        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if (t->state == TASK_FREE || t->parent != myid)
                continue;
            if (t->state == TASK_ZOMBIE) {
                int id = t->id;
                if (buf && nbuf > 0)
                    strlcpy(buf, t->status, nbuf);
                t->state = TASK_FREE;
                unlock_irq(f);
                return id;
            }
            live = 1;
        }
        unlock_irq(f);
        if (!live)
            return -1;
        task_yield();       /* let the children make progress */
    }
}

int
task_reap(int id)
{
    if (id < 0 || id >= MAX_TASKS)
        return -1;
    unsigned long f = lock_irq();
    struct task *t = &tasks[id];
    int ok = (t->state == TASK_ZOMBIE && t->stack == NULL); /* off its cpu */
    if (ok)
        t->state = TASK_FREE;
    unlock_irq(f);
    return ok ? 0 : -1;
}

int
task_note(int id, const char *note)
{
    if (id < 0 || id >= MAX_TASKS)
        return -1;

    unsigned long f = lock_irq();
    struct task *t = &tasks[id];
    if (t->state == TASK_FREE || t->note_tail - t->note_head >= NNOTES) {
        unlock_irq(f);
        return -1;          /* gone, or queue full */
    }
    strlcpy(t->notes[t->note_tail % NNOTES], note, NOTE_MAX);
    t->note_tail++;
    unlock_irq(f);
    return 0;
}

int
task_recv_note(char *buf, int nbuf)
{
    unsigned long f = lock_irq();
    struct task *t = this_cpu()->cur;
    if (t->note_head == t->note_tail) {
        unlock_irq(f);
        return 0;
    }
    if (buf && nbuf > 0)
        strlcpy(buf, t->notes[t->note_head % NNOTES], nbuf);
    t->note_head++;
    unlock_irq(f);
    return 1;
}

static const char *
state_name(enum task_state s)
{
    switch (s) {
    case TASK_FREE:     return "free";
    case TASK_READY:    return "ready";
    case TASK_RUNNING:  return "running";
    case TASK_BLOCKED:  return "blocked";
    case TASK_ZOMBIE:   return "zombie";
    }
    return "?";
}

void
task_dump(void)
{
    con_puts("task  state    name\n");
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->state == TASK_FREE)
            continue;
        const char *st = state_name(t->state);
        int n = 0;

        con_putc('0' + (char)t->id);
        con_puts("     ");
        con_puts(st);
        /* pad the state column to a fixed width of nine */
        while (st[n])
            n++;
        for (int pad = 9 - n; pad > 0; pad--)
            con_putc(' ');
        con_puts(t->name);
        con_putc('\n');
    }
}
