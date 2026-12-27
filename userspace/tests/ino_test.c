#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <sys/inotify.h>

static int fails = 0;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("ino_test: %s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; } while (0)

int main(void) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK("init1", fd >= 0);
    int wd = inotify_add_watch(fd, "/", IN_CREATE | IN_MODIFY | IN_DELETE);
    CHECK("add_watch_existing", wd > 0);
    CHECK("add_watch_missing_enoent", inotify_add_watch(fd, "/no/such/path", IN_MODIFY) < 0 && errno == ENOENT);
    CHECK("rm_watch", inotify_rm_watch(fd, wd) == 0);
    char buf[64];
    CHECK("read_nonblock_eagain", read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
    CHECK("close", close(fd) == 0);
    printf("ino_test: %s (%d failures)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails ? 2 : 0;
}
