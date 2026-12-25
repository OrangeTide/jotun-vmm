/* linuxcowthr.c : stress COW fork concurrently with sibling threads dirtying pages (SMP). */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned char *buf;
static long ps;
static atomic_int stop_flag;

static void *
writer_thread(void *arg)
{
    int id = (int)(long)arg;
    unsigned char val = (unsigned char)(0x20 + id);
    unsigned char *page = buf + (size_t)(id + 1) * (size_t)ps;
    while (!atomic_load(&stop_flag)) {
        for (long i = 0; i < ps; i += 64)
            page[i] = val;
        val++;
        sched_yield();
    }
    return NULL;
}

int
main(void)
{
    ps = sysconf(_SC_PAGESIZE);
    buf = mmap(NULL, (size_t)ps * 8, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    memset(buf, 0x11, (size_t)ps * 8);

    pthread_t th[3];
    for (long i = 0; i < 3; i++) {
        if (pthread_create(&th[i], NULL, writer_thread, (void *)i) != 0) {
            perror("pthread_create");
            return 1;
        }
    }

    for (int iter = 0; iter < 16; iter++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            /* Child writes page 0 and verifies its own write sticks. */
            memset(buf, (unsigned char)(0xa0 + iter), (size_t)ps);
            if (buf[0] != (unsigned char)(0xa0 + iter))
                _exit(2);
            _exit(0);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "iter %d failed status=0x%x\n", iter, st);
            return 1;
        }
        if (buf[0] != 0x11) {
            fprintf(stderr, "parent page 0 corrupted: %02x\n", buf[0]);
            return 1;
        }
    }

    atomic_store(&stop_flag, 1);
    for (int i = 0; i < 3; i++)
        pthread_join(th[i], NULL);

    munmap(buf, (size_t)ps * 8);
    printf("linuxcowthr: ok\n");
    return 0;
}
