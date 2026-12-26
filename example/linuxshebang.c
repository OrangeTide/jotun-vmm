/* linuxshebang.c : a static Linux test for "#!" interpreter resolution.
 *
 * execve of a script runs the interpreter named on its "#!" line, with the
 * script path spliced into argv ahead of the script's own arguments. The error
 * paths matter as much as the happy one:
 *
 *   - a present interpreter runs (checked against /linuxhello, an in-bundle
 *     program, so there is no host round trip);
 *   - a missing interpreter makes execve fail with ENOENT. This is the error a
 *     shell reports as "cannot execute: required file not found", which is why
 *     /usr/bin/which (a "#!/bin/sh" script) fails on an image that carries no
 *     /bin/sh: the failure is a correct ENOENT, not a resolver bug;
 *   - a "#!" line with no interpreter fails with ENOEXEC.
 *
 * Run with `make linux-example EXAMPLE_PROG=linuxshebang`. An ordinary Linux
 * binary. */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void
puts2(const char *s)
{
    write(1, s, strlen(s));
}

static int fails;

static void
check(int ok, const char *what)
{
    puts2(ok ? "[ok]   " : "[FAIL] ");
    puts2(what);
    puts2("\n");
    if (!ok)
        fails++;
}

/* Write a script carrying the given "#!" first line. Returns 0 on success. */
static int
make_script(const char *path, const char *shebang)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0)
        return -1;
    int rc = write(fd, shebang, strlen(shebang)) == (long)strlen(shebang) ? 0 : -1;
    close(fd);
    return rc;
}

/* Fork a child that execve()s the script. The happy path replaces the child
 * with the interpreter, which exits 0; an execve failure makes the child exit
 * carrying errno, so the parent reads the outcome from the wait status. A
 * status of 0 means the interpreter ran and exited 0. */
static int
run_script(const char *path)
{
    char *argv[] = { (char *)path, NULL };
    char *envp[] = { NULL };
    pid_t pid = fork();
    if (pid == 0) {
        execve(path, argv, envp);
        _exit(errno & 0x7f);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        return -1;
    if (!WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

int
main(void)
{
    /* A present interpreter: the script runs it and it exits 0. */
    check(make_script("/tmp/sh_ok", "#!/linuxhello\n") == 0, "write /tmp/sh_ok");
    check(run_script("/tmp/sh_ok") == 0, "#! with a present interpreter runs");

    /* A missing interpreter: execve fails with ENOENT (the /usr/bin/which
     * case). */
    check(make_script("/tmp/sh_missing", "#!/no/such/interp\n") == 0,
          "write /tmp/sh_missing");
    check(run_script("/tmp/sh_missing") == ENOENT,
          "#! with a missing interpreter is ENOENT");

    /* A "#!" line with no interpreter named: execve fails with ENOEXEC. */
    check(make_script("/tmp/sh_none", "#!\n") == 0, "write /tmp/sh_none");
    check(run_script("/tmp/sh_none") == ENOEXEC, "#! with no interpreter is ENOEXEC");

    puts2(fails ? "linuxshebang: FAILED\n" : "linuxshebang: all ok\n");
    return fails ? 1 : 0;
}
