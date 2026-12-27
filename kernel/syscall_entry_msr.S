/* SYSCALL (0F 05) entry. The CPU does not switch stacks or save the user rsp for us, so this
 * stub switches to the kernel stack, builds the same frame layout the int 0x80 path uses
 * (BlockOSSyscallFrame: rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15,rip,cs,rflags,rsp,ss) and returns
 * with iretq. SYSCALL leaves rcx = user rip and r11 = user rflags. */
.text
.globl blockos_syscall_msr_entry
.type blockos_syscall_msr_entry,@function
blockos_syscall_msr_entry:
    mov %rsp, blockos_user_rsp_tmp(%rip)
    mov blockos_syscall_kstack_top(%rip), %rsp
    push $0x23                          /* ss */
    pushq blockos_user_rsp_tmp(%rip)    /* rsp */
    push %r11                           /* rflags */
    push $0x1b                          /* cs */
    push %rcx                           /* rip */
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rbx
    push %rax
    mov %rsp, %rdi
    cld
    call blockos_syscall_dispatch_frame
    pop %rax
    pop %rbx
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rbp
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    iretq
.size blockos_syscall_msr_entry,.-blockos_syscall_msr_entry

.bss
.align 8
.globl blockos_user_rsp_tmp
blockos_user_rsp_tmp: .skip 8
