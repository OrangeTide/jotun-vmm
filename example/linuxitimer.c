/* linuxitimer.c : setitimer(2) and getitimer(2) for ITIMER_REAL (SIGALRM).
 *
 * Requires the host timer (JOTUN_HZ=100, which linux-smoke sets). Checks
 * one-shot delivery, getitimer remaining time, repeating intervals, disarming,
 * old_value reporting, and EINVAL on bad arguments. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

static int fails;
static volatile sig_atomic_t alarms;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

static void
on_alrm(int sig)
{
    (void)sig;
    alarms++;
}

int
main(void)
{
    struct sigaction sa;
    struct itimerval it, old, cur;

    setvbuf(stdout, NULL, _IONBF, 0);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alrm;
    check(sigaction(SIGALRM, &sa, NULL) == 0, "install SIGALRM handler");

    /* One-shot timer: 50ms. */
    memset(&it, 0, sizeof it);
    it.it_value.tv_usec = 50000;
    check(setitimer(ITIMER_REAL, &it, &old) == 0, "arm one-shot ITIMER_REAL");
    check(old.it_value.tv_sec == 0 && old.it_value.tv_usec == 0,
          "prior timer was disarmed");

    check(getitimer(ITIMER_REAL, &cur) == 0 &&
          (cur.it_value.tv_sec > 0 || cur.it_value.tv_usec > 0),
          "getitimer reports remaining time");

    /* Wait for the alarm to fire. */
    while (alarms < 1)
        pause();
    check(alarms == 1, "one-shot SIGALRM delivered");

    check(getitimer(ITIMER_REAL, &cur) == 0 &&
          cur.it_value.tv_sec == 0 && cur.it_value.tv_usec == 0,
          "one-shot disarms after firing");

    /* Repeating interval: 30ms, collect 3 ticks then disarm. */
    alarms = 0;
    memset(&it, 0, sizeof it);
    it.it_interval.tv_usec = 30000;
    it.it_value.tv_usec = 30000;
    check(setitimer(ITIMER_REAL, &it, NULL) == 0, "arm repeating ITIMER_REAL");
    while (alarms < 3)
        pause();
    check(alarms >= 3, "repeating SIGALRM fired 3 times");

    /* Disarm and verify old_value reports the previous interval. */
    memset(&it, 0, sizeof it);
    memset(&old, 0, sizeof old);
    check(setitimer(ITIMER_REAL, &it, &old) == 0, "disarm ITIMER_REAL");
    check(old.it_interval.tv_usec > 0, "old_value reports previous interval");

    /* Error cases. */
    errno = 0;
    check(setitimer(ITIMER_VIRTUAL, &it, NULL) == -1 && errno == EINVAL,
          "ITIMER_VIRTUAL is EINVAL");
    it.it_value.tv_usec = 1000000;
    errno = 0;
    check(setitimer(ITIMER_REAL, &it, NULL) == -1 && errno == EINVAL,
          "tv_usec >= 1000000 is EINVAL");

    printf("linuxitimer: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
