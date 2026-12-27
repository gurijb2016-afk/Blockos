#include "hardware_tables.hpp"
#include "irq.hpp"
#include "isr_stubs.hpp"
#include "libc/include/stdio.h"
#include "drivers/serial.hpp"
#define SERLOG(...) do{ char b_[256]; snprintf(b_,sizeof b_,__VA_ARGS__); serial::write_string(b_); }while(0)
#include "libc/include/string.h"
#include "preempt.hpp"
#include "process.hpp"
#include "paging.hpp"
#include "input_bridge.hpp"
extern "C" void reload_segments();
extern "C" void blockos_syscall_entry();
extern "C" void blockos_syscall_msr_init(uint64_t);
__attribute__((aligned(4096))) static GDTEntry gdt[7]; static GDTDescriptor gdt_desc; __attribute__((aligned(16))) static IDTEntry idt[256]; __attribute__((aligned(16))) static TSS tss; __attribute__((aligned(16))) static uint8_t df_stack[8192]; __attribute__((aligned(16))) static uint8_t user_kernel_stack[16384];
HardwareTablesManager cpu_tables;
void HardwareTablesManager::register_stubs(){for(int i=0;i<256;i++)register_interrupt_handler(i,(void*)default_stubs[i],0x8E);register_interrupt_handler(128,(void*)blockos_syscall_entry,0xEE);}
void HardwareTablesManager::init(){setup_cpu_security();register_stubs();idt[8].ist=1;load_idt();pic_remap();pit_init(500);__asm__ volatile("sti");}
void HardwareTablesManager::setup_cpu_security(){__asm__ volatile("cli");gdt[0]={0,0,0,0,0,0};gdt[1]={0,0,0,0x9A,0x20,0};gdt[2]={0,0,0,0x92,0,0};gdt[3]={0,0,0,0xFA,0x20,0};gdt[4]={0,0,0,0xF2,0,0};setup_tss();gdt_desc.limit=sizeof(gdt)-1;gdt_desc.base=(uint64_t)&gdt;__asm__ volatile("lgdt %0"::"m"(gdt_desc));reload_segments();__asm__ volatile("ltr %w0"::"r"((uint16_t)0x28)); blockos_syscall_msr_init((uint64_t)user_kernel_stack+sizeof(user_kernel_stack));}
void HardwareTablesManager::setup_tss(){memset(&tss,0,sizeof(tss));tss.rsp0=(uint64_t)user_kernel_stack+sizeof(user_kernel_stack);tss.ist1=(uint64_t)df_stack+sizeof(df_stack);tss.iomap_base=sizeof(tss);uint64_t b=(uint64_t)&tss;uint32_t l=sizeof(tss)-1;gdt[5]={(uint16_t)(l&0xffff),(uint16_t)(b&0xffff),(uint8_t)((b>>16)&0xff),0x89,(uint8_t)((l>>16)&0x0f),(uint8_t)((b>>24)&0xff)};gdt[6]={0,(uint16_t)((b>>32)&0xffff),(uint8_t)((b>>48)&0xff),0,0,(uint8_t)((b>>56)&0xff)};}

/*
 * InterruptFrame now lives in preempt.hpp so the scheduler and this
 * handler cannot drift apart - a mismatch between the two would corrupt
 * every saved register on a task switch, which is exactly the kind of bug
 * that is near-impossible to find after the fact.
 */
extern "C" void blockos_panic_flush(void);
/* Last CPU exception, so the boot path can report why a process ended. */
extern "C" {
volatile uint64_t blockos_fault_vector = 0;
volatile uint64_t blockos_fault_seen = 0;   /* set on any CPU exception (vector 0 is #DE) */
volatile uint64_t blockos_fault_error = 0;
volatile uint64_t blockos_fault_rip = 0;
volatile uint64_t blockos_fault_cr2 = 0;
volatile uint64_t blockos_fault_bt[12];
volatile uint64_t blockos_fault_bt_count = 0;
volatile uint64_t blockos_fault_proc[5];
volatile uint64_t blockos_fault_proc_valid = 0;
}
extern "C" void blockos_user_return();
extern "C" uint64_t blockos_user_saved_rsp;

static const char* exception_name(uint64_t v){
    switch(v){
        case 0: return "divide error";
        case 6: return "invalid opcode";
        case 8: return "double fault";
        case 13: return "general protection";
        case 14: return "page fault";
        default: return "CPU exception";
    }
}

