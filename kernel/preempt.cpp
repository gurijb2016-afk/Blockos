#include "preempt.hpp"
#include "process.hpp"
#include "arch/86_64x/paging.hpp"
#include "tls.hpp"
#include "drivers/serial.hpp"
#include "progress_watch.hpp"
#include <string.h>
extern "C" uint64_t timer_uptime_ms();
extern "C" void blockos_space_tick(uint64_t now_ms);


namespace preempt {

void to_trap(const InterruptFrame* s, TrapFrame* d) {
    d->rax=s->rax; d->rbx=s->rbx; d->rcx=s->rcx; d->rdx=s->rdx;
    d->rsi=s->rsi; d->rdi=s->rdi; d->rbp=s->rbp;
    d->r8=s->r8; d->r9=s->r9; d->r10=s->r10; d->r11=s->r11;
    d->r12=s->r12; d->r13=s->r13; d->r14=s->r14; d->r15=s->r15;
    d->rip=s->rip; d->cs=s->cs; d->rflags=s->rflags; d->rsp=s->rsp; d->ss=s->ss;
}
void from_trap(const TrapFrame* s, InterruptFrame* d) {
    d->rax=s->rax; d->rbx=s->rbx; d->rcx=s->rcx; d->rdx=s->rdx;
    d->rsi=s->rsi; d->rdi=s->rdi; d->rbp=s->rbp;
    d->r8=s->r8; d->r9=s->r9; d->r10=s->r10; d->r11=s->r11;
    d->r12=s->r12; d->r13=s->r13; d->r14=s->r14; d->r15=s->r15;
    d->rip=s->rip; d->cs=s->cs; d->rflags=s->rflags; d->rsp=s->rsp; d->ss=s->ss;
    /* vector/error_code are left as-is: isr_common discards them with
     * `add $16,%rsp` before iretq, so their values never reach the CPU. */
}
void to_trap(const BlockOSSyscallFrame* s, TrapFrame* d) {
    memcpy(d, s, sizeof(TrapFrame)); /* identical layout */
}
void from_trap(const TrapFrame* s, BlockOSSyscallFrame* d) {
    memcpy(d, s, sizeof(TrapFrame));
}

namespace {

/*
 * Round-robin over process::Process slots. The scheduler deliberately
 * owns no storage of its own beyond this cursor - the saved frame lives
 * in the Process struct, so there is exactly one source of truth per task.
 */
static size_t rr_cursor = 0;

/*
 * Why kernel code is never preempted:
 *
 * The TSS has a single rsp0 (arch/86_64x/hardware_tables.cpp sets one
 * static `user_kernel_stack`). Every ring3 -> ring0 entry starts at the
 * top of that one stack. That is safe as long as at most ONE task is ever
 * inside the kernel at a time, which holds because we only ever switch
 * tasks at a point where the outgoing task's entire kernel-side state has
 * already been copied out into its Process::saved_frame - nothing of it
 * remains on the shared kernel stack.
 *
 * Preempting ring0 code would break that invariant: a half-finished
 * syscall's locals live on the shared kernel stack, and switching away
 * would let another task overwrite them. So we simply don't - a task that
 * is inside a syscall runs to completion, then gets preempted on a later
 * tick once it is back in ring3. Syscalls here are all short and
 * non-blocking, so this costs very little.
 */

static void wake_timed_tasks() {
    const uint64_t now = timer_uptime_ms();
    for (size_t i = 0; i < process::slot_count(); ++i) {
        process::Process* p = process::slot_at(i);
        if (!p || p->state != process::State::BLOCKED || !p->wake_deadline_ms) continue;
        if (now >= p->wake_deadline_ms) p->state = process::State::READY;
    }
}

/*
 * FXSAVE image of a freshly started task: FCW=0x037F, MXCSR=0x1F80
 * (all exceptions masked, default rounding). Built once from the
 * hardware defaults so no hand-written offsets are needed.
 */
static const uint8_t* default_fpu_area() {
    alignas(16) static uint8_t area[512];
    static bool ready = false;
    if (!ready) {
        asm volatile("fninit" ::: "memory");
        uint32_t mxcsr = 0x1F80;
        asm volatile("ldmxcsr %0" :: "m"(mxcsr));
        process::fpu_save_area(area);
        ready = true;
    }
    return area;
}

static process::Process* pick_next(process::Process* skip) {
    size_t n = process::slot_count();
    for (size_t i = 0; i < n; i++) {
        size_t idx = (rr_cursor + 1 + i) % n;
        process::Process* p = process::slot_at(idx);
        if (!p || p == skip) continue;
        if (p->state != process::State::READY) continue;
        rr_cursor = idx;
        return p;
    }
    return nullptr;
}

/* Saves `from`'s state, activates `to`, and returns `to`'s frame to load. */
static bool isolation_ok(const process::Process* p) {
    if (!p || !p->pml4 || !p->frame_valid) return false;
    if (p->saved_frame.cs != 0x1b || p->saved_frame.ss != 0x23) return false;
    if (p->saved_frame.rip == 0 || p->saved_frame.rsp == 0) return false;
    if (p->saved_frame.rsp >= 0x0000800000000000ULL) return false;
    if (p->saved_frame.rip >= 0x0000800000000000ULL) return false;
    return true;
}

static void switch_to(process::Process* from, const TrapFrame* from_state,
                      process::Process* to, TrapFrame* out) {
    if (!isolation_ok(to)) {
        if (to) {
            to->state = process::State::TERMINATED;
            to->frame_valid = false;
        }
        return;
    }
    /* The live FPU/SSE registers belong to `from` (the task that trapped). */
    if (from) {
        process::fpu_save_area(from->fpu_state);
        from->fpu_valid = true;
    }
    if (from && from->state == process::State::RUNNING) {
        from->saved_frame = *from_state;
        from->frame_valid = true;
        from->state = process::State::READY;
    }
    to->state = process::State::RUNNING;
    to->wake_deadline_ms = 0;
    process::set_current(to);
    *out = to->saved_frame;
    if (to->fpu_valid) {
        process::fpu_restore_area(to->fpu_state);
    } else {
        process::fpu_restore_area(default_fpu_area());
        to->fpu_valid = true;
    }
    paging::switch_pml4(to->pml4);
    tls::activate_for_process(to->fs_base);
}

}

bool on_timer(InterruptFrame* f) {
    if (!f) return false;
    const uint64_t now_ms = timer_uptime_ms();
    blockos_space_tick(now_ms);
    wake_timed_tasks();
    progress::tick(now_ms);
    if ((f->cs & 3) == 3) progress::note();  /* user code was running: progress */
    if ((f->cs & 3) != 3) return false;  /* kernel was running - see note above */

    process::Process* cur = process::current();
    process::Process* next = pick_next(cur);
    if (!next) { progress::note_idle(); return false; }  /* nothing runnable: idle, not hung */

    TrapFrame cur_state, next_state;
    to_trap(f, &cur_state);
    if (!isolation_ok(next)) { next->state = process::State::TERMINATED; return false; }
    switch_to(cur, &cur_state, next, &next_state);
    if (next->state != process::State::RUNNING) return false;
    from_trap(&next_state, f);
    return true;
}

bool yield_from_syscall(BlockOSSyscallFrame* f) {
    if (!f) return false;
    process::Process* cur = process::current();
    process::Process* next = pick_next(cur);
    if (!next) return false;

    TrapFrame cur_state, next_state;
    to_trap(f, &cur_state);
    if (!isolation_ok(next)) { next->state = process::State::TERMINATED; return false; }
    switch_to(cur, &cur_state, next, &next_state);
    if (next->state != process::State::RUNNING) return false;
    from_trap(&next_state, f);
    return true;
}

bool block_from_syscall(BlockOSSyscallFrame* f) {
    if (!f) return false;
    process::Process* cur = process::current();
    if (!cur) return false;
    process::Process* next = pick_next(cur);
    if (!next) return false;

    if (!isolation_ok(next)) { next->state = process::State::TERMINATED; return false; }

    TrapFrame cur_state, next_state;
    to_trap(f, &cur_state);
    cur->saved_frame = cur_state;
    cur->frame_valid = true;
    cur->state = process::State::BLOCKED;

    next->state = process::State::RUNNING;
    process::set_current(next);
    next_state = next->saved_frame;
    paging::switch_pml4(next->pml4);
    tls::activate_for_process(next->fs_base);
    from_trap(&next_state, f);
    return true;
}

bool block_until_from_syscall(BlockOSSyscallFrame* f, uint64_t deadline_ms) {
    if (!f) return false;
    process::Process* cur = process::current();
    if (!cur) return false;
    process::Process* next = pick_next(cur);
    if (!next) return false;

    if (!isolation_ok(next)) { next->state = process::State::TERMINATED; return false; }

    TrapFrame cur_state, next_state;
    to_trap(f, &cur_state);
    cur->saved_frame = cur_state;
    cur->frame_valid = true;
    cur->wake_deadline_ms = deadline_ms;
    cur->state = process::State::BLOCKED;

    next->state = process::State::RUNNING;
    next->wake_deadline_ms = 0;
    process::set_current(next);
    next_state = next->saved_frame;
    paging::switch_pml4(next->pml4);
    tls::activate_for_process(next->fs_base);
    from_trap(&next_state, f);
    return true;
}

bool on_exit(BlockOSSyscallFrame* f) {
    if (!f) return false;
    process::Process* cur = process::current();
    if (cur) {
        cur->state = process::State::TERMINATED;
        cur->frame_valid = false;
    }
    process::Process* next = pick_next(cur);
    if (!next) {
        /* Nothing is READY, but a sibling may be asleep on a timeout (poll,
         * nanosleep). Waking the earliest one now lets it re-check its
         * condition instead of the system falling back into the boot
         * context. Its sleep ends early; callers already loop on that. */
        process::Process* sleeper = nullptr;
        for (size_t i = 0; i < process::slot_count(); ++i) {
            process::Process* p = process::slot_at(i);
            if (!p || p == cur || p->state != process::State::BLOCKED || !p->wake_deadline_ms) continue;
            if (!sleeper || p->wake_deadline_ms < sleeper->wake_deadline_ms) sleeper = p;
        }
        if (sleeper) {
            sleeper->state = process::State::READY;
            sleeper->wake_deadline_ms = 0;
            next = sleeper;
        }
    }
    if (!next) {
        process::set_current(nullptr);
        return false;                    /* caller returns into the kernel */
    }

    if (!isolation_ok(next)) {
        next->state = process::State::TERMINATED;
        process::set_current(nullptr);
        return false;
    }

    TrapFrame next_state;
    next->state = process::State::RUNNING;
    process::set_current(next);
    next_state = next->saved_frame;
    paging::switch_pml4(next->pml4);
    tls::activate_for_process(next->fs_base);
    from_trap(&next_state, f);
    return true;
}

}
