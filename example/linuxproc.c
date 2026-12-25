/* linuxproc.c : synthetic /proc directory listing and core entries.
 *
 * Checks that /proc lists its standard entries and the running pid, that
 * /proc/self and /proc/self/fd resolve and list open descriptors, that key
 * pseudo-files are readable, and that /proc rejects writes. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

static int
dir_has(const char *path, const char *want)
{
    DIR *d = opendir(path);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, want) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static ssize_t
read_proc(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t r = read(fd, buf, cap - 1);
    close(fd);
    if (r >= 0)
        buf[r] = '\0';
    return r;
}

int
main(void)
{
    char buf[512], pidstr[32], fdstr[32];
    struct stat st;

    setvbuf(stdout, NULL, _IONBF, 0);

    snprintf(pidstr, sizeof pidstr, "%d", (int)getpid());

    /* /proc root listing. */
    check(dir_has("/proc", "self"), "/proc lists self");
    check(dir_has("/proc", "cpuinfo"), "/proc lists cpuinfo");
    check(dir_has("/proc", "meminfo"), "/proc lists meminfo");
    check(dir_has("/proc", "mounts"), "/proc lists mounts");
    check(dir_has("/proc", "uptime"), "/proc lists uptime");
    check(dir_has("/proc", "version"), "/proc lists version");
    check(dir_has("/proc", pidstr), "/proc lists own pid");

    /* /proc/self symlink matches getpid(). */
    ssize_t rl = readlink("/proc/self", buf, sizeof buf - 1);
    if (rl >= 0)
        buf[rl] = '\0';
    check(rl > 0 && strcmp(buf, pidstr) == 0, "readlink /proc/self == pid");

    /* /proc/self/fd listing includes an open descriptor. */
    int p[2];
    check(pipe(p) == 0, "pipe");
    snprintf(fdstr, sizeof fdstr, "%d", p[0]);
    check(dir_has("/proc/self/fd", "0"), "/proc/self/fd lists 0");
    check(dir_has("/proc/self/fd", fdstr), "/proc/self/fd lists pipe fd");
    close(p[0]);
    close(p[1]);

    /* Key pseudo-files are readable and non-empty. */
    check(read_proc("/proc/cpuinfo", buf, sizeof buf) > 0, "read /proc/cpuinfo");
    check(read_proc("/proc/meminfo", buf, sizeof buf) > 0 &&
          strstr(buf, "MemTotal:") != NULL, "read /proc/meminfo");
    check(read_proc("/proc/mounts", buf, sizeof buf) > 0 &&
          strstr(buf, "proc") != NULL, "read /proc/mounts");
    check(read_proc("/proc/uptime", buf, sizeof buf) > 0, "read /proc/uptime");
    check(read_proc("/proc/self/status", buf, sizeof buf) > 0 &&
          strstr(buf, "Pid:") != NULL, "read /proc/self/status");
    check(read_proc("/proc/self/comm", buf, sizeof buf) > 0,
          "read /proc/self/comm");

    /* /proc is read-only. */
    errno = 0;
    check(open("/proc/version", O_WRONLY) == -1 && errno == EACCES,
          "write open /proc/version is EACCES");
    check(stat("/proc", &st) == 0 && S_ISDIR(st.st_mode), "/proc is a dir");

    printf("linuxproc: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
