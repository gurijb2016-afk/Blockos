#include "progress_watch.hpp"
#include "audit.hpp"
extern "C" void blockos_space_flush(void);
#include "preempt.hpp"
#include "kernel/allocator.hpp"
#include "drivers/serial.hpp"
extern int g_frame_tag;
#define SERLOG(...) do{ char b_[256]; snprintf(b_,sizeof b_,__VA_ARGS__); serial::write_string(b_); }while(0)
#include "tls.hpp"
#include "syscall/syscall_numbers.hpp"
#include "process.hpp"
#include "arch/86_64x/paging.hpp"
#include "vfs.hpp"
#include "elf_loader.hpp"
#include "pe_loader.hpp"
#include "net_ping.hpp"
#include "input_bridge.hpp"
#include "ata_devices.hpp"
#include "drivers/virtio_rng.hpp"
#include "drivers/ahci.hpp"
#include "drivers/nvme/nvme.hpp"
#include "net/socket.hpp"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include "drivers/serial.hpp"
#include "fd_objects.hpp"

/* Address-space reclamation guard. A space may be freed only when no other
 * process still uses it (vfork children share their parent's space). Shared
 * spaces are left alone and counted, so the fault report shows the cases. */
uint64_t g_pml4_skips = 0;
uint64_t g_alias_hits = 0;
uint64_t g_reaps = 0;
uint64_t g_alias_pids = 0;
uint64_t g_alias_first_pa = 0;
uint64_t g_alias_first_va = 0;
static bool pml4_used_elsewhere(uint64_t root, const process::Process* self) {
    root &= 0x000ffffffffff000ULL;
    for (size_t i = 0; i < process::slot_count(); i++) {
        auto* x = process::slot_at(i);
        if (!x || x == self || x->state == process::State::EMPTY) continue;
        if ((x->pml4 & 0x000ffffffffff000ULL) == root) return true;
    }
    return false;
}

extern "C" int64_t blockos_tty_read(void*,size_t);
extern "C" int64_t blockos_tty_ioctl(uint64_t,void*);
extern "C" int64_t blockos_tty_write(const void*,size_t);
extern "C" uint64_t timer_uptime_ms();
extern "C" void blockos_user_return();
extern "C" uint64_t blockos_user_saved_cr3;
extern "C" uint64_t blockos_user_saved_rsp;

extern const char* (*g_map_name_lookup)(uint64_t, uint64_t*);
static int g_lock_write_pending=0;
static uint64_t g_pp_deadline=0; static uint64_t g_pp_pid=0;
namespace {
constexpr int64_t EPERM=-1,ESRCH=-3,EINTR=-4,EBADF=-9,EAGAIN=-11,EMFILE=-24,EFAULT=-14,EINVAL=-22,ENOSYS=-38,ENOTCONN=-107,EADDRINUSE=-98,ENOENT=-2,ENOTSOCK=-88,EMSGSIZE=-90,ENOMEM=-12,ESPIPE=-29,ECHILD=-10,EEXIST=-17,ENOTDIR=-20,EISDIR=-21,ENAMETOOLONG=-36,ENOSPC=-28,ENOTEMPTY=-39,EACCES=-13,ENOTTY=-25,EIO=-5,EPIPE=-32,EOPNOTSUPP=-95;
constexpr uint64_t PAGE=0x1000;
constexpr uint64_t MAP_ANONYMOUS=0x20;
constexpr uint64_t MAP_FIXED=0x10;
/* brk_log: debug trace helper, disabled (no-op). */
#define DRM_STAT(tag) do{ static uint64_t n_=0; if(++n_<=5||(n_%60)==0) SERLOG("BLOCKOS-DRM %s n=%llu pid=%llu\n",tag,(unsigned long long)n_,(unsigned long long)(process::current()?process::current()->pid:0)); }while(0)
static void brk_log(const char* tag, uint64_t a, uint64_t b, uint64_t c){ (void)tag;(void)a;(void)b;(void)c; return;
    char buf[200]; int k=0;
    for(const char* t=tag; *t && k<100; t++) buf[k++]=*t;
    uint64_t v[3]={a,b,c};
    for(int j=0;j<3;j++){
        buf[k++]=' ';
        uint64_t x=v[j]; char d[20]; int m=0;
        do{ d[m++]=(char)("0123456789abcdef"[x&15]); x>>=4; }while(x && m<16);
        while(m) buf[k++]=d[--m];
    }
    buf[k++]='\n';
    serial::write(buf,k);
}
constexpr int AF_UNIX=1;
constexpr int SOCK_STREAM=1;
constexpr int FUTEX_WAIT=0;
constexpr int FUTEX_WAKE=1;
constexpr int ARCH_SET_FS=0x1002;
constexpr int ARCH_GET_FS=0x1003;
constexpr int F_DUPFD=0;
constexpr int F_GETFD=1;
constexpr int F_SETFD=2;
constexpr int F_GETFL=3;
constexpr int F_SETFL=4;
constexpr uint64_t FD_CLOEXEC=1;
constexpr uint64_t FD_NONBLOCK=04000;
/* Pipe direction (kept in RuntimeFd::flags): F_GETFL reports O_RDONLY / O_WRONLY for pipe ends. */
constexpr uint32_t FD_PIPE_READ=0x20000000u, FD_PIPE_WRITE=0x10000000u;
/* Open access mode of regular files (F_GETFL / fdopen check it); neither bit set means O_RDONLY. */
constexpr uint32_t FD_ACC_WRONLY=0x08000000u, FD_ACC_RDWR=0x04000000u;
static uint32_t fd_acc_bits(uint32_t open_flags){ uint32_t a=open_flags&3u; return a==1u?FD_ACC_WRONLY:(a==2u?FD_ACC_RDWR:0u); }
constexpr int O_WRONLY=1, O_RDWR=2, O_CREAT=0100, O_EXCL=0200, O_TRUNC=01000, O_APPEND=02000, O_NONBLOCK=04000, O_DIRECTORY=0200000, O_CLOEXEC=02000000;
constexpr int WNOHANG=1;
constexpr int TIOCGWINSZ=0x5413;
constexpr uint32_t POLLIN=0x001, POLLOUT=0x004, POLLERR=0x008, POLLHUP=0x010;

/* Reloads an open file fd's data after a write/truncate. The old buffer is freed only when it is
 * private and no other fd of this process still points at it. */
static void fd_reload_data(process::RuntimeFd* tbl, process::RuntimeFd& d){
    if(d.owns_data && d.data){
        bool shared=false;
        for(size_t i=0;i<process::MAX_RUNTIME_FDS;i++){ if(&tbl[i]!=&d && tbl[i].used && tbl[i].data==d.data){shared=true;break;} }
        if(!shared) allocator::free((void*)d.data);
    }
    uint32_t ns=0;
    d.data=vfs::read_file_owned(d.path,&ns,&d.owns_data);
    d.size=ns;
}

struct UnixSocket {
    bool used;
    bool netlink;   /* AF_NETLINK stand-in (udev monitor): bind succeeds, no events */
    bool listener;
    bool connected;
    bool closed;
    char path[108];
    int peer;
    int pending[16];
    uint8_t pending_count;
    uint8_t rx[65536];
    uint32_t rx_head;
    uint32_t rx_size;
    /* SCM_RIGHTS: copies of fd entries sent to this socket, handed out by recvmsg */
    process::RuntimeFd passed[4];
    uint8_t passed_count;
    /* socket options and creator credentials (SO_PEERCRED, SO_TYPE, SO_ERROR, ...) */
    int stype;
    uint32_t cpid, cuid, cgid;
    int passcred, sockerr, reuseaddr, keepalive;
    uint32_t rcvbuf, sndbuf;
};
static UnixSocket unix_socks[256];
static char directory_paths[128][256];
static uint8_t directory_path_used[128];
static vfs::DeviceNodeInfo device_infos[64];
static uint8_t device_info_used[64];
static const vfs::DeviceNodeInfo* store_device_info(const vfs::DeviceNodeInfo& in){for(size_t i=0;i<64;i++)if(!device_info_used[i]){device_info_used[i]=1;device_infos[i]=in;return &device_infos[i];}return nullptr;}
static const char* store_directory_path(const char* path){for(size_t i=0;i<128;i++)if(!directory_path_used[i]){directory_path_used[i]=1;strncpy(directory_paths[i],path,255);directory_paths[i][255]=0;return directory_paths[i];}return nullptr;}

struct FutexWaiter { bool used; uint64_t addr; uint64_t pid; };
static FutexWaiter futex_waiters[128];

struct EpollWatch { bool used; int fd; uint32_t events; uint64_t data; bool last; };
struct EpollObj { bool used; EpollWatch watch[64]; bool waiting; uint64_t deadline; };
static EpollObj epolls[64];
struct __attribute__((packed)) EpEv { uint32_t events; uint64_t data; };
static const uint32_t EP_HUP_BIT = 0x10, EP_ET_BIT = 1u << 31, EP_ONESHOT_BIT = 1u << 30;

static bool userstr(uint64_t p,size_t maxlen=4096){
    if(!p||!paging::is_user_range(p,1,false))return false;
    for(size_t i=0;i<maxlen;i++){
        uint64_t a=p+i;
        if(!paging::is_user_range(a,1,false))return false;
        if(*(volatile char*)a==0)return true;
    }
    return false;
}

static bool copy_user_string(uint64_t up,char* out,size_t cap){
    if(!out||cap<1||!userstr(up,cap-1)) return false;
    for(size_t i=0;i+1<cap;i++){
        char c=*(const char*)(uintptr_t)(up+i); out[i]=c;
        if(!c){return true;}
    }
    out[cap-1]=0; return false;
}

static process::Process* owner_process(){
    process::Process* p=process::current();
    return p && p->fd_owner ? p->fd_owner : p;
}
/* Threads share the address space of their group leader: brk and mmap state lives there. */
static process::Process* vm_of(process::Process* p){ return (p && p->is_thread && p->fd_owner) ? p->fd_owner : p; }

static process::RuntimeFd* fdtable(){
    process::Process* p=owner_process();
    return p ? p->fds : nullptr;
}

static int alloc_fd(uint16_t start=0){
    auto* fs=fdtable(); if(!fs) return -1;
    for(int i=start;i<(int)process::MAX_RUNTIME_FDS;i++) if(!fs[i].used){
        fs[i]={true,process::RuntimeFd::None,0,0,nullptr,0,0}; return i;
    }
    return -1;
}

/* Canonical lookup key for a sockaddr_un path. Path names are kept as-is;
 * abstract names (sun_path[0]==NUL, as Xtrans/Xlib use for the "local"
 * transport) are stored as "@" + name so they can be matched by strcmp. */
static bool unix_key_from_addr(uint64_t addr, uint64_t len, char* key, size_t cap){
    if(len<3||cap<2) return false;
    const uint8_t* b=(const uint8_t*)(uintptr_t)addr+2; size_t n=(size_t)len-2;
    if(b[0]==0){
        if(n>cap-1) return false;
        key[0]='@'; size_t m=n-1; if(m>cap-2) return false;
        memcpy(key+1,b+1,m); key[1+m]=0; return m>0;
    }
    size_t m=0; while(m<n && b[m]) m++;
    if(m+1>cap) return false;
    memcpy(key,b,m); key[m]=0; return true;
}

static void socket_free(int idx){
    const int N=(int)(sizeof(unix_socks)/sizeof(unix_socks[0]));
    if(idx<0||idx>=N) return;
    int pe=unix_socks[idx].peer;
    if(pe>=0&&pe<N&&unix_socks[pe].used&&unix_socks[pe].peer==idx) unix_socks[pe].peer=-1;
    unix_socks[idx]={};
}

/* Socket objects have no reference count. Instead, a socket is still in use
 * while any fd of any live process refers to it (fork copies fd tables, so
 * the count is taken over all processes). Returns how many such fds exist,
 * skipping the fd (except_p, except_fd) when given. */
static int socket_other_refs(int si, process::Process* except_p, int except_fd){
    int n=0;
    for(size_t i=0;;i++){
        process::Process* q=process::slot_at(i);
        if(!q) break;
        if(q->state==process::State::EMPTY) continue;
        for(int fd=0;fd<(int)process::MAX_RUNTIME_FDS;fd++){
            if(q==except_p && fd==except_fd) continue;
            const auto& d=q->fds[fd];
            if(d.used && d.kind==process::RuntimeFd::UnixSocket && (int)d.object-1==si) n++;
        }
    }
    return n;
}

/* Closes one unix-socket fd entry: frees the socket only when no other fd
 * refers to it, and then marks the peer as closed (EOF for its reader). */
/* Wakes every task asleep in a read on unix socket idx (data arrived or the peer closed). */
static void wake_socket_writers(int idx){
    if(idx<0) return;
    for(size_t i=0;i<process::slot_count();++i){
        process::Process* q=process::slot_at(i);
        if(q&&q->state==process::State::BLOCKED&&q->wait_sock_plus1==(((uint32_t)idx+1)|0x80000000u)){ q->wait_sock_plus1=0; q->state=process::State::READY; }
    }
}
static void wake_socket_readers(int idx){
    if(idx<0) return;
    for(size_t i=0;i<process::slot_count();++i){
        process::Process* q=process::slot_at(i);
        if(q&&q->state==process::State::BLOCKED&&q->wait_sock_plus1==(uint32_t)idx+1){ q->wait_sock_plus1=0; q->state=process::State::READY; }
    }
}
/* Unix-style permission check for a regular file: root passes; otherwise owner, group or other bits apply. */
static bool perm_allows(process::Process* p,const char* path,bool want_r,bool want_w){
    if(!p||p->euid==0) return true;
    uint32_t mode=0644u,ou=0,og=0; vfs::get_mode(path,&mode); vfs::get_owner(path,&ou,&og);
    uint32_t bits = (p->euid==ou) ? ((mode>>6)&7u) : (p->egid==og) ? ((mode>>3)&7u) : (mode&7u);
    if(want_r&&!(bits&4u)) return false;
    if(want_w&&!(bits&2u)) return false;
    return true;
}
static void socket_release_fd(int si, process::Process* except_p, int except_fd){
    if(si<0) return;
    if(socket_other_refs(si, except_p, except_fd)!=0) return;
    int pe=unix_socks[si].peer;
    /* Only the socket that is still linked back to us may be marked closed: the peer index can be
     * stale (freed and reused by an unrelated socket), and closing that would EOF a live connection. */
    if(pe>=0 && pe<(int)(sizeof(unix_socks)/sizeof(unix_socks[0])) && unix_socks[pe].used && unix_socks[pe].peer==si) { unix_socks[pe].closed=true; wake_socket_readers(pe); }
    socket_free(si);
}

/* Inet (TCP) sockets: the net stack has no reference count, so the count is
 * taken over every live fd that refers to the same net socket. A forked child
 * shares its parent's socket; closing one copy must not tear the connection
 * down while the other copy is still in use (Apache prefork pattern). */
static int inet_other_refs(int ns, process::Process* except_p, int except_fd){
    int n=0;
    for(size_t i=0;;i++){
        process::Process* q=process::slot_at(i);
        if(!q) break;
        if(q->state==process::State::EMPTY) continue;
        for(int fd=0;fd<(int)process::MAX_RUNTIME_FDS;fd++){
            if(q==except_p && fd==except_fd) continue;
            const auto& d=q->fds[fd];
            if(d.used && d.kind==process::RuntimeFd::InetSocket && (int)d.object==ns) n++;
        }
    }
    return n;
}
static void inet_release_fd(int ns, process::Process* except_p, int except_fd){
    if(ns<0) return;
    if(inet_other_refs(ns, except_p, except_fd)!=0) return;
    blockos::net::close(ns);
}

/* Process exit: drops every unix-socket and inet-socket fd the process still holds. */
static void release_process_fds(process::Process* q){
    if(!q) return;
    for(int fd=0;fd<(int)process::MAX_RUNTIME_FDS;fd++){
        auto& d=q->fds[fd];
        if(!d.used) continue;
        if(d.kind==process::RuntimeFd::InetSocket){
            int ns=(int)d.object;
            d={};
            inet_release_fd(ns, nullptr, -1);
            continue;
        }
        if(d.kind!=process::RuntimeFd::UnixSocket) continue;
        int si=(int)d.object-1;
        d={};
        socket_release_fd(si, nullptr, -1);
    }
}

static int socket_obj_alloc(){
    for(int i=0;i<(int)(sizeof(unix_socks)/sizeof(unix_socks[0]));i++) if(!unix_socks[i].used){
        unix_socks[i]={}; unix_socks[i].used=true; unix_socks[i].peer=-1;
        unix_socks[i].stype=1; unix_socks[i].rcvbuf=212992; unix_socks[i].sndbuf=212992;
        if(auto* cp=process::current()){ unix_socks[i].cpid=(uint32_t)cp->pid; unix_socks[i].cuid=cp->euid; unix_socks[i].cgid=cp->egid; }
        return i;
    }
    return -1;
}

/* SCM_RIGHTS over AF_UNIX: sendmsg copies the sent fd entries onto the peer
 * socket; recvmsg allocates them in the receiver. Only plain files, ttys and
 * other non-socket fds can be passed (socket objects have no reference count). */
static int scm_queue_rights(int si,const uint8_t* buf,size_t len){
    auto* fs=fdtable(); if(!fs) return EBADF;
    int pe=unix_socks[si].peer; if(pe<0) return EPIPE;
    size_t off=0, count=0;
    /* validate everything first so a failing call queues nothing */
    while(off+16<=len){
        uint64_t clen=*(const uint64_t*)(buf+off);
        int32_t level=*(const int32_t*)(buf+off+8), type=*(const int32_t*)(buf+off+12);
        if(clen<16||clen>len-off) return EINVAL;
        if(level==1 && type==1){
            size_t n=(clen-16)/4; const int32_t* ids=(const int32_t*)(buf+off+16);
            for(size_t i=0;i<n;i++){
                int fd=ids[i];
                if(fd<0||fd>=(int)process::MAX_RUNTIME_FDS||!fs[fd].used) return EBADF;
                if(fs[fd].kind==process::RuntimeFd::UnixSocket||fs[fd].kind==process::RuntimeFd::InetSocket) return EOPNOTSUPP;
                count++;
            }
        }
        off+=(clen+7)&~(uint64_t)7;
    }
    if(unix_socks[pe].passed_count+count>4) return EAGAIN;
    off=0;
    while(off+16<=len){
        uint64_t clen=*(const uint64_t*)(buf+off);
        int32_t level=*(const int32_t*)(buf+off+8), type=*(const int32_t*)(buf+off+12);
        if(level==1 && type==1){
            size_t n=(clen-16)/4; const int32_t* ids=(const int32_t*)(buf+off+16);
            for(size_t i=0;i<n;i++){
                unix_socks[pe].passed[unix_socks[pe].passed_count++]=fs[ids[i]];
            }
        }
        off+=(clen+7)&~(uint64_t)7;
    }
    wake_socket_readers(pe);
    return 0;
}

static int64_t unix_setsockopt(BlockOSSyscallFrame* f, int si){
    int level=(int)f->rsi, opt=(int)f->rdx; uint64_t val=f->r10;
    if(f->r8<4 || !paging::is_user_range(val,4,false)) return EINVAL;
    int v=*(const int*)(uintptr_t)val;
    UnixSocket& s=unix_socks[si];
    if(level==1){
        switch(opt){
            case 16: s.passcred=v?1:0; break;   /* SO_PASSCRED */
            case 7:  s.sndbuf=(uint32_t)v; break; /* SO_SNDBUF */
            case 8:  s.rcvbuf=(uint32_t)v; break; /* SO_RCVBUF */
            case 2:  s.reuseaddr=v; break;      /* SO_REUSEADDR */
            case 9:  s.keepalive=v; break;      /* SO_KEEPALIVE */
            default: break;
        }
    }
    return 0;
}
static int64_t unix_getsockopt(BlockOSSyscallFrame* f, int si){
    int level=(int)f->rsi, opt=(int)f->rdx; uint64_t val=f->r10; uint64_t lenp=f->r8;
    if(!paging::is_user_range(lenp,4,true)) return EFAULT;
    uint32_t cap=*(uint32_t*)(uintptr_t)lenp;
    UnixSocket& s=unix_socks[si];
    uint32_t out[3]={0,0,0}; uint32_t n=4;
    if(level!=1) return 0;
    switch(opt){
        case 3:  out[0]=(uint32_t)s.stype; break;            /* SO_TYPE */
        case 4:  out[0]=(uint32_t)s.sockerr; s.sockerr=0; break; /* SO_ERROR (read clears) */
        case 16: out[0]=(uint32_t)s.passcred; break;          /* SO_PASSCRED */
        case 17: { int p=(s.peer>=0)?s.peer:si;               /* SO_PEERCRED: struct ucred */
                   out[0]=unix_socks[p].cpid; out[1]=unix_socks[p].cuid; out[2]=unix_socks[p].cgid; n=12; break; }
        case 7:  out[0]=s.sndbuf; break;
        case 8:  out[0]=s.rcvbuf; break;
        case 2:  out[0]=(uint32_t)s.reuseaddr; break;
        case 9:  out[0]=(uint32_t)s.keepalive; break;
        case 30: out[0]=s.listener?1u:0u; break;              /* SO_ACCEPTCONN */
        case 39: out[0]=1; break;                             /* SO_DOMAIN = AF_UNIX */
        case 38: out[0]=0; break;                             /* SO_PROTOCOL */
        default: return -92;                                  /* ENOPROTOOPT */
    }
    if(!paging::is_user_range(val,cap<n?cap:n,true)) return EFAULT;
    memcpy((void*)(uintptr_t)val,out,cap<n?cap:n);
    *(uint32_t*)(uintptr_t)lenp=n;
    return 0;
}
static int fd_socket_index(int fd){
    auto* fs=fdtable(); if(!fs||fd<0||fd>=(int)process::MAX_RUNTIME_FDS||!fs[fd].used||fs[fd].kind!=process::RuntimeFd::UnixSocket) return -1;
    return (int)fs[fd].object-1;
}

/* AF_NETLINK (NETLINK_ROUTE): answers RTM_GETLINK / RTM_GETADDR dump requests with the
 * loopback and the NIC, so libraries that enumerate interfaces (avahi) get a valid list.
 * The reply is queued on the netlink socket's own receive buffer. */
struct NlBuf { uint8_t d[1024]; size_t n; };
static void nlb_put(NlBuf& b,const void* p,size_t l){ if(b.n+l<=sizeof(b.d)){ memcpy(b.d+b.n,p,l); b.n+=l; } }
static void nlb_pad(NlBuf& b){ while(b.n&3){ uint8_t z=0; nlb_put(b,&z,1); } }
static void nlb_attr(NlBuf& b,uint16_t type,const void* data,size_t dl){ uint16_t len=(uint16_t)(4+dl); nlb_put(b,&len,2); nlb_put(b,&type,2); nlb_put(b,data,dl); nlb_pad(b); }
static size_t nlb_begin(NlBuf& b,uint16_t type,uint16_t flags,uint32_t seq,uint32_t pid){
    size_t at=b.n; uint32_t len=0; nlb_put(b,&len,4); nlb_put(b,&type,2); nlb_put(b,&flags,2); nlb_put(b,&seq,4); nlb_put(b,&pid,4); return at; }
static void nlb_end(NlBuf& b,size_t at){ uint32_t len=(uint32_t)(b.n-at); if(at+4<=sizeof(b.d)) memcpy(b.d+at,&len,4); nlb_pad(b); }
static void nl_link(NlBuf& b,uint32_t seq,uint32_t pid,uint16_t arphrd,int32_t idx,uint32_t flags,const char* name,uint32_t mtu,const uint8_t* mac){
    size_t at=nlb_begin(b,16 /*RTM_NEWLINK*/,2 /*NLM_F_MULTI*/,seq,pid);
    uint8_t fam=0,pad=0; uint32_t change=0xffffffffu;
    nlb_put(b,&fam,1); nlb_put(b,&pad,1); nlb_put(b,&arphrd,2); nlb_put(b,&idx,4); nlb_put(b,&flags,4); nlb_put(b,&change,4);
    nlb_attr(b,3,name,strlen(name)+1);
    nlb_attr(b,4,&mtu,4);
    if(mac) nlb_attr(b,1,mac,6);
    nlb_end(b,at);
}
static void nl_addr(NlBuf& b,uint32_t seq,uint32_t pid,uint8_t prefix,int32_t idx,uint8_t scope,const uint8_t* ip,const char* label){
    size_t at=nlb_begin(b,20 /*RTM_NEWADDR*/,2,seq,pid);
    uint8_t fam=2 /*AF_INET*/, flags=0x80 /*IFA_F_PERMANENT*/;
    uint32_t ui=(uint32_t)idx;
    nlb_put(b,&fam,1); nlb_put(b,&prefix,1); nlb_put(b,&flags,1); nlb_put(b,&scope,1); nlb_put(b,&ui,4);
    nlb_attr(b,1,ip,4); nlb_attr(b,2,ip,4); nlb_attr(b,3,label,strlen(label)+1);
    nlb_end(b,at);
}
static int netlink_request(int idx,const uint8_t* src,size_t n){
    UnixSocket& s=unix_socks[idx];
    if(n<16) return 0;
    uint16_t type=0; uint32_t seq=0,pid=0;
    memcpy(&type,src+4,2); memcpy(&seq,src+8,4); memcpy(&pid,src+12,4);
    NlBuf b; b.n=0;
    blockos::net::IPv4Address ip=blockos::net::ip_address();
    blockos::net::IPv4Address nm=blockos::net::netmask();
    uint32_t mk=0; for(int i=0;i<4;i++) mk=(mk<<8)|nm.b[i];
    uint8_t prefix=0; while(mk&0x80000000u){ prefix++; mk<<=1; }
    blockos::net::MacAddress mac=blockos::net::mac_address();
    const uint8_t lo_ip[4]={127,0,0,1};
    if(type==18 /*RTM_GETLINK*/){
        nl_link(b,seq,pid,772 /*ARPHRD_LOOPBACK*/,1,0x10049 /*UP|LOOPBACK|RUNNING|LOWER_UP*/,"lo",65536,nullptr);
        nl_link(b,seq,pid,1 /*ARPHRD_ETHER*/,2,0x11043 /*UP|BROADCAST|RUNNING|MULTICAST|LOWER_UP*/,"eth0",1500,mac.b);
    } else if(type==22 /*RTM_GETADDR*/){
        nl_addr(b,seq,pid,8,1,254 /*host*/,lo_ip,"lo");
        nl_addr(b,seq,pid,prefix,2,0 /*global*/,ip.b,"eth0");
    }
    { size_t at=nlb_begin(b,3 /*NLMSG_DONE*/,2,seq,pid); int32_t z=0; nlb_put(b,&z,4); nlb_end(b,at); }
    if(s.rx_size+b.n>sizeof(s.rx)) return 0;
    for(size_t i=0;i<b.n;i++) s.rx[(s.rx_head+s.rx_size+i)%sizeof(s.rx)]=b.d[i];
    s.rx_size+=(uint32_t)b.n;
    wake_socket_readers(idx);
    return 1;
}

static bool socket_write_idx(int idx,const uint8_t* src,size_t n){
    if(idx>=0&&idx<256&&unix_socks[idx].used&&unix_socks[idx].netlink){ netlink_request(idx,src,n); return true; }
    if(idx<0||idx>=256||!unix_socks[idx].used||unix_socks[idx].peer<0)return false;
    UnixSocket& p=unix_socks[unix_socks[idx].peer];
    if(!p.used)return false;
    if(n>sizeof(p.rx)-p.rx_size)return false;
    for(size_t i=0;i<n;i++) p.rx[(p.rx_head+p.rx_size+i)%sizeof(p.rx)]=src[i];
    p.rx_size+=(uint32_t)n;
    wake_socket_readers(unix_socks[idx].peer);
    return true;
}

/* Partial write, like a pipe: stores as much as fits and returns the count (0 when full). */
static size_t socket_write_partial(int idx,const uint8_t* src,size_t n){
    if(idx<0||idx>=256||!unix_socks[idx].used||unix_socks[idx].peer<0)return 0;
    UnixSocket& p=unix_socks[unix_socks[idx].peer];
    if(!p.used)return 0;
    size_t fr=sizeof(p.rx)-p.rx_size; if(n>fr)n=fr;
    if(!n)return 0;
    for(size_t i=0;i<n;i++) p.rx[(p.rx_head+p.rx_size+i)%sizeof(p.rx)]=src[i];
    p.rx_size+=(uint32_t)n;
    wake_socket_readers(unix_socks[idx].peer);
    return n;
}

static size_t socket_read_idx(int idx,uint8_t* dst,size_t n){
    if(idx<0||idx>=256||!unix_socks[idx].used)return 0;
    UnixSocket& s=unix_socks[idx];
    size_t k=n<s.rx_size?n:s.rx_size;
    for(size_t i=0;i<k;i++) dst[i]=s.rx[(s.rx_head+i)%sizeof(s.rx)];
    s.rx_head=(s.rx_head+(uint32_t)k)%sizeof(s.rx); s.rx_size-=(uint32_t)k;
    if(k) wake_socket_writers(idx);
    return k;
}

static bool resolve_path_plain(process::Process* p, const char* in, char* out, size_t cap);

/* Resolves a path and follows symbolic links (at most 8 hops). */
static bool resolve_path_for_process(process::Process* p, const char* in, char* out, size_t cap) {
    if(!resolve_path_plain(p,in,out,cap)) return false;
    char cur[256];
    if(strlen(out)>=sizeof(cur)) return false;
    memcpy(cur,out,strlen(out)+1);
    for(int hop=0;hop<8;hop++){
        const char* t=vfs::read_symlink(cur);
        if(!t) break;
        char next[256];
        size_t tl=strlen(t);
        if(t[0]=='/'){
            if(tl>=sizeof(next)) return false;
            memcpy(next,t,tl+1);
        } else {
            /* relative target: relative to the directory that holds the link */
            size_t last=0; for(size_t i=0;cur[i];i++) if(cur[i]=='/') last=i;
            size_t dl=last==0?1:last;
            if(dl+1+tl>=sizeof(next)) return false;
            if(last==0) next[0]='/'; else memcpy(next,cur,dl);
            next[dl]='/';
            memcpy(next+dl+1,t,tl+1);
        }
        if(strlen(next)>=sizeof(cur)) return false;
        memcpy(cur,next,strlen(next)+1);
        if(hop==7) return false; /* too many links */
    }
    if(strlen(cur)>=cap) return false;
    memcpy(out,cur,strlen(cur)+1);
    return true;
}

/* Collapses "." and ".." components of an absolute path, in place. */
static void normalize_path(char* s){
    char tmp[256]; size_t o=1; tmp[0]='/'; tmp[1]=0;
    const char* p=s;
    while(*p){
        while(*p=='/') p++;
        if(!*p) break;
        const char* q=p; while(*q && *q!='/') q++;
        size_t len=(size_t)(q-p);
        if(len==1 && p[0]=='.'){ }
        else if(len==2 && p[0]=='.' && p[1]=='.'){
            if(o>1){ while(o>1 && tmp[o-1]!='/') o--; if(o>1) o--; tmp[o]=0; }
        } else {
            if(o>1) tmp[o++]='/';
            if(o+len>=sizeof(tmp)) return;
            memcpy(tmp+o,p,len); o+=len; tmp[o]=0;
        }
        p=q;
    }
    size_t n=strlen(tmp);
    memcpy(s,tmp,n+1);
}

static bool resolve_path_plain_raw(process::Process* p, const char* in, char* out, size_t cap) {
    if (!in || !out || cap < 2) return false;
    if (in[0] == '/') {
        size_t n = strlen(in);
        if (n >= cap) return false;
        memcpy(out, in, n + 1);
        return true;
    }
    const char* cwd = process::cwd(p);
    size_t a = strlen(cwd);
    size_t b = strlen(in);
    if (a + 1 + b + 1 > cap) return false;
    memcpy(out, cwd, a);
    if (a == 0 || out[a - 1] != '/') out[a++] = '/';
    memcpy(out + a, in, b + 1);
    return true;
}

static bool resolve_path_plain(process::Process* p, const char* in, char* out, size_t cap) {
    if (!resolve_path_plain_raw(p, in, out, cap)) return false;
    normalize_path(out);
    return true;
}

static int copy_user_vec(uint64_t up, char out[][256], int max_count) {
    if (!up) return 0;
    int n = 0;
    for (;;) {
        if (n >= max_count) return -1;
        if (!paging::is_user_range(up + (uint64_t)n * 8, 8, false)) return -1;
        uint64_t ptr = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(up + (uint64_t)n * 8));
        if (!ptr) break;
        if (!copy_user_string(ptr, out[n], 256)) return -1;
        ++n;
    }
    return n;
}

