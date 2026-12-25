/* linuxfp : FP/vector registers must survive syscalls, blocking switches and
 * fork, and must not leak from one process into another.
 *
 * Linux preserves the full vector register set across syscalls, including a
 * blocking one that parks the task while others run. The guest used to save
 * only the callee-saved vector registers on a task switch, so a process
 * returning from a blocking read saw whatever another process had left in
 * the caller-saved registers, and a forked child started with zeros instead
 * of its parent's registers.
 *
 * The checks use raw syscalls in inline asm: a libc call may clobber
 * caller-saved vector registers by ABI, so only a raw syscall boundary tests
 * what the kernel preserves. */
#include <stdint.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static void
check(int ok, const char *what)
{
    write(1, ok ? "[ok]   " : "[FAIL] ", ok ? 7 : 8);
    write(1, what, strlen(what));
    write(1, "\n", 1);
    if (!ok)
        fails++;
}

#if defined(__aarch64__)
#define NWIDE 64
#elif defined(__x86_64__)
#define NWIDE 32
#else
#define NWIDE 0
#endif

static uint64_t patbuf[NWIDE > 0 ? NWIDE : 1];
static uint64_t patb[NWIDE > 0 ? NWIDE : 1];
static uint64_t gotbuf[NWIDE > 0 ? NWIDE : 1];

static void
fill(uint64_t *p, uint64_t seed)
{
    for (int i = 0; i < NWIDE; i++)
        p[i] = seed | (uint64_t)i;
}

static int
matches(const uint64_t *p)
{
    for (int i = 0; i < NWIDE; i++)
        if (gotbuf[i] != p[i])
            return 0;
    return 1;
}

#if defined(__aarch64__)
/* Set every vector register from patp, raw-read one byte from fd, capture
 * all vector registers into gotp. The read blocks until the child writes,
 * so other tasks run (and clobber the registers) in between. */
