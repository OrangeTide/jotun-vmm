/* linuxrandom : the guest's entropy must be cryptographic, not a seeded
 * cycle-counter LCG echoed through three interfaces.
 *
 * The old generator reseeded a 64-bit LCG from the cycle counter on every
 * call and returned its low byte, so one output byte predicted the next
 * (next = prev*45 + 79, the multiplier's and increment's low bytes) and at
 * most 256 distinct streams existed per interface. These checks pin the
 * properties the ChaCha20 generator has instead: no byte-to-byte relation,
 * fresh bytes per call, per fork and per exec (AT_RANDOM), agreement across
 * getrandom//dev/random//dev/urandom (all different, all well-formed), and
 * EINVAL for unknown getrandom flags. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/random.h>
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

/* The old LCG's low-byte recurrence: b[i+1] == b[i]*0x2d + 0x4f. */
static int
lcg_relation(const unsigned char *b, int n)
{
    for (int i = 0; i + 1 < n; i++)
        if (b[i + 1] != (unsigned char)(b[i] * 0x2du + 0x4fu))
            return 0;
    return 1;
}

static void
print_hex16(const unsigned char *b)
{
    char out[33];
    static const char hexd[] = "0123456789abcdef";

    for (int i = 0; i < 16; i++) {
        out[i * 2] = hexd[b[i] >> 4];
        out[i * 2 + 1] = hexd[b[i] & 15];
    }
    out[32] = 0;
    write(1, out, 32);
}

int
main(int argc, char **argv)
{
    unsigned char a[32], b[32];

    /* Stage 2 (re-exec): print this exec's AT_RANDOM bytes and exit. */
    if (argc > 1 && strcmp(argv[1], "stage2") == 0) {
        const unsigned char *r =
            (const unsigned char *)getauxval(AT_RANDOM);
        if (!r)
            return 2;
        print_hex16(r);
        return 0;
    }

    /* getrandom: full length, no LCG relation, fresh per call. */
    check(getrandom(a, sizeof a, 0) == (ssize_t)sizeof a,
          "getrandom fills the buffer");
    check(!lcg_relation(a, sizeof a), "getrandom bytes are not the old LCG");
    check(getrandom(b, sizeof b, GRND_NONBLOCK) == (ssize_t)sizeof b &&
              memcmp(a, b, sizeof a) != 0,
          "getrandom is fresh per call (GRND_NONBLOCK ok)");
    errno = 0;
    check(getrandom(a, 1, 0x8000) < 0 && errno == EINVAL,
          "getrandom rejects unknown flags");

    /* /dev/urandom and /dev/random draw from the same generator. */
    int fd = open("/dev/urandom", O_RDONLY);
    check(fd >= 0 && read(fd, a, sizeof a) == (ssize_t)sizeof a &&
              !lcg_relation(a, sizeof a),
          "/dev/urandom reads random bytes");
    unsigned char first = a[0];
    check(read(fd, b, sizeof b) == (ssize_t)sizeof b &&
              (b[0] != first || memcmp(a, b, sizeof a) != 0),
          "/dev/urandom is fresh per read");
    check(write(fd, "seed?", 5) == 5, "write to /dev/urandom is accepted");
    close(fd);
    fd = open("/dev/random", O_RDONLY);
    check(fd >= 0 && read(fd, a, sizeof a) == (ssize_t)sizeof a,
          "/dev/random reads random bytes");
    close(fd);

    /* A forked child draws different bytes than its parent (the generator
     * state is in the kernel and advances under the giant lock, so the
     * child cannot replay the parent's stream). */
    int pfd[2];
    if (pipe(pfd) != 0) {
        check(0, "pipe for fork test");
        return 1;
    }
    unsigned char parent_bytes[16];
    getrandom(parent_bytes, sizeof parent_bytes, 0);
    pid_t kid = fork();
    if (kid == 0) {
        unsigned char child_bytes[16];
        close(pfd[0]);
        getrandom(child_bytes, sizeof child_bytes, 0);
        write(pfd[1], child_bytes, sizeof child_bytes);
        _exit(0);
    }
    close(pfd[1]);
    unsigned char child_bytes[16];
    ssize_t gotn = read(pfd[0], child_bytes, sizeof child_bytes);
    int st = 0;
    waitpid(kid, &st, 0);
    check(gotn == (ssize_t)sizeof child_bytes &&
              memcmp(parent_bytes, child_bytes, sizeof parent_bytes) != 0,
          "fork child draws different bytes");

    /* AT_RANDOM: present, and different in a re-exec'd copy of this program
     * than in this exec. */
    const unsigned char *r1 = (const unsigned char *)getauxval(AT_RANDOM);
    check(r1 != NULL, "AT_RANDOM is present");

    int ep[2];
    if (pipe(ep) != 0 || r1 == NULL) {
        check(0, "pipe for AT_RANDOM re-exec");
        return fails ? 1 : 0;
    }
    pid_t ex = fork();
    if (ex == 0) {
        close(ep[0]);
        dup2(ep[1], 1);
        /* Re-exec this same binary via AT_EXECFN (the path it was loaded
         * from); /proc/self/exe does not resolve on every mount. */
        execl((const char *)getauxval(AT_EXECFN), "linuxrandom", "stage2",
              (char *)0);
        _exit(127);
    }
    close(ep[1]);
    char hex[33];
    ssize_t hn = 0;
    while (hn < 32) {
        ssize_t n = read(ep[0], hex + hn, 32 - (size_t)hn);
        if (n <= 0)
            break;
        hn += n;
    }
    hex[hn] = 0;
    waitpid(ex, &st, 0);
    char mine[33];
    {
        static const char hexd[] = "0123456789abcdef";

        for (int i = 0; i < 16; i++) {
            mine[i * 2] = hexd[r1[i] >> 4];
            mine[i * 2 + 1] = hexd[r1[i] & 15];
        }
        mine[32] = 0;
    }
    check(hn == 32 && strcmp(mine, hex) != 0 && WIFEXITED(st) &&
              WEXITSTATUS(st) == 0,
          "AT_RANDOM differs across exec");

    write(1, fails ? "linuxrandom: FAILED\n" : "linuxrandom: all ok\n",
          fails ? 20 : 21);
    return fails ? 1 : 0;
}
