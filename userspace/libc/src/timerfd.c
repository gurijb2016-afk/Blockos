#include <sys/timerfd.h>
#include "blockos_syscall.h"
#include "errno.h"
int timerfd_create(int clockid, int flags){long r=__blockos_syscall(__SYS_timerfd_create,clockid,flags,0,0,0,0);if(r<0){errno=(int)-r;return -1;}return (int)r;}
int timerfd_settime(int fd,int flags,const struct itimerspec*nv,struct itimerspec*ov){long r=__blockos_syscall(__SYS_timerfd_settime,fd,flags,(long)nv,(long)ov,0,0);if(r<0){errno=(int)-r;return -1;}return 0;}
int timerfd_gettime(int fd,struct itimerspec*cv){long r=__blockos_syscall(__SYS_timerfd_gettime,fd,(long)cv,0,0,0,0);if(r<0){errno=(int)-r;return -1;}return 0;}
