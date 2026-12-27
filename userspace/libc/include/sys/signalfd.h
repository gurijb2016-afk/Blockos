#ifndef _SYS_SIGNALFD_H
#define _SYS_SIGNALFD_H
#include <signal.h>
#include <stdint.h>
#include <fcntl.h>
#define SFD_NONBLOCK O_NONBLOCK
#define SFD_CLOEXEC O_CLOEXEC
struct signalfd_siginfo {
    uint32_t ssi_signo, ssi_errno, ssi_code, ssi_pid, ssi_uid, ssi_fd;
    uint32_t ssi_tid, ssi_band, ssi_overrun, ssi_trapno;
    int32_t ssi_status; int32_t ssi_int; uint64_t ssi_ptr; uint64_t ssi_utime, ssi_stime, ssi_addr;
    uint16_t ssi_addr_lsb; uint8_t pad[46];
};
int signalfd(int fd, const sigset_t* mask, int flags);
#endif
