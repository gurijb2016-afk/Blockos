#include <stdio.h>
#include <unistd.h>
#include <sys/epoll.h>

static int fails = 0;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("ep_test: %s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; } while (0)

int main(void) {
    int p[2];
    if (pipe(p) != 0) { printf("ep_test: pipe failed\n"); return 1; }
    int ep = epoll_create1(0);
    CHECK("create", ep >= 0);

    struct epoll_event ev = { EPOLLIN, { .u64 = 42 } }, out[4];
    CHECK("ctl_add", epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0);

    CHECK("empty_timeout0", epoll_wait(ep, out, 4, 0) == 0);

    write(p[1], "x", 1);
    int n = epoll_wait(ep, out, 4, 500);
    CHECK("ready_after_write", n == 1 && (out[0].events & EPOLLIN) && out[0].data.u64 == 42);

    char c; read(p[0], &c, 1);
    CHECK("drained_timeout0", epoll_wait(ep, out, 4, 0) == 0);

    CHECK("ctl_del", epoll_ctl(ep, EPOLL_CTL_DEL, p[0], 0) == 0);
    write(p[1], "y", 1);
    CHECK("deleted_not_reported", epoll_wait(ep, out, 4, 0) == 0);
    read(p[0], &c, 1);

    CHECK("ctl_add_again", epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0);
    close(p[1]);
    n = epoll_wait(ep, out, 4, 500);
    CHECK("hup_on_eof", n == 1 && (out[0].events & (EPOLLIN | EPOLLHUP)));

    epoll_ctl(ep, EPOLL_CTL_DEL, p[0], 0);
    struct epoll_event et = { EPOLLIN | EPOLLET, { .u64 = 7 } };
    int q[2];
    pipe(q);
    CHECK("et_add", epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &et) == 0);
    write(q[1], "z", 1);
    CHECK("et_first_event", epoll_wait(ep, out, 4, 500) >= 1);
    CHECK("et_no_repeat", epoll_wait(ep, out, 4, 0) == 0);

    CHECK("close_epoll", close(ep) == 0);
    printf("ep_test: %s (%d failures)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails ? 2 : 0;
}
