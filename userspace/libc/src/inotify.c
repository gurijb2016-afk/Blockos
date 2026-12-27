#include <sys/inotify.h>
#include "blockos_syscall.h"
#include "errno.h"
int inotify_init1(int flags){long r=__blockos_syscall(__SYS_inotify_init1,flags,0,0,0,0,0);if(r<0){errno=(int)-r;return -1;}return (int)r;}
int inotify_init(void){return inotify_init1(0);}
int inotify_add_watch(int fd,const char*path,uint32_t mask){long r=__blockos_syscall(__SYS_inotify_add_watch,fd,(long)path,mask,0,0,0);if(r<0){errno=(int)-r;return -1;}return (int)r;}
int inotify_rm_watch(int fd,int wd){long r=__blockos_syscall(__SYS_inotify_rm_watch,fd,wd,0,0,0,0);if(r<0){errno=(int)-r;return -1;}return 0;}
