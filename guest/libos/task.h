/* task.h : preemptive tasks with spawn, exec, await, and notes.
 *
 * A task is a function on its own stack. A timer preempts running tasks, and
 * tasks also yield, exit, or return voluntarily. The scheduler is per-cpu over
 * a shared run queue, so ready tasks spread across whatever vcpus are idle.
 * One shared trust domain, no privilege split, so these are the process-model
 * primitives applied to tasks rather than isolated address spaces. */
#ifndef LIBOS_TASK_H
#define LIBOS_TASK_H

#include <stdint.h>

typedef void (*task_fn)(void);

/* The task-table size, so other subsystems can size per-task arrays. It bounds
 * how many tasks (libOS threads and Linux processes) can be live at once, which
 * is the real ceiling a forking workload hits first: a deep configure or a
 * parallel make holds many processes live, and at 8 the host toolchain reported
 * "fork: Cannot allocate memory". The per-slot cost is a small struct here plus
 * the per-task arrays in task.c, draw.c, net.c, and threads.c; a task's kernel
 * stacks are allocated from the growable kernel heap only when it spawns, so an
 * unused slot costs almost nothing. It must stay above LINUX_NPROC (the Linux
 * process/thread ceiling in linuxelf.c): every Linux thread runs on one libOS
 * task, and the libOS service tasks (init, net) need slots too,
 * so this is sized a little above that cap. */
#define TASK_MAX    320

/* Bind this vcpu's per-cpu state and make arch_get_percpu return it. Each vcpu
 * calls this once, with its vcpu id, before touching any task primitive. */
void cpu_init(unsigned long id);

/* Longest exit-status string, including the terminator. Like a Plan 9 exit
 * status: empty means success, non-empty names the failure. */
#define STATUS_MAX  32

/* Note strings: a small per-task queue of posted messages (the cooperative
 * stand-in for signals until async delivery arrives with preemption). */
#define NOTE_MAX    48
#define NNOTES      4

/* Create a ready task that runs fn, as a child of the current task. name is
 * borrowed, not copied, so pass stable storage. Returns the task id, or -1 if
 * the table is full or a stack cannot be allocated. */
int task_spawn(const char *name, task_fn fn);

/* Like task_spawn, but attach an opaque per-process pointer. Before the
 * scheduler runs a task whose proc is non-NULL, it calls the resume hook with
 * that pointer, so a subsystem can switch address spaces (CR3) into the right
 * process. Used by the Linux-compat guest for fork. */
int task_spawn_proc(const char *name, task_fn fn, void *proc);

/* Like task_spawn_proc, but the new task's first FP/vector state is a copy of
 * fpstate (ARCH_FPSTATE_SIZE bytes, from arch_fpstate_save) instead of zero.
 * The copy lands in the task's initial context before it is queued, so it is
 * race-free on SMP. Fork and thread clone pass the parent's live state. */
int task_spawn_proc_fp(const char *name, task_fn fn, void *proc,
                       const void *fpstate);

/* Attach proc to the current task (see task_spawn_proc). Lets a task that
 * started as an ordinary task become a process the resume hook recognises. */
void task_set_proc(void *proc);

/* Register the hook the scheduler calls with t->proc before running a task
 * that has one. Only one hook; a later call replaces it. */
void task_set_resume_hook(void (*fn)(void *proc));

/* Replace the current task's program with fn, restarting on a fresh stack. The
 * task keeps its id, name, and parent. Does not return on success; returns -1
 * only if the stack cannot be reset. */
int task_exec(task_fn fn);

/* Run this cpu's scheduler until the system quiesces (no task running and the
 * run queue empty), then return to the caller. Every vcpu calls it; the boot
 * stack becomes that cpu's scheduler stack. An idle cpu blocks in the host
 * until another cpu queues work. */
void sched_start(void);

/* Yield the CPU to the next ready task. Returns when scheduled again. */
void task_yield(void);

/* Park the current task until task_wake(its id) is called. Unlike yield, a
 * blocked task is not runnable and is not rescheduled on its own. A wake that
 * races in just before the task parks is not lost. Used to wait on an external
 * event (for example network readiness) without busy-polling. */
void task_block(void);

/* Make a blocked task runnable again. Safe to call whether or not the task has
 * parked yet, and whether or not it is currently blocked. */
void task_wake(int id);

/* The id of the running task. Valid only inside a task, not the scheduler. */
int task_self(void);

/* Whether a task is parked in task_block, and how many vcpus are running the
 * scheduler. Snapshots, for reporting. */
int task_is_blocked(int id);
int task_ncpu(void);

/* The cpu running the caller, and the set of online cpus a task may run on (one
 * bit each; a new task inherits its creator's). Setting a mask with no online
 * cpu returns -1. A running task moves the next time it is scheduled. */
int task_cpu(void);
uint64_t task_affinity(int id);
int task_set_affinity(int id, uint64_t mask);

/* Register a hook the scheduler calls on an event interrupt and whenever an
 * idle cpu is woken. A subsystem (net, draw) uses it to wake its own parked
 * tasks when a device event arrives. Several may be registered. */
void task_set_idle_hook(void (*fn)(void));
void task_add_event_hook(void (*fn)(void));

/* End the current task with an exit status (NULL or "" means success). Does
 * not return. A task that returns from its function exits with success. */
void task_exits(const char *status) __attribute__((noreturn));

/* Wait for any child to exit. Copies its status into buf (truncated to nbuf)
 * and returns the child's id. Returns -1 at once if the caller has no
 * children. Yields while children are still running. */
int task_await(char *buf, int nbuf);

/* Reap a specific exited (zombie) task by id, freeing its slot. Returns 0 if it
 * was reaped, -1 if the id is not a zombie. For a layer that tracks child
 * lifetimes itself (the Linux guest reaps by process, not by task). */
int task_reap(int id);

/* Post a note to a task. Borrowed string, copied into the target's queue.
 * Returns 0, or -1 if the id is invalid or its note queue is full. */
int task_note(int id, const char *note);

/* Receive the oldest note for the current task into buf. Returns 1 if a note
 * was delivered, 0 if the queue was empty. */
int task_recv_note(char *buf, int nbuf);

/* Print the task table: id, state, name. Observability for bring-up. */
void task_dump(void);

/* The event-interrupt handler, called from the arch ISR with the privilege
 * level the interrupt came from (3 = ring 3 / a Linux user thread, 0 = the
 * kernel). Runs the device-event hooks always, and preempts the running task
 * only when it was a Linux user thread (ring 3); the kernel stays cooperative. */
void irq_event(unsigned cpl);

#endif /* LIBOS_TASK_H */