static void
arm_block_read(const uint64_t *patp, uint64_t *gotp, int fd, char *bytep)
{
    register long x8 asm("x8") = 63;
    register long x0 asm("x0") = fd;
    register char *x1 asm("x1") = bytep;
    register long x2 asm("x2") = 1;

    __asm__ volatile(
        "ldr q0, [%[p], #0]\n"
        "ldr q1, [%[p], #16]\n"
        "ldr q2, [%[p], #32]\n"
        "ldr q3, [%[p], #48]\n"
        "ldr q4, [%[p], #64]\n"
        "ldr q5, [%[p], #80]\n"
        "ldr q6, [%[p], #96]\n"
        "ldr q7, [%[p], #112]\n"
        "ldr q8, [%[p], #128]\n"
        "ldr q9, [%[p], #144]\n"
        "ldr q10, [%[p], #160]\n"
        "ldr q11, [%[p], #176]\n"
        "ldr q12, [%[p], #192]\n"
        "ldr q13, [%[p], #208]\n"
        "ldr q14, [%[p], #224]\n"
        "ldr q15, [%[p], #240]\n"
        "ldr q16, [%[p], #256]\n"
        "ldr q17, [%[p], #272]\n"
        "ldr q18, [%[p], #288]\n"
        "ldr q19, [%[p], #304]\n"
        "ldr q20, [%[p], #320]\n"
        "ldr q21, [%[p], #336]\n"
        "ldr q22, [%[p], #352]\n"
        "ldr q23, [%[p], #368]\n"
        "ldr q24, [%[p], #384]\n"
        "ldr q25, [%[p], #400]\n"
        "ldr q26, [%[p], #416]\n"
        "ldr q27, [%[p], #432]\n"
        "ldr q28, [%[p], #448]\n"
        "ldr q29, [%[p], #464]\n"
        "ldr q30, [%[p], #480]\n"
        "ldr q31, [%[p], #496]\n"
        "svc #0\n\t"
        "str q0, [%[g], #0]\n"
        "str q1, [%[g], #16]\n"
        "str q2, [%[g], #32]\n"
        "str q3, [%[g], #48]\n"
        "str q4, [%[g], #64]\n"
        "str q5, [%[g], #80]\n"
        "str q6, [%[g], #96]\n"
        "str q7, [%[g], #112]\n"
        "str q8, [%[g], #128]\n"
        "str q9, [%[g], #144]\n"
        "str q10, [%[g], #160]\n"
        "str q11, [%[g], #176]\n"
        "str q12, [%[g], #192]\n"
        "str q13, [%[g], #208]\n"
        "str q14, [%[g], #224]\n"
        "str q15, [%[g], #240]\n"
        "str q16, [%[g], #256]\n"
        "str q17, [%[g], #272]\n"
        "str q18, [%[g], #288]\n"
        "str q19, [%[g], #304]\n"
        "str q20, [%[g], #320]\n"
        "str q21, [%[g], #336]\n"
        "str q22, [%[g], #352]\n"
        "str q23, [%[g], #368]\n"
        "str q24, [%[g], #384]\n"
        "str q25, [%[g], #400]\n"
        "str q26, [%[g], #416]\n"
        "str q27, [%[g], #432]\n"
        "str q28, [%[g], #448]\n"
        "str q29, [%[g], #464]\n"
        "str q30, [%[g], #480]\n"
        "str q31, [%[g], #496]\n"
        : "+r"(x0)
        : [p] "r"(patp), [g] "r"(gotp), "r"(x8), "r"(x1), "r"(x2)
        : "x9", "x10", "x11", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
}

/* Child half of the pipe test: load a different pattern everywhere, raw-write
 * the byte the parent is blocked reading, raw-exit. */
static void
arm_child_pollute(const uint64_t *patp, int fd, char c)
{
    register long x8 asm("x8") = 64;
    register long x0 asm("x0") = fd;
    register char *x1 asm("x1") = &c;
    register long x2 asm("x2") = 1;

    __asm__ volatile(
        "ldr q0, [%[p], #0]\n"
        "ldr q1, [%[p], #16]\n"
        "ldr q2, [%[p], #32]\n"
        "ldr q3, [%[p], #48]\n"
        "ldr q4, [%[p], #64]\n"
        "ldr q5, [%[p], #80]\n"
        "ldr q6, [%[p], #96]\n"
        "ldr q7, [%[p], #112]\n"
        "ldr q8, [%[p], #128]\n"
        "ldr q9, [%[p], #144]\n"
        "ldr q10, [%[p], #160]\n"
        "ldr q11, [%[p], #176]\n"
        "ldr q12, [%[p], #192]\n"
        "ldr q13, [%[p], #208]\n"
        "ldr q14, [%[p], #224]\n"
        "ldr q15, [%[p], #240]\n"
        "ldr q16, [%[p], #256]\n"
        "ldr q17, [%[p], #272]\n"
        "ldr q18, [%[p], #288]\n"
        "ldr q19, [%[p], #304]\n"
        "ldr q20, [%[p], #320]\n"
        "ldr q21, [%[p], #336]\n"
        "ldr q22, [%[p], #352]\n"
        "ldr q23, [%[p], #368]\n"
        "ldr q24, [%[p], #384]\n"
        "ldr q25, [%[p], #400]\n"
        "ldr q26, [%[p], #416]\n"
        "ldr q27, [%[p], #432]\n"
        "ldr q28, [%[p], #448]\n"
        "ldr q29, [%[p], #464]\n"
        "ldr q30, [%[p], #480]\n"
        "ldr q31, [%[p], #496]\n"
        "svc #0\n\t"
        "mov x8, #93\n\t"
        "mov x0, #0\n\t"
        "svc #0\n\t"
        :
        : [p] "r"(patp), "r"(x8), "r"(x0), "r"(x1), "r"(x2)
        : "x9", "memory");
}

/* Set every vector register from patp, raw clone() with flags 0 (fork),
 * capture all registers into gotp, and return the syscall result. */
static long
arm_raw_fork(const uint64_t *patp, uint64_t *gotp)
{
    register long x8 asm("x8") = 220;
    register long x0 asm("x0") = 0;
    register long x1 asm("x1") = 0;
    register long x2 asm("x2") = 0;
    register long x3 asm("x3") = 0;
    register long x4 asm("x4") = 0;

    __asm__ volatile(
        "ldr q0, [%[p], #0]\n"
        "ldr q1, [%[p], #16]\n"
        "ldr q2, [%[p], #32]\n"
        "ldr q3, [%[p], #48]\n"
        "ldr q4, [%[p], #64]\n"
        "ldr q5, [%[p], #80]\n"
        "ldr q6, [%[p], #96]\n"
        "ldr q7, [%[p], #112]\n"
        "ldr q8, [%[p], #128]\n"
        "ldr q9, [%[p], #144]\n"
        "ldr q10, [%[p], #160]\n"
        "ldr q11, [%[p], #176]\n"
        "ldr q12, [%[p], #192]\n"
        "ldr q13, [%[p], #208]\n"
        "ldr q14, [%[p], #224]\n"
        "ldr q15, [%[p], #240]\n"
        "ldr q16, [%[p], #256]\n"
        "ldr q17, [%[p], #272]\n"
        "ldr q18, [%[p], #288]\n"
        "ldr q19, [%[p], #304]\n"
        "ldr q20, [%[p], #320]\n"
        "ldr q21, [%[p], #336]\n"
        "ldr q22, [%[p], #352]\n"
        "ldr q23, [%[p], #368]\n"
        "ldr q24, [%[p], #384]\n"
        "ldr q25, [%[p], #400]\n"
        "ldr q26, [%[p], #416]\n"
        "ldr q27, [%[p], #432]\n"
        "ldr q28, [%[p], #448]\n"
        "ldr q29, [%[p], #464]\n"
        "ldr q30, [%[p], #480]\n"
        "ldr q31, [%[p], #496]\n"
        "svc #0\n\t"
        "str q0, [%[g], #0]\n"
        "str q1, [%[g], #16]\n"
        "str q2, [%[g], #32]\n"
        "str q3, [%[g], #48]\n"
        "str q4, [%[g], #64]\n"
        "str q5, [%[g], #80]\n"
        "str q6, [%[g], #96]\n"
        "str q7, [%[g], #112]\n"
        "str q8, [%[g], #128]\n"
        "str q9, [%[g], #144]\n"
        "str q10, [%[g], #160]\n"
        "str q11, [%[g], #176]\n"
        "str q12, [%[g], #192]\n"
        "str q13, [%[g], #208]\n"
        "str q14, [%[g], #224]\n"
        "str q15, [%[g], #240]\n"
        "str q16, [%[g], #256]\n"
        "str q17, [%[g], #272]\n"
        "str q18, [%[g], #288]\n"
        "str q19, [%[g], #304]\n"
        "str q20, [%[g], #320]\n"
        "str q21, [%[g], #336]\n"
        "str q22, [%[g], #352]\n"
        "str q23, [%[g], #368]\n"
        "str q24, [%[g], #384]\n"
        "str q25, [%[g], #400]\n"
        "str q26, [%[g], #416]\n"
        "str q27, [%[g], #432]\n"
        "str q28, [%[g], #448]\n"
        "str q29, [%[g], #464]\n"
        "str q30, [%[g], #480]\n"
        "str q31, [%[g], #496]\n"
        : "+r"(x0)
        : [p] "r"(patp), [g] "r"(gotp), "r"(x8), "r"(x1), "r"(x2), "r"(x3),
          "r"(x4)
        : "x9", "x10", "x11", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
    return x0;
}
#elif defined(__x86_64__)
static void
x86_block_read(const uint64_t *patp, uint64_t *gotp, int fd, char *bytep)
{
    register long rax asm("rax") = 0;
    register long rdi asm("rdi") = fd;
    register char *rsi asm("rsi") = bytep;
    register long rdx asm("rdx") = 1;

    __asm__ volatile(
        "movaps 0(%[p]), %%xmm0\n"
        "movaps 16(%[p]), %%xmm1\n"
        "movaps 32(%[p]), %%xmm2\n"
        "movaps 48(%[p]), %%xmm3\n"
        "movaps 64(%[p]), %%xmm4\n"
        "movaps 80(%[p]), %%xmm5\n"
        "movaps 96(%[p]), %%xmm6\n"
        "movaps 112(%[p]), %%xmm7\n"
        "movaps 128(%[p]), %%xmm8\n"
        "movaps 144(%[p]), %%xmm9\n"
        "movaps 160(%[p]), %%xmm10\n"
        "movaps 176(%[p]), %%xmm11\n"
        "movaps 192(%[p]), %%xmm12\n"
        "movaps 208(%[p]), %%xmm13\n"
        "movaps 224(%[p]), %%xmm14\n"
        "movaps 240(%[p]), %%xmm15\n"
        "syscall\n\t"
        "movaps %%xmm0, 0(%[g])\n"
        "movaps %%xmm1, 16(%[g])\n"
        "movaps %%xmm2, 32(%[g])\n"
        "movaps %%xmm3, 48(%[g])\n"
        "movaps %%xmm4, 64(%[g])\n"
        "movaps %%xmm5, 80(%[g])\n"
        "movaps %%xmm6, 96(%[g])\n"
        "movaps %%xmm7, 112(%[g])\n"
        "movaps %%xmm8, 128(%[g])\n"
        "movaps %%xmm9, 144(%[g])\n"
        "movaps %%xmm10, 160(%[g])\n"
        "movaps %%xmm11, 176(%[g])\n"
        "movaps %%xmm12, 192(%[g])\n"
        "movaps %%xmm13, 208(%[g])\n"
        "movaps %%xmm14, 224(%[g])\n"
        "movaps %%xmm15, 240(%[g])\n"
        : "+r"(rax)
        : [p] "r"(patp), [g] "r"(gotp), "r"(rdi), "r"(rsi), "r"(rdx)
        : "rcx", "r11", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

static void
x86_child_pollute(const uint64_t *patp, int fd, char c)
{
    register long rax asm("rax") = 1;
    register long rdi asm("rdi") = fd;
    register char *rsi asm("rsi") = &c;
    register long rdx asm("rdx") = 1;

    __asm__ volatile(
        "movaps 0(%[p]), %%xmm0\n"
        "movaps 16(%[p]), %%xmm1\n"
        "movaps 32(%[p]), %%xmm2\n"
        "movaps 48(%[p]), %%xmm3\n"
        "movaps 64(%[p]), %%xmm4\n"
        "movaps 80(%[p]), %%xmm5\n"
        "movaps 96(%[p]), %%xmm6\n"
        "movaps 112(%[p]), %%xmm7\n"
        "movaps 128(%[p]), %%xmm8\n"
        "movaps 144(%[p]), %%xmm9\n"
        "movaps 160(%[p]), %%xmm10\n"
        "movaps 176(%[p]), %%xmm11\n"
        "movaps 192(%[p]), %%xmm12\n"
        "movaps 208(%[p]), %%xmm13\n"
        "movaps 224(%[p]), %%xmm14\n"
        "movaps 240(%[p]), %%xmm15\n"
        "syscall\n\t"
        "mov $60, %%rax\n\t"
        "mov $0, %%rdi\n\t"
        "syscall\n\t"
        :
        : [p] "r"(patp), "r"(rax), "r"(rdi), "r"(rsi), "r"(rdx)
        : "rcx", "r11", "memory");
}

static long
x86_raw_fork(const uint64_t *patp, uint64_t *gotp)
{
    register long rax asm("rax") = 57;

    __asm__ volatile(
        "movaps 0(%[p]), %%xmm0\n"
        "movaps 16(%[p]), %%xmm1\n"
        "movaps 32(%[p]), %%xmm2\n"
        "movaps 48(%[p]), %%xmm3\n"
        "movaps 64(%[p]), %%xmm4\n"
        "movaps 80(%[p]), %%xmm5\n"
        "movaps 96(%[p]), %%xmm6\n"
        "movaps 112(%[p]), %%xmm7\n"
        "movaps 128(%[p]), %%xmm8\n"
        "movaps 144(%[p]), %%xmm9\n"
        "movaps 160(%[p]), %%xmm10\n"
        "movaps 176(%[p]), %%xmm11\n"
        "movaps 192(%[p]), %%xmm12\n"
        "movaps 208(%[p]), %%xmm13\n"
        "movaps 224(%[p]), %%xmm14\n"
        "movaps 240(%[p]), %%xmm15\n"
        "syscall\n\t"
        "movaps %%xmm0, 0(%[g])\n"
        "movaps %%xmm1, 16(%[g])\n"
        "movaps %%xmm2, 32(%[g])\n"
        "movaps %%xmm3, 48(%[g])\n"
        "movaps %%xmm4, 64(%[g])\n"
        "movaps %%xmm5, 80(%[g])\n"
        "movaps %%xmm6, 96(%[g])\n"
        "movaps %%xmm7, 112(%[g])\n"
        "movaps %%xmm8, 128(%[g])\n"
        "movaps %%xmm9, 144(%[g])\n"
        "movaps %%xmm10, 160(%[g])\n"
        "movaps %%xmm11, 176(%[g])\n"
        "movaps %%xmm12, 192(%[g])\n"
        "movaps %%xmm13, 208(%[g])\n"
        "movaps %%xmm14, 224(%[g])\n"
        "movaps %%xmm15, 240(%[g])\n"
        : "+r"(rax)
        : [p] "r"(patp), [g] "r"(gotp)
        : "rcx", "r11", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    return rax;
}
#endif

int
main(void)
{
#if NWIDE == 0
    write(1, "linuxfp: skipped (unknown arch)\n", 33);
    return 0;
#else
    fill(patbuf, 0x5ec2000000000000ULL);
    fill(patb, 0xa110000000000000ULL);

    /* 1: a blocking read preserves this process's vector registers, and the
     * child's different pattern (loaded while the parent is parked) does not
     * leak into them. */
    int pfd[2];
    if (pipe(pfd) != 0) {
        write(2, "pipe failed\n", 12);
        return 1;
    }
    pid_t kid = fork();
    if (kid == 0) {
#if defined(__aarch64__)
        arm_child_pollute(patb, pfd[1], 'x');
#else
        x86_child_pollute(patb, pfd[1], 'x');
#endif
        _exit(0);
    }
    char byte = 0;
#if defined(__aarch64__)
    arm_block_read(patbuf, gotbuf, pfd[0], &byte);
#else
    x86_block_read(patbuf, gotbuf, pfd[0], &byte);
#endif
    check(byte == 'x', "blocking read returns after child write");
    check(matches(patbuf), "vector registers survive blocking syscall");
    int st = 0;
    waitpid(kid, &st, 0);

    /* 2: a forked child (and the parent) resumes with the parent's vector
     * registers, preserved across the fork syscall itself. */
    memset(gotbuf, 0, sizeof gotbuf);
#if defined(__aarch64__)
    long fr = arm_raw_fork(patbuf, gotbuf);
#else
    long fr = x86_raw_fork(patbuf, gotbuf);
#endif
    int mine = matches(patbuf);
    if (fr == 0)
        _exit(mine ? 0 : 1);            /* child: registers must be parent's */
    check(fr > 0 && mine, "vector registers survive fork (parent side)");
    st = 0;
    pid_t w = waitpid((pid_t)fr, &st, 0);
    check(w == (pid_t)fr && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "vector registers survive fork (child side)");

    write(1, fails ? "linuxfp: FAILED\n" : "linuxfp: all ok\n",
          fails ? 16 : 17);
    return fails ? 1 : 0;
#endif
}