extern "C" void blockos_display_claim(void);
/* memfd: anonymous pages behind a file descriptor. Every mapping and every fd
 * copy (fork, SCM_RIGHTS) refers to the same pages, so MAP_SHARED works between
 * processes. There is no reference count yet: an object lives until reboot. */
constexpr uint64_t MEMFD_MAX_PAGES=256;
struct MemfdObj{bool used; uint64_t size; uint64_t npages; uint64_t pages[MEMFD_MAX_PAGES];};
static MemfdObj memfd_objs[16];
static int memfd_resize(MemfdObj& m,uint64_t size){
    if(size>MEMFD_MAX_PAGES*PAGE) return -1;
    uint64_t need=(size+PAGE-1)/PAGE;
    for(uint64_t i=m.npages;i<need;i++){ void* pg=paging::alloc_page(); if(!pg) return -1; m.pages[i]=(uint64_t)(uintptr_t)pg; }
    if(need>m.npages) m.npages=need;
    m.size=size; return 0;
}
static uint64_t fd_size(const process::RuntimeFd& d){ return d.kind==process::RuntimeFd::Memfd ? memfd_objs[d.object].size : d.size; }

/* Dumb buffers for the DRM node: page-backed, handle = slot+1, mapped by the offset handle<<32. */
struct DumbBuf { bool used; uint32_t handle; uint32_t width, height, pitch; uint64_t size; uint32_t npages; uint64_t pages[4096]; };
struct DumbFb  { bool used; uint32_t fb_id; uint32_t handle; };
static DumbBuf dumb_bufs[16];
static DumbFb  dumb_fbs[16];
static DumbBuf* dumb_find(uint32_t handle){
    if(handle==0 || handle>16) return nullptr;
    DumbBuf* b=&dumb_bufs[handle-1];
    return b->used ? b : nullptr;
}
static int64_t dumb_map(uint64_t addr,uint64_t rounded,uint64_t prot,uint32_t handle){
    auto* p=process::current(); if(!p) return EINVAL;
    DumbBuf* b=dumb_find(handle); if(!b) return EINVAL;
    if(rounded>(uint64_t)b->npages*PAGE) return EINVAL;
    uint64_t pf=((prot&2)?2:0)|4|((prot&4)?0:(1ULL<<63));
    for(uint64_t i=0;i<rounded/PAGE;i++)
        if(!paging::map_4k(p->pml4,addr+i*PAGE,b->pages[i],pf)) return ENOMEM;
    return (int64_t)addr;
}
/* MAP_SHARED file mappings are private copies in this kernel, so writes made through them must
 * reach the file. Each live shared mapping is recorded; its contents are written back to the file
 * on munmap, and before any later open of a file (so a re-open sees what was written). */
struct SharedFileMap { bool used; uint64_t pml4; uint64_t addr; uint64_t len; char path[256]; };
static SharedFileMap g_shared_maps[32];
static void shared_map_flush(const SharedFileMap& m){
    if(!m.used) return;
    if(m.pml4 != (process::current()?process::current()->pml4:0)) return;   /* only flushable from the mapping's own address space */
    uint64_t sz = m.len > 0xffffffffULL ? 0xffffffffULL : m.len;
    vfs::write_file_at(m.path, 0, (const uint8_t*)(uintptr_t)m.addr, (uint32_t)sz, false, nullptr);
}
static void shared_maps_flush_all(){
    for(auto& m : g_shared_maps) shared_map_flush(m);
}
static void shared_map_record(uint64_t pml4, uint64_t addr, uint64_t len, const char* path){
    for(auto& m : g_shared_maps) if(!m.used){ m.used=true; m.pml4=pml4; m.addr=addr; m.len=len; strncpy(m.path,path,sizeof(m.path)-1); m.path[sizeof(m.path)-1]=0; return; }
}
static void shared_maps_unmap_range(uint64_t pml4, uint64_t addr, uint64_t len){
    for(auto& m : g_shared_maps){
        if(!m.used || m.pml4!=pml4) continue;
        if(addr < m.addr + m.len && m.addr < addr + len){ shared_map_flush(m); m.used=false; }
    }
}
/* Debug: remember which file backs each file-mapped range so a fault address can be named. */
struct MapNameEntry { uint64_t base, len; char path[128]; };
static MapNameEntry g_map_names[2048];
static const char* blockos_map_name_of(uint64_t va, uint64_t* off){
    for(auto& e:g_map_names) if(e.len && va>=e.base && va<e.base+e.len){ if(off) *off=va-e.base; return e.path; }
    return nullptr;
}
static void g_map_name_lookup_set(){ g_map_name_lookup=&blockos_map_name_of; }
static void blockos_map_name_note(uint64_t base, uint64_t len, const char* path){
    g_map_name_lookup_set();
    for(auto& e:g_map_names) if(e.len==0){ e.base=base; e.len=len; strncpy(e.path,path,127); e.path[127]=0; return; }
}
static int64_t do_mmap(uint64_t addr,uint64_t len,uint64_t prot,uint64_t flags,uint64_t fd_raw,uint64_t offset){
    auto* p=process::current(); if(!p||!len)return EINVAL;
    uint64_t rounded=(len+PAGE-1)&~(PAGE-1); if(rounded<len)return EINVAL;
    { static int n_mm=0; if(!(flags&MAP_ANONYMOUS) && (flags&1) && ++n_mm<=60){ auto* tb=fdtable(); bool ok=fd_raw<process::MAX_RUNTIME_FDS && tb && tb[fd_raw].used;
        SERLOG("BLOCKOS-MMAPFILE fd=%lld kind=%u size=%llu len=%llu off=%llu prot=%llu flags=0x%llx",(long long)fd_raw,ok?(unsigned)tb[fd_raw].kind:99u,(unsigned long long)(ok?(tb[fd_raw].kind==process::RuntimeFd::Memfd?memfd_objs[tb[fd_raw].object].size:tb[fd_raw].size):0),(unsigned long long)len,(unsigned long long)offset,(unsigned long long)prot,(unsigned long long)flags); } }
    process::Process* vm=vm_of(p);
    if(addr==0){addr=(vm->mmap_next+PAGE-1)&~(PAGE-1);vm->mmap_next=addr+rounded;}
    else { addr&=~(PAGE-1); if(!(flags&MAP_FIXED) && addr<vm->mmap_next) addr=(vm->mmap_next+PAGE-1)&~(PAGE-1); }
    if(addr<0x10000||addr+rounded<addr||addr+rounded>0x00007ffff0000000ULL)return EINVAL;
    { auto* tb2=fdtable(); if(tb2 && fd_raw<process::MAX_RUNTIME_FDS && tb2[fd_raw].used && tb2[fd_raw].kind==process::RuntimeFd::File) SERLOG("BLOCKOS-MAPADDR addr=0x%llx end=0x%llx off=%llu prot=%llu path=%s\n",(unsigned long long)addr,(unsigned long long)(addr+rounded),(unsigned long long)offset,(unsigned long long)prot,tb2[fd_raw].path); }
    /* A user-chosen MAP_FIXED/hinted address near the top of the address space can wrap addr+rounded
     * around to a small value and bypass the checks below: reject any range that wraps or leaves user space. */
    if(addr+rounded<addr || addr+rounded>0x0000800000000000ULL) return ENOMEM;
    /* Every mapping, including hinted and MAP_FIXED ones placed above the bump pointer, must move mmap_next past its end;
     * otherwise a later address-0 mmap is handed the same range and overwrites live pages. */
    if(addr+rounded>vm->mmap_next) vm->mmap_next=(addr+rounded+PAGE-1)&~(PAGE-1);
    if(flags&MAP_FIXED){ for(uint64_t va=addr;va<addr+rounded;va+=PAGE) paging::unmap_free(p->pml4,va,(uint16_t)p->pid); }
    {
        auto* mfs=fdtable(); int64_t mfd=(int64_t)fd_raw;
        if(!(flags&MAP_ANONYMOUS)&&mfd>=0&&mfd<(int64_t)process::MAX_RUNTIME_FDS&&mfs&&mfs[mfd].used&&mfs[mfd].kind==process::RuntimeFd::Memfd){
            MemfdObj& m=memfd_objs[mfs[mfd].object];
            uint64_t msz=(m.size+PAGE-1)&~(PAGE-1);
            if((offset&(PAGE-1))||offset>=msz||rounded>msz-offset) return EINVAL;
            uint64_t pf=((prot&2)?2:0)|4|((prot&4)?0:(1ULL<<63));
            for(uint64_t va=addr,po=offset;va<addr+rounded;va+=PAGE,po+=PAGE)
                if(!paging::map_4k(p->pml4,va,m.pages[po/PAGE],pf)) return ENOMEM;
            return (int64_t)addr;
        }
    }
    /* Handle device-backed mappings BEFORE allocating anonymous RAM pages! */
    int64_t fd=(int64_t)fd_raw;
    auto* fs=fdtable();
    bool device_backed=!(flags&MAP_ANONYMOUS)&&fd>=0&&fd<(int64_t)process::MAX_RUNTIME_FDS&&fs&&fs[fd].used&&fs[fd].kind==process::RuntimeFd::Device;
    if(device_backed){
        const auto* di=reinterpret_cast<const vfs::DeviceNodeInfo*>(fs[fd].data);
        if(di && di->type==vfs::DEVICE_GPU && (offset>>32)) return dumb_map(addr,rounded,prot,(uint32_t)(offset>>32));
        if(!di || offset>=di->size || rounded>di->size-offset){return EINVAL;}
        if(di->type==vfs::DEVICE_GPU) blockos_display_claim();
        /* Map GPU framebuffer with Write-Combining (PWT=1, PCD=0 -> PAT1=WC) for fast X11 blits */
        uint64_t dev_pf = ((prot&2)?2:0) | 4 | ((prot&4)?0:(1ULL<<63)) | ((di->type==vfs::DEVICE_GPU) ? 8ULL : 24ULL);
        for(uint64_t va=addr,po=offset;va<addr+rounded;va+=PAGE,po+=PAGE){
            if(!paging::map_4k(p->pml4,va,di->base+po,dev_pf)) return ENOMEM;
        }
        return (int64_t)addr;
    }
    uint64_t pflags=4; if(prot&2)pflags|=2; if(!(prot&4))pflags|=1ULL<<63;
    /* Map writable while the kernel fills the pages: the kernel writes them with
     * memset/memcpy, and a write to a read-only page is a kernel-mode page fault,
     * which halts the machine. The requested protection is applied after the fill. */
    /* paging::alloc_page() already zeroes every frame, so no extra memset here. */
    /* PROT_NONE anonymous reservations (glibc arenas) take no frames until mprotect makes them usable. */
    if(prot==0 && (flags&MAP_ANONYMOUS)) return (int64_t)addr;
    g_frame_tag=1; paging::g_alloc_owner=(uint16_t)p->pid; bool mok=paging::map_user_range(p->pml4,addr,(size_t)rounded,(pflags|4)|2); paging::g_alloc_owner=0; g_frame_tag=0;
    if(!mok)return ENOMEM;
    bool file_backed=!(flags&MAP_ANONYMOUS)&&fd>=0&&fd<(int64_t)process::MAX_RUNTIME_FDS&&fs&&fs[fd].used&&fs[fd].kind==process::RuntimeFd::File;
    if(file_backed){ auto &f=fs[fd]; uint64_t avail=offset<f.size?f.size-offset:0; uint64_t n=rounded<avail?rounded:avail; if(n)memcpy((void*)(uintptr_t)addr,f.data+offset,(size_t)n); }
    if(file_backed && (flags&1) && offset==0) shared_map_record(p->pml4, addr, rounded, fs[fd].path);
    if(file_backed) blockos_map_name_note(addr, rounded, fs[fd].path);
    if(!(pflags&2)) paging::protect_user_range(p->pml4,addr,(size_t)rounded,pflags);
    return (int64_t)addr;
}

static bool wake_futex(uint64_t addr,uint32_t count){
    uint32_t woken=0, matched=0, notblocked=0;
    for(auto& w:futex_waiters){
        if(!w.used||w.addr!=addr)continue;
        matched++;
        process::Process* p=process::get(w.pid);
        w.used=false;
        if(p&&p->state==process::State::BLOCKED){p->state=process::State::READY; if(++woken>=count)break;}
        else notblocked++;
    }
    return true;
}

/* FUTEX_REQUEUE / FUTEX_CMP_REQUEUE: wake up to wake_n waiters on `from`, then move up to requeue_n
 * of the remaining waiters to `to`. Returns how many were woken. */
static uint32_t requeue_futex(uint64_t from,uint64_t to,uint32_t wake_n,uint32_t requeue_n){
    uint32_t woken=0, moved=0;
    for(auto& w:futex_waiters){
        if(!w.used||w.addr!=from) continue;
        if(woken<wake_n){
            w.used=false;
            process::Process* p=process::get(w.pid);
            if(p&&p->state==process::State::BLOCKED){ p->state=process::State::READY; woken++; }
            continue;
        }
        if(moved<requeue_n){ w.addr=to; moved++; continue; }
        break;
    }
    return woken;
}

static bool fd_readable(int fd){
    auto* fs=fdtable(); if(!fs||fd<0||fd>=(int)process::MAX_RUNTIME_FDS||!fs[fd].used)return false;
    if(fs[fd].kind==process::RuntimeFd::Tty) return true;
    if(fs[fd].kind==process::RuntimeFd::File) return true; /* POSIX: regular files are always readable (EOF reads 0) */
    if(fs[fd].kind==process::RuntimeFd::Device) return false;
    if(fs[fd].kind==process::RuntimeFd::UnixSocket){int i=fd_socket_index(fd);if(i<0)return false;if(unix_socks[i].listener)return unix_socks[i].pending_count>0;return unix_socks[i].rx_size>0||unix_socks[i].closed;}
    if(fs[fd].kind==process::RuntimeFd::EventFd) return fdobj::eventfd_readable((int)fs[fd].object);
    if(fs[fd].kind==process::RuntimeFd::TimerFd) return fdobj::timerfd_readable((int)fs[fd].object);
    if(fs[fd].kind==process::RuntimeFd::SignalFd) return fdobj::signalfd_readable((int)fs[fd].object);
    return false;
}
static bool fd_writable(int fd){
    auto* fs=fdtable(); if(!fs||fd<0||fd>=(int)process::MAX_RUNTIME_FDS||!fs[fd].used)return false;
    if(fs[fd].kind==process::RuntimeFd::Tty||fs[fd].kind==process::RuntimeFd::File||fs[fd].kind==process::RuntimeFd::Device)return true;
    if(fs[fd].kind==process::RuntimeFd::UnixSocket){int i=fd_socket_index(fd);return i>=0&&unix_socks[i].peer>=0;}
    if(fs[fd].kind==process::RuntimeFd::EventFd) return fdobj::eventfd_writable((int)fs[fd].object);
    return false;
}

/* Collapses "." and ".." in an absolute path (vfs normalization only squeezes slashes). */
static void collapse_dotdot(char* s){
    char out[256]; size_t n=0; const char* q=s;
    while(*q){
        while(*q=='/') q++;
        if(!*q) break;
        const char* st=q; while(*q && *q!='/') q++;
        size_t len=(size_t)(q-st);
        if(len==1 && st[0]=='.') continue;
        if(len==2 && st[0]=='.' && st[1]=='.'){ while(n>0 && out[n-1]!='/') n--; if(n>0) n--; continue; }
        if(n+1+len>=sizeof(out)-1) break;
        out[n++]='/'; memcpy(out+n,st,len); n+=len;
    }
    if(n==0) out[n++]='/';
    out[n]=0; memcpy(s,out,n+1);
}

static bool prepare_execve(BlockOSSyscallFrame* f) {
    auto* p=process::current(); if(!p) { { return false; } }
    char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))) { { return false; } }
    { uint64_t w0=0,w1=0; memcpy(&w0,path,8); memcpy(&w1,path+8,8); audit::log(audit::Event::ExecStart, p->pid, w0, w1); }
    if(path[0] != '/') { char abs[256]; if(!resolve_path_for_process(p,path,abs,sizeof(abs))) { { return false; } } memcpy(path,abs,sizeof(path)); }
    /* execve follows symlinks: /usr/bin/qmake6 -> ../lib/qt6/bin/qmake (relative targets resolve against the link's directory). */
    for(int depth=0; depth<8; ++depth){
        const char* t=vfs::read_symlink(path);
        if(!t) break;
        char next[256]; size_t nl=0;
        if(t[0]=='/'){ while(t[nl] && nl<sizeof(next)-1){ next[nl]=t[nl]; ++nl; } }
        else {
            size_t dl=strlen(path); while(dl>1 && path[dl-1]!='/') --dl; /* keep the trailing '/' */
            for(size_t i=0;i<dl && nl<sizeof(next)-1;i++) next[nl++]=path[i];
            for(size_t i=0;t[i] && nl<sizeof(next)-1;i++) next[nl++]=t[i];
        }
        next[nl]=0;
        if(nl==0) return false;
        collapse_dotdot(next);
        memcpy(path,next,nl+1);
    }
    uint32_t sz=0; const uint8_t* main_buf=vfs::read_file(path,&sz); if(!main_buf||sz==0) { { return false; } }

    /* static: exec vectors are large and prepare_execve never yields while using them.
     * pkgsrc bootstrap exports more than 16 variables, so allow up to 128. */
    static char argv[128][256], envp[128][256];
    int argc=copy_user_vec(f->rsi,argv,128); int envc=copy_user_vec(f->rdx,envp,128);
    if(argc<0||envc<0) { { return false; } }
    static const char* argv_ptrs[128]; static const char* envp_ptrs[128];
    if(argc==0){ strncpy(argv[0],path,sizeof(argv[0])-1); argv[0][sizeof(argv[0])-1]=0; argc=1; }
    for(int i=0;i<argc;i++) argv_ptrs[i]=argv[i];
    for(int i=0;i<envc;i++) envp_ptrs[i]=envp[i];
    /* Qt refuses the C locale ("Detected locale C ... not UTF-8"): default LANG to C.UTF-8
     * when the caller did not set one. */
    bool has_lang=false;
    for(int i=0;i<envc;i++) if(envp[i][0]=='L'&&envp[i][1]=='A'&&envp[i][2]=='N'&&envp[i][3]=='G'&&envp[i][4]=='=') has_lang=true;
    if(!has_lang && envc<127){ static char lang_entry[]="LANG=C.UTF-8"; envp_ptrs[envc]=lang_entry; envc++; }
    /* kwin/Qt need XDG_RUNTIME_DIR ("invalid or not set"): default it to the directory the
     * boot code creates (/run/user/0). */
    bool has_xdg=false;
    for(int i=0;i<envc;i++) if(strncmp(envp_ptrs[i],"XDG_RUNTIME_DIR=",16)==0) has_xdg=true;
    if(!has_xdg && envc<127){ static char xdg_entry[]="XDG_RUNTIME_DIR=/run/user/0"; envp_ptrs[envc]=xdg_entry; envc++; }

    uint64_t new_pml4=paging::create_user_pml4(); if(!new_pml4) { { return false; } }
    const bool is_pe_prog=pe_loader::is_pe(main_buf,sz);
    elf_loader::LoadResult main_image{};
    if(is_pe_prog){
        /* Windows x64 program: PE32+ image plus its imported DLLs; no ELF interpreter. */
        uint64_t pe_entry=0;
        if(!pe_loader::load_pe_into(new_pml4,path,main_buf,sz,&pe_entry)) { return false; }
        main_image.entry=pe_entry;
    } else if(!elf_loader::load_elf64_into(new_pml4,main_buf,sz,0x0000000100000000ULL,&main_image)) { { return false; } }
    constexpr uint64_t INTERP_BASE=0x0000700000000000ULL;
    uint64_t start_entry=main_image.entry, start_rsp=0, real_entry=main_image.entry;
    if(is_pe_prog){
        uint64_t stack_base=0x00007ffffff00000ULL-32*0x1000ULL;
        if(!paging::map_user_range(new_pml4,stack_base,32*0x1000ULL,4|2|(1ULL<<63))) { return false; }
        start_rsp=elf_loader::build_initial_stack(new_pml4,0x00007ffffff00000ULL,32,argv_ptrs,argc,envp_ptrs,envc,main_image,0);
        if(!start_rsp) { return false; }
        /* PE entry is entered like a called function: rsp = 8 mod 16, with 32 bytes of shadow space below argc. */
        start_rsp=((start_rsp-0x48)&~0xFULL)+8;
    } else if(main_image.has_interp){
        const char* selected_interp=main_image.interp_path;
        bool glibc_name = strcmp(selected_interp,"/lib64/ld-linux-x86-64.so.2")==0 || strcmp(selected_interp,"/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2")==0 || strcmp(selected_interp,"/lib/ld-linux-x86-64.so.2")==0;
        if(glibc_name) {
            /* glibc-built binary (OSABI 0 or 3): it needs the Linux syscall layer and the real glibc
             * loader from the rootfs. OSABI 3 used to select /system/lib/ld.so, which does not exist,
             * so such binaries failed to exec with ENOENT. */
            main_image.linux_abi=true;
            uint32_t tsz=0; const uint8_t* tb=vfs::read_file("/system/lib/ld.so",&tsz);
            selected_interp = (tb && tsz) ? "/system/lib/ld.so" : "/lib64/ld-linux-x86-64.so.2";
        }
        uint32_t isz=0; const uint8_t* ib=vfs::read_file(selected_interp,&isz); if(!ib||isz==0) { { return false; } }
        elf_loader::LoadResult interp{}; if(!elf_loader::load_elf64_into(new_pml4,ib,isz,INTERP_BASE,&interp)) { { return false; } }
        if(interp.has_interp) { { return false; } }
        start_entry=interp.entry;
        start_rsp=elf_loader::build_initial_stack(new_pml4,0x00007ffffff00000ULL,32,argv_ptrs,argc,envp_ptrs,envc,main_image,interp.load_bias);
        if(!start_rsp) { { return false; } }
        real_entry=main_image.entry;
    } else {
        uint64_t stack_base=0x00007ffffff00000ULL-32*0x1000ULL;
        if(!paging::map_user_range(new_pml4,stack_base,32*0x1000ULL,4|2|(1ULL<<63))) { { return false; } }
        const char* const empty_env[1]={nullptr};
        start_rsp=elf_loader::build_initial_stack(new_pml4,0x00007ffffff00000ULL,32,argv_ptrs,argc,envp_ptrs,envc,main_image,0);
        if(!start_rsp){ (void)empty_env; { { return false; } } }
    }

    for(size_t i=3;i<process::MAX_RUNTIME_FDS;i++) if(p->fd_owner->fds[i].used && (p->fd_owner->fds[i].flags & 1u)) p->fd_owner->fds[i]={};
    if(p->pml4_owned && p->pml4 && p->pml4 != new_pml4 && !p->pml4_pending_free) p->pml4_pending_free=p->pml4;
    p->pml4=new_pml4; p->pml4_owned=true; p->entry=start_entry; p->stack=start_rsp; p->has_interp=main_image.has_interp; p->linux_abi=main_image.linux_abi; p->real_entry=real_entry; p->fs_base=0; p->brk_current=p->brk_base; p->brk_mapped=0; p->mmap_next=0x0000000300000000ULL;
    size_t pn=strlen(path); if(pn>=sizeof(p->name)) pn=sizeof(p->name)-1; memcpy(p->name,path,pn); p->name[pn]=0;
    if (p->vfork_child) { if(auto* parent=process::get(p->vfork_parent_pid)){ if(parent->state==process::State::BLOCKED) parent->state=process::State::READY; } p->vfork_child=false; p->vfork_parent_pid=0; }
    paging::switch_pml4(new_pml4);
    f->rax=0; f->rip=start_entry; f->rsp=start_rsp; f->cs=0x1b; f->ss=0x23; f->rflags=0x202;
    return true;
}
}

