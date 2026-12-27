#include <sys/signalfd.h>
#include "blockos_syscall.h"
#include "errno.h"
int signalfd(int fd,const sigset_t*mask,int flags){long r=__blockos_syscall(__SYS_signalfd4,fd,(long)mask,8,flags,0,0);if(r<0){errno=(int)-r;return -1;}return (int)r;}
