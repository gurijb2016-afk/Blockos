#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>

static int fails = 0;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("tfd_test: %s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; } while (0)

static uint64_t now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u; }

int main(void) {
    /* One-shot timer, 100 ms, blocking read. */
    int t = timerfd_create(CLOCK_MONOTONIC, 0);
    CHECK("timerfd_create", t >= 0);
    struct itimerspec its; memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 100 * 1000000L;
    CHECK("settime_oneshot", timerfd_settime(t, 0, &its, 0) == 0);
    uint64_t t0 = now_ms();
    uint64_t cnt = 0;
    CHECK("read_oneshot", read(t, &cnt, 8) == 8 && cnt == 1);
    uint64_t el = now_ms() - t0;
    CHECK("oneshot_elapsed_ge_90ms", el >= 90);
    printf("tfd_test: oneshot elapsed=%llu ms\n", (unsigned long long)el);

    /* Nothing pending: non-blocking read must fail with EAGAIN. */
    int nb = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    CHECK("nonblock_create", nb >= 0);
    CHECK("nonblock_empty_eagain", read(nb, &cnt, 8) < 0 && errno == EAGAIN);

    /* Periodic timer, 50 ms interval, read three expirations. */
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 50 * 1000000L;
    its.it_interval.tv_nsec = 50 * 1000000L;
    CHECK("settime_interval", timerfd_settime(nb, 0, &its, 0) == 0);
    struct itimerspec cur; memset(&cur, 0, sizeof cur);
    CHECK("gettime_running", timerfd_gettime(nb, &cur) == 0 && (cur.it_value.tv_sec || cur.it_value.tv_nsec));
    t0 = now_ms();
    int got = 0;
    while (got < 3) {
        uint64_t c = 0;
        ssize_t n = read(nb, &c, 8);
        if (n == 8) { got++; continue; }
        if (n < 0 && errno == EAGAIN) { usleep(5000); continue; }
        break;
    }
    el = now_ms() - t0;
    CHECK("interval_three_expirations", got == 3);
    CHECK("interval_elapsed_ge_120ms", el >= 120);

    /* epoll on a timerfd: 80 ms timer, epoll_wait with 500 ms timeout. */
    int ep = epoll_create1(0);
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 80 * 1000000L;
    timerfd_settime(t, 0, &its, 0);
    struct epoll_event ev = { EPOLLIN, { .u64 = 9 } }, out[2];
    CHECK("epoll_add_timerfd", epoll_ctl(ep, EPOLL_CTL_ADD, t, &ev) == 0);
    int n = epoll_wait(ep, out, 2, 500);
    CHECK("epoll_reports_timerfd", n == 1 && out[0].data.u64 == 9);
    read(t, &cnt, 8);

    /* signalfd: block SIGUSR1, send it to ourselves, read it from the fd. */
    sigset_t m; sigemptyset(&m); sigaddset(&m, SIGUSR1);
    CHECK("sigprocmask_block", sigprocmask(SIG_BLOCK, &m, 0) == 0);
    int sfd = signalfd(-1, &m, 0);
    CHECK("signalfd_create", sfd >= 0);
    CHECK("kill_self", kill(getpid(), SIGUSR1) == 0);
    struct signalfd_siginfo si; memset(&si, 0, sizeof si);
    ssize_t sn = read(sfd, &si, sizeof si);
    CHECK("signalfd_read", sn == (ssize_t)sizeof si);
    CHECK("signalfd_signo_usr1", sn == (ssize_t)sizeof si && si.ssi_signo == SIGUSR1);

    printf("tfd_test: %s (%d failures)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails ? 2 : 0;
}