extern "C" void blockos_kernel_poll_input();
/* Hardware-backed entropy: VirtIO-RNG -> x86 RDRAND -> RDTSC-mixed xorshift64*. */
static bool cpu_has_rdrand() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    cached = ((ecx & (1u << 30)) != 0) ? 1 : 0;
    return cached != 0;
}

static bool rdrand64(uint64_t* out) {
    for (int i = 0; i < 10; ++i) {
        uint64_t val = 0;
        unsigned char ok = 0;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(val), "=qm"(ok));
        if (ok) { *out = val; return true; }
    }
    return false;
}

static void fill_random_bytes(uint8_t* dst, size_t len) {
    if (!dst || len == 0) return;
    if (virtio_rng::is_available() && virtio_rng::get_random_bytes(dst, len)) {
        return;
    }
    size_t off = 0;
    if (cpu_has_rdrand()) {
        while (off < len) {
            uint64_t v = 0;
            if (!rdrand64(&v)) break;
            size_t take = (len - off < 8) ? (len - off) : 8;
            memcpy(dst + off, &v, take);
            off += take;
        }
        if (off == len) return;
    }
    static uint64_t state = 0;
    if (!state) state = __builtin_ia32_rdtsc() ^ (timer_uptime_ms() << 17) ^ 0x9E3779B97F4A7C15ULL;
    while (off < len) {
        state ^= __builtin_ia32_rdtsc();
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        uint64_t out = state * 2685821657736338717ULL;
        size_t take = (len - off < 8) ? (len - off) : 8;
        memcpy(dst + off, &out, take);
        off += take;
    }
}

/* AF_INET stream/dgram sockets: RuntimeFd.object holds a blockos::net socket index. */
static inline bool inet_of(int fd,int* ns){auto* t=fdtable();if(fd<0||fd>=(int)process::MAX_RUNTIME_FDS||!t||!t[fd].used||t[fd].kind!=process::RuntimeFd::InetSocket)return false;*ns=(int)t[fd].object;return true;}
/* Readiness of one fd for epoll: EPOLLHUP when the peer closed and nothing is left to read. */
static uint32_t epoll_ready_bits(int fd, uint32_t want){
    uint32_t ready = 0;
    if((want & POLLIN) && fd_readable(fd)) ready |= POLLIN;
    if((want & POLLOUT) && fd_writable(fd)) ready |= POLLOUT;
    auto* fs = fdtable();
    if(fs && fd>=0 && fd<(int)process::MAX_RUNTIME_FDS && fs[fd].used && fs[fd].kind==process::RuntimeFd::UnixSocket){
        int i = fd_socket_index(fd);
        if(i>=0 && !unix_socks[i].listener && unix_socks[i].closed && unix_socks[i].rx_size==0) ready |= POLLIN | EP_HUP_BIT;
    }
    return ready;
}
/* Scan the watch list once. Level-triggered by default, edge-triggered with EPOLLET. */
static int epoll_scan(EpollObj& ep, EpEv* out, int maxev){
    int n = 0;
    for(auto& w : ep.watch){
        if(!w.used) continue;
        uint32_t ready = epoll_ready_bits(w.fd, w.events);
        bool et = (w.events & EP_ET_BIT) != 0;
        bool report = ready != 0 && (!et || !w.last);
        w.last = ready != 0;
        if(!report || n >= maxev) continue;
        out[n++] = { ready, w.data };
        if(w.events & EP_ONESHOT_BIT) w.events &= ~(uint32_t)(POLLIN | POLLOUT);
    }
    return n;
}
/* Blocking read of a timer/event/signal fd: park the process for a short slice and re-run the
 * syscall from the same frame. Returns true when the process was switched away (caller returns). */
static bool fd_wait_retry(BlockOSSyscallFrame* f){
    uint64_t slice=timer_uptime_ms()+1;
    f->rip-=2; f->rax=blockos::syscall::SYS_read;
    if(preempt::block_until_from_syscall(f,slice)) return true;
    f->rip+=2;
    while(timer_uptime_ms()<slice){ progress::note_idle(); blockos_space_flush(); __asm__ volatile("sti; hlt; cli" ::: "memory"); }
    return false;
}
/* Linux-ABI processes (ELF OSABI 3) use Linux syscall numbers and the same argument registers as the
 * native table. Translate the number to the native one; unsupported calls return -ENOSYS.
 * Returns false when the call is already answered here. */
/* Linux x86_64 struct stat (144 bytes). The native stat layout differs, so the
 * Linux-ABI path writes this layout itself. */
static uint64_t path_ino(const char* s){
    /* Stable per-file inode for Linux stat: glibc's loader treats equal (st_dev, st_ino) as the same object. */
    uint64_t h=1469598103934665603ULL; for(const char* q=s;*q;++q){ h^=(uint8_t)*q; h*=1099511628211ULL; }
    return (h&0x7fffffffffffffffULL)|1ULL;
}
/* Hard links are copies (the filesystem has no shared inodes), but st_nlink must still
 * count the alias: QLockFile links a unique file to the lock name and requires nlink == 2. */
struct HardLinkPair { bool used; char a[256]; char b[256]; };
static HardLinkPair g_hardlinks[64];
static void hardlink_add(const char* a, const char* b){
    for(auto& h:g_hardlinks) if(!h.used){ h.used=true; strncpy(h.a,a,255); h.a[255]=0; strncpy(h.b,b,255); h.b[255]=0; return; }
}
static void hardlink_remove_path(const char* p){
    for(auto& h:g_hardlinks) if(h.used && (strcmp(h.a,p)==0 || strcmp(h.b,p)==0)) h.used=false;
}
static uint64_t path_nlink(const char* p){
    uint64_t n=1; for(auto& h:g_hardlinks) if(h.used && (strcmp(h.a,p)==0 || strcmp(h.b,p)==0)) n++; return n;
}
static uint64_t drm_node_rdev(const char* path){
    // Linux DRM char major is 226; card<N> -> minor N, renderD<N> -> minor N (renderD128 base)
    if(!path) return 0;
    const char* card=strstr(path,"/dri/card");
    if(card){ unsigned n=0; const char* d=card+9; if(*d>='0'&&*d<='9'){ while(*d>='0'&&*d<='9'){ n=n*10+(unsigned)(*d-'0'); d++; } return (226ULL<<8)|n; } }
    const char* rnd=strstr(path,"/dri/renderD");
    if(rnd){ unsigned n=0; const char* d=rnd+12; if(*d>='0'&&*d<='9'){ while(*d>='0'&&*d<='9'){ n=n*10+(unsigned)(*d-'0'); d++; } return (226ULL<<8)|n; } }
    return 0;
}
/* Path whose owner is reported in the next linux_put_stat (set only around linux_stat_path). */
static const char* g_stat_owner_path=nullptr;
static int64_t linux_put_stat(uint64_t up, uint64_t ino, uint32_t mode, uint64_t nlink, uint64_t size, uint64_t rdev){
    if(!paging::is_user_range(up,144,true)) return EFAULT;
    uint8_t* b=(uint8_t*)(uintptr_t)up; memset(b,0,144);
    uint64_t dev=1, blocks=(size+511)/512;
    memcpy(b+0,&dev,8); memcpy(b+8,&ino,8); memcpy(b+16,&nlink,8); memcpy(b+24,&mode,4);
    memcpy(b+40,&rdev,8); memcpy(b+48,&size,8); uint64_t blk=4096; memcpy(b+56,&blk,8); memcpy(b+64,&blocks,8);
    if(g_stat_owner_path){ uint32_t ou=0,og=0; vfs::get_owner(g_stat_owner_path,&ou,&og); memcpy(b+28,&ou,4); memcpy(b+32,&og,4); }
    return 0;
}
static int64_t linux_stat_fd(uint64_t fd, uint64_t up){
    auto* fs=fdtable();
    if(fs && fd<process::MAX_RUNTIME_FDS && fs[fd].used && strstr(fs[fd].path,".lock")) SERLOG("BLOCKOS-LFSTAT fd=%llu nlink=%llu\n",(unsigned long long)fd,(unsigned long long)path_nlink(fs[fd].path));
    if(!fs||fd>=process::MAX_RUNTIME_FDS||!fs[fd].used) return EBADF;
    const auto& d=fs[fd];
    uint32_t mode=0100600u; uint64_t size=0;
    switch(d.kind){
        case process::RuntimeFd::Directory: mode=0040755u; break;
        case process::RuntimeFd::File:
        case process::RuntimeFd::Memfd: { uint32_t fm=0644u; if(d.path[0]) vfs::get_mode(d.path,&fm); mode=0100000u|(fm&07777u); size=fd_size(d); break; }
        case process::RuntimeFd::Tty:
        case process::RuntimeFd::Null:
        case process::RuntimeFd::Random:
        case process::RuntimeFd::Device: mode=0020620u; break;
        default: mode=0010600u; break;
    }
    return linux_put_stat(up,d.path[0]?path_ino(d.path):fd+1,mode,d.path[0]?path_nlink(d.path):1,size,d.path[0]?drm_node_rdev(d.path):0);
}
static int64_t linux_stat_path_impl(const char* raw, uint64_t up, bool nofollow, int depth);
static int64_t linux_stat_path(const char* raw, uint64_t up, bool nofollow, int depth){
    /* Report the real owner (uid/gid) of regular files and directories. */
    const char* saved=g_stat_owner_path;
    char path[256];
    if(resolve_path_for_process(process::current(),raw,path,sizeof(path)) && (vfs::is_directory(path)||vfs::exists(path))){
        static char owner_path[256];
        memcpy(owner_path,path,sizeof(owner_path)); g_stat_owner_path=owner_path;
    }
    int64_t rc=linux_stat_path_impl(raw,up,nofollow,depth);
    g_stat_owner_path=saved;
    return rc;
}
static int64_t linux_stat_path_impl(const char* raw, uint64_t up, bool nofollow, int depth){
    auto* p=process::current();
    char path[256];
    if(!resolve_path_for_process(p,raw,path,sizeof(path))) return ENAMETOOLONG;
    /* The root directory is always a directory (libalpm checks stat("/") for its root option). */
    if((path[0]=='/' && path[1]==0) || vfs::is_directory(path)){ uint32_t pm=0755u; vfs::get_mode(path,&pm); return linux_put_stat(up,path_ino(path),0040000u|(pm&07777u),2,0,0); }
    if(vfs::is_device(path)) return linux_put_stat(up,path_ino(path),0020666u,1,0,drm_node_rdev(path));
    const char* target=vfs::read_symlink(path);
    if(target){
        if(nofollow) return linux_put_stat(up,path_ino(path),0120777u,1,strlen(target),0);
        if(depth>=8) return -40;
        return linux_stat_path(target,up,false,depth+1);
    }
    uint32_t sz=0; (void)vfs::read_file(path,&sz);
    if(!vfs::exists(path)) return ENOENT;
    uint32_t pm=0644u; vfs::get_mode(path,&pm);
    { if(strstr(path,".lock")){ static int n_sn=0; if(n_sn++<30) SERLOG("BLOCKOS-STATNL path=%s nlink=%llu\n",path,(unsigned long long)path_nlink(path)); } } return linux_put_stat(up,path_ino(path),0100000u|(pm&07777u),path_nlink(path),sz,0);
}

static int64_t drm_ioctl(const vfs::DeviceNodeInfo* dev, uint64_t req, uint64_t arg);
extern "C" void blockos_gop_geometry(uint32_t* w, uint32_t* h, uint32_t* stride_px);
/* Linux fbdev ioctls on /dev/fb0 (= /devices/display, device_id 0): Qt linuxfb asks for the
 * variable and fixed screen info, then mmaps the device. Layouts follow linux/fb.h (x86_64).
 * The framebuffer is 32 bpp XRGB8888: red at 16, green at 8, blue at 0. */
static int64_t fbdev_ioctl(uint64_t req, uint64_t arg){
    uint32_t w=0,h=0,s=0; blockos_gop_geometry(&w,&h,&s);
    if(!w||!h||!s) return EIO;
    switch(req){
    case 0x4600: { /* FBIOGET_VSCREENINFO: struct fb_var_screeninfo, 160 bytes */
        if(!paging::is_user_range(arg,160,true)) return EFAULT;
        uint8_t* p=(uint8_t*)(uintptr_t)arg; memset(p,0,160);
        auto put=[&](size_t off,uint32_t v){ memcpy(p+off,&v,4); };
        put(0,w); put(4,h); put(8,w); put(12,h);          /* xres yres xres_virtual yres_virtual */
        put(24,32);                                        /* bits_per_pixel */
        put(32,16); put(36,8); put(40,0);                  /* red   offset,length,msb_right */
        put(44,8);  put(48,8); put(52,0);                  /* green */
        put(56,0);  put(60,8); put(64,0);                  /* blue */
        put(68,24); put(72,0); put(76,0);                  /* transp */
        /* height/width (mm) at 88/92 stay 0: unknown physical size */
        return 0; }
    case 0x4602: { /* FBIOGET_FSCREENINFO: struct fb_fix_screeninfo, 80 bytes */
        if(!paging::is_user_range(arg,80,true)) return EFAULT;
        uint8_t* p=(uint8_t*)(uintptr_t)arg; memset(p,0,80);
        memcpy(p,"BLOCKOS-GOP",11);                       /* id[16] */
        const uint32_t smem_len=s*h*4;
        memcpy(p+24,&smem_len,4);                          /* smem_len */
        const uint32_t type=0, visual=2 /* FB_VISUAL_TRUECOLOR */;
        memcpy(p+28,&type,4); memcpy(p+36,&visual,4);
        const uint32_t line=s*4;
        memcpy(p+48,&line,4);                              /* line_length */
        return 0; }
    case 0x4611: /* FBIOBLANK */
        return 0;
    default:
        return ENOTTY;
    }
}
/* Linux ioctl on the terminal: the native tty uses BlockOS request codes and a
 * 36-byte termios without c_line (Linux puts c_line at 16 and c_cc at 17). */
static int64_t linux_ioctl(uint64_t fd, uint64_t req, uint64_t arg){
    auto* fs=fdtable();
    if(fd>=process::MAX_RUNTIME_FDS||!fs||!fs[fd].used) return EBADF;
    const bool is_tty = fs[fd].kind==process::RuntimeFd::Tty;
    switch(req){
    case 0x5401: /* TCGETS */
    case 0x5402: /* TCSETS */
    case 0x5403: /* TCSETSW */
    case 0x5404: /* TCSETSF */ {
        if(!is_tty) return ENOTTY;
        if(!paging::is_user_range(arg,36,req==0x5401)) return EFAULT;
        uint8_t* up=(uint8_t*)(uintptr_t)arg;
        uint8_t tmp[48]; memset(tmp,0,sizeof(tmp));
        if(req==0x5401){
            if(blockos_tty_ioctl(0x424F5303ULL,tmp)!=0) return EIO;
            memcpy(up,tmp,16);            /* iflag, oflag, cflag, lflag */
            up[16]=0;                     /* c_line */
            memcpy(up+17,tmp+16,19);      /* c_cc[19] */
        } else {
            memcpy(tmp,up,16);
            memcpy(tmp+16,up+17,19);      /* c_cc[0..18] -> native cc[0..18] */
            if(blockos_tty_ioctl(0x424F5304ULL,tmp)!=0) return EIO;
        }
        return 0;
    }
    case 0x5413: /* TIOCGWINSZ: native WindowSize has the same 8-byte layout */
        if(!is_tty) return ENOTTY;
        if(!paging::is_user_range(arg,8,true)) return EFAULT;
        return blockos_tty_ioctl(0x424F5301ULL,(void*)(uintptr_t)arg)==0 ? 0 : EIO;
    default:
        if(fs[fd].kind==process::RuntimeFd::Device && fs[fd].data){
            const auto* di=reinterpret_cast<const vfs::DeviceNodeInfo*>(fs[fd].data);
            if(di->type==vfs::DEVICE_GPU && di->device_id==0) return fbdev_ioctl(req,arg);
            if(di->type==vfs::DEVICE_GPU) return drm_ioctl(di,req,arg);
        }
        return is_tty ? 0 : ENOTTY;
    }
}

/* Linux mremap: shrink in place; growing always moves to a fresh anonymous range
 * (the old protection is not tracked, so the new range is read/write). */
static int64_t linux_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags){
    auto* p=process::current(); if(!p) return EINVAL;
    if(old_addr&(PAGE-1)) return EINVAL;
    uint64_t os=(old_size+PAGE-1)&~(PAGE-1), ns=(new_size+PAGE-1)&~(PAGE-1);
    if(!ns) return EINVAL;
    if(ns<=os){
        for(uint64_t va=old_addr+ns; va<old_addr+os; va+=PAGE) paging::unmap_4k(p->pml4,va);
        return (int64_t)old_addr;
    }
    if(!(flags&1)) return ENOMEM; /* MREMAP_MAYMOVE not set and growing in place is not supported */
    int64_t nadr=do_mmap(0,ns,3,MAP_ANONYMOUS|0x02,(uint64_t)-1,0);
    if(nadr<0) return nadr;
    memcpy((void*)(uintptr_t)nadr,(const void*)(uintptr_t)old_addr,(size_t)os);
    for(uint64_t va=old_addr; va<old_addr+os; va+=PAGE) paging::unmap_4k(p->pml4,va);
    return nadr;
}

/* DRM (KMS) ioctls on /devices/dri/card0. Structures follow the Linux x86_64 uapi
 * (drm.h / drm_mode.h). One fixed pipe: crtc 1 -> encoder 3 -> connector 2 (the GOP output). */
extern "C" void blockos_gop_geometry(uint32_t* w, uint32_t* h, uint32_t* stride_px);
/* Copies n bytes starting at byte offset off of the buffer's (page-split) storage. */
static void dumb_read(const DumbBuf* b, uint64_t off, uint8_t* dst, uint64_t n){
    while(n){
        uint64_t pg=off/PAGE, in=off%PAGE;
        uint64_t chunk = PAGE-in < n ? PAGE-in : n;
        memcpy(dst, (const uint8_t*)(uintptr_t)b->pages[pg]+in, (size_t)chunk);
        dst+=chunk; off+=chunk; n-=chunk;
    }
}
/* Copies a dumb buffer into the GOP framebuffer, row by row (buffer pitch -> GOP stride). */
static void dumb_blit(const vfs::DeviceNodeInfo* dev, uint32_t handle){
    DumbBuf* b=dumb_find(handle); if(!b || !dev || !dev->base) return;
    blockos_display_claim(); /* userspace owns the screen: the console must not repaint over it */
    uint32_t gw=0, gh=0, gs=0;
    blockos_gop_geometry(&gw,&gh,&gs);
    uint8_t* dst=(uint8_t*)(uintptr_t)dev->base;
    if(!gs || !gh){ /* geometry unknown: linear copy */
        uint64_t limit = b->size < dev->size ? b->size : dev->size;
        dumb_read(b, 0, dst, limit);
        return;
    }
    uint64_t rows = b->height < gh ? b->height : gh;
    uint64_t rowbytes = (uint64_t)b->width*4 < (uint64_t)gw*4 ? (uint64_t)b->width*4 : (uint64_t)gw*4;
    uint64_t dstpitch = (uint64_t)gs*4;
    for(uint64_t y=0; y<rows; y++)
        dumb_read(b, y*b->pitch, dst + y*dstpitch, rowbytes);
}
static DumbFb* dumb_fb_find(uint32_t fb_id){
    for(auto& f:dumb_fbs) if(f.used && f.fb_id==fb_id) return &f;
    return nullptr;
}
static int64_t drm_ioctl(const vfs::DeviceNodeInfo* dev, uint64_t req, uint64_t arg){
    { static uint64_t n_dioc=0; if((++n_dioc)<=80 || n_dioc%500==0) SERLOG("BLOCKOS-DRMIOC n=%llu req=0x%llx pid=%llu",(unsigned long long)n_dioc,(unsigned long long)req,(unsigned long long)(process::current()?process::current()->pid:0)); }
    auto rd32=[&](uint64_t off)->uint32_t{ return *(const uint32_t*)(uintptr_t)(arg+off); };
    auto wr32=[&](uint64_t off,uint32_t v){ *(uint32_t*)(uintptr_t)(arg+off)=v; };
    auto wr64=[&](uint64_t off,uint64_t v){ *(uint64_t*)(uintptr_t)(arg+off)=v; };
    auto rd64=[&](uint64_t off)->uint64_t{ return *(const uint64_t*)(uintptr_t)(arg+off); };
    auto put_str=[&](uint64_t len_off,uint64_t ptr_off,const char* str){
        uint64_t cap=rd64(len_off), ptr=rd64(ptr_off);
        size_t n=strlen(str);
        if(ptr && cap){ size_t c=(size_t)(cap<n?cap:n); memcpy((void*)(uintptr_t)ptr,str,c); }
        wr64(len_off,(uint64_t)n);
    };
    const uint64_t DRM_VERSION=0xC0406400ULL, DRM_GET_CAP=0xC010640CULL, DRM_GETRES=0xC04064A0ULL;
    const uint64_t DRM_SET_MASTER=0x641EULL, DRM_DROP_MASTER=0x641FULL;
    switch(req){
    case DRM_VERSION:
        if(!paging::is_user_range(arg,64,true)) return EFAULT;
        wr32(0,1); wr32(4,0); wr32(8,0);
        put_str(16,24,"blockos_gop");
        put_str(32,40,"20261130");
        put_str(48,56,"BlockOS GOP framebuffer (DRM/KMS subset)");
        return 0;
    case DRM_GET_CAP:{
        if(!paging::is_user_range(arg,16,true)) return EFAULT;
        uint64_t cap=rd64(0);
        uint64_t v=0;
        if(cap==1) v=1;      /* DRM_CAP_DUMB_BUFFER */
        else if(cap==3) v=32;/* DRM_CAP_DUMB_PREFERRED_DEPTH */
        else if(cap==6) v=1; /* TIMESTAMP_MONOTONIC */
        else if(cap==8||cap==9) v=64; /* CURSOR_WIDTH/HEIGHT */
        wr64(8,v);
        return 0;
    }
    case DRM_GETRES:{
        if(!paging::is_user_range(arg,64,true)) return EFAULT;
        uint64_t fb_ptr=rd64(0), crtc_ptr=rd64(8), conn_ptr=rd64(16), enc_ptr=rd64(24);
        uint32_t want_crtc=rd32(36), want_conn=rd32(40), want_enc=rd32(44);
        if(crtc_ptr && want_crtc>=1) *(uint32_t*)(uintptr_t)crtc_ptr=1;
        if(conn_ptr && want_conn>=1) *(uint32_t*)(uintptr_t)conn_ptr=2;
        if(enc_ptr && want_enc>=1)   *(uint32_t*)(uintptr_t)enc_ptr=3;
        (void)fb_ptr;
        wr32(32,0); wr32(36,1); wr32(40,1); wr32(44,1);
        wr32(48,640); wr32(52,4096); wr32(56,480); wr32(60,4096);
        return 0;
    }
    case DRM_SET_MASTER:
    case DRM_DROP_MASTER:
        return 0;
    case 0x80046402ULL: /* DRM_IOCTL_GET_MAGIC: drm_auth{magic} */
        if(!paging::is_user_range(arg,4,true)) return EFAULT;
        wr32(0,1); return 0;
    case 0x40046411ULL: /* DRM_IOCTL_AUTH_MAGIC */
        return 0;
    case 0x4010640DULL: { /* DRM_IOCTL_SET_CLIENT_CAP: capability, value */
        if(!paging::is_user_range(arg,16,false)) return EFAULT;
        uint64_t capv=rd64(0);
        if(capv==3) return EOPNOTSUPP; /* ATOMIC: not supported, stay in legacy modeset */
        return 0;
    }
    case 0xC05064A7ULL: { /* DRM_IOCTL_MODE_GETCONNECTOR */
        if(!paging::is_user_range(arg,80,true)) return EFAULT;
        uint64_t enc_ptr=rd64(0), mode_ptr=rd64(8), prop_ptr=rd64(16), pval_ptr=rd64(24);
        (void)prop_ptr; (void)pval_ptr;
        if(enc_ptr && rd32(40)>=1) *(uint32_t*)(uintptr_t)enc_ptr=3;
        if(mode_ptr && rd32(32)>=1 && paging::is_user_range(mode_ptr,68,true)){
            uint8_t* m=(uint8_t*)(uintptr_t)mode_ptr;
            memset(m,0,68);
            auto w16=[&](int o,uint16_t v){ *(uint16_t*)(m+o)=v; };
            auto w32=[&](int o,uint32_t v){ *(uint32_t*)(m+o)=v; };
            w32(0,25175); w16(4,640); w16(6,656); w16(8,752); w16(10,800);
            w16(14,480); w16(16,490); w16(18,492); w16(20,525);
            w32(24,60); w32(28,0); w32(32,0x48);
            memcpy(m+36,"640x480",8);
        }
        wr32(32,1); wr32(36,0); wr32(40,1); wr32(44,3); wr32(48,2);
        wr32(52,15); wr32(56,1); wr32(60,1);
        wr32(64,340); wr32(68,190); wr32(72,0);
        return 0;
    }
    case 0xC01464A6ULL: { /* DRM_IOCTL_MODE_GETENCODER */
        if(!paging::is_user_range(arg,20,true)) return EFAULT;
        wr32(0,3); wr32(4,5); wr32(8,1); wr32(12,1); wr32(16,0);
        return 0;
    }
    case 0xC06864A1ULL: { /* DRM_IOCTL_MODE_GETCRTC */
        if(!paging::is_user_range(arg,104,true)) return EFAULT;
        wr32(8,0); wr32(12,1); wr32(16,0); wr32(20,0); wr32(24,0); wr32(28,0); wr32(32,0);
        return 0;
    }
    case 0xC01064B5ULL: { /* DRM_IOCTL_MODE_GETPLANERESOURCES */
        if(!paging::is_user_range(arg,16,true)) return EFAULT;
        /* Report no planes: KWin then uses the legacy (non-atomic) layer path,
           which does not need typed plane objects (our plane has no "type" prop). */
        wr32(8,0);
        return 0;
    }
    case 0xC02064B6ULL: { /* DRM_IOCTL_MODE_GETPLANE */
        if(!paging::is_user_range(arg,32,true)) return EFAULT;
        uint64_t fp=rd64(24);
        if(fp && rd32(20)>=1) *(uint32_t*)(uintptr_t)fp=0x34325258u; /* XRGB8888 */
        wr32(0,1); wr32(4,1); wr32(8,0); wr32(12,1); wr32(16,0); wr32(20,1);
        return 0;
    }
    case 0xC02064B9ULL: { /* DRM_IOCTL_MODE_OBJ_GETPROPERTIES: count_props at 16 */
        if(!paging::is_user_range(arg,32,true)) return EFAULT;
        wr32(16,0);
        return 0;
    }
    case 0xC02064B2ULL: { /* DRM_IOCTL_MODE_CREATE_DUMB: height, width, bpp, flags, handle, pitch, size */
        if(!paging::is_user_range(arg,32,true)) return EFAULT;
        uint32_t h=rd32(0), w=rd32(4), bpp=rd32(8);
        if(bpp==0) bpp=32;
        if(bpp!=32 || w==0 || h==0 || w>8192 || h>8192) return EINVAL;
        uint64_t pitch=((uint64_t)w*4+63)&~63ULL;
        uint64_t size=pitch*h;
        uint64_t np=(size+PAGE-1)/PAGE;
        if(np==0 || np>4096) return EINVAL;
        int slot=-1; for(int i=0;i<16;i++) if(!dumb_bufs[i].used){ slot=i; break; }
        if(slot<0) return ENOMEM;
        DumbBuf& b=dumb_bufs[slot];
        for(uint64_t i=0;i<np;i++){
            void* pg=paging::alloc_page(); if(!pg) return ENOMEM;
            memset(pg,0,PAGE); b.pages[i]=(uint64_t)(uintptr_t)pg;
        }
        b.used=true; b.handle=(uint32_t)slot+1; b.width=w; b.height=h; b.pitch=(uint32_t)pitch; b.size=size; b.npages=(uint32_t)np;
        wr32(16,b.handle); wr32(20,(uint32_t)pitch); wr64(24,size);
        return 0;
    }
    case 0xC01064B3ULL: { /* DRM_IOCTL_MODE_MAP_DUMB: handle -> mmap offset */
        if(!paging::is_user_range(arg,16,true)) return EFAULT;
        DumbBuf* b=dumb_find(rd32(0)); if(!b) return ENOENT;
        wr64(8,(uint64_t)b->handle<<32);
        return 0;
    }
    case 0xC00464B4ULL: { /* DRM_IOCTL_MODE_DESTROY_DUMB */
        if(!paging::is_user_range(arg,4,false)) return EFAULT;
        DumbBuf* b=dumb_find(rd32(0)); if(!b) return ENOENT;
        b->used=false;
        return 0;
    }
    case 0xC06864B8ULL: { /* DRM_IOCTL_MODE_ADDFB2: width, height, format, handles[0] at 20, pitches[0] at 36 */
        if(!paging::is_user_range(arg,104,true)) return EFAULT;
        DumbBuf* b=dumb_find(rd32(20)); if(!b) return ENOENT;
        int slot=-1; for(int i=0;i<16;i++) if(!dumb_fbs[i].used){ slot=i; break; }
        if(slot<0) return ENOMEM;
        dumb_fbs[slot].used=true; dumb_fbs[slot].fb_id=(uint32_t)slot+1; dumb_fbs[slot].handle=b->handle;
        wr32(0,dumb_fbs[slot].fb_id);
        return 0;
    }
    case 0xC01864B1ULL: { /* DRM_IOCTL_MODE_DIRTYFB: fb_id */
        if(!paging::is_user_range(arg,24,true)) return EFAULT;
        DumbFb* f=dumb_fb_find(rd32(0)); if(!f) return ENOENT;
        DRM_STAT("DIRTYFB"); dumb_blit(dev,f->handle);
        return 0;
    }
    case 0xC06864A2ULL: { /* DRM_IOCTL_MODE_SETCRTC: fb_id at 16 (0 disables the output) */
        if(!paging::is_user_range(arg,104,true)) return EFAULT;
        uint32_t fb=rd32(16);
        if(fb==0) return 0;
        DumbFb* f=dumb_fb_find(fb); if(!f) return ENOENT;
        DRM_STAT("SETCRTC"); dumb_blit(dev,f->handle);
        return 0;
    }
    case 0xC01864B0ULL: { /* DRM_IOCTL_MODE_PAGE_FLIP: crtc_id, fb_id at 4 */
        if(!paging::is_user_range(arg,24,true)) return EFAULT;
        DumbFb* f=dumb_fb_find(rd32(4)); if(!f) return ENOENT;
        DRM_STAT("PAGE_FLIP"); dumb_blit(dev,f->handle);
        return 0;
    }
    default:
        return ENOTTY;
    }
}

