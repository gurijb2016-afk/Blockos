#include "process.hpp"
#include "elf_loader.hpp"
#include "arch/86_64x/paging.hpp"
#include "vfs.hpp"
#include "allocator.hpp"
#include <string.h>

extern "C" void blockos_user_enter(uint64_t entry, uint64_t stack, uint64_t pml4, uint64_t fs_base);
extern "C" uint64_t blockos_user_saved_rsp;
extern "C" void blockos_user_return();

namespace process {

namespace {
constexpr uint64_t PAGE = 0x1000;
constexpr uint64_t STACK_TOP = 0x00007ffffff00000ULL;
constexpr uint64_t STACK_PAGES = 32;
constexpr uint64_t DEFAULT_INTERP_BASE = 0x0000700000000000ULL;
constexpr uint64_t USER_FLAGS = 4 | 2 | (1ULL << 63);

/* Selectors set up by hardware_tables.cpp: gdt[3]=user code, gdt[4]=user
 * data, both with RPL 3 -> 0x1b / 0x23. These match what user_entry.S
 * pushes for its iretq, so a task entered by the scheduler and a task
 * entered by blockos_user_enter start in exactly the same CPU state. */
constexpr uint64_t USER_CS = 0x1b;
constexpr uint64_t USER_SS = 0x23;
constexpr uint64_t USER_RFLAGS = 0x202;   /* IF set, everything else default */
}

static constexpr size_t MAX_PROCESS = 128;
static Process ps[MAX_PROCESS];
static uint64_t next_pid = 1;
static Process* cur = nullptr;

static Process* free_slot() { for (auto& p : ps) if (p.state == State::EMPTY) return &p; return nullptr; }

void init() {
    memset(ps, 0, sizeof(ps));
    for (auto& p : ps) {
        p.state = State::EMPTY;
        p.fd_owner = &p;
    }
    next_pid = 1;
    cur = nullptr;
}

size_t slot_count() { return MAX_PROCESS; }
Process* slot_at(size_t i) { return i < MAX_PROCESS ? &ps[i] : nullptr; }
void set_current(Process* p) { cur = p; }

Process* spawn(const void* elf, size_t size, const char* path) {
    Process* p = free_slot();
    if (!p || !elf || !size) return nullptr;

    uint64_t pml4 = paging::create_user_pml4();
    if (!pml4) return nullptr;

    elf_loader::LoadResult main_image;
    if (!elf_loader::load_elf64_into(pml4, elf, size, 0, &main_image)) return nullptr;

    memset(p, 0, sizeof(*p));
    p->state = State::EMPTY;
    memset(&p->context, 0, sizeof(p->context));
    memset(&p->saved_frame, 0, sizeof(p->saved_frame));
    p->pid = next_pid++;
    p->pml4 = pml4;
    p->fd_owner = p;
    p->parent_pid = 0;
    p->pgid = p->pid;
    p->sid = p->pid;
    p->tid = p->pid;
    p->fs_base = 0;
    p->exit_code = 0;
    p->is_thread = false;
    p->task_id = 0;
    p->cwd[0] = '/'; p->cwd[1] = 0;
    p->brk_base = 0x0000000200000000ULL;
    p->brk_current = p->brk_base;
    p->brk_mapped = 0;
    p->mmap_next = 0x0000000300000000ULL;
    p->has_interp = main_image.has_interp;
    p->linux_abi = main_image.linux_abi;
    p->real_entry = 0;
    p->exit_code = 0;
    /* stdin/stdout/stderr are process-local descriptors. Their data fields
     * are unused; the syscall dispatcher treats Tty specially. */
    p->fds[0] = {true, RuntimeFd::Tty, 0, 0, nullptr, 0, 0};
    p->fds[1] = {true, RuntimeFd::Tty, 0, 0, nullptr, 0, 0};
    p->fds[2] = {true, RuntimeFd::Tty, 0, 0, nullptr, 0, 0};

    uint64_t start_entry, start_rsp;

    if (!main_image.has_interp) {
        /* Even a static ELF must start with the SysV process stack:
         * argc, argv[], envp[], and auxv. A blank mapped stack (or merely
         * STACK_TOP-16) leaves crt0 reading garbage as argc/argv. */
        const char* argv[1] = { path ? path : "/bin/sh" };
        const char* envp[4] = {
            "PATH=/system/bin:/bin",
            "HOME=/root",
            "USER=root",
            "LOGNAME=root"
        };
        start_rsp = elf_loader::build_initial_stack(
            pml4, STACK_TOP, STACK_PAGES, argv, 1, envp, 2,
            main_image, 0);
        if (!start_rsp)
            return nullptr;
        start_entry = main_image.entry;
    } else {
        uint32_t interp_size = 0;
        const uint8_t* interp_buf = vfs::read_file(main_image.interp_path, &interp_size);
        if (!interp_buf || interp_size == 0) return nullptr;

        elf_loader::LoadResult interp_image;
        if (!elf_loader::load_elf64_into(pml4, interp_buf, interp_size, DEFAULT_INTERP_BASE, &interp_image))
            return nullptr;
        if (interp_image.has_interp) return nullptr;

        const char* argv[1] = { path ? path : "/bin/app" };
        const char* envp[] = {
            "DISPLAY=:0",
            "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket",
            "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus",
            "GDK_BACKEND=x11",
            "XDG_SESSION_TYPE=x11",
            "XDG_CURRENT_DESKTOP=GNOME",
            "HOME=/root",
            "USER=root",
            "LOGNAME=root",
            "PATH=/system/bin:/bin",
            nullptr
        };
        uint64_t rsp = elf_loader::build_initial_stack(
            pml4, STACK_TOP, STACK_PAGES, argv, 1, envp, 8,
            main_image, interp_image.load_bias);
        if (!rsp) return nullptr;

        start_entry = interp_image.entry;
        p->real_entry = main_image.entry;
        start_rsp = rsp;
    }

    p->entry = start_entry;
    p->stack = start_rsp;

    /* Seed the frame as if the task had just been preempted at its very
     * first instruction. This is what lets the scheduler treat a brand-new
     * task and a long-running one identically. */
    p->saved_frame.rip    = start_entry;
    p->saved_frame.rsp    = start_rsp;
    p->saved_frame.cs     = USER_CS;
    p->saved_frame.ss     = USER_SS;
    p->saved_frame.rflags = USER_RFLAGS;
    p->frame_valid = true;

    p->state = State::READY;
    return p;
}

Process* create(const void* elf, size_t size, const char* path) {
    return spawn(elf, size, path);
}

int run(Process* p) {
    if (!p || p->state != State::READY) return -1;
    cur = p;
    p->state = State::RUNNING;
    /* Enters ring3. Returns here only once NO task is runnable any more:
     * the exit path (preempt::on_exit) switches directly into the next
     * task when there is one, and only falls back to returning into the
     * kernel when the last task has exited. */
    blockos_user_enter(p->entry, p->stack, p->pml4, p->fs_base);
    if (p->state == State::RUNNING) p->state = State::TERMINATED;
    cur = nullptr;
    return 0;
}

void run_scheduler() {
    for (auto& p : ps) {
        if (p.state == State::READY) { run(&p); return; }
    }
}

bool terminate(Process* p) {
    if (!p || p->state == State::EMPTY) return false;
    p->state = State::TERMINATED;
    if (cur == p) cur = nullptr;
    return true;
}

Process* current() { return cur; }

Process* fork_like(Process* parent, const TrapFrame& parent_frame, bool vfork_mode) {
    if (!parent) return nullptr;
    Process* child = free_slot();
    if (!child) return nullptr;

    /* Clang's driver follows fork/vfork with execve almost immediately.
     * BlockOS therefore uses a vfork-like shared address space here instead
     * of pretending that we already have a full copy-on-write VM subsystem.
     * The parent is blocked by the syscall layer until the child execs or
     * exits. */
    memset(child, 0, sizeof(*child));
    child->state = State::EMPTY;
    child->pid = next_pid++;
    if (vfork_mode) {
        /* vfork: share the address space; the caller blocks until exec/exit. */
        child->pml4 = parent->pml4;
    } else {
        /* fork: the child gets its own tables and private copies of its
         * writable pages, so it can run (and return through its stack)
         * without touching the parent. */
        child->pml4 = paging::clone_for_fork(parent->pml4);
        if (!child->pml4) { child->state = State::EMPTY; return nullptr; }
    }
    child->fd_owner = child;
    child->parent_pid = parent->pid;
    child->pgid = parent->pgid;
    child->sid = parent->sid;
    child->tid = child->pid;
    child->fs_base = parent->fs_base;
    child->brk_base = parent->brk_base;
    child->brk_current = parent->brk_current;
    child->brk_mapped = parent->brk_mapped;
    child->mmap_next = parent->mmap_next;
    child->has_interp = parent->has_interp;
    child->linux_abi = parent->linux_abi;
    child->real_entry = parent->real_entry;
    child->wake_deadline_ms = 0;
    child->exit_code = 0;
    child->clear_tid = 0;
    child->is_thread = false;
    child->vfork_child = vfork_mode;
    child->vfork_parent_pid = parent->pid;
    memcpy(child->name, parent->name, sizeof(child->name));
    memcpy(child->cwd, parent->cwd, sizeof(child->cwd));
    memcpy(child->fds, parent->fds, sizeof(child->fds));
    /* Owned fd buffers must not be shared: either side may close (and free) its fd. */
    for (size_t i = 0; i < MAX_RUNTIME_FDS; i++) {
        RuntimeFd& c = child->fds[i];
        if (!(c.used && c.owns_data && c.data && c.size)) continue;
        uint8_t* nb = static_cast<uint8_t*>(allocator::alloc((size_t)c.size));
        if (!nb) { c = {}; continue; }
        for (uint64_t k = 0; k < c.size; ++k) nb[k] = c.data[k];
        c.data = nb;
    }
    memcpy(child->signal_handlers, parent->signal_handlers, sizeof(child->signal_handlers));
    memcpy(child->signal_flags, parent->signal_flags, sizeof(child->signal_flags));
    child->signal_mask = parent->signal_mask;
    child->saved_frame = parent_frame;
    child->saved_frame.rax = 0;
    child->frame_valid = true;
    /* Live FPU/SSE registers still belong to the parent here: inherit them. */
    fpu_save_area(child->fpu_state);
    child->fpu_valid = true;
    child->state = State::READY;
    return child;
}

RuntimeFd* fds(Process* p) {
    if (!p) return nullptr;
    Process* owner = p->fd_owner ? p->fd_owner : p;
    return owner->fds;
}

Process* get(uint64_t pid) { if (!pid) return nullptr; for (auto& p : ps) if (p.state != State::EMPTY && p.pid == pid) return &p; return nullptr; }
size_t count() { size_t n = 0; for (auto& p : ps) if (p.state != State::EMPTY) n++; return n; }
const char* cwd(Process* p) { return p ? p->cwd : "/"; }
bool set_cwd(Process* p, const char* path) {
    if (!p || !path || path[0] != '/') return false;
    size_t n = strlen(path); if (n == 0 || n >= sizeof(p->cwd)) return false;
    memcpy(p->cwd, path, n + 1); return true;
}

}