extern "C" void interrupt_handler_c(InterruptFrame* f){
    if(f->vector<32){
        uint64_t cr2 = 0;
        if(f->vector==14) __asm__ volatile("mov %%cr2,%0":"=r"(cr2));
        const bool from_user = (f->cs & 3) == 3;
        blockos_fault_vector = f->vector;
        blockos_fault_seen = 1;
        blockos_fault_error = f->error_code;
        blockos_fault_rip = f->rip;
        blockos_fault_cr2 = cr2;
        printf("\n*** BlockOS %s ***\n", from_user ? "PROCESS FAULT" : "KERNEL PANIC");
        printf("%s (vector %llu) error=0x%llx rip=0x%llx",
               exception_name(f->vector), f->vector, f->error_code, f->rip);
        if(f->vector==14) printf(" cr2=0x%llx", cr2);
        printf("\n");
        if(from_user){ if(auto* fp=process::current()){ const uint8_t* ip_=(const uint8_t*)(uintptr_t)f->rip; { extern const char* (*g_map_name_lookup)(uint64_t, uint64_t*); uint64_t o_=0; const char* nm_=g_map_name_lookup?g_map_name_lookup(f->rip,&o_):nullptr; SERLOG("BLOCKOS-RIPMAP rip=%llx file=%s off=%llx\n",(unsigned long long)f->rip,nm_?nm_:"-",(unsigned long long)o_); } { uint64_t bs_[2]={f->rbx-64,f->rsp}; for(int q=0;q<2;++q){ uint64_t b_=bs_[q]; if(!paging::is_user_range(b_,160,false)) continue; for(int k=0;k<20;++k){ uint64_t a_=b_+8*k; SERLOG("BLOCKOS-MEM[%d] +%d=%llx\n",q,8*k,(unsigned long long)*(uint64_t*)(uintptr_t)a_); } } }
        SERLOG("BLOCKOS-PTE cr2=%llx pte=%llx err=%llx rip=%llx rax=%llx rbx=%llx rdi=%llx rsi=%llx rdx=%llx rcx=%llx code=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",(unsigned long long)cr2,(unsigned long long)paging::pte_of(fp->pml4,cr2),(unsigned long long)f->error_code,(unsigned long long)f->rip,(unsigned long long)f->rax,(unsigned long long)f->rbx,(unsigned long long)f->rdi,(unsigned long long)f->rsi,(unsigned long long)f->rdx,(unsigned long long)f->rcx,ip_[0],ip_[1],ip_[2],ip_[3],ip_[4],ip_[5],ip_[6],ip_[7],ip_[8],ip_[9],ip_[10],ip_[11]); } }
        if(!from_user){
            printf("CPU halted.\n");
            blockos_panic_flush();
            for(;;)__asm__ volatile("cli;hlt");
        }
        /* User-mode fault: end the process through the same return path as
         * exit(), then report it. The kernel's caller then stops the system. */
        /* Return-address chain of the faulting user code (rbp frame links), printed raw:
         * map each address to a loaded library with the file-mapping trace. */
        {
            uint64_t bp = f->rbp;
            /* Capture the faulting process's brk/mmap state now, before the process is torn down. */
            if (auto* fp = process::current()) {
                blockos_fault_proc[0] = fp->pid;
                blockos_fault_proc[1] = fp->brk_base;
                blockos_fault_proc[2] = fp->brk_current;
                blockos_fault_proc[3] = fp->brk_mapped;
                blockos_fault_proc[4] = fp->mmap_next;
                blockos_fault_proc_valid = 1;
            }
            printf("backtrace:");
            blockos_fault_bt_count = 0;
            for (int i = 0; i < 12; ++i) {
                if (!bp || (bp & 7) || !paging::is_user_range(bp, 16, false)) break;
                uint64_t ret = *(uint64_t*)(uintptr_t)(bp + 8);
                blockos_fault_bt[blockos_fault_bt_count++] = ret;
                printf(" 0x%llx", ret);
                { extern const char* (*g_map_name_lookup)(uint64_t, uint64_t*); uint64_t o_=0; const char* nm_=g_map_name_lookup?g_map_name_lookup(ret,&o_):nullptr; SERLOG("BLOCKOS-BTMAP i=%d ret=%llx file=%s off=%llx\n",i,(unsigned long long)ret,nm_?nm_:"-",(unsigned long long)o_); }
                uint64_t next = *(uint64_t*)(uintptr_t)bp;
                if (next <= bp) break;
                bp = next;
            }
            printf("\n");
        }
        printf("process terminated.\n");
        blockos_panic_flush();
        f->rip = (uint64_t)(uintptr_t)&blockos_user_return;
        f->cs = 0x08;
        f->ss = 0x10;
        f->rsp = blockos_user_saved_rsp;
        f->rflags = 0x202;
        return;
    }
    if(f->vector<48){
        if(f->vector==32) {
            pit_handler_c();
        } else {
            if(f->vector==33 || f->vector==44) blockos::input::poll_hardware();
            pic_send_eoi((uint8_t)f->vector);
        }

        /* EOI is sent BEFORE switching, so the PIC is ready for the next
         * tick regardless of which task we return into. on_timer() only
         * acts when the interrupted code was ring3 and another task is
         * READY; otherwise the frame is untouched and isr_common's iretq
         * resumes exactly what was running. */
        if(f->vector==32) preempt::on_timer(f);
    }
}

void HardwareTablesManager::register_interrupt_handler(uint8_t v,void* h,uint8_t flags){uint64_t a=(uint64_t)h;idt[v].isr_low=a&0xffff;idt[v].cs_selector=0x08;idt[v].ist=0;idt[v].attributes=flags;idt[v].isr_mid=(a>>16)&0xffff;idt[v].isr_high=(a>>32)&0xffffffff;idt[v].reserved=0;}
void HardwareTablesManager::load_idt(){IDTR x={sizeof(idt)-1,(uint64_t)&idt};asm volatile("lidt %0"::"m"(x));}