/* Set by the translator for calls whose native errors are positive and must reach Linux negated. */
static bool g_linux_negate=false;
/* Resource limits: RLIMIT_STACK is 8 MiB (glibc sizes thread stacks from it; a huge value
 * makes pthread_create ask mmap for ~2^63 bytes). Everything else is RLIM_INFINITY (~0). */
static void rlimit_fill(uint64_t resource, uint64_t* q){
    const uint64_t RLIM_INF=~0ULL;
    if(resource==3){ q[0]=8ULL*1024*1024; q[1]=RLIM_INF; return; } /* RLIMIT_STACK */
    q[0]=RLIM_INF; q[1]=RLIM_INF;
}
static uint64_t g_clone_flags=0, g_clone_ptid=0, g_clone_ctid=0;

/* chown/lchown/fchownat(path): records the owner in the VFS (uid/gid of -1 keeps the current value).
 * Returns the raw Linux result (0 or -errno). */
static int64_t linux_chown_path(uint64_t up, uint64_t uid, uint64_t gid){
    char raw[256],path[256];
    if(!copy_user_string(up,raw,sizeof(raw))) return EFAULT;
    if(!resolve_path_for_process(process::current(),raw,path,sizeof(path))) return ENAMETOOLONG;
    if(!vfs::exists(path)) return ENOENT;
    uint32_t ou=0,og=0; vfs::get_owner(path,&ou,&og);
    uint32_t nu=(uid==0xffffffffu)?ou:(uint32_t)uid;
    uint32_t ng=(gid==0xffffffffu)?og:(uint32_t)gid;
    vfs::set_owner(path,nu,ng);
    return 0;
}

static bool linux_translate(BlockOSSyscallFrame* f){
    uint64_t n;
    g_linux_negate=false;
    g_clone_flags=0; g_clone_ptid=0; g_clone_ctid=0;
    switch(f->rax){
    case 0:   n=0;  break;                 /* read */
    case 1:   n=1;  break;                 /* write */
    case 3:   n=3;  break;                 /* close */
    case 22:  n=68; break;                 /* pipe -> pipe2 (flags 0 in rsi, set below) */
    case 24:  n=46; break;                 /* sched_yield */
    case 39:  n=52; break;                 /* getpid */
    case 60:  n=44; break;                 /* exit */
    case 62:  n=74; break;                 /* kill */
    case 186: n=54; break;                 /* gettid */
    case 202: n=41; break;                 /* futex */
    case 231: n=45; break;                 /* exit_group */
    case 228: n=51; break;                 /* clock_gettime */
    case 232: n=38; break;                 /* epoll_wait */
    case 233: n=37; break;                 /* epoll_ctl */
    case 281: n=38; break;                 /* epoll_pwait (sigmask ignored) */
    case 283: n=115; break;                /* timerfd_create */
    case 286: n=116; break;                /* timerfd_settime */
    case 287: n=117; break;                /* timerfd_gettime */
    case 289: n=118; break;                /* signalfd4 */
    case 291: n=36; break;                 /* epoll_create1 */
    case 273: f->rax=0; return false;      /* set_robust_list: accepted, no robust-futex support yet */
    case 285: f->rax=0; return false;      /* fallocate: accepted as no-op (KCoreAddons disk cache needs success) */
    case 221: f->rax=0; return false;      /* fadvise64: accepted as no-op */
    case 334: f->rax=(uint64_t)-38; return false; /* rseq: ENOSYS, glibc falls back */
    case 98: { /* getrusage(who, struct rusage*): 144 bytes; only CPU times are filled, rest zero */
        if(!paging::is_user_range(f->rsi,144,true)){ f->rax=(uint64_t)EFAULT; return false; }
        uint64_t ms=timer_uptime_ms();
        int64_t* ru=(int64_t*)(uintptr_t)f->rsi;
        for(int i=0;i<18;i++) ru[i]=0;
        ru[0]=(int64_t)(ms/1000); ru[1]=(int64_t)((ms%1000)*1000); /* ru_utime */
        f->rax=0; return false;
    }
    case 100: { /* times(struct tms*): clock ticks at 100 Hz since boot; returns the same value */
        uint64_t ticks=timer_uptime_ms()/10;
        if(f->rdi){
            if(!paging::is_user_range(f->rdi,32,true)){ f->rax=(uint64_t)EFAULT; return false; }
            int64_t* t=(int64_t*)(uintptr_t)f->rdi;
            t[0]=(int64_t)ticks; t[1]=0; t[2]=0; t[3]=0;
        }
        f->rax=ticks; return false;
    }
    case 267: /* readlinkat(dirfd, path, buf, size): only AT_FDCWD is supported; it maps to readlink */
        if((int32_t)(uint32_t)f->rdi!=-100){ f->rax=(uint64_t)EBADF; return false; }
        f->rdi=f->rsi; f->rsi=f->rdx; f->rdx=f->r10; n=22; break;
    case 72:  n=65; break;                 /* fcntl (same layout, Linux F_* commands) */
    case 293: n=68; break;                 /* pipe2 (same layout) */
    case 102: n=13;  break;     /* getuid */
    case 107: n=15; break;     /* geteuid */
    /* sockets (Linux numbers -> native; argument layouts match except where noted) */
    case 41:  n=25; break;                 /* socket */
    case 42:  n=30; break;                 /* connect */
    case 43:  n=28; break;                 /* accept */
    case 288: n=29; break;                 /* accept4 */
    case 44:  n=31; break;                 /* sendto */
    case 45:  n=32; break;                 /* recvfrom */
    case 46:  n=85; break;                 /* sendmsg */
    case 47:  n=86; break;                 /* recvmsg */
    case 48:  n=33; break;                 /* shutdown */
    case 49:  n=26; break;                 /* bind */
    case 50:  n=27; break;                 /* listen */
    case 51:  n=101; break;                /* getsockname */
    case 52:  n=102; break;                /* getpeername */
    case 53:  f->r9=f->r10; n=84; break;   /* socketpair: Linux sv in r10, native reads r9 */
    case 54:  n=34; break;                 /* setsockopt (native accepts and ignores) */
    case 55:  n=35; break;                 /* getsockopt (native accepts and ignores) */
    /* misc */
    case 17:  n=103; break;                /* pread64 (same layout, offset in r10) */
    case 73:  { /* flock: single-user system, locks are granted (libwayland uses it for the display lock file) */
        auto* fdt=fdtable();
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fdt||!fdt[f->rdi].used){ f->rax=(uint64_t)EBADF; return false; }
        f->rax=0; return false; }
    case 87:  n=blockos::syscall::SYS_unlink; g_linux_negate=true; break;   /* unlink(path) */
    case 500: n=blockos::syscall::SYS_netping; break;                       /* BlockOS netping(ipv4 as 0xAABBCCDD): ICMP echo x4 */
    case 263: /* unlinkat(dirfd, path, flags): AT_REMOVEDIR selects rmdir; relative paths resolve against the cwd */
        f->rdi=f->rsi; n=(f->rdx&0x200)?blockos::syscall::SYS_rmdir:blockos::syscall::SYS_unlink; g_linux_negate=true; break;
    case 83:  n=71; g_linux_negate=true; break; /* mkdir(path, mode): native errno is positive */
    case 90: n=blockos::syscall::SYS_chmod; g_linux_negate=true; break; /* chmod(path, mode) */
    case 268: f->rdi=f->rsi; f->rsi=f->rdx; n=blockos::syscall::SYS_chmod; g_linux_negate=true; break; /* fchmodat(dirfd, path, mode, flags): dirfd ignored; glibc chmod() uses this */
    case 258: f->rdi=f->rsi; f->rsi=f->rdx; n=71; g_linux_negate=true; break; /* mkdirat(dirfd, path, mode): dirfd ignored, as openat (AT_FDCWD assumed) */
    case 86:  n=blockos::syscall::SYS_link; g_linux_negate=true; break; /* link(old, new) */
    case 265: f->rdi=f->rsi; f->rsi=f->r10; n=blockos::syscall::SYS_link; g_linux_negate=true; break; /* linkat(AT_FDCWD, old, AT_FDCWD, new, 0) */
    /* faccessat(dirfd, path, mode[, flags]) -> access(path, mode): absolute paths (dirfd ignored). */
    case 269: f->rdi=f->rsi; f->rsi=f->rdx; n=blockos::syscall::SYS_access; g_linux_negate=true; break;
    case 439: f->rdi=f->rsi; f->rsi=f->rdx; n=blockos::syscall::SYS_access; g_linux_negate=true; break;
    case 201: { /* time(t): no RTC driver yet, so this is seconds since boot */
        uint64_t secs=timer_uptime_ms()/1000;
        if(f->rdi){ if(!paging::is_user_range(f->rdi,8,true)){ f->rax=(uint64_t)EFAULT; return false; } *(uint64_t*)(uintptr_t)f->rdi=secs; }
        f->rax=secs; return false; }
    case 79:  n=20; break;                 /* getcwd */
    case 80:  n=19; break;                 /* chdir */
    case 81:  n=200; break;                /* fchdir (internal 200) */
    case 204: f->r9=f->rdx; n=99; break;   /* sched_getaffinity: Linux mask in rdx, native reads r9 */
    case 290: n=114; break;                /* eventfd2 */
    case 302: n=112; break;                /* prlimit64 */
    case 13:  n=76; break;                 /* rt_sigaction (Linux layout: handler, flags, restorer, mask) */
    case 14:  n=77; break;                 /* rt_sigprocmask (sigsetsize 8) */
    case 157: f->rax=0; return false;      /* prctl: accepted (name/dumpable flags are not tracked yet) */
    case 16:  f->rax=(uint64_t)linux_ioctl(f->rdi,f->rsi,f->rdx); return false;
    case 332: f->rax=(uint64_t)-38; return false; /* statx: ENOSYS, glibc falls back to fstatat */
    case 25:  f->rax=(uint64_t)linux_mremap(f->rdi,f->rsi,f->rdx,f->r10); return false;
    case 2:   /* open(path, flags, mode) -> openat(AT_FDCWD, path, flags, mode) */
        f->r10=f->rdx; f->rdx=f->rsi; f->rsi=f->rdi; f->rdi=(uint64_t)-100; n=2; break;
    case 257: n=2; break;                  /* openat (same argument layout) */
    case 253: n=119; f->rdi=0; break;      /* inotify_init */
    case 294: n=119; break;                /* inotify_init1 */
    case 254: n=120; break;                /* inotify_add_watch */
    case 255: n=121; break;                /* inotify_rm_watch */
    case 9:   n=5;  break;                 /* mmap (same argument order) */
    case 10:  n=7;  break;                 /* mprotect */
    case 11:  n=6;  break;                 /* munmap */
    case 12:  n=8;  break;                 /* brk */
    case 8: { /* lseek: Linux returns -errno on failure and the position otherwise, so it is handled here directly */
        auto* tab=fdtable();
        uint64_t fdn=f->rdi;
        if(fdn>=process::MAX_RUNTIME_FDS||!tab||!tab[fdn].used){ f->rax=(uint64_t)(int64_t)-9; return false; }   /* EBADF */
        auto& d=tab[fdn];
        if(d.kind==process::RuntimeFd::Null||d.kind==process::RuntimeFd::Random||d.kind==process::RuntimeFd::Device||d.kind==process::RuntimeFd::Directory){ f->rax=(f->rdx==0)?f->rsi:0; return false; }
        if(d.kind!=process::RuntimeFd::File&&d.kind!=process::RuntimeFd::Memfd){ SERLOG("BLOCKOS-ESPIPE fd=%llu kind=%u path=%s",(unsigned long long)fdn,(unsigned)d.kind,d.path); f->rax=(uint64_t)(int64_t)-29; return false; } /* ESPIPE */
        if(f->rdx>2){ f->rax=(uint64_t)(int64_t)-22; return false; }   /* EINVAL */
        int64_t base=(f->rdx==0)?0:(f->rdx==1?(int64_t)d.off:(int64_t)fd_size(d));
        int64_t nn=base+(int64_t)f->rsi;
        if(nn<0){ f->rax=(uint64_t)(int64_t)-22; return false; }
        d.off=(uint64_t)nn; f->rax=(uint64_t)nn; return false;
    }
    case 77:  n=80; g_linux_negate=true; break;   /* ftruncate: native errno is positive, Linux needs -errno */
    case 21:  n=21; break;                 /* access */
    case 89:  n=22; break;                 /* readlink */
    case 217: n=62; break;                 /* getdents64 */
    case 218: n=55; break;                 /* set_tid_address */
    case 318: n=50; break;                 /* getrandom */
    case 158: n=83; break;                 /* arch_prctl */
    case 20:  n=60; break;                 /* writev */
    case 5:   f->rax=(uint64_t)linux_stat_fd(f->rdi,f->rsi); return false;   /* fstat */
    case 4: {                              /* stat */
        char raw[256]; if(!copy_user_string(f->rdi,raw,sizeof(raw))){ f->rax=(uint64_t)EFAULT; return false; }
        { int64_t rr=linux_stat_path(raw,f->rsi,false,0); f->rax=(uint64_t)(rr>0?-rr:rr); } return false; }
    case 6: {                              /* lstat */
        char raw[256]; if(!copy_user_string(f->rdi,raw,sizeof(raw))){ f->rax=(uint64_t)EFAULT; return false; }
        { int64_t rr=linux_stat_path(raw,f->rsi,true,0); f->rax=(uint64_t)(rr>0?-rr:rr); } return false; }
    case 262: {                            /* newfstatat(dirfd, path, buf, flags) */
        if(f->r10 & 0x1000){ int64_t rr=linux_stat_fd(f->rdi,f->rdx); f->rax=(uint64_t)(rr>0?-rr:rr); return false; }
        char raw[256]; if(!copy_user_string(f->rsi,raw,sizeof(raw))){ f->rax=(uint64_t)EFAULT; return false; }
        { int64_t rr=linux_stat_path(raw,f->rdx,(f->r10 & 0x100)!=0,0); f->rax=(uint64_t)(rr>0?-rr:rr); } return false; }
    /* Scheduler queries/settings: BlockOS has only SCHED_OTHER, so a real-time request
     * is granted as SCHED_OTHER priority 0 (kwin prints "Failed to gain real time thread
     * priority" when these return ENOSYS). */
    case 142: f->rax=0; return false;                           /* sched_setparam */
    case 144: f->rax=0; return false;                           /* sched_setscheduler */
    case 145: f->rax=0; return false;                           /* sched_getscheduler: SCHED_OTHER */
    case 143: {                                                 /* sched_getparam(pid, param*) */
        if(!paging::is_user_range(f->rsi,4,true)){ f->rax=(uint64_t)-14; return false; }
        *(int32_t*)(uintptr_t)f->rsi=0; f->rax=0; return false; }
    case 314: f->rax=0; return false;                           /* sched_setattr */
    case 315: {                                                 /* sched_getattr(pid, attr*, size, flags) */
        if(!paging::is_user_range(f->rsi,48,true)){ f->rax=(uint64_t)-14; return false; }
        uint8_t* a=(uint8_t*)(uintptr_t)f->rsi; for(int i=0;i<48;i++) a[i]=0;
        *(uint32_t*)(uintptr_t)f->rsi=48; f->rax=0; return false; }
    case 7:   n=blockos::syscall::SYS_poll; break;      /* poll(fds, nfds, timeout_ms): same layout */
    case 271: {                                         /* ppoll(fds, nfds, timespec*, sigmask, size) -> native poll */
        uint64_t tp=f->rdx;
        if(tp && paging::is_user_range(tp,16,false)){ int64_t* ts=(int64_t*)(uintptr_t)tp; f->rdx=(uint64_t)(ts[0]*1000+ts[1]/1000000); }
        else f->rdx=(uint64_t)-1;                       /* NULL timespec: wait without a limit */
        n=blockos::syscall::SYS_poll; break; }
    case 57:  n=blockos::syscall::SYS_vfork; break;  /* fork: vfork-like shared VM (see fork_like); full COW copy hits ENOMEM on large processes */
    case 32:  n=blockos::syscall::SYS_dup; break;   /* dup */
    case 33:  n=blockos::syscall::SYS_dup2; break;  /* dup2 */
    case 292: n=blockos::syscall::SYS_dup3; break;  /* dup3 */
    case 96:  n=blockos::syscall::SYS_gettimeofday; break;  /* gettimeofday */
    case 105: n=blockos::syscall::SYS_setuid; g_linux_negate=true; break;  /* setuid */
    case 106: n=blockos::syscall::SYS_setgid; g_linux_negate=true; break;  /* setgid */
    case 104: n=blockos::syscall::SYS_getgid; break;        /* getgid */
    case 108: n=blockos::syscall::SYS_getegid; break;       /* getegid */
    case 229: { /* clock_getres(clk, ts): 1 ns resolution */
        if(paging::is_user_range(f->rsi,16,true)){ int64_t* t=(int64_t*)(uintptr_t)f->rsi; t[0]=0; t[1]=1; }
        f->rax=0; return false; }
    case 92:                              /* chown(path, uid, gid) */
    case 94: {                            /* lchown(path, uid, gid) (no symlink support: same as chown) */
        f->rax=(uint64_t)linux_chown_path(f->rdi,f->rsi,f->rdx); return false; }
    case 260: {                           /* fchownat(dirfd, path, uid, gid, flags): dirfd ignored (AT_FDCWD assumed) */
        f->rax=(uint64_t)linux_chown_path(f->rsi,f->rdx,f->r10); return false; }
    case 91:                              /* fchmod(fd, mode): fds carry no mode bits here; success (dbus sets 0777 on its listening socket) */
        f->rax=0; return false;
    case 93:                              /* fchown(fd, uid, gid): fds do not track their path, so the owner is left as is */
        f->rax=0; return false;
    case 436: { /* close_range(first, last, flags): no-op success (extra inherited fds stay open) */
        f->rax=0; return false; }
    case 118:
    case 120: { /* getresuid/getresgid(r*, e*, s*): root */
        uint64_t ptrs[3]={f->rdi,f->rsi,f->rdx};
        for(int i=0;i<3;i++){ if(ptrs[i] && paging::is_user_range(ptrs[i],4,true)) *(uint32_t*)(uintptr_t)ptrs[i]=0; }
        f->rax=0; return false; }
    case 61:  n=43; break;                 /* wait4 */
    case 63:  n=96; break;                 /* uname */
    case 95:  n=110; break;                /* umask */
    case 230: f->rdi=f->rdx; f->rsi=f->r10; n=47; break; /* clock_nanosleep(clk, flags, req, rem) -> nanosleep(req, rem) */
    case 58:  n=blockos::syscall::SYS_vfork; break;  /* vfork */
    case 59:  n=48; break;                 /* execve (same argument layout) */
    case 56: {                             /* clone(flags, stack, ptid, ctid, tls): threads share the VM */
        uint64_t flags=f->rdi;
        if(!(flags&0x100) || !(flags&0x10000)){ /* CLONE_VM|CLONE_THREAD: a fork-like clone, use fork */
            if(flags&0x100){ f->rax=(uint64_t)-38; return false; }
            n=blockos::syscall::SYS_fork; break; }
        g_clone_flags=flags; g_clone_ptid=f->rdx; g_clone_ctid=f->r10;
        if(!(flags&0x80000)) f->r8=0;      /* CLONE_SETTLS not set: no TLS change */
        n=blockos::syscall::SYS_clone; break; }
    default:
        f->rax=(uint64_t)-38;              /* ENOSYS */
        return false;
    }
    if(f->rax==22){ f->rsi=0; }
    /* Linux epoll_ctl takes the event in r10; the native call reads it from r9. */
    if(f->rax==233){ f->r9=f->r10; }
    f->rax=n;
    return true;
}
extern "C" void blockos_syscall_dispatch_frame(BlockOSSyscallFrame* f){
    if(!f)return;
    progress::note();
    blockos_space_flush();
    { /* BLOCKOS-FE: first Linux syscall whose user stack window (rsp-2048..rsp+2048) contains 8 bytes of 0xfe. */
      static int fe_done=0; auto* fp_=process::current();
      if(!fe_done && fp_ && fp_->linux_abi && f->rsp>=0x10000){
          uint64_t lo_=f->rsp-2048;
          if(paging::is_user_range(lo_,4096,false)){
              for(uint64_t a_=lo_; a_+8<=lo_+4096; a_+=8){
                  if(*(volatile uint64_t*)(uintptr_t)a_==0xfefefefefefefefeULL){
                      fe_done=1; SERLOG("BLOCKOS-FE addr=%llx rsp=%llx rip=%llx nr=%llu pid=%llu\n",(unsigned long long)a_,(unsigned long long)f->rsp,(unsigned long long)f->rip,(unsigned long long)f->rax,(unsigned long long)fp_->pid);
                      break;
                  }
              }
          }
      }
    }
    { auto* lp=process::current(); if(lp && lp->linux_abi){
        { bool hnd=!linux_translate(f);
          if(hnd) return; } } }
    /* Poll hardware input only on input/wait/yield syscalls instead of every
     * write/stat/clock_gettime, avoiding costly inb(0x64)/COM1 VMEXITs per syscall. */
    /* A signal sent to the calling process itself with the default action that terminates
     * (abort() raises SIGABRT, and nothing delivers signals yet) ends the process through the
     * exit path with status 128+sig, instead of returning into abort()'s trap instruction. */
    auto* sp=process::current();
    if(sp && sp->linux_abi && (f->rax==blockos::syscall::SYS_kill || f->rax==blockos::syscall::SYS_tgkill)){
        const int64_t tgt=(f->rax==blockos::syscall::SYS_kill)?(int64_t)f->rdi:(int64_t)f->rsi;
        const int sg=(f->rax==blockos::syscall::SYS_kill)?(int)f->rsi:(int)f->rdx;
        const bool self=(tgt==(int64_t)sp->pid)||(tgt==(int64_t)sp->tid);
        static const int fatal_sigs[]={1,2,3,4,5,6,7,8,9,11,13,15,31};
        bool fatal=false;
        for(int x:fatal_sigs) if(x==sg) fatal=true;
        if(self && fatal && sg>=1 && sg<=64){
            const uint64_t h=sp->signal_handlers[sg-1];
            if(h==0){ f->rax=blockos::syscall::SYS_exit_group; f->rdi=(uint64_t)(128+sg); }
        }
    }
    switch(f->rax){
    case blockos::syscall::SYS_read:
    case blockos::syscall::SYS_readv:
    case blockos::syscall::SYS_poll:
    case blockos::syscall::SYS_ppoll:
    case blockos::syscall::SYS_epoll_wait:
    case blockos::syscall::SYS_sched_yield:
    case blockos::syscall::SYS_nanosleep:
    case blockos::syscall::SYS_ioctl:
        blockos_kernel_poll_input();
        break;
    default:
        break;
    }
    int64_t r=ENOSYS; auto* p=process::current(); auto* fs=fdtable();
    /* A space replaced by exec is freed here: this syscall runs on the new space. */
    if(p&&p->pml4_pending_free){ if(pml4_used_elsewhere(p->pml4_pending_free,p)) g_pml4_skips++; else paging::destroy_user_space(p->pml4_pending_free); p->pml4_pending_free=0; }
    switch(f->rax){
    case blockos::syscall::SYS_write:{
        { static int n_wb=0; if(n_wb<20 && ((f->rdi>=process::MAX_RUNTIME_FDS)||!fs||!fs[f->rdi].used||((fs[f->rdi].kind==process::RuntimeFd::File)&&((fs[f->rdi].flags&3u)==0)))){ n_wb++;
            SERLOG("BLOCKOS-WBAD fd=%llu n=%llu used=%d kind=%u flags=0x%llx path=%s pid=%llu\n",(unsigned long long)f->rdi,(unsigned long long)f->rdx,(f->rdi<process::MAX_RUNTIME_FDS&&fs)?(int)fs[f->rdi].used:-1,(f->rdi<process::MAX_RUNTIME_FDS&&fs)?(unsigned)fs[f->rdi].kind:99u,(unsigned long long)((f->rdi<process::MAX_RUNTIME_FDS&&fs)?fs[f->rdi].flags:0),(f->rdi<process::MAX_RUNTIME_FDS&&fs)?fs[f->rdi].path:"-",(unsigned long long)(p?p->pid:0)); } }
        /* Console: a native program's stdout/stderr goes to the serial port (persists in serial.log). */
        if((f->rdi==1||f->rdi==2) && f->rdx<=4096 && paging::is_user_range(f->rsi,(size_t)f->rdx,false)) serial::write((const void*)(uintptr_t)f->rsi,(size_t)f->rdx);
        if((f->rdi==1||f->rdi==2)&&(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used)){ r=(int64_t)f->rdx; break; } /* std fds without an fd entry: serial already took the bytes */
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(f->rdx==0){r=0;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){ { static int n_wf=0; if(n_wf++<20) SERLOG("BLOCKOS-WEFAULT buf=%llx n=%llx pte=%llx fd=%llu cur=%d\n",(unsigned long long)f->rsi,(unsigned long long)f->rdx,(unsigned long long)(p?paging::pte_of(p->pml4,f->rsi):0),(unsigned long long)f->rdi,p?1:0); } r=EFAULT;break;}
        auto& d=fs[f->rdi];
        if(d.kind==process::RuntimeFd::EventFd){
            if(f->rdx<8){r=EINVAL;break;}
            uint64_t v=*(const uint64_t*)(uintptr_t)f->rsi;
            int64_t e=fdobj::eventfd_write((int)d.object,v);
            if(e){ if(e==EAGAIN && (d.flags&FD_NONBLOCK)==0){ r=EAGAIN; break; } r=e; break; }
            r=8; break;
        }
        if(d.kind==process::RuntimeFd::Memfd){
            MemfdObj& m=memfd_objs[d.object];
            if((d.flags&3u)==0){r=EBADF;break;}
            if(d.flags&O_APPEND) d.off=m.size;
            uint64_t end=d.off+f->rdx;
            if(end>m.size && memfd_resize(m,end)!=0){r=ENOSPC;break;}
            const uint8_t* ub=(const uint8_t*)(uintptr_t)f->rsi; size_t n=(size_t)f->rdx;
            for(size_t k=0;k<n;){ uint64_t po=d.off+k; size_t chunk=PAGE-(po%PAGE); if(chunk>n-k)chunk=n-k; memcpy((uint8_t*)(uintptr_t)(m.pages[po/PAGE]+po%PAGE),ub+k,chunk); k+=chunk; }
            d.off+=n; r=(int64_t)n; break;
        }
        if(d.kind==process::RuntimeFd::Null){ r=f->rdx; }
        else if(d.kind==process::RuntimeFd::Tty){ r=blockos_tty_write((const void*)(uintptr_t)f->rsi,(size_t)f->rdx); }
        else if(d.kind==process::RuntimeFd::File){ if((d.flags&3u)==0){r=EBADF;break;} uint64_t noff=d.off; if(!vfs::write_file_at(d.path,d.off,(const uint8_t*)(uintptr_t)f->rsi,(uint32_t)f->rdx,(d.flags&O_APPEND)!=0,&noff)){ if(strstr(d.path,".lock")) SERLOG("BLOCKOS-LFILE fail\n"); r=ENOSPC;break;} fd_reload_data(fs,d); d.off=noff; r=f->rdx; if(strstr(d.path,".lock")) SERLOG("BLOCKOS-LFILE ok r=%lld off=%llu\n",(long long)r,(unsigned long long)noff); }
        else if(d.kind==process::RuntimeFd::InetSocket){int64_t n=blockos::net::send((int)d.object,(const void*)(uintptr_t)f->rsi,(size_t)f->rdx);r=n>0?n:EAGAIN;}
        else if(d.kind==process::RuntimeFd::UnixSocket){
            int si=fd_socket_index((int)f->rdi);
            if(si<0){r=ENOTCONN;break;}
            /* A blocking writer waits until the whole request (up to one buffer) fits, so
             * stdio-style callers that do not loop on short writes lose nothing. */
            const size_t cap=sizeof(unix_socks[0].rx);
            size_t want=(size_t)f->rdx<cap?(size_t)f->rdx:cap;
            int wpeer=unix_socks[si].peer;
            size_t freeb=(wpeer>=0&&wpeer<256)?cap-unix_socks[wpeer].rx_size:0;
            if(!(d.flags&FD_NONBLOCK) && wpeer>=0 && freeb<want){
                f->rax=blockos::syscall::SYS_write; f->rip-=2;
                if(p){ p->wait_sock_plus1=(((uint32_t)wpeer+1)|0x80000000u); if(preempt::block_from_syscall(f)) return; p->wait_sock_plus1=0; }
                if(preempt::yield_from_syscall(f)) return;
                f->rip+=2; r=EAGAIN; break;
            }
            size_t wn=socket_write_partial(si,(const uint8_t*)(uintptr_t)f->rsi,(size_t)f->rdx);
            if(wn==0){ r=EAGAIN; }
            else r=(int64_t)wn;
        }
        else { static int n_wk=0; if(n_wk++<20) SERLOG("BLOCKOS-WKIND fd=%llu kind=%u flags=0x%llx path=%s\n",(unsigned long long)f->rdi,(unsigned)d.kind,(unsigned long long)d.flags,d.path); r=EBADF; break; }
        break; /* write completed: do not fall through into SYS_chmod */
    }
    case blockos::syscall::SYS_chmod:{
        /* chmod(path, mode): sets the permission bits; ownership checks are not enforced yet. */
        char raw[256],path[256]; if(!copy_user_string(f->rdi,raw,sizeof(raw))){r=EFAULT;break;}
        if(!resolve_path_for_process(p,raw,path,sizeof(path))){r=ENAMETOOLONG;break;}
        if(!vfs::exists(path)){
            /* Bound AF_UNIX socket paths are not VFS nodes; accept the mode change as a no-op. */
            bool bound=false;
            for(int i=0;i<256;i++) if(unix_socks[i].used&&unix_socks[i].path[0]&&strcmp(unix_socks[i].path,path)==0){bound=true;break;}
            r=bound?0:ENOENT; break;
        }
        /* Only root or the file's owner may change its mode. */
        if(p&&p->euid!=0){ uint32_t ou=0,og=0; vfs::get_owner(path,&ou,&og); if(p->euid!=ou){r=EPERM;break;} }
        r=vfs::set_mode(path,(uint32_t)f->rsi)?0:EIO; break;
    }
    case blockos::syscall::SYS_symlink:{
        /* symlink(target, linkpath): the link itself is not followed. */
        char target[256],raw[256],link[256];
        if(!copy_user_string(f->rdi,target,sizeof(target))){r=EFAULT;break;}
        if(!copy_user_string(f->rsi,raw,sizeof(raw))){r=EFAULT;break;}
        if(!resolve_path_plain(p,raw,link,sizeof(link))){r=ENAMETOOLONG;break;}
        if(vfs::exists(link)){r=EEXIST;break;}
        r=vfs::create_symlink(target,link)?0:ENOSPC; break;
    }
    case blockos::syscall::SYS_link:{
        /* link(old, new): a regular-file copy (no hard links in this filesystem layer).
         * EEXIST when new exists, which is what the X lock file relies on. */
        char oldp[256],newp[256],oldres[256],newres[256];
        if(!copy_user_string(f->rdi,oldp,sizeof(oldp))){r=EFAULT;break;}
        if(!copy_user_string(f->rsi,newp,sizeof(newp))){r=EFAULT;break;}
        if(!resolve_path_plain(p,oldp,oldres,sizeof(oldres))){r=ENAMETOOLONG;break;}
        if(!resolve_path_plain(p,newp,newres,sizeof(newres))){r=ENAMETOOLONG;break;}
        if(!vfs::exists(oldres)){r=ENOENT;break;}
        if(vfs::exists(newres)){r=EEXIST;break;}
        if(vfs::is_directory(oldres)){r=EPERM;break;}
        uint32_t sz=0;
        const uint8_t* data=vfs::read_file(oldres,&sz);
        static const uint8_t empty_byte=0;
        if(vfs::create_file(newres,data?data:&empty_byte,sz)){ hardlink_add(oldres,newres); r=0; } else r=ENOSPC;
        { static int n_ln=0; if(n_ln++<30) SERLOG("BLOCKOS-LINK old=%s new=%s r=%lld\n",oldres,newres,(long long)r); } break;
    }
    case blockos::syscall::SYS_pread64:{
        /* pread64(fd, buf, count, offset): like read, at an explicit offset; the fd offset is not changed. */
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}
        auto& d=fs[f->rdi];
        if(d.kind!=process::RuntimeFd::File){r=ESPIPE;break;}
        if((d.flags&3u)==1u){r=EBADF;break;}
        uint64_t off=(uint64_t)f->r10; uint64_t avail=off<d.size?d.size-off:0;
        size_t n=(size_t)((uint64_t)f->rdx<avail?(uint64_t)f->rdx:avail);
        if(n) memcpy((void*)(uintptr_t)f->rsi,d.data+off,n);
        r=(int64_t)n; break;
    }
    case blockos::syscall::SYS_pwrite64:{
        /* pwrite64(fd, buf, count, offset): like write, at an explicit offset; the fd offset is not changed. */
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}
        auto& d=fs[f->rdi];
        if(d.kind!=process::RuntimeFd::File){r=ESPIPE;break;}
        if((d.flags&3u)==0){r=EBADF;break;}
        uint64_t noff=(uint64_t)f->r10;
        if(!vfs::write_file_at(d.path,(uint64_t)f->r10,(const uint8_t*)(uintptr_t)f->rsi,(uint32_t)f->rdx,false,&noff)){r=ENOSPC;break;}
        fd_reload_data(fs,d);
        r=(int64_t)f->rdx; break;
    }
    case blockos::syscall::SYS_read:{
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(f->rdx==0){r=0;break;} /* zero-length read: no buffer check (POSIX) */
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}
        auto& d=fs[f->rdi];
        if(d.kind==process::RuntimeFd::Null){r=0;break;}
        if(d.kind==process::RuntimeFd::EventFd||d.kind==process::RuntimeFd::TimerFd){
            if(f->rdx<8){r=EINVAL;break;}
            uint64_t v=0; int64_t e;
            for(;;){
                e=(d.kind==process::RuntimeFd::EventFd)
                    ? fdobj::eventfd_read((int)d.object,&v,(d.flags&FD_NONBLOCK)!=0)
                    : fdobj::timerfd_read((int)d.object,&v,(d.flags&FD_NONBLOCK)!=0);
                if(e!=-11 || (d.flags&FD_NONBLOCK)) break;
                if(fd_wait_retry(f)) return;
            }
            if(e){r=e;break;}
            memcpy((void*)(uintptr_t)f->rsi,&v,8); r=8; break;
        }
        if(d.kind==process::RuntimeFd::SignalFd){
            int64_t e;
            for(;;){
                e=fdobj::signalfd_read((int)d.object,(void*)(uintptr_t)f->rsi,(size_t)f->rdx,(d.flags&FD_NONBLOCK)!=0);
                if(e!=-11 || (d.flags&FD_NONBLOCK)) break;
                if(fd_wait_retry(f)) return;
            }
            r=e; break;
        }
        if(d.kind==process::RuntimeFd::Memfd){
            MemfdObj& m=memfd_objs[d.object];
            uint64_t left=d.off<m.size?m.size-d.off:0; size_t n=f->rdx<left?(size_t)f->rdx:(size_t)left;
            uint8_t* ub=(uint8_t*)(uintptr_t)f->rsi;
            for(size_t k=0;k<n;){ uint64_t po=d.off+k; size_t chunk=PAGE-(po%PAGE); if(chunk>n-k)chunk=n-k; memcpy(ub+k,(const uint8_t*)(uintptr_t)(m.pages[po/PAGE]+po%PAGE),chunk); k+=chunk; }
            d.off+=n; r=(int64_t)n; break;
        }
        if(d.kind==process::RuntimeFd::Random){
            fill_random_bytes((uint8_t*)(uintptr_t)f->rsi, (size_t)f->rdx);
            r=f->rdx; break;
        }
        if(d.kind==process::RuntimeFd::Tty){
            r=blockos_tty_read((void*)(uintptr_t)f->rsi,(size_t)f->rdx);
            if(r==0 && f->rdx!=0 && (d.flags&FD_NONBLOCK)) r=EAGAIN; /* O_NONBLOCK with no key pending: EAGAIN, not EOF */
            if(r==0 && f->rdx!=0 && !(d.flags&FD_NONBLOCK)){
                /* Nothing typed yet. A blocking terminal read waits for a key; reporting 0 here
                 * looks like EOF, so a shell (BusyBox ash) would exit at its first prompt.
                 * Let other tasks run first and re-run this read when this task is scheduled
                 * again; if no other task is runnable, poll the keyboard until a key arrives. */
                f->rax=blockos::syscall::SYS_read; f->rip-=2;
                if(p && preempt::yield_from_syscall(f)) return;
                f->rip+=2;
                for(;;){
                    blockos_kernel_poll_input();
                    r=blockos_tty_read((void*)(uintptr_t)f->rsi,(size_t)f->rdx);
                    if(r!=0) break;
                    /* Yield the CPU with HLT until the next keyboard IRQ (instant)
                     * or 500 Hz PIT tick (<=2 ms for VirtIO/serial/USB), avoiding
                     * 100% host-CPU VMEXIT spin loops inside VMs. */
                    progress::note_idle(); blockos_space_flush(); __asm__ volatile("sti; hlt; cli" ::: "memory");
                }
            }
        }
        else if(d.kind==process::RuntimeFd::File){uint64_t avail=d.off<d.size?d.size-d.off:0;size_t n=(size_t)((uint64_t)f->rdx<avail?(uint64_t)f->rdx:avail);if(n)memcpy((void*)(uintptr_t)f->rsi,d.data+d.off,n);d.off+=n;r=n;}
        else if(d.kind==process::RuntimeFd::UnixSocket){int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTCONN;break;}if(unix_socks[si].rx_size==0&&!unix_socks[si].closed&&unix_socks[si].peer>=0&&f->rdx>0){ /* open but empty: not EOF. A blocking fd gives up the CPU and re-runs this read later. */ if(!(d.flags&FD_NONBLOCK)){ f->rax=0; f->rip-=2; if(p){ p->wait_sock_plus1=(uint32_t)si+1; if(preempt::block_from_syscall(f)) return; p->wait_sock_plus1=0; } if(preempt::yield_from_syscall(f)) return; f->rip+=2; } r=EAGAIN;break;} r=(int64_t)socket_read_idx(si,(uint8_t*)(uintptr_t)f->rsi,(size_t)f->rdx);}
        else if(d.kind==process::RuntimeFd::InetSocket){int64_t n=blockos::net::recv((int)d.object,(void*)(uintptr_t)f->rsi,(size_t)f->rdx);r=n>0?n:EAGAIN;}
        else if(d.kind==process::RuntimeFd::Device){
            const auto* di=reinterpret_cast<const vfs::DeviceNodeInfo*>(d.data);
            if(!di || di->type!=vfs::DEVICE_INPUT){ r=ENOTTY; break; }
            size_t cap=(size_t)f->rdx/sizeof(blockos::input::Event);
            if(cap==0){ r=0; break; }
            blockos::input::Event tmp[32];
            size_t want=cap<32?cap:32;
            size_t n=blockos::input::read(tmp,want);
            if(n==0 && !(d.flags&FD_NONBLOCK)){ r=EAGAIN; break; }
            if(n) memcpy((void*)(uintptr_t)f->rsi,tmp,n*sizeof(tmp[0]));
            r=(int64_t)(n*sizeof(tmp[0]));
        }
        else r=EBADF; break;
    }
    case blockos::syscall::SYS_close:{
        { auto* csx=fdtable(); if(csx && f->rdi<process::MAX_RUNTIME_FDS && csx[f->rdi].used && strstr(csx[f->rdi].path,".lock")) SERLOG("BLOCKOS-LCLOSE fd=%llu\n",(unsigned long long)f->rdi); }
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(fs[f->rdi].owns_data && fs[f->rdi].data){
            bool shared=false;
            for(size_t i=0;i<process::MAX_RUNTIME_FDS;i++) if(i!=(size_t)f->rdi && fs[i].used && fs[i].data==fs[f->rdi].data){ shared=true; break; }
            if(!shared) allocator::free((void*)fs[f->rdi].data);
        }
        if(fs[f->rdi].kind==process::RuntimeFd::InetSocket){int ns=(int)fs[f->rdi].object; fs[f->rdi]={}; inet_release_fd(ns,p,(int)f->rdi); r=0;break;}
        if(fs[f->rdi].kind==process::RuntimeFd::UnixSocket){int si=fd_socket_index((int)f->rdi); fs[f->rdi]={}; socket_release_fd(si,p,(int)f->rdi);} else fs[f->rdi]={}; r=0; break;
    }
    case blockos::syscall::SYS_lseek:{
        if(f->rdi<process::MAX_RUNTIME_FDS && fs && fs[f->rdi].used && (fs[f->rdi].kind==process::RuntimeFd::Null||fs[f->rdi].kind==process::RuntimeFd::Random||fs[f->rdi].kind==process::RuntimeFd::Device)){
            /* Character devices and /dev/null accept seeks and report the position (Linux behaviour). */
            r=(f->rdx==0)?(int64_t)f->rsi:0; break;
        }
        if(f->rdi<process::MAX_RUNTIME_FDS && fs && fs[f->rdi].used) SERLOG("BLOCKOS-ESPIPE fd=%llu kind=%u path=%s",(unsigned long long)f->rdi,(unsigned)fs[f->rdi].kind,fs[f->rdi].path);
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||(fs[f->rdi].kind!=process::RuntimeFd::File&&fs[f->rdi].kind!=process::RuntimeFd::Memfd)){r=ESPIPE;break;}
        auto& d=fs[f->rdi]; int64_t base=(f->rdx==0?0:(f->rdx==1?(int64_t)d.off:(f->rdx==2?(int64_t)fd_size(d):0))); if(f->rdx>2){r=EINVAL;break;} int64_t n=base+(int64_t)f->rsi;if(n<0){r=EINVAL;break;} d.off=(uint64_t)n;r=n;break;
    }
    case blockos::syscall::SYS_fstat:{
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||!paging::is_user_range(f->rsi,128,true)){r=EBADF;break;} memset((void*)(uintptr_t)f->rsi,0,128); uint64_t* q=(uint64_t*)(uintptr_t)f->rsi; q[0]=1;q[1]=1;uint32_t fm=0644u; if(fs[f->rdi].path[0]) vfs::get_mode(fs[f->rdi].path,&fm); q[2]=((fs[f->rdi].kind==process::RuntimeFd::Directory)?0040000u:((fs[f->rdi].kind==process::RuntimeFd::File||fs[f->rdi].kind==process::RuntimeFd::Memfd)?0100000u:0140000u))|(fm&07777u);q[7]=fd_size(fs[f->rdi]);r=0;break;
    }
    case blockos::syscall::SYS_openat:{
        char raw[256], path[256]; if(!copy_user_string(f->rsi,raw,sizeof(raw))){r=EFAULT;break;}
        { static int n_lk=0; bool iv=strstr(raw,".lock")||strstr(raw,"ksycoca")||strstr(raw,"/usr/share/applications")||strstr(raw,"kservices")||strstr(raw,"/usr/share/mime")||strstr(raw,"kconf_update")||strstr(raw,"kdeglobals")||strstr(raw,"kwinrc")||strstr(raw,"kglobalshortcuts");
  if(n_lk<400 && iv){ n_lk++; char rp[256]; bool ex=resolve_path_for_process(p,raw,rp,sizeof(rp)) && vfs::exists(rp); SERLOG("BLOCKOS-LOCKOPEN name=%s exists=%d flags=0x%llx mode=0x%llx pid=%llu\n",raw,(int)ex,(unsigned long long)f->rdx,(unsigned long long)f->r10,(unsigned long long)(p?p->pid:0)); } }
        { /* openat with a directory fd: relative names are relative to that directory */
            int64_t dfd=(int64_t)f->rdi;
            if(raw[0]!='/' && dfd>=0 && dfd<(int64_t)process::MAX_RUNTIME_FDS && fs && fs[dfd].used && fs[dfd].kind==process::RuntimeFd::Directory){
                char comb[256]; size_t dl=strlen(fs[dfd].path); size_t rl=strlen(raw);
                if(dl+1+rl<sizeof(comb)){ memcpy(comb,fs[dfd].path,dl); comb[dl]='/'; memcpy(comb+dl+1,raw,rl+1); memcpy(raw,comb,dl+2+rl); }
            }
        }
        if(!resolve_path_for_process(p,raw,path,sizeof(path))){r=ENAMETOOLONG;break;}
        if(strcmp(path,"/devices/console")==0||strcmp(path,"/devices/console0")==0||strcmp(path,"/dev/tty")==0||strcmp(path,"/dev/tty0")==0||strcmp(path,"/dev/console")==0){ int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} fs=fdtable(); uint32_t ff=(uint32_t)f->rdx; if(f->rdx&O_CLOEXEC) ff|=FD_CLOEXEC; fs[fd]={true,process::RuntimeFd::Tty,ff,0,nullptr,0,0,{}}; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); r=fd; break; }
        if(strcmp(path,"/dev/null")==0){ int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} fs=fdtable(); uint32_t ff=(uint32_t)f->rdx; if(f->rdx&O_CLOEXEC) ff|=FD_CLOEXEC; fs[fd]={true,process::RuntimeFd::Null,ff,0,nullptr,0,0,{}}; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); r=fd; break; }
        if((strcmp(path,"/dev/urandom")==0||strcmp(path,"/dev/random")==0)){ int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} fs=fdtable(); uint32_t ff=(uint32_t)f->rdx; if(f->rdx&O_CLOEXEC) ff|=FD_CLOEXEC; fs[fd]={true,process::RuntimeFd::Random,ff,0,nullptr,0,0,{}}; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); r=fd; break; }
        if(vfs::is_directory(path)){ int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} fs=fdtable(); fs[fd]={true,process::RuntimeFd::Directory,(uint32_t)f->rdx,0,(const uint8_t*)store_directory_path(path),0,0,{}}; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); r=fd; break; }
        if(vfs::exists(path)&&!vfs::is_directory(path)){
            int acc=(int)(f->rdx&3); bool wantw=(acc==1||acc==2)||((f->rdx&O_TRUNC)!=0); bool wantr=(acc==0||acc==2);
            if(!perm_allows(p,path,wantr,wantw)){r=EACCES;break;}
        }
        shared_maps_flush_all();
        uint32_t sz=0; bool own=false; const uint8_t* data=vfs::read_file_owned(path,&sz,&own); bool exists=vfs::exists(path);
        if(exists && (f->rdx&O_CREAT) && (f->rdx&O_EXCL)){r=EEXIST;break;} /* O_CREAT|O_EXCL: must not exist (lock files) */
        if(!exists && (f->rdx&O_CREAT)){ if(!vfs::create_file(path,nullptr,0)){r=EEXIST;break;} vfs::set_owner(path,p?p->euid:0,p?p->egid:0); vfs::set_mode(path,(uint32_t)(f->r10&07777u&~0022u)); exists=true; if(own){allocator::free((void*)data);own=false;} data=vfs::read_file_owned(path,&sz,&own); }
        if(exists && !vfs::is_directory(path) && !vfs::is_device(path)){ int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} if(f->rdx&O_TRUNC){ if(!vfs::truncate_file(path,0)){fs[fd]={};r=EIO;break;} if(own){allocator::free((void*)data);own=false;} data=vfs::read_file_owned(path,&sz,&own);} uint32_t ff=(uint32_t)f->rdx; if(f->rdx&O_CLOEXEC) ff|=FD_CLOEXEC; fs=fdtable(); fs[fd]={true,process::RuntimeFd::File,ff|fd_acc_bits((uint32_t)f->rdx),0,data,sz,(f->rdx&O_APPEND)?sz:0,{}}; fs[fd].owns_data=own; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); fs[fd].path[sizeof(fs[fd].path)-1]=0; r=fd; break; }
        if(vfs::is_device(path)){int fd=alloc_fd(); if(fd<0){r=EMFILE;break;} vfs::DeviceNodeInfo di{}; if(!vfs::get_device_info(path,&di)){fs[fd]={};r=ENOENT;break;} const auto* saved=store_device_info(di); if(!saved){fs[fd]={};r=ENOMEM;break;} fs[fd]={true,process::RuntimeFd::Device,(uint32_t)f->rdx,0,(const uint8_t*)saved,di.size,0,{}}; strncpy(fs[fd].path,path,sizeof(fs[fd].path)-1); r=fd; break;}
        r=ENOENT; break;
    }
    case blockos::syscall::SYS_execve:
        if(prepare_execve(f)) return;
        /* Exists but is not a loadable image: ENOEXEC lets the shell run it as a script. */
        r=ENOENT;
        { auto* xp=process::current(); char ep[256];
          if(xp && copy_user_string(f->rdi,ep,sizeof(ep))){
            char ab[256]; const char* pth=ep;
            if(ep[0]!='/'){ pth = resolve_path_for_process(xp,ep,ab,sizeof(ab)) ? ab : nullptr; }
            uint32_t esz=0; if(pth && vfs::read_file(pth,&esz) && esz) r=-8; /* ENOEXEC */
          } }
        break;
    case blockos::syscall::SYS_getcwd:{
        char* out=(char*)(uintptr_t)f->rdi; size_t cap=(size_t)f->rsi; const char* c=process::cwd(p); size_t n=strlen(c); if(!cap||n+1>cap||!paging::is_user_range(f->rdi,n+1,true)){r=EINVAL;break;} memcpy(out,c,n+1); r=(int64_t)(n+1); break; }
    case blockos::syscall::SYS_chdir:{
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;} char abs[256]; if(!resolve_path_for_process(p,path,abs,sizeof(abs))){r=ENOTDIR;break;}
        /* "dir/" must name the same directory as "dir" (pacman passes a trailing slash). */
        { size_t al=strlen(abs); while(al>1 && abs[al-1]=='/') abs[--al]=0; }
        if(!vfs::is_directory(abs)){r=ENOTDIR;break;} process::set_cwd(p,abs); r=0; break; }
    case 200: { /* internal fchdir(fd): change to the directory an open Directory fd refers to */
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::Directory){r=ENOTDIR;break;}
        if(!process::set_cwd(p,(const char*)fs[f->rdi].data)){r=ENOTDIR;break;}
        r=0; break; }
    case blockos::syscall::SYS_mkdir:{
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;} char abs[256]; if(!resolve_path_for_process(p,path,abs,sizeof(abs))){r=ENAMETOOLONG;break;} if(vfs::create_directory(abs)){ vfs::set_owner(abs,p?p->euid:0,p?p->egid:0); r=0; } else r=-EEXIST; break; }
    case blockos::syscall::SYS_unlink:{
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;} char abs[256]; if(!resolve_path_for_process(p,path,abs,sizeof(abs))){r=ENAMETOOLONG;break;} if(vfs::remove_file(abs)){ hardlink_remove_path(abs); r=0; } else r=ENOENT; break; }
    case blockos::syscall::SYS_rename:{
        char a[256],b[256],aa[256],bb[256]; if(!copy_user_string(f->rdi,a,sizeof(a))||!copy_user_string(f->rsi,b,sizeof(b))){r=EFAULT;break;} if(!resolve_path_for_process(p,a,aa,sizeof(aa))||!resolve_path_for_process(p,b,bb,sizeof(bb))){r=ENAMETOOLONG;break;} r=vfs::rename_path(aa,bb)?0:ENOENT; break; }
    case blockos::syscall::SYS_getdents64:{
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::Directory){r=ENOTDIR;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}
        auto& d=fs[f->rdi]; const char* dir=(const char*)(uintptr_t)d.data; size_t count=vfs::directory_entry_count(dir); size_t idx=(size_t)d.off; size_t used=0;
        while(idx<count){ const char* nm=vfs::directory_entry_name(dir,idx); if(!nm) break; size_t nl=strlen(nm); size_t reclen=(24+nl+1+7)&~(size_t)7; if(used+reclen>(size_t)f->rdx) break; uint8_t* out=(uint8_t*)(uintptr_t)(f->rsi+used); memset(out,0,reclen); uint64_t ino=idx+2; memcpy(out,&ino,8); int64_t off=(int64_t)(idx+1); memcpy(out+8,&off,8); uint16_t rr=(uint16_t)reclen; memcpy(out+16,&rr,2); char child[256]; size_t dl=strlen(dir); if(dl==1 && dir[0]=='/') snprintf(child,sizeof(child),"/%s",nm); else snprintf(child,sizeof(child),"%s/%s",dir,nm); out[18]=vfs::is_directory(child)?4:8; memcpy(out+19,nm,nl+1); used+=reclen; ++idx; } d.off=idx; r=(int64_t)used; break; }
    case blockos::syscall::SYS_mmap:
    r=do_mmap(f->rdi,f->rsi,f->rdx,f->r10,f->r8,f->r9);
    if((r==EINVAL||r==ENOMEM) && p) audit::log(audit::Event::MmapRefused, p->pid, f->rdi, f->rsi);
        break;
    case blockos::syscall::SYS_memfd_create:{
        char name[64]; if(!copy_user_string(f->rdi,name,sizeof(name))){r=EFAULT;break;}
        int oi=-1; for(int i=0;i<16;i++) if(!memfd_objs[i].used){ memfd_objs[i]={}; memfd_objs[i].used=true; oi=i; break; }
        if(oi<0){r=ENOMEM;break;}
        int fd=alloc_fd(); if(fd<0){memfd_objs[oi]={};r=EMFILE;break;}
        fs=fdtable(); fs[fd]={true,process::RuntimeFd::Memfd,(uint32_t)((f->rsi&1)?FD_CLOEXEC:0),(uint32_t)oi,nullptr,0,0};
        r=fd; break;}
    case blockos::syscall::SYS_munmap:{if(!p||!f->rsi||f->rsi>0xFFFFFFFFFFFFF000ULL){ audit::log(audit::Event::MunmapRefused, p?p->pid:0, f->rdi, f->rsi); r=EINVAL; break; } /* len rounding would wrap to 0 */
        uint64_t len=(f->rsi+PAGE-1)&~(PAGE-1),addr=f->rdi&~(PAGE-1);
        /* The whole range must lie inside the user half: addr < 2^47 and len <= 2^47-addr (no wrap). */
        if(addr>=0x0000800000000000ULL||len>0x0000800000000000ULL-addr){ audit::log(audit::Event::MunmapRefused, p->pid, f->rdi, f->rsi); r=EINVAL; break; }
        shared_maps_unmap_range(p->pml4,addr,len);
        for(uint64_t va=addr;va<addr+len;va+=PAGE)paging::unmap_free(p->pml4,va,(uint16_t)p->pid);r=0;break;}
    case blockos::syscall::SYS_mprotect:{{static int n_mp=0; if(n_mp++<400) SERLOG("BLOCKOS-MPROT addr=%llx len=%llx prot=%llx\n",(unsigned long long)f->rdi,(unsigned long long)f->rsi,(unsigned long long)f->rdx);} if(!p||!f->rsi){r=EINVAL;break;}uint64_t len=(f->rsi+PAGE-1)&~(PAGE-1);uint64_t pf=4;if(f->rdx&2)pf|=2;if(!(f->rdx&4))pf|=1ULL<<63;paging::g_alloc_owner=(uint16_t)p->pid; r=(paging::map_user_missing(p->pml4,f->rdi&~(PAGE-1),(size_t)len,4|2) && paging::protect_user_range(p->pml4,f->rdi&~(PAGE-1),(size_t)len,pf))?0:ENOMEM; paging::g_alloc_owner=0; break;}
    case blockos::syscall::SYS_brk:{if(!p){r=ENOMEM;break;}uint64_t want=f->rdi;if(!want){r=vm_of(p)->brk_current;break;}/* Linux brk semantics: on failure return the CURRENT break (never an errno; glibc treats small values as addresses). */
    if(want<vm_of(p)->brk_base||want>0x0000000300000000ULL){r=(int64_t)vm_of(p)->brk_current;break;}uint64_t old=(vm_of(p)->brk_current+PAGE-1)&~(PAGE-1),nw=(want+PAGE-1)&~(PAGE-1);/* Pages up to brk_mapped are still mapped (brk never unmaps on shrink): map only the new tail, never remap live pages. */uint64_t from=old>vm_of(p)->brk_mapped?old:vm_of(p)->brk_mapped;bool bok=true; if(nw>from){ g_frame_tag=2; paging::g_alloc_owner=(uint16_t)p->pid; bok=paging::map_user_range(p->pml4,from,(size_t)(nw-from),6|(1ULL<<63)); paging::g_alloc_owner=0; g_frame_tag=0; } if(!bok){r=(int64_t)vm_of(p)->brk_current;break;}if(nw>vm_of(p)->brk_mapped)vm_of(p)->brk_mapped=nw;vm_of(p)->brk_current=want;r=want;break;}
    case blockos::syscall::SYS_getuid:r=p?(int64_t)p->uid:0;break;
    case blockos::syscall::SYS_geteuid:r=p?(int64_t)p->euid:0;break;
    case blockos::syscall::SYS_getgid:r=p?(int64_t)p->gid:0;break;
    case blockos::syscall::SYS_getegid:r=p?(int64_t)p->egid:0;break;
    case blockos::syscall::SYS_setuid:{ if(!p){r=EPERM;break;} uint32_t v=(uint32_t)f->rdi; if(p->euid==0){p->uid=p->euid=v;} else if(v==p->uid){p->euid=v;} else {r=EPERM;break;} r=0; break; }
    case blockos::syscall::SYS_seteuid:{ if(!p){r=EPERM;break;} uint32_t v=(uint32_t)f->rdi; if(p->euid==0||v==p->uid||v==p->euid){p->euid=v;} else {r=EPERM;break;} r=0; break; }
    case blockos::syscall::SYS_setgid:{ if(!p){r=EPERM;break;} uint32_t v=(uint32_t)f->rdi; if(p->euid==0){p->gid=p->egid=v;} else if(v==p->gid){p->egid=v;} else {r=EPERM;break;} r=0; break; }
    case blockos::syscall::SYS_setegid:{ if(!p){r=EPERM;break;} uint32_t v=(uint32_t)f->rdi; if(p->euid==0||v==p->gid||v==p->egid){p->egid=v;} else {r=EPERM;break;} r=0; break; }
    case blockos::syscall::SYS_setgroups:
    case blockos::syscall::SYS_capget:
    case blockos::syscall::SYS_capset:r=0;break;
    case blockos::syscall::SYS_getpid:r=p?p->pid:-1;break;
    case blockos::syscall::SYS_getppid:r=p?(int64_t)p->parent_pid:0;break;
    case blockos::syscall::SYS_gettid:r=p?(int64_t)p->tid:-1;break;
    case blockos::syscall::SYS_set_tid_address: if(!p||!paging::is_user_range(f->rdi,4,true)){r=EFAULT;break;}p->clear_tid=f->rdi;r=(int64_t)p->tid;break;
    case blockos::syscall::SYS_arch_prctl:{if(!p) {r=EINVAL;break;} if(f->rdi==ARCH_SET_FS){if(f->rsi>0x00007ffffffff000ULL){r=EINVAL;break;}p->fs_base=f->rsi; tls::write_fs_base(f->rsi); r=0;}else if(f->rdi==ARCH_GET_FS){if(!paging::is_user_range(f->rsi,8,true)){r=EFAULT;break;}*(uint64_t*)(uintptr_t)f->rsi=p->fs_base;r=0;}else r=EINVAL;break;}
    case blockos::syscall::SYS_nanosleep:{
        if(!paging::is_user_range(f->rdi,16,false)){r=EFAULT;break;}
        const int64_t sec=*(const int64_t*)(uintptr_t)f->rdi; const int64_t nsec=*(const int64_t*)(uintptr_t)(f->rdi+8);
        if(sec<0||nsec<0||nsec>=1000000000){r=EINVAL;break;}
        uint64_t deadline=timer_uptime_ms()+(uint64_t)sec*1000ull+(uint64_t)(nsec/1000000);
        r=0;
        if(preempt::block_until_from_syscall(f,deadline)) return;
        /* Nothing else is runnable: idle here until the deadline instead of returning early. */
        while(timer_uptime_ms()<deadline){ progress::note_idle(); blockos_space_flush(); __asm__ volatile("sti; hlt; cli" ::: "memory"); }
        break;
    }
    case blockos::syscall::SYS_clone:{
        if(!p){r=EINVAL;break;}uint64_t child_sp=f->rsi; if(child_sp && (child_sp&0xF))child_sp-=8; if(!child_sp||!paging::is_user_range(child_sp-8,8,true)){r=EFAULT;break;}
        process::Process* child=nullptr;for(size_t i=0;i<process::slot_count();i++){auto* x=process::slot_at(i);if(x&&x->state==process::State::EMPTY){child=x;break;}}
        if(!child){r=ENOMEM;break;}memset(child,0,sizeof(*child)); child->pid=child->tid=process::count()+1000; while(process::get(child->pid))child->pid++; child->pml4=p->pml4; p->pml4_owned=false; child->pml4_owned=false; child->fd_owner=p->fd_owner?p->fd_owner:p; child->parent_pid=p->tid; child->is_thread=true; child->fs_base=f->r8?f->r8:p->fs_base; child->entry=p->entry; child->stack=child_sp; child->saved_frame=*reinterpret_cast<TrapFrame*>(f); child->saved_frame.rax=0; child->saved_frame.rdi=f->rdx; child->saved_frame.rsp=child_sp; child->state=process::State::READY; child->frame_valid=true;
        child->linux_abi=p->linux_abi; child->has_interp=p->has_interp; child->real_entry=p->real_entry;
        memcpy(child->name,p->name,sizeof(child->name)); memcpy(child->cwd,p->cwd,sizeof(child->cwd));
        child->uid=p->uid; child->euid=p->euid; child->gid=p->gid; child->egid=p->egid; child->pgid=p->pgid; child->sid=p->sid;
        child->signal_mask=p->signal_mask; memcpy(child->signal_handlers,p->signal_handlers,sizeof(child->signal_handlers)); memcpy(child->signal_flags,p->signal_flags,sizeof(child->signal_flags));
        if(g_clone_flags&0x200000) child->clear_tid=g_clone_ctid;          /* CLONE_CHILD_CLEARTID */
        if((g_clone_flags&0x100000) && g_clone_ptid && paging::is_user_range(g_clone_ptid,4,true)) *(uint32_t*)(uintptr_t)g_clone_ptid=(uint32_t)child->tid; /* CLONE_PARENT_SETTID */
        if((g_clone_flags&0x1000000) && g_clone_ctid && paging::is_user_range(g_clone_ctid,4,true)) *(uint32_t*)(uintptr_t)g_clone_ctid=(uint32_t)child->tid; /* CLONE_CHILD_SETTID */
        r=(int64_t)child->tid; break;
    }
    case blockos::syscall::SYS_sched_yield:{r=0;f->rax=0;if(preempt::yield_from_syscall(f))return;break;}
    case blockos::syscall::SYS_futex:{
        /* op: 0 WAIT, 1 WAKE, 9 WAIT_BITSET, 10 WAKE_BITSET (PRIVATE/CLOCK flags are masked off by op&0x7f).
         * Time base: clock_gettime reports timer_uptime_ms() for every clock, so absolute timeouts are compared to it. */
        uint64_t uaddr=f->rdi;uint32_t op=(uint32_t)f->rsi&0x7f;uint32_t val=(uint32_t)f->rdx;
        const bool is_wait=(op==FUTEX_WAIT||op==9), is_wake=(op==FUTEX_WAKE||op==10);
        const bool is_requeue=(op==3||op==4);
        if(!is_wait&&!is_wake&&!is_requeue){ r=ENOSYS; break; }
        if(is_requeue){
            /* REQUEUE(uaddr, val=wake, val2=r10, uaddr2=r8); CMP_REQUEUE also needs *uaddr == val3 (r9). */
            const uint64_t uaddr2=f->r8; const uint32_t val3=(uint32_t)f->r9; const uint32_t requeue_n=(uint32_t)f->r10;
            if(!paging::is_user_range(uaddr,4,true)||!paging::is_user_range(uaddr2,4,true)){ r=EFAULT; break; }
            if(op==4 && *(const uint32_t*)(uintptr_t)uaddr!=val3){ r=EAGAIN; break; }
            r=(int64_t)requeue_futex(uaddr,uaddr2,val,requeue_n);
            break;
        }
        if(!paging::is_user_range(uaddr,4,is_wait)){ r=EFAULT;break;}
        if(is_wake){ wake_futex(uaddr,val?val:0xffffffffu); r=0; break; }
        /* The futex word must still hold the expected value, otherwise the wake already happened. */
        if(*(const uint32_t*)(uintptr_t)uaddr!=val){ r=EAGAIN; break; }
        uint64_t deadline=~0ull>>1; /* no timeout */
        if(f->r10){
            if(!paging::is_user_range(f->r10,16,false)){ r=EFAULT; break; }
            const int64_t tsec=*(const int64_t*)(uintptr_t)f->r10; const int64_t tnsec=*(const int64_t*)(uintptr_t)(f->r10+8);
            const uint64_t ms=(uint64_t)(tsec<0?0:tsec)*1000ull+(uint64_t)(tnsec<0?0:tnsec/1000000);
            deadline = (op==9) ? ms : timer_uptime_ms()+ms; /* WAIT_BITSET timeouts are absolute */
        }
        /* Entries are only cleared by a wake. A timed-out wait is never woken, so its entry would stay
         * forever and the 128-slot table would fill up (then futex returns ENOMEM and glibc aborts).
         * A task waits on one futex at a time, so any entry of this task is stale now. Entries of
         * tasks that are no longer blocked (timed out, or gone) are stale too. */
        for(auto& w:futex_waiters){
            if(!w.used) continue;
            process::Process* wp=process::get(w.pid);
            if(w.pid==p->pid || !wp || wp->state!=process::State::BLOCKED) w.used=false;
        }
        int slot=-1; for(int i=0;i<(int)(sizeof(futex_waiters)/sizeof(futex_waiters[0]));i++) if(!futex_waiters[i].used){ slot=i; break; }
        if(slot<0){ r=ENOMEM; break; }
        futex_waiters[slot]={true,uaddr,p->pid};
        r=0;
        /* The resumed task returns through this frame, so rax must already hold the result (0). A task
         * whose timeout expires is resumed by the scheduler without a wake, and would otherwise see the
         * stale syscall number in rax, which glibc reports as an unexpected futex error. */
        f->rax=0;
        if(preempt::block_until_from_syscall(f,deadline)) return;
        futex_waiters[slot].used=false;
        break;
    }
    case blockos::syscall::SYS_netping:{ r=(int64_t)net_ping_syscall((uint32_t)f->rdi); break; }
    case blockos::syscall::SYS_wincall:{ r=(int64_t)pe_loader::win_call(f->rdi,f->rsi,f->rdx,f->r10,f->r8,f->r9); break; }
    case blockos::syscall::SYS_exit:
    case blockos::syscall::SYS_exit_group:{ 
        SERLOG("BLOCKOS-EXIT pid=%llu code=%llu nr=%llu name=%s",(unsigned long long)(p?p->pid:0),(unsigned long long)f->rdi,(unsigned long long)f->rax,p?p->name:"-");
        if(paging::is_user_range(f->rsp,512,false)){
            for(int i_=0;i_<64;i_++){
                uint64_t v_=*(const uint64_t*)(uintptr_t)(f->rsp+(uint64_t)i_*8);
                if(v_>=0x300000000ULL && v_<0x320000000ULL) SERLOG("BLOCKOS-EXITRET %d %llx",i_,(unsigned long long)v_);
            }
        }
        release_process_fds(p);
        if(p&&p->vfork_child){ if(auto* parent=process::get(p->vfork_parent_pid)){ if(parent->state==process::State::BLOCKED) parent->state=process::State::READY; } p->vfork_child=false; p->vfork_parent_pid=0; }
        if(p && f->rax==blockos::syscall::SYS_exit_group && !p->is_thread){ /* the whole thread group ends */
            for(size_t i=0;i<process::slot_count();i++){ auto* x=process::slot_at(i);
                if(x && x!=p && x->pml4==p->pml4 && x->state!=process::State::EMPTY && x->state!=process::State::TERMINATED){
                    x->exit_code=f->rdi; x->state=process::State::TERMINATED; if(x->clear_tid&&paging::is_user_range(x->clear_tid,4,true)){*(uint32_t*)(uintptr_t)x->clear_tid=0;wake_futex(x->clear_tid,1);} } } }
        if(p){p->exit_code=f->rdi; if(p->parent_pid && !p->is_thread) fdobj::signal_raise(p->parent_pid, 17 /* SIGCHLD */); if(auto* parent=(p->is_thread?nullptr:process::get(p->parent_pid))){ if(parent->state==process::State::BLOCKED && (parent->wait_target_pid==0 || parent->wait_target_pid==p->pid)){ parent->saved_frame.rax=p->pid; if(parent->wait_status_ptr && parent->pml4){ /* the parent's stack lives in the parent's tables; fork gave us private copies, so write through the parent's pml4 */ uint64_t my_cr3=paging::read_cr3(); paging::switch_pml4(parent->pml4); if(paging::is_user_range(parent->wait_status_ptr,4,true)) *reinterpret_cast<int*>(static_cast<uintptr_t>(parent->wait_status_ptr))=(int)(p->exit_code<<8); paging::switch_pml4(my_cr3); } parent->wait_target_pid=0; parent->wait_status_ptr=0; parent->state=process::State::READY; } }if(p->clear_tid&&paging::is_user_range(p->clear_tid,4,true)){*(uint32_t*)(uintptr_t)p->clear_tid=0;wake_futex(p->clear_tid,1);}p->state=process::State::TERMINATED;}
        if(preempt::on_exit(f))return; f->rax=0;f->rip=(uint64_t)(uintptr_t)&blockos_user_return;f->cs=0x08;f->ss=0x10;f->rsp=blockos_user_saved_rsp;f->rflags|=0x200;return;
    }
    case blockos::syscall::SYS_blockos_disk:{
        /* rdi=op rsi=disk rdx=lba r10=count r8=buf
         * disk: 0 = boot disk, 1 = data disk, 2 = fs disk (ATA PIO first, then AHCI/NVMe fallback)
         * op: 0 count present disks, 1 sector count of disk, 2 read, 3 write, 4 flush
         * Writes to the boot disk (0) are always refused. */
        constexpr int64_t ENODEV_=-19;
        AtaPio* d=nullptr;
        if(f->rsi==0) d=&ata_boot_disk();
        else if(f->rsi==1) d=&ata_data_disk();
        else if(f->rsi==2) d=&ata_fs_disk();
        const uint64_t op=f->rdi;

        ahci::PortInfo ahci_ports[32]{};
        size_t ahci_disk_count=0;
        uint8_t ahci_disk_ports[32]{};
        if(ahci::available()){
            size_t np=ahci::ports(ahci_ports,32);
            for(size_t i=0;i<np;++i){
                if(ahci_ports[i].disk) ahci_disk_ports[ahci_disk_count++]=ahci_ports[i].port;
            }
        }
        uint64_t nvme_blocks=0; uint32_t nvme_bs=512;
        bool has_nvme = nvme::available() && nvme::identify_namespace(1, nvme_blocks, nvme_bs) && nvme_blocks>0;

        if(op==0){
            int n=0;
            if(ata_boot_disk().present())n++;
            if(ata_data_disk().present())n++;
            if(ata_fs_disk().present())n++;
            if(n==0){
                n=(int)ahci_disk_count + (has_nvme ? 1 : 0);
            }
            r=n; break;
        }
        if(d && d->present()){
            if(op==1){ r=(int64_t)d->sector_count(); break; }
            if(op==4){ r=d->flush()?0:EIO; break; }
            if(op!=2 && op!=3){r=EINVAL;break;}
            if(op==3 && f->rsi==0){r=EPERM;break;}
            const uint64_t count=f->r10;
            if(count==0 || count>255){r=EINVAL;break;}
            if(f->rdx + count > (uint64_t)d->sector_count()){r=EINVAL;break;}
            const size_t bytes=(size_t)count*512;
            if(!paging::is_user_range(f->r8,bytes,op==2)){r=EFAULT;break;}
            const bool ok = (op==2)
                ? d->read_sectors((uint32_t)f->rdx,(uint8_t)count,(void*)(uintptr_t)f->r8)
                : d->write_sectors((uint32_t)f->rdx,(uint8_t)count,(const void*)(uintptr_t)f->r8);
            r = ok ? 0 : EIO;
            break;
        }
        // Fallback to AHCI ports [0..ahci_disk_count-1], then NVMe namespace 1
        if(f->rsi < ahci_disk_count){
            uint8_t port = ahci_disk_ports[f->rsi];
            if(op==1){ r=131072; break; } // fallback reported sectors when IDENTIFY isn't cached
            if(op==4){ r=0; break; }
            if(op!=2 && op!=3){r=EINVAL;break;}
            if(op==3 && f->rsi==0){r=EPERM;break;}
            const uint64_t count=f->r10;
            if(count==0 || count>255){r=EINVAL;break;}
            const size_t bytes=(size_t)count*512;
            if(!paging::is_user_range(f->r8,bytes,op==2)){r=EFAULT;break;}
            const bool ok = (op==2)
                ? ahci::read(port, f->rdx, (uint16_t)count, (void*)(uintptr_t)f->r8)
                : ahci::write(port, f->rdx, (uint16_t)count, (const void*)(uintptr_t)f->r8);
            r = ok ? 0 : EIO;
            break;
        }
        if(has_nvme && f->rsi == ahci_disk_count){
            if(op==1){ r=(int64_t)nvme_blocks; break; }
            if(op==4){ r=0; break; }
            if(op!=2 && op!=3){r=EINVAL;break;}
            if(op==3 && f->rsi==0){r=EPERM;break;}
            const uint64_t count=f->r10;
            if(count==0 || count>255 || f->rdx + count > nvme_blocks){r=EINVAL;break;}
            const size_t bytes=(size_t)count*nvme_bs;
            if(!paging::is_user_range(f->r8,bytes,op==2)){r=EFAULT;break;}
            const bool ok = (op==2)
                ? nvme::read(1, f->rdx, (uint16_t)count, (void*)(uintptr_t)f->r8, nvme_bs)
                : nvme::write(1, f->rdx, (uint16_t)count, (const void*)(uintptr_t)f->r8, nvme_bs);
            r = ok ? 0 : EIO;
            break;
        }
        r=ENODEV_;
        break;
    }
    case blockos::syscall::SYS_blockos_reboot:{
        /* Pulse the reset line through the keyboard controller (port 0x64, cmd 0xFE). */
        __asm__ volatile("outb %0, %1" :: "a"((uint8_t)0xFE), "Nd"((uint16_t)0x64));
        for(;;) __asm__ volatile("hlt");
    }
    case blockos::syscall::SYS_getrandom:{
        if(!paging::is_user_range(f->rdi,(size_t)f->rsi,true)){r=EFAULT;break;}
        fill_random_bytes((uint8_t*)(uintptr_t)f->rdi, (size_t)f->rsi);
        r=(int64_t)f->rsi; break; }
    case blockos::syscall::SYS_pipe2:{
        if(!paging::is_user_range(f->rdi,8,true)){r=EFAULT;break;} int sfds[2]; int sa=socket_obj_alloc(), sb=socket_obj_alloc(); if(sa<0||sb<0){if(sa>=0)socket_free(sa);if(sb>=0)socket_free(sb);r=ENOMEM;break;} unix_socks[sa].peer=sb;unix_socks[sb].peer=sa; int a=alloc_fd(),b=alloc_fd(); if(a<0||b<0){if(a>=0)fs[a]={};if(b>=0)fs[b]={};socket_free(sa);socket_free(sb);r=EMFILE;break;} uint32_t pf=(f->rsi&(O_CLOEXEC))?FD_CLOEXEC:0; if(f->rsi&O_NONBLOCK)pf|=FD_NONBLOCK; fs=fdtable();fs[a]={true,process::RuntimeFd::UnixSocket,pf|FD_PIPE_READ,(uint32_t)(sa+1),nullptr,0,0,{}};fs[b]={true,process::RuntimeFd::UnixSocket,pf|FD_PIPE_WRITE,(uint32_t)(sb+1),nullptr,0,0,{}};sfds[0]=a;sfds[1]=b;memcpy((void*)(uintptr_t)f->rdi,sfds,8);r=0;break; }
    case blockos::syscall::SYS_readv:{
        struct IOV{void* base;size_t len;};
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(f->rdx>1024){r=EINVAL;break;}
        if(f->rdx==0){r=0;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx*sizeof(IOV),false)){r=EFAULT;break;}
        auto& d=fs[f->rdi];
        const IOV* v=(const IOV*)(uintptr_t)f->rsi;
        int64_t total=0;
        for(size_t i=0;i<(size_t)f->rdx;i++){
            if(v[i].len==0) continue;
            if(!v[i].base||!paging::is_user_range((uint64_t)(uintptr_t)v[i].base,v[i].len,true)){r=total?total:EFAULT;break;}
            int64_t n=EBADF;
            if(d.kind==process::RuntimeFd::Null){ n=0; }
            else if(d.kind==process::RuntimeFd::Random){ fill_random_bytes((uint8_t*)v[i].base,v[i].len); n=(int64_t)v[i].len; }
            else if(d.kind==process::RuntimeFd::Tty){ n=blockos_tty_read(v[i].base,v[i].len); }
            else if(d.kind==process::RuntimeFd::File){
                uint64_t avail=d.off<d.size?d.size-d.off:0;
                size_t k=(size_t)((uint64_t)v[i].len<avail?(uint64_t)v[i].len:avail);
                if(k) memcpy(v[i].base,d.data+d.off,k);
                d.off+=k; n=(int64_t)k;
            }
            else if(d.kind==process::RuntimeFd::Memfd){
                MemfdObj& m=memfd_objs[d.object];
                uint64_t left=d.off<m.size?m.size-d.off:0;
                size_t k=v[i].len<left?v[i].len:(size_t)left;
                uint8_t* ub=(uint8_t*)v[i].base;
                for(size_t off=0;off<k;){ uint64_t po=d.off+off; size_t chunk=PAGE-(po%PAGE); if(chunk>k-off)chunk=k-off; memcpy(ub+off,(const uint8_t*)(uintptr_t)(m.pages[po/PAGE]+po%PAGE),chunk); off+=chunk; }
                d.off+=k; n=(int64_t)k;
            }
            else if(d.kind==process::RuntimeFd::UnixSocket){
                int si=fd_socket_index((int)f->rdi);
                if(si<0){ n=ENOTCONN; }
                else if(unix_socks[si].rx_size==0&&!unix_socks[si].closed&&unix_socks[si].peer>=0){ n=EAGAIN; }
                else { n=(int64_t)socket_read_idx(si,(uint8_t*)v[i].base,v[i].len); }
            }
            else if(d.kind==process::RuntimeFd::InetSocket){
                int64_t got=blockos::net::recv((int)d.object,v[i].base,v[i].len);
                n=got>0?got:EAGAIN;
            }
            if(n<0){ if(total==0) r=n; break; }
            total+=n;
            if((size_t)n<v[i].len) break;
        }
        if(r==ENOSYS) r=total;
        break;
    }
    case blockos::syscall::SYS_writev:{
        struct IOV{const void* base;size_t len;};
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(f->rdx>1024){r=EINVAL;break;}
        if(f->rdx==0){r=0;break;}
        if(!paging::is_user_range(f->rsi,(size_t)f->rdx*sizeof(IOV),false)){r=EFAULT;break;}
        if(f->rdi==1||f->rdi==2){ /* console: stdout/stderr go to the serial log, as in write */
            const IOV* iv=(const IOV*)(uintptr_t)f->rsi;
            for(size_t k=0;k<f->rdx;k++) if(iv[k].len && iv[k].len<=4096 && paging::is_user_range((uint64_t)(uintptr_t)iv[k].base,iv[k].len,false)) serial::write(iv[k].base,iv[k].len);
        }
        auto& d=fs[f->rdi];
        const IOV* v=(const IOV*)(uintptr_t)f->rsi;
        int64_t total=0;
        for(size_t i=0;i<(size_t)f->rdx;i++){
            if(v[i].len==0) continue;
            if(!v[i].base||!paging::is_user_range((uint64_t)(uintptr_t)v[i].base,v[i].len,false)){r=total?total:EFAULT;break;}
            int64_t n=EBADF;
            if(d.kind==process::RuntimeFd::Null){ n=(int64_t)v[i].len; }
            else if(d.kind==process::RuntimeFd::Tty){ n=blockos_tty_write(v[i].base,v[i].len); }
            else if(d.kind==process::RuntimeFd::File){
                if((d.flags&3u)==0){ n=EBADF; }
                else {
                    uint64_t noff=d.off;
                    if(!vfs::write_file_at(d.path,d.off,(const uint8_t*)v[i].base,(uint32_t)v[i].len,(d.flags&O_APPEND)!=0,&noff)){ n=ENOSPC; }
                    else { fd_reload_data(fs,d); d.off=noff; n=(int64_t)v[i].len; }
                }
            }
            else if(d.kind==process::RuntimeFd::Memfd){
                MemfdObj& m=memfd_objs[d.object];
                if((d.flags&3u)==0){ n=EBADF; }
                else {
                    if(d.flags&O_APPEND) d.off=m.size;
                    uint64_t end=d.off+v[i].len;
                    if(end>m.size && memfd_resize(m,end)!=0){ n=ENOSPC; }
                    else {
                        const uint8_t* ub=(const uint8_t*)v[i].base;
                        for(size_t off=0;off<v[i].len;){ uint64_t po=d.off+off; size_t chunk=PAGE-(po%PAGE); if(chunk>v[i].len-off)chunk=v[i].len-off; memcpy((uint8_t*)(uintptr_t)(m.pages[po/PAGE]+po%PAGE),ub+off,chunk); off+=chunk; }
                        d.off+=v[i].len; n=(int64_t)v[i].len;
                    }
                }
            }
            else if(d.kind==process::RuntimeFd::UnixSocket){
                int si=fd_socket_index((int)f->rdi);
                if(si<0){ n=ENOTCONN; }
                else {
                    size_t wn=socket_write_partial(si,(const uint8_t*)v[i].base,v[i].len);
                    n=wn>0?(int64_t)wn:EAGAIN;
                }
            }
            else if(d.kind==process::RuntimeFd::InetSocket){
                int64_t sent=blockos::net::send((int)d.object,v[i].base,v[i].len);
                n=sent>0?sent:EAGAIN;
            }
            if(n<0){ if(total==0) r=n; break; }
            total+=n;
            if((size_t)n<v[i].len) break;
        }
        if(r==ENOSYS) r=total;
        break;
    }
    case blockos::syscall::SYS_ioctl:{
        /* Only tty termios GET/SET are implemented; other requests stay no-ops. */
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(fs[f->rdi].kind==process::RuntimeFd::Device && fs[f->rdi].data){
            const auto* di=reinterpret_cast<const vfs::DeviceNodeInfo*>(fs[f->rdi].data);
            if(di->type==vfs::DEVICE_GPU){ r=drm_ioctl(di,f->rsi,f->rdx); break; }
        }
        if(f->rsi==0x424F5303ULL||f->rsi==0x424F5304ULL){
            /* termios GET/SET only work on a terminal; elsewhere it is ENOTTY (not a silent success). */
            if(fs[f->rdi].kind!=process::RuntimeFd::Tty){r=ENOTTY;break;}
            const bool get = (f->rsi==0x424F5303ULL);
            if(!paging::is_user_range(f->rdx,48,get)){r=EFAULT;break;}
            r=blockos_tty_ioctl(f->rsi,(void*)(uintptr_t)f->rdx);
            break;
        }
        r=0;break;
    }
    case blockos::syscall::SYS_rt_sigaction:{
        if(!p || f->rdi==0 || f->rdi>64 || f->r10!=8){r=EINVAL;break;}
        const uint64_t idx=f->rdi-1;
        struct SigAction { uint64_t handler; uint64_t flags; uint64_t restorer; uint64_t mask; };
        if(f->rsi && !paging::is_user_range(f->rsi,sizeof(SigAction),false)){r=EFAULT;break;}
        if(f->rdx && !paging::is_user_range(f->rdx,sizeof(SigAction),true)){r=EFAULT;break;}
        if(f->rdx){ SigAction* old=(SigAction*)(uintptr_t)f->rdx; old->handler=p->signal_handlers[idx]; old->flags=p->signal_flags[idx]; old->restorer=0; old->mask=0; }
        if(f->rsi){ const SigAction* neu=(const SigAction*)(uintptr_t)f->rsi; p->signal_handlers[idx]=neu->handler; p->signal_flags[idx]=neu->flags; }
        r=0;break;
    }
    case blockos::syscall::SYS_rt_sigprocmask:{
        if(!p || f->r10!=8){r=EINVAL;break;}
        if(f->rdx && !paging::is_user_range(f->rdx,8,true)){r=EFAULT;break;}
        if(f->rsi && !paging::is_user_range(f->rsi,8,false)){r=EFAULT;break;}
        if(f->rdx)*(uint64_t*)(uintptr_t)f->rdx=p->signal_mask;
        if(f->rsi){uint64_t m=*(const uint64_t*)(uintptr_t)f->rsi;switch((int)f->rdi){case 0:p->signal_mask|=m;break;case 1:p->signal_mask&=~m;break;case 2:p->signal_mask=m;break;default:r=EINVAL;break;}}
        if(r==ENOSYS)r=0;
        break;
    }
    case blockos::syscall::SYS_rt_sigreturn:r=0;break;
    case blockos::syscall::SYS_kill:{
        /* Signals reach signalfd descriptors; default actions are not implemented yet. */
        int sig=(int)f->rsi; if(sig<0||sig>64){r=EINVAL;break;}
        if((int64_t)f->rdi>0 && sig>0) fdobj::signal_raise(f->rdi, sig);
        r=0; break;}
    case blockos::syscall::SYS_tgkill:{
        int sig=(int)f->rdx; if(sig<0||sig>64){r=EINVAL;break;}
        if((int64_t)f->rsi>0 && sig>0) fdobj::signal_raise(f->rsi, sig);
        r=0; break;}
    case blockos::syscall::SYS_setpgid:{
        if(!p){r=ESRCH;break;}
        uint64_t pid=f->rdi?f->rdi:p->pid, pgid=f->rsi;
        if(!pgid) pgid=pid;
        auto* x=process::get(pid); if(!x){r=ESRCH;break;}
        x->pgid=pgid; r=0; break;
    }
    case blockos::syscall::SYS_getpgid:{
        if(!p){r=ESRCH;break;}
        uint64_t pid=f->rdi?f->rdi:p->pid; auto* x=process::get(pid);
        if(!x){r=ESRCH;break;}
        r=(int64_t)x->pgid; break;
    }
    case blockos::syscall::SYS_setsid:{
        if(!p){r=ESRCH;break;}
        p->sid=p->pid; p->pgid=p->pid; r=(int64_t)p->sid; break;
    }
    case blockos::syscall::SYS_getsid:{
        if(!p){r=ESRCH;break;}
        uint64_t pid=f->rdi?f->rdi:p->pid; auto* x=process::get(pid);
        if(!x){r=ESRCH;break;}
        r=(int64_t)x->sid; break;
    }
    case blockos::syscall::SYS_umask:{
        if(!p){r=ESRCH;break;}
        uint16_t old=p->umask_set?p->umask_val:022;
        p->umask_val=(uint16_t)(f->rdi&0777); p->umask_set=true;
        r=(int64_t)old; break;
    }
    case blockos::syscall::SYS_set_robust_list:
    case blockos::syscall::SYS_rseq:
    case blockos::syscall::SYS_prctl:
        r=0;break;
    case blockos::syscall::SYS_statx:{
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;} char abs[256];if(!resolve_path_for_process(p,path,abs,sizeof(abs))){r=ENAMETOOLONG;break;} uint32_t sz=0; const uint8_t*d=vfs::read_file(abs,&sz); if(!d&&!vfs::is_directory(abs)){r=ENOENT;break;} if(!paging::is_user_range(f->r9,256,true)){r=EFAULT;break;} memset((void*)(uintptr_t)f->r9,0,256); ((uint64_t*)(uintptr_t)f->r9)[0]=1; ((uint64_t*)(uintptr_t)f->r9)[2]=vfs::is_directory(abs)?0040755:0100444; ((uint64_t*)(uintptr_t)f->r9)[11]=sz; r=0;break; }
    case blockos::syscall::SYS_socket:{
        int domain=(int)f->rdi,type=(int)(f->rsi&0xffff),proto=(int)f->rdx;
        uint32_t sflags=((type&0x80000)?FD_CLOEXEC:0u)|((type&0x800)?FD_NONBLOCK:0u);
        int stype=type&0xf;
        if(domain==2&&(stype==1||stype==2)){
            int ns=blockos::net::socket(2,stype,proto);
            if(ns<0){r=ENOMEM;break;}
            int fd=alloc_fd();
            if(fd<0){blockos::net::close(ns);r=ENOMEM;break;}
            fs=fdtable();fs[fd]={true,process::RuntimeFd::InetSocket,sflags,(uint32_t)ns,nullptr,0,0,{}};r=fd;break;
        }
        if(domain==16){ /* AF_NETLINK: udev's kernel-event monitor. Give a socket that binds and never has events,
                         * so libudev gets a valid monitor fd instead of NULL (kwin then dereferences it). */
            int si=socket_obj_alloc();if(si<0){r=ENOMEM;break;}
            unix_socks[si].netlink=true;
            int fd=alloc_fd();if(fd<0){socket_free(si);r=ENOMEM;break;}
            fs=fdtable();fs[fd]={true,process::RuntimeFd::UnixSocket,sflags,(uint32_t)(si+1),nullptr,0,0,{}};r=fd;break;
        }
        /* AF_UNIX DGRAM (syslog /dev/log, agetty) is accepted as a plain socket object; no datagram delivery. */
        if(domain!=AF_UNIX||(stype!=SOCK_STREAM&&stype!=2 /* SOCK_DGRAM */)){r=ENOSYS;break;}
        int si=socket_obj_alloc();if(si<0){r=ENOMEM;break;}
        int fd=alloc_fd();if(fd<0){socket_free(si);r=ENOMEM;break;}
        fs=fdtable();fs[fd]={true,process::RuntimeFd::UnixSocket,sflags,(uint32_t)(si+1),nullptr,0,0,{}};r=fd;break;
    }
    case blockos::syscall::SYS_bind:{{int nsi=fd_socket_index((int)f->rdi);if(nsi>=0&&unix_socks[nsi].netlink){r=0;break;}}{int ns;if(inet_of((int)f->rdi,&ns)){if(f->rdx<8||!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}const uint8_t*sa=(const uint8_t*)(uintptr_t)f->rsi;uint16_t port=(uint16_t)((sa[2]<<8)|sa[3]);r=blockos::net::bind(ns,port)==0?0:EINVAL;break;}}int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTSOCK;break;}if(f->rdx<3||!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}char key[sizeof(unix_socks[0].path)]; if(!unix_key_from_addr(f->rsi,f->rdx,key,sizeof(key))){r=EINVAL;break;}bool collision=false;for(auto& s:unix_socks)if(s.used&&s.listener&&strcmp(s.path,key)==0){collision=true;break;}if(collision){r=EADDRINUSE;break;}strncpy(unix_socks[si].path,key,sizeof(unix_socks[si].path)-1);unix_socks[si].path[sizeof(unix_socks[si].path)-1]=0;r=0;break;}
    case blockos::syscall::SYS_listen:{{int ns;if(inet_of((int)f->rdi,&ns)){r=blockos::net::listen(ns,(int)f->rsi)==0?0:EINVAL;break;}}int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTSOCK;break;}unix_socks[si].listener=true;r=0;break;}
    case blockos::syscall::SYS_connect:{{int ns;if(inet_of((int)f->rdi,&ns)){if(f->rdx<8||!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}const uint8_t*sa=(const uint8_t*)(uintptr_t)f->rsi;uint16_t port=(uint16_t)((sa[2]<<8)|sa[3]);blockos::net::IPv4Address ip{sa[4],sa[5],sa[6],sa[7]};if(!blockos::net::is_initialized()) blockos::net::init();
 { int rc=-1; for(int spin=0; spin<400000 && rc!=0; ++spin){ rc=blockos::net::connect(ns,ip,port); if(rc!=0) blockos::net::poll(); }
   if(rc==0) for(int spin=0; spin<200000; ++spin) blockos::net::poll();
   r=rc==0?0:EIO; }
 break;}}int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTSOCK;break;}if(!paging::is_user_range(f->rsi,(size_t)f->rdx,false)||f->rdx<3){r=EFAULT;break;}char sp[sizeof(unix_socks[0].path)]; if(!unix_key_from_addr(f->rsi,f->rdx,sp,sizeof(sp))){r=EINVAL;break;}int li=-1;for(int i=0;i<256;i++)if(unix_socks[i].used&&unix_socks[i].listener&&strcmp(unix_socks[i].path,sp)==0){li=i;break;}if(li<0){r=ENOENT;break;}int peer=socket_obj_alloc();if(peer<0||unix_socks[li].pending_count>=16){r=ENOMEM;break;}unix_socks[si].peer=peer;unix_socks[si].connected=true;unix_socks[peer].peer=si;unix_socks[peer].connected=true;unix_socks[li].pending[unix_socks[li].pending_count++]=peer;r=0;break;}
    case blockos::syscall::SYS_accept:
    case blockos::syscall::SYS_accept4:{{int ns;if(inet_of((int)f->rdi,&ns)){int nfd=blockos::net::accept(ns);if(nfd==-2){r=EAGAIN;break;}if(nfd<0){r=EINVAL;break;}int fd=alloc_fd();if(fd<0){blockos::net::close(nfd);r=ENOMEM;break;}fs=fdtable();fs[fd]={true,process::RuntimeFd::InetSocket,0,(uint32_t)nfd,nullptr,0,0,{}};r=fd;break;}}int li=fd_socket_index((int)f->rdi);if(li<0||!unix_socks[li].listener){r=ENOTSOCK;break;}if(unix_socks[li].pending_count==0){r=EAGAIN;break;}int si=unix_socks[li].pending[0];for(int i=1;i<unix_socks[li].pending_count;i++)unix_socks[li].pending[i-1]=unix_socks[li].pending[i];--unix_socks[li].pending_count;int fd=alloc_fd();if(fd<0){r=ENOMEM;break;}fs=fdtable();fs[fd]={true,process::RuntimeFd::UnixSocket,(uint16_t)f->r10,(uint32_t)(si+1),nullptr,0,0,{}};r=fd;break;}
    case blockos::syscall::SYS_sendto:{{int ns;if(inet_of((int)f->rdi,&ns)){if(!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}int64_t sent=-1; for(int spin=0; spin<400000 && sent<0; ++spin){ sent=blockos::net::send(ns,(const void*)(uintptr_t)f->rsi,(size_t)f->rdx); if(sent<0) blockos::net::poll(); }r=sent>=0?sent:EAGAIN;break;}}int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTSOCK;break;}if(!paging::is_user_range(f->rsi,(size_t)f->rdx,false)){r=EFAULT;break;}if(!socket_write_idx(si,(const uint8_t*)(uintptr_t)f->rsi,(size_t)f->rdx)){r=EAGAIN;break;}r=f->rdx;break;}
    case blockos::syscall::SYS_recvfrom:{{int ns;if(inet_of((int)f->rdi,&ns)){if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}int64_t got=-1; for(int spin=0; spin<400000 && got<0; ++spin){ got=blockos::net::recv(ns,(void*)(uintptr_t)f->rsi,(size_t)f->rdx); if(got<0) blockos::net::poll(); }r=got>=0?got:EAGAIN;break;}}int si=fd_socket_index((int)f->rdi);if(si<0){r=ENOTSOCK;break;}if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}if(unix_socks[si].rx_size==0&&!unix_socks[si].closed&&unix_socks[si].peer>=0&&f->rdx>0){r=EAGAIN;break;} /* open but empty: not EOF */ r=(int64_t)socket_read_idx(si,(uint8_t*)(uintptr_t)f->rsi,(size_t)f->rdx);break;}
    case blockos::syscall::SYS_getsockname:
    case blockos::syscall::SYS_getpeername:{
        /* sockaddr_un layout: u16 family (AF_UNIX=1) + path; *len in/out. */
        int si=fd_socket_index((int)f->rdi);
        if(si<0){r=ENOTSOCK;break;}
        if(unix_socks[si].netlink){
            /* sockaddr_nl: u16 family (AF_NETLINK=16), u16 pad, u32 nl_pid, u32 nl_groups. */
            if(!paging::is_user_range(f->rsi,12,true)||!paging::is_user_range(f->rdx,4,true)){r=EFAULT;break;}
            uint8_t* sa=(uint8_t*)(uintptr_t)f->rsi;
            uint16_t fam=16; uint16_t pad=0; uint32_t pid=p?(uint32_t)p->pid:1; uint32_t groups=0; uint32_t len=12;
            memcpy(sa,&fam,2); memcpy(sa+2,&pad,2); memcpy(sa+4,&pid,4); memcpy(sa+8,&groups,4);
            memcpy((void*)(uintptr_t)f->rdx,&len,4);
            r=0; break;
        }
        if(!paging::is_user_range(f->rdx,4,true)){r=EFAULT;break;}
        uint32_t cap=*reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(f->rdx));
        const char* path=unix_socks[si].path;
        if(f->rax==blockos::syscall::SYS_getpeername){
            int pi=unix_socks[si].peer;
            if(pi<0||!unix_socks[si].connected){r=ENOTCONN;break;}
            path=unix_socks[pi].path;
        }
        uint32_t need=2u+(uint32_t)strlen(path)+1u;
        uint32_t n=cap<need?cap:need;
        if(n>0){
            if(!paging::is_user_range(f->rsi,n,true)){r=EFAULT;break;}
            uint8_t* o=reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(f->rsi));
            if(n>=1)o[0]=1;
            if(n>=2)o[1]=0;
            for(uint32_t i=2;i<n;i++)o[i]=(uint8_t)path[i-2];
        }
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(f->rdx))=need;
        r=0; break;}
    case blockos::syscall::SYS_shutdown:{r=0;break;}
    case blockos::syscall::SYS_setsockopt:{ int si=fd_socket_index((int)f->rdi); r = si<0 ? 0 : unix_setsockopt(f,si); break; }
    case blockos::syscall::SYS_getsockopt:{ int si=fd_socket_index((int)f->rdi); r = si<0 ? 0 : unix_getsockopt(f,si); break; }
    case blockos::syscall::SYS_socketpair:{
        if((int)f->rdi!=AF_UNIX||(int)(f->rsi&0xffff)!=SOCK_STREAM||!paging::is_user_range(f->r9,8,true)){r=ENOSYS;break;}int a=socket_obj_alloc(),b=socket_obj_alloc();if(a<0||b<0){if(a>=0)socket_free(a);if(b>=0)socket_free(b);r=ENOMEM;break;}unix_socks[a].peer=b;unix_socks[b].peer=a;unix_socks[a].connected=unix_socks[b].connected=true;int fda=alloc_fd(),fdb=alloc_fd();if(fda<0||fdb<0){r=ENOMEM;break;}fs=fdtable();fs[fda]={true,process::RuntimeFd::UnixSocket,0,(uint32_t)(a+1),nullptr,0,0};fs[fdb]={true,process::RuntimeFd::UnixSocket,0,(uint32_t)(b+1),nullptr,0,0};int* up=(int*)(uintptr_t)f->r9;up[0]=fda;up[1]=fdb;r=0;break;}
    case blockos::syscall::SYS_sendmsg:{
        int si=fd_socket_index((int)f->rdi);if(si<0||!paging::is_user_range(f->rsi,56,false)){r=ENOTSOCK;break;}
        struct IOV{void*base;size_t len;};struct MSG{void*name;uint32_t namelen;uint32_t pad;IOV*iov;size_t iovlen;void*control;size_t controllen;int flags;};
        auto*m=(MSG*)(uintptr_t)f->rsi;
        if(m->controllen){
            if(!paging::is_user_range((uint64_t)(uintptr_t)m->control,m->controllen,false)){r=EFAULT;break;}
            int e=scm_queue_rights(si,(const uint8_t*)(uintptr_t)m->control,m->controllen);
            if(e){r=e;break;}
        }
        size_t total=0;
        for(size_t i=0;i<m->iovlen&&i<64;i++){if(m->iov[i].len==0) continue; /* zero-length segments are valid and carry no bytes */ if(!paging::is_user_range((uint64_t)(uintptr_t)m->iov[i].base,m->iov[i].len,false)){r=EFAULT;goto sendmsg_done;}if(!socket_write_idx(si,(const uint8_t*)m->iov[i].base,m->iov[i].len)){r=EAGAIN;goto sendmsg_done;}total+=m->iov[i].len;}
        r=(int64_t)total;
        sendmsg_done: break;}
    case blockos::syscall::SYS_recvmsg:{
        int si=fd_socket_index((int)f->rdi);if(si<0||!paging::is_user_range(f->rsi,56,true)){r=ENOTSOCK;break;}
        struct IOV{void*base;size_t len;};struct MSG{void*name;uint32_t namelen;uint32_t pad;IOV*iov;size_t iovlen;void*control;size_t controllen;int flags;};
        auto*m=(MSG*)(uintptr_t)f->rsi;size_t total=0;
        size_t space=m->controllen; m->controllen=0; m->flags=0;
        if(unix_socks[si].rx_size==0&&unix_socks[si].passed_count==0&&!unix_socks[si].closed&&unix_socks[si].peer>=0&&m->iovlen>0){r=EAGAIN;break;} /* open but empty: not EOF */
        for(size_t i=0;i<m->iovlen&&i<64;i++){if(m->iov[i].len==0) continue; if(!paging::is_user_range((uint64_t)(uintptr_t)m->iov[i].base,m->iov[i].len,true)){r=EFAULT;goto recvmsg_done;}size_t n=socket_read_idx(si,(uint8_t*)m->iov[i].base,m->iov[i].len);total+=n;if(n<m->iov[i].len)break;}
        /* hand out the passed fds, as one SCM_RIGHTS control message */
        if(unix_socks[si].passed_count){
            size_t maxn=(space>=16)?(space-16)/4:0;
            size_t n=unix_socks[si].passed_count<maxn?unix_socks[si].passed_count:maxn;
            if(n==0){m->flags|=8; /* MSG_CTRUNC: fds stay queued */}
            else if(!paging::is_user_range((uint64_t)(uintptr_t)m->control,space,true)){r=EFAULT;goto recvmsg_done;}
            else{
                uint8_t* cb=(uint8_t*)(uintptr_t)m->control;
                int32_t* ids=(int32_t*)(cb+16);
                for(size_t i=0;i<n;i++){
                    int nfd=alloc_fd();
                    if(nfd<0){ for(size_t j=0;j<i;j++){ auto* ff=fdtable(); if(ff) ff[ids[j]]={}; } r=EMFILE; goto recvmsg_done; }
                    auto* ff=fdtable(); ff[nfd]=unix_socks[si].passed[i]; ff[nfd].used=true;
                    ids[i]=nfd;
                }
                *(uint64_t*)cb=16+4*n; *(int32_t*)(cb+8)=1; *(int32_t*)(cb+12)=1;
                m->controllen=(16+4*n+7)&~(size_t)7;
                size_t left=unix_socks[si].passed_count-n;
                for(size_t i=0;i<left;i++) unix_socks[si].passed[i]=unix_socks[si].passed[i+n];
                unix_socks[si].passed_count=(uint8_t)left;
            }
        }
        r=(int64_t)total;
        recvmsg_done: break;}
    case blockos::syscall::SYS_poll:{
        /* poll(fds, nfds, timeout_ms): reports ready fds, otherwise parks the caller until the
         * timeout (-1 = forever). A zero timeout returns at once. */
        struct Pollfd{int fd;short events;short revents;};
        if(!paging::is_user_range(f->rdi,(size_t)f->rsi*sizeof(Pollfd),true)){r=EFAULT;break;}
        auto* pfd=(Pollfd*)(uintptr_t)f->rdi;
        int64_t tmo=(int64_t)(int32_t)(uint32_t)f->rdx;
        int ready=0;
        for(uint64_t i=0;i<f->rsi;i++){
            pfd[i].revents=0;
            if((pfd[i].events&POLLIN)&&fd_readable(pfd[i].fd)) pfd[i].revents|=POLLIN;
            if((pfd[i].events&POLLOUT)&&fd_writable(pfd[i].fd)) pfd[i].revents|=POLLOUT;
            if(pfd[i].revents) ready++;
        }
        if(ready||tmo==0){ g_pp_pid=0; g_pp_deadline=0; r=ready; break; }
        uint64_t now=timer_uptime_ms();
        uint64_t myp=p?(uint64_t)p->pid:0;
        if(g_pp_pid!=myp||g_pp_deadline==0){ g_pp_pid=myp; g_pp_deadline=(tmo<0)?UINT64_MAX:now+(uint64_t)tmo; }
        if(now>=g_pp_deadline){ g_pp_pid=0; g_pp_deadline=0; r=0; break; }
        f->rax=(p && p->linux_abi) ? 7 : blockos::syscall::SYS_poll; f->rip-=2;
        if(preempt::yield_from_syscall(f)) return;
        f->rip+=2; r=0; break;
    }
    case blockos::syscall::SYS_epoll_create1:{int ei=-1;for(int i=0;i<64;i++)if(!epolls[i].used){epolls[i]={};epolls[i].used=true;ei=i;break;}if(ei<0){r=ENOMEM;break;}int fd=alloc_fd();if(fd<0){epolls[ei]={};r=ENOMEM;break;}fs=fdtable();fs[fd]={true,process::RuntimeFd::File,0,(uint32_t)(0x80000000u|(uint32_t)ei),nullptr,0,0};r=fd;break;}
    case blockos::syscall::SYS_epoll_ctl:{if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}uint32_t obj=fs[f->rdi].object; if(!(obj&0x80000000u)){r=EINVAL;break;}EpollObj& ep=epolls[obj&0x7fffffffu];struct __attribute__((packed)) Ev{uint32_t events;uint64_t data;}; /* x86-64 struct epoll_event is packed (12 bytes) */if((int)f->rsi!=2 && !paging::is_user_range(f->r9,12,false)){r=EFAULT;break;}auto* ev=(Ev*)(uintptr_t)f->r9;int idx=-1;for(int i=0;i<64;i++)if(ep.watch[i].used&&ep.watch[i].fd==(int)f->rdx){idx=i;break;}int op=(int)f->rsi;if(op==1){for(int i=0;i<64;i++)if(!ep.watch[i].used){ep.watch[i]={true,(int)f->rdx,ev->events,ev->data};r=0;break;}if(r!=0)r=ENOMEM;}else if(op==2){if(idx>=0){ep.watch[idx]={};r=0;}else r=ENOENT;}else if(op==3){if(idx>=0){ep.watch[idx].events=ev->events;ep.watch[idx].data=ev->data;r=0;}else r=ENOENT;}else r=EINVAL;break;}
    case blockos::syscall::SYS_epoll_wait:{if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}uint32_t obj=fs[f->rdi].object;if(!(obj&0x80000000u)){r=EINVAL;break;}EpollObj& ep=epolls[obj&0x7fffffffu];if(!paging::is_user_range(f->rsi,(size_t)f->rdx*sizeof(EpEv),true)){r=EFAULT;break;}auto*out=(EpEv*)(uintptr_t)f->rsi;int timeout=(int)f->r10;
        /* Rescan until something is ready or the deadline passes. The deadline is kept per epoll object so a
         * blocked wait that is re-executed after a context switch keeps its original timeout. */
        uint64_t now=timer_uptime_ms();
        if(!ep.waiting){ep.waiting=true; ep.deadline=timeout<0?~0ULL:now+(uint64_t)timeout;}
        for(;;){
            int n=epoll_scan(ep,out,(int)f->rdx);
            now=timer_uptime_ms();
            if(n>0 || timeout==0 || now>=ep.deadline){ep.waiting=false; r=n; break;}
            uint64_t slice=now+1; if(ep.deadline<slice) slice=ep.deadline;
            /* Block; a switched-away process re-executes this syscall from the same frame. */
            /* The retry re-executes the instruction, so rax must hold the number the process called with. */
            f->rip-=2; f->rax=(process::current() && process::current()->linux_abi) ? 232 : blockos::syscall::SYS_epoll_wait;
            if(preempt::block_until_from_syscall(f,slice)) return;
            f->rip+=2;
            while(timer_uptime_ms()<slice){ progress::note_idle(); blockos_space_flush(); __asm__ volatile("sti; hlt; cli" ::: "memory"); }
        }
        break;}
    case blockos::syscall::SYS_fcntl:{if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}auto&d=fs[f->rdi];switch(f->rsi){case F_GETFD:r=(d.flags&FD_CLOEXEC)?FD_CLOEXEC:0;break;case F_SETFD:d.flags=(uint16_t)((d.flags&~FD_CLOEXEC)|((uint16_t)f->rdx&FD_CLOEXEC));r=0;break;case F_GETFL:{uint64_t acc; if(d.kind==process::RuntimeFd::File||d.kind==process::RuntimeFd::Directory||d.kind==process::RuntimeFd::Memfd) acc=(d.flags&FD_ACC_RDWR)?2u:(d.flags&FD_ACC_WRONLY)?1u:0u; else if(d.flags&FD_PIPE_READ) acc=0u; else if(d.flags&FD_PIPE_WRITE) acc=1u; else acc=2u; r=(int64_t)(acc|(d.flags&FD_NONBLOCK));break;}case F_SETFL:d.flags=(d.flags&~(uint32_t)FD_NONBLOCK)|((uint32_t)f->rdx&(uint32_t)FD_NONBLOCK);r=0;break;case F_DUPFD:{int n=alloc_fd((uint16_t)f->rdx);if(n<0){r=EMFILE;break;}fs[n]=d;r=n;break;}case 1030 /* F_DUPFD_CLOEXEC */:{int n=alloc_fd((uint16_t)f->rdx);if(n<0){r=EMFILE;break;}fs[n]=d;fs[n].flags=(uint16_t)(fs[n].flags|FD_CLOEXEC);r=n;break;}case 5 /* F_GETLK */:{if(!paging::is_user_range(f->rdx,8,true)){r=-14;break;}*(int16_t*)f->rdx=2 /* F_UNLCK */;r=0;break;}case 6 /* F_SETLK */: case 7 /* F_SETLKW */:r=0;break;default:r=EINVAL;break;}break;}
    case blockos::syscall::SYS_dup:{if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}int n=alloc_fd();if(n<0){r=ENOMEM;break;}fs[n]=fs[f->rdi];r=n;break;}
    case blockos::syscall::SYS_dup2:{if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||f->rsi>=process::MAX_RUNTIME_FDS){r=EBADF;break;}if(f->rdi==f->rsi){r=f->rsi;break;} if(fs[f->rsi].used&&fs[f->rsi].kind==process::RuntimeFd::UnixSocket){int oi=(int)fs[f->rsi].object-1; fs[f->rsi]={}; socket_release_fd(oi,p,(int)f->rsi);} fs[f->rsi]=fs[f->rdi];r=f->rsi;break;}
    case blockos::syscall::SYS_ppoll:{
        /* ppoll(fds, nfds, timeout*, sigmask, sigsetsize). Regular files, ttys, null and memfd
         * fds count as ready for the requested events; other fds report no events. With no
         * ready fd and a timeout, the caller is parked (yield + restart) until the deadline. */
        struct PFD{int32_t fd;int16_t events;int16_t revents;};
        size_t n=(size_t)f->rsi;
        if(n>256){r=EINVAL;break;}
        if(n && !paging::is_user_range(f->rdi,n*sizeof(PFD),true)){r=EFAULT;break;}
        PFD* pfds=(PFD*)(uintptr_t)f->rdi;
        int64_t tmo_ms=-1;
        if(f->rdx){ if(!paging::is_user_range(f->rdx,16,false)){r=EFAULT;break;} struct TS2{int64_t s,ns;}*tp=(TS2*)(uintptr_t)f->rdx; tmo_ms=tp->s*1000+tp->ns/1000000; if(tmo_ms<0) tmo_ms=0; }
        int64_t ready=0;
        for(size_t i=0;i<n;i++){
            pfds[i].revents=0;
            if(pfds[i].fd<0) continue;
            if((size_t)pfds[i].fd>=process::MAX_RUNTIME_FDS||!fs||!fs[pfds[i].fd].used){ pfds[i].revents=0x20; ready++; continue; } /* POLLNVAL */
            auto kind=fs[pfds[i].fd].kind;
            bool generic=(kind==process::RuntimeFd::File||kind==process::RuntimeFd::Tty||kind==process::RuntimeFd::Null||kind==process::RuntimeFd::Memfd||kind==process::RuntimeFd::Device);
            if(generic){ pfds[i].revents=(int16_t)(pfds[i].events&(0x001|0x004)); }
            else {
                uint32_t bits=epoll_ready_bits(pfds[i].fd, (uint32_t)(pfds[i].events&(POLLIN|POLLOUT)));
                int16_t rev=(int16_t)(bits&(POLLIN|POLLOUT));
                if(bits&EP_HUP_BIT) rev|=0x010; /* POLLHUP */
                pfds[i].revents=rev;
            }
            if(pfds[i].revents) ready++;
        }
        if(ready||tmo_ms==0){ g_pp_pid=0; g_pp_deadline=0; r=ready; break; }
        uint64_t now=timer_uptime_ms();
        uint64_t myp=p?(uint64_t)p->pid:0;
        if(g_pp_pid!=myp||g_pp_deadline==0){ g_pp_pid=myp; g_pp_deadline=(tmo_ms<0)?UINT64_MAX:now+(uint64_t)tmo_ms; }
        if(now>=g_pp_deadline){ g_pp_pid=0; g_pp_deadline=0; r=0; break; }
        f->rax=blockos::syscall::SYS_ppoll; f->rip-=2;
        if(preempt::yield_from_syscall(f)) return;
        f->rip+=2; r=0; break;
    }
    case blockos::syscall::SYS_clock_gettime:{if(!paging::is_user_range(f->rsi,16,true)){r=EFAULT;break;}uint64_t ms=timer_uptime_ms(); struct TS{int64_t sec,nsec;}*ts=(TS*)(uintptr_t)f->rsi;ts->sec=(int64_t)(ms/1000);ts->nsec=(int64_t)((ms%1000)*1000000);r=0;break;}
    case blockos::syscall::SYS_wait4:{
        if(!p){r=ECHILD;break;} r=ECHILD; int64_t wanted=(int64_t)f->rdi; if(wanted<=0) wanted=0; /* pid -1 / 0: any child */ bool nohang=(f->r10&WNOHANG)!=0; bool have_child=false;
        for(size_t i=0;i<process::slot_count();i++){auto*x=process::slot_at(i);if(!x||x->state==process::State::EMPTY||x->parent_pid!=p->tid)continue;have_child=true;if(x->state!=process::State::TERMINATED)continue;if(wanted>0 && (int64_t)x->pid!=wanted)continue;{ /* File offsets are per-process copies here; a child that wrote through an inherited fd
         * hands its offset back when it is reaped, like a shared open file. */
  auto* cf=process::fds(x); auto* pf=process::fds(p);
  if(cf&&pf) for(size_t i=0;i<process::MAX_RUNTIME_FDS;i++){
    if(cf[i].used&&pf[i].used&&cf[i].kind==process::RuntimeFd::File&&pf[i].kind==process::RuntimeFd::File&&strcmp(cf[i].path,pf[i].path)==0) pf[i].off=cf[i].off;
  } }
if(x->pml4_owned&&x->pml4&&x->pml4!=(paging::read_cr3()&0x000ffffffffff000ULL)){ if(pml4_used_elsewhere(x->pml4,x)) g_pml4_skips++; else { paging::free_owned_frames((uint16_t)x->pid); paging::destroy_user_space(x->pml4); } x->pml4_owned=false; x->pml4=0; }
        r=x->pid;if(f->rdx&&paging::is_user_range(f->rdx,4,true))*reinterpret_cast<int*>(static_cast<uintptr_t>(f->rdx))=(int)(x->exit_code<<8);x->state=process::State::EMPTY;break;}
        if(r==ECHILD){ if(!have_child){r=ECHILD;break;} if(nohang){r=0;break;} p->wait_target_pid=wanted; p->wait_status_ptr=f->rdx; f->rax=0; p->state=process::State::BLOCKED; if(preempt::block_from_syscall(f)) return; return; }
        break; }
    case blockos::syscall::SYS_fsync: { auto* fsx=fdtable(); if(fsx && f->rdi<process::MAX_RUNTIME_FDS && fsx[f->rdi].used && strstr(fsx[f->rdi].path,".lock")) SERLOG("BLOCKOS-LFSYNC fd=%llu\n",(unsigned long long)f->rdi); r=0; break; }
    case blockos::syscall::SYS_ftruncate: {
        if(f->rdi<process::MAX_RUNTIME_FDS&&fs&&fs[f->rdi].used&&fs[f->rdi].kind==process::RuntimeFd::Memfd){ r=memfd_resize(memfd_objs[fs[f->rdi].object],f->rsi)==0?0:ENOSPC; break; }
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::File){r=EBADF;break;}
        auto& d=fs[f->rdi]; if(f->rsi>0xffffffffULL||!vfs::truncate_file(d.path,(uint32_t)f->rsi)){ SERLOG("BLOCKOS-FTRUNC-FAIL fd=%llu size=%llu path=%s",(unsigned long long)f->rdi,(unsigned long long)f->rsi,d.path); r=EINVAL;break;}
        fd_reload_data(fs,d); if(d.off>d.size)d.off=d.size; r=0; break;
    }
    case blockos::syscall::SYS_readlink: {
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;}
        const char* target = (p && strcmp(path,"/proc/self/exe")==0) ? p->name : nullptr;
        if(!target){r=EINVAL;break;} if(!paging::is_user_range(f->rsi,(size_t)f->rdx,true)){r=EFAULT;break;}
        size_t n=strlen(target); if(n>(size_t)f->rdx)n=(size_t)f->rdx; memcpy((void*)(uintptr_t)f->rsi,target,n); r=(int64_t)n; break;
    }
    case blockos::syscall::SYS_rmdir: {
        char path[256]; if(!copy_user_string(f->rdi,path,sizeof(path))){r=EFAULT;break;} char abs[256]; if(!resolve_path_for_process(p,path,abs,sizeof(abs))){r=ENAMETOOLONG;break;} r=vfs::remove_file(abs)?0:ENOTEMPTY; break;
    }
    case blockos::syscall::SYS_fork:
    case blockos::syscall::SYS_vfork: {
        if(!p){r=EFAULT;break;}
        bool vf = (f->rax==blockos::syscall::SYS_vfork);
        auto* child=process::fork_like(p,*reinterpret_cast<TrapFrame*>(f),vf);
        if(!child){r=ENOMEM;break;}
        f->rax=child->pid;
        /* fork: the child has its own copy, so the parent keeps running.
         * vfork: the parent waits until the child execs or exits. */
        if(!vf) return;
        p->state=process::State::BLOCKED;
        if(preempt::block_from_syscall(f)) return;
        return;
    }
    case blockos::syscall::SYS_dup3: {
        if(f->rdi>=process::MAX_RUNTIME_FDS||f->rsi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used){r=EBADF;break;}
        if(f->rdi==f->rsi){r=EINVAL;break;} if(fs[f->rsi].used&&fs[f->rsi].kind==process::RuntimeFd::UnixSocket){int oi=(int)fs[f->rsi].object-1; fs[f->rsi]={}; socket_release_fd(oi,p,(int)f->rsi);} fs[f->rsi]=fs[f->rdi]; fs[f->rsi].flags=(fs[f->rsi].flags & ~FD_CLOEXEC)|((f->rdx&O_CLOEXEC)?FD_CLOEXEC:0); r=f->rsi; break;
    }
    case blockos::syscall::SYS_madvise: { r=0; break; }
    case blockos::syscall::SYS_gettimeofday: {
        if(!paging::is_user_range(f->rdi,16,true)){r=EFAULT;break;} struct TV{int64_t sec,usec;}*tv=(TV*)(uintptr_t)f->rdi; uint64_t ms=timer_uptime_ms(); tv->sec=(int64_t)(ms/1000); tv->usec=(int64_t)((ms%1000)*1000); r=0; break;
    }
    case blockos::syscall::SYS_uname: {
        if(!paging::is_user_range(f->rdi,390,true)){r=EFAULT;break;} char* q=(char*)(uintptr_t)f->rdi; memset(q,0,390); const char* a[]={"BlockOS","blockos","1.0","BlockOS x86_64","x86_64"}; for(int i=0;i<5;i++)strncpy(q+i*65,a[i],64); r=0; break;
    }
    case blockos::syscall::SYS_prlimit64: {
        /* prlimit64(pid, resource, new, old): limits are unbounded here, so set is accepted
         * and get reports infinity, the same as getrlimit above. */
        if(f->r10){ if(!paging::is_user_range(f->r10,16,true)){r=EFAULT;break;} uint64_t* q=(uint64_t*)(uintptr_t)f->r10; rlimit_fill(f->rsi,q); }
        r=0; break;
    }
    case blockos::syscall::SYS_sigaltstack: {
        /* stack_t { void* sp; int flags; size_t size; }. The stack is recorded per process
         * for compatibility; signal delivery does not switch to it yet. */
        static uint64_t alt_sp=0, alt_size=0; static int alt_flags=2 /* SS_DISABLE */;
        if(f->rdi){ if(!paging::is_user_range(f->rdi,24,false)){r=EFAULT;break;} uint64_t* q=(uint64_t*)(uintptr_t)f->rdi; alt_sp=q[0]; alt_flags=(int)(uint32_t)q[1]; alt_size=q[2]; }
        if(f->rsi){ if(!paging::is_user_range(f->rsi,24,true)){r=EFAULT;break;} uint64_t* q=(uint64_t*)(uintptr_t)f->rsi; q[0]=alt_sp; q[1]=(uint64_t)(uint32_t)alt_flags; q[2]=alt_size; }
        r=0; break;
    }
    case blockos::syscall::SYS_getrlimit:
    case blockos::syscall::SYS_setrlimit: {
        if(!paging::is_user_range(f->rsi,16,f->rax==blockos::syscall::SYS_getrlimit)){r=EFAULT;break;}
        if(f->rax==blockos::syscall::SYS_getrlimit){uint64_t* q=(uint64_t*)(uintptr_t)f->rsi; rlimit_fill(f->rdi,q);} r=0; break;
    }
    case blockos::syscall::SYS_sched_getaffinity: { if(!paging::is_user_range(f->r9,8,true)){r=EFAULT;break;} *(uint64_t*)(uintptr_t)f->r9=1ULL; r=8; break; }
    case blockos::syscall::SYS_access:{char raw[256],path[256];if(!copy_user_string(f->rdi,raw,sizeof(raw))){r=EFAULT;break;}if(!resolve_path_for_process(p,raw,path,sizeof(path))){r=ENAMETOOLONG;break;}r=(vfs::exists(path)||vfs::is_directory(path)||vfs::is_device(path))?0:ENOENT;break;}
    case blockos::syscall::SYS_stat: case blockos::syscall::SYS_lstat:{
        char raw[256],path[256];if(!copy_user_string(f->rdi,raw,sizeof(raw))){r=EFAULT;break;}
        if(!resolve_path_for_process(p,raw,path,sizeof(path))){r=ENAMETOOLONG;break;}
        if(!paging::is_user_range(f->rsi,128,true)){r=EFAULT;break;}
        uint32_t sz=0;const uint8_t*d=vfs::read_file(path,&sz);bool dir=vfs::is_directory(path);bool dev=vfs::is_device(path);
        if(!d&&!dir&&!dev){r=ENOENT;break;}
        uint32_t pm=dir?0755u:(dev?0666u:0644u); vfs::get_mode(path,&pm);
        /* The image format carries no exec bits: a regular file that is clearly a program (ELF or #! script) reports execute permission so shell tests such as [ -x ] work. */
        if(!dir&&!dev&&d&&sz>=4&&(pm&0111u)==0&&((d[0]==0x7f&&d[1]=='E'&&d[2]=='L'&&d[3]=='F')||(d[0]=='#'&&d[1]=='!')))pm|=0111u;
        memset((void*)(uintptr_t)f->rsi,0,128);uint64_t*q=(uint64_t*)(uintptr_t)f->rsi;q[0]=1;q[1]=1;q[2]=(dev?0140000u:(dir?0040000u:0100000u))|(pm&07777u);q[7]=d?(uint64_t)sz:0;r=0;break;
    }
    case blockos::syscall::SYS_eventfd2:{
        /* rdi=initval, rsi=flags (EFD_SEMAPHORE=1, EFD_NONBLOCK=O_NONBLOCK, EFD_CLOEXEC) */
        uint64_t flags=f->rsi;
        if(flags & ~(uint64_t)(1|04000|02000000)){r=EINVAL;break;}
        int idx=fdobj::eventfd_create((uint64_t)(uint32_t)f->rdi,(flags&1)!=0);
        if(idx<0){r=idx;break;}
        int fd=alloc_fd(); if(fd<0){r=EMFILE;break;}
        fs=fdtable();
        uint32_t ff=((flags&04000)?(uint32_t)FD_NONBLOCK:0u)|((flags&02000000)?(uint32_t)FD_CLOEXEC:0u);
        fs[fd]={true,process::RuntimeFd::EventFd,ff,(uint32_t)idx,nullptr,0,0};
        r=fd; break;
    }
    case blockos::syscall::SYS_timerfd_create:{
        /* rdi=clockid (CLOCK_REALTIME/MONOTONIC share the uptime clock), rsi=flags */
        if(f->rdi!=0 && f->rdi!=1){r=EINVAL;break;}
        uint64_t flags=f->rsi;
        if(flags & ~(uint64_t)(04000|02000000)){r=EINVAL;break;}
        int idx=fdobj::timerfd_create_obj();
        if(idx<0){r=idx;break;}
        int fd=alloc_fd(); if(fd<0){r=EMFILE;break;}
        fs=fdtable();
        uint32_t ff=((flags&04000)?(uint32_t)FD_NONBLOCK:0u)|((flags&02000000)?(uint32_t)FD_CLOEXEC:0u);
        fs[fd]={true,process::RuntimeFd::TimerFd,ff,(uint32_t)idx,nullptr,0,0};
        r=fd; break;
    }
    case blockos::syscall::SYS_timerfd_settime:{
        /* rdi=fd, rsi=flags (TFD_TIMER_ABSTIME=1), rdx=const itimerspec*, r10=itimerspec* old (optional) */
        struct TS{int64_t sec,nsec;};
        struct ITS{TS interval,value;};
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::TimerFd){r=EBADF;break;}
        if(f->rsi & ~(uint64_t)1){r=EINVAL;break;}
        if(!paging::is_user_range(f->rdx,sizeof(ITS),false)){r=EFAULT;break;}
        if(f->r10 && !paging::is_user_range(f->r10,sizeof(ITS),true)){r=EFAULT;break;}
        const ITS* nv=(const ITS*)(uintptr_t)f->rdx;
        if(nv->value.nsec<0||nv->value.nsec>=1000000000||nv->interval.nsec<0||nv->interval.nsec>=1000000000){r=EINVAL;break;}
        uint64_t value_ms=(uint64_t)nv->value.sec*1000ull+(uint64_t)nv->value.nsec/1000000ull;
        uint64_t interval_ms=(uint64_t)nv->interval.sec*1000ull+(uint64_t)nv->interval.nsec/1000000ull;
        uint64_t old_v=0, old_i=0;
        int64_t e=fdobj::timerfd_settime((int)fs[f->rdi].object,(f->rsi&1)!=0,value_ms,interval_ms,
                                         f->r10?&old_v:nullptr, f->r10?&old_i:nullptr);
        if(e){r=e;break;}

        if(f->r10){
            ITS* ov=(ITS*)(uintptr_t)f->r10;
            ov->interval.sec=(int64_t)(old_i/1000ull); ov->interval.nsec=(int64_t)((old_i%1000ull)*1000000ull);
            ov->value.sec=(int64_t)(old_v/1000ull);    ov->value.nsec=(int64_t)((old_v%1000ull)*1000000ull);
        }
        r=0; break;
    }
    case blockos::syscall::SYS_timerfd_gettime:{
        /* rdi=fd, rsi=struct itimerspec* (out) */
        struct TS{int64_t sec,nsec;};
        struct ITS{TS interval,value;};
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::TimerFd){r=EBADF;break;}
        if(!paging::is_user_range(f->rsi,sizeof(ITS),true)){r=EFAULT;break;}
        uint64_t v=0, iv=0;
        int64_t e=fdobj::timerfd_gettime((int)fs[f->rdi].object,&v,&iv);
        if(e){r=e;break;}
        ITS* out=(ITS*)(uintptr_t)f->rsi;
        out->interval.sec=(int64_t)(iv/1000ull); out->interval.nsec=(int64_t)((iv%1000ull)*1000000ull);
        out->value.sec=(int64_t)(v/1000ull);     out->value.nsec=(int64_t)((v%1000ull)*1000000ull);
        r=0; break;
    }
    case blockos::syscall::SYS_signalfd4:{
        /* rdi=fd (-1 = new), rsi=const sigset_t* mask, rdx=sizeof(mask) (8), r10=flags */
        if(f->rdx!=8){r=EINVAL;break;}
        if(!paging::is_user_range(f->rsi,8,false)){r=EFAULT;break;}
        uint64_t mask=*(const uint64_t*)(uintptr_t)f->rsi;
        uint64_t flags=f->r10;
        if(flags & ~(uint64_t)(04000|02000000)){r=EINVAL;break;}
        if((int64_t)f->rdi==-1){
            if(!p){r=ESRCH;break;}
            int idx=fdobj::signalfd_create(p->pid,mask);
            if(idx<0){r=idx;break;}
            int fd=alloc_fd(); if(fd<0){r=EMFILE;break;}
            fs=fdtable();
            uint32_t ff=((flags&04000)?(uint32_t)FD_NONBLOCK:0u)|((flags&02000000)?(uint32_t)FD_CLOEXEC:0u);
            fs[fd]={true,process::RuntimeFd::SignalFd,ff,(uint32_t)idx,nullptr,0,0};
            r=fd; break;
        }
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::SignalFd){r=EBADF;break;}
        fdobj::signalfd_set_mask((int)fs[f->rdi].object,mask);
        r=f->rdi; break;
    }
    case blockos::syscall::SYS_inotify_init1:{
        /* Watch descriptors are accepted, but file events are not generated yet: the fd never becomes readable. */
        if(f->rdi & ~(uint64_t)(04000|02000000)){r=EINVAL;break;}
        int ei=fdobj::eventfd_create(0,false);
        if(ei<0){r=ei;break;}
        int fd=alloc_fd(); if(fd<0){r=EMFILE;break;}
        fs=fdtable();
        uint32_t ff=((f->rdi&04000)?(uint32_t)FD_NONBLOCK:0u)|((f->rdi&02000000)?(uint32_t)FD_CLOEXEC:0u);
        fs[fd]={true,process::RuntimeFd::EventFd,ff,(uint32_t)ei,nullptr,0,0};
        r=fd; break;}
    case blockos::syscall::SYS_inotify_add_watch:{
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::EventFd){r=EBADF;break;}
        char raw[256],path[256];
        if(!copy_user_string(f->rsi,raw,sizeof(raw))){r=EFAULT;break;}
        if(!resolve_path_for_process(p,raw,path,sizeof(path))){r=ENAMETOOLONG;break;}
        uint32_t sz=0;
        if(!(vfs::read_file(path,&sz)||vfs::is_directory(path)||vfs::is_device(path))){r=ENOENT;break;}
        static int next_wd=1; r=next_wd++; break;}
    case blockos::syscall::SYS_inotify_rm_watch:{
        if(f->rdi>=process::MAX_RUNTIME_FDS||!fs||!fs[f->rdi].used||fs[f->rdi].kind!=process::RuntimeFd::EventFd){r=EBADF;break;}
        r=0; break;}
    default:r=ENOSYS;break;
    }
    { int64_t rr=(int64_t)r; if(g_linux_negate && rr>0 && rr<4096) rr=-rr;
      if(g_lock_write_pending){ g_lock_write_pending=0; SERLOG("BLOCKOS-LWRITERET rax=%lld\n",(long long)rr); }
      f->rax=(uint64_t)rr; }
}

