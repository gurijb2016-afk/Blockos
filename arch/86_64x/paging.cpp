#include "paging.hpp"
#include "dma.hpp"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "libc/include/stdio.h"
#include "drivers/serial.hpp"
#include "allocator.hpp"
#define SERLOG(...) do{ char b_[256]; snprintf(b_,sizeof b_,__VA_ARGS__); serial::write_string(b_); }while(0)

static const uint64_t PTE_PRESENT  = 1ULL << 0;
static const uint64_t PTE_WRITABLE = 1ULL << 1;
static const uint64_t PTE_USER     = 1ULL << 2;
static const uint64_t PTE_PWT      = 1ULL << 3;
static const uint64_t PTE_PCD      = 1ULL << 4;
static const uint64_t PTE_NX       = 1ULL << 63;
static const uint64_t ADDR_MASK    = 0x000ffffffffff000ULL;
static const uint64_t PAGE_MASK    = ~0xFFFULL;

static inline uint64_t idx(uint64_t v, int level) {
    return (v >> (12 + (level - 1) * 9)) & 0x1ffULL;
}

/* Frame accounting by the caller that asked for them: 0 other, 1 mmap, 2 brk. */
uint64_t g_frame_stats[4] = {0,0,0,0};
int g_frame_tag = 0;
void* paging::alloc_page() {
    void* p = dma::alloc(4096, 4096);
    if (p) { memset(p, 0, 4096); g_frame_stats[g_frame_tag]++; }
    return p;
}

uint64_t paging::create_pml4() {
    void* p = paging::alloc_page();
    return (uint64_t)(uintptr_t)p;
}

uint64_t paging::create_user_pml4() {
    // A user address space still needs the kernel mappings. Clone the
    // currently active PML4 so kernel code, interrupt/CPU state, and
    // shared kernel services remain mapped while user pages are added.
    return paging::clone_current_pml4();
}

/* Deep-copies one paging level. Only the table pages are duplicated; leaf
 * entries (4 KB pages and 2 MB/1 GB huge pages) are copied as-is, so the
 * physical user pages stay shared with the source address space, which is
 * the vfork-style sharing fork relies on. Each new space must own its
 * PDPT/PD/PT pages, because map_4k/table() add entries and set flags in
 * them; a shallow copy of the PML4 page alone let a new ELF image overwrite
 * the parent's low mappings (both link at 0x400000). */
static uint64_t clone_table_level(uint64_t src_phys, int level) {
    void* np = paging::alloc_page();
    if (!np) return 0;
    const uint64_t* s = (const uint64_t*)(uintptr_t)src_phys;
    uint64_t* d = (uint64_t*)np;
    for (uint64_t i = 0; i < 512; i++) {
        uint64_t e = s[i];
        if (!(e & PTE_PRESENT)) continue;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (is_table) {
            uint64_t child = clone_table_level(e & ADDR_MASK, level - 1);
            if (!child) return 0;
            d[i] = (child & ADDR_MASK) | (e & 0xFFFULL) | (e & (1ULL << 63));
        } else if (e & PTE_USER) {
            /* User leaves are never inherited: a new space starts with kernel
             * mappings only and maps its own pages. */
            continue;
        } else {
            d[i] = e;
        }
    }
    return (uint64_t)(uintptr_t)np;
}

uint64_t paging::clone_current_pml4() {
    uint64_t cur = paging::read_cr3() & ADDR_MASK;
    if (!cur) return 0;
    return clone_table_level(cur, 4);
}

/*
 * Fork clones all page-table levels and makes a private copy of each 4 KB user
 * leaf. The allocator API does not expose heap ownership/range checks, so this
 * code deliberately does not attempt to identify or free arbitrary user leaf
 * physical addresses (which may be MMIO). Private copies are allocated with
 * dma::alloc and are valid for ordinary RAM-backed user mappings.
 */
static uint64_t clone_table_fork(uint64_t src_phys, int level) {
    void* np = paging::alloc_page();
    if (!np) return 0;

    const uint64_t* s = (const uint64_t*)(uintptr_t)src_phys;
    uint64_t* d = (uint64_t*)np;

    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t e = s[i];
        if (!(e & PTE_PRESENT)) continue;

        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (is_table) {
            uint64_t child = clone_table_fork(e & ADDR_MASK, level - 1);
            if (!child) {
                dma::free(np);
                return 0;
            }
            d[i] = (child & ADDR_MASK) | (e & 0xFFFULL) | (e & PTE_NX);
        } else if (level == 1 && (e & PTE_USER)) {
            void* pg = paging::alloc_page();
            if (!pg) {
                dma::free(np);
                return 0;
            }
            memcpy(pg, (const void*)(uintptr_t)(e & ADDR_MASK), 4096);
            d[i] = ((uint64_t)(uintptr_t)pg & ADDR_MASK) |
                    (e & 0xFFFULL) | (e & PTE_NX);
        } else {
            /* Preserve kernel mappings and huge leaves unchanged. */
            d[i] = e;
        }
    }
    return (uint64_t)(uintptr_t)np;
}

uint64_t paging::clone_for_fork(uint64_t src_pml4) {
    if (!src_pml4) return 0;
    return clone_table_fork(src_pml4 & ADDR_MASK, 4);
}

/*
 * Destroy only page-table pages. The allocator has no pointer-ownership query,
 * so freeing user leaf physical addresses here could release MMIO or memory
 * owned by another subsystem. User leaf pages are intentionally not freed.
 */
static void destroy_level(uint64_t phys, int level) {
    const uint64_t* t = (const uint64_t*)(uintptr_t)phys;
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) continue;

        uint64_t addr = e & ADDR_MASK;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (is_table) {
            destroy_level(addr, level - 1);
        }
    }
    if (level > 1) dma::free((void*)(uintptr_t)phys);
}

/* Diagnostics: count user leaf pages in address space a also mapped in b. */
static bool has_user_leaf(uint64_t phys, int level, uint64_t pa) {
    const uint64_t* t = (const uint64_t*)(uintptr_t)phys;
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) continue;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (is_table) {
            if (has_user_leaf(e & ADDR_MASK, level - 1, pa)) return true;
        } else if (level == 1 && (e & PTE_USER) && (e & ADDR_MASK) == pa) {
            return true;
        }
    }
    return false;
}

static uint64_t count_user_leaves(uint64_t phys, int level, uint64_t other) {
    const uint64_t* t = (const uint64_t*)(uintptr_t)phys;
    uint64_t n = 0;
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) continue;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (is_table) {
            n += count_user_leaves(e & ADDR_MASK, level - 1, other);
        } else if (level == 1 && (e & PTE_USER) &&
                   has_user_leaf(other, 4, e & ADDR_MASK)) {
            ++n;
        }
    }
    return n;
}

uint64_t paging::count_shared_user_leaves(uint64_t a, uint64_t b) {
    if (!a || !b) return 0;
    return count_user_leaves(a & ADDR_MASK, 4, b & ADDR_MASK);
}

/* Diagnostics: table pages of `a` that some other space also points to. */
static bool has_table_ptr(uint64_t phys, int level, uint64_t tp) {
    const uint64_t* t = (const uint64_t*)(uintptr_t)phys;
    for (uint64_t i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) continue;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (!is_table) continue;
        if ((e & ADDR_MASK) == tp) return true;
        if (has_table_ptr(e & ADDR_MASK, level - 1, tp)) return true;
    }
    return false;
}
static uint64_t count_shared_tables_rec(uint64_t phys, int level, uint64_t other) {
    const uint64_t* t = (const uint64_t*)(uintptr_t)phys;
    uint64_t n = 0;
    for (uint64_t i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) continue;
        bool is_table = (level > 1) && (level == 4 || !(e & (1ULL << 7)));
        if (!is_table) continue;
        if (has_table_ptr(other, 4, e & ADDR_MASK)) n++;
        n += count_shared_tables_rec(e & ADDR_MASK, level - 1, other);
    }
    return n;
}
uint64_t paging::count_shared_tables(uint64_t a, uint64_t b) {
    if (!a || !b) return 0;
    return count_shared_tables_rec(a & ADDR_MASK, 4, b & ADDR_MASK);
}

void paging::destroy_user_space(uint64_t pml4_phys) {
    uint64_t root = pml4_phys & ADDR_MASK;
    if (!root) return;
    /* destroy_level(…, 4) frees the root table itself. */
    destroy_level(root, 4);
}

static bool table(uint64_t phys, uint64_t i, uint64_t flags, uint64_t*& out) {
    uint64_t* t = (uint64_t*)(uintptr_t)phys;
    uint64_t e = t[i];
    /* Firmware identity maps use 2MB pages. Those entries have PS=1 and their
     * address is a physical page, not a page-table pointer. Split them into
     * 512 x 4KB PTEs with identical permissions before descending. */
    if ((e & PTE_PRESENT) && (e & (1ULL << 7))) {
        void* np = dma::alloc(4096, 4096);
        if (!np) return false;
        memset(np, 0, 4096);
        uint64_t* pt = (uint64_t*)np;
        uint64_t base = e & 0x000fffffffe00000ULL;
        uint64_t keep = e & (PTE_WRITABLE | PTE_USER | PTE_PWT | PTE_PCD | PTE_NX);
        for (uint64_t j = 0; j < 512; j++) pt[j] = (base + (j << 12)) | keep | PTE_PRESENT;
        t[i] = ((uint64_t)(uintptr_t)np & ADDR_MASK) | PTE_PRESENT | PTE_WRITABLE | (e & PTE_USER);
        e = t[i];
    }
    if (!(e & PTE_PRESENT)) {
        void* p = dma::alloc(4096,4096);
        if (!p) return false;
        memset(p,0,4096);
        uint64_t f = PTE_PRESENT | PTE_WRITABLE | (flags & PTE_USER);
        t[i] = ((uint64_t)(uintptr_t)p & ADDR_MASK) | f;
        out=(uint64_t*)(uintptr_t)p;
        return true;
    }
    if (flags & PTE_USER) t[i] |= PTE_USER;
    if (flags & PTE_WRITABLE) t[i] |= PTE_WRITABLE;
    out=(uint64_t*)(uintptr_t)(e & ADDR_MASK);
    return true;
}

bool paging::map_4k(uint64_t pml4_phys,uint64_t vaddr,uint64_t paddr,uint64_t flags) {
    if (!pml4_phys || (vaddr & 0xfff) || (paddr & 0xfff)) return false;
    uint64_t* a=nullptr; uint64_t* b=nullptr; uint64_t* c=nullptr;
    if (!table(pml4_phys,idx(vaddr,4),flags,a)) return false;
    if (!table((uint64_t)(uintptr_t)a,idx(vaddr,3),flags,b)) return false;
    if (!table((uint64_t)(uintptr_t)b,idx(vaddr,2),flags,c)) return false;
    uint64_t* pt=c;
    pt[idx(vaddr,1)] = (paddr & ADDR_MASK) | (flags & (PTE_WRITABLE|PTE_USER|PTE_PWT|PTE_PCD|PTE_NX)) | PTE_PRESENT;
    /* A remapped page may still be cached in the TLB (e.g. after mmap touched it). */
    asm volatile("invlpg (%0)"::"r"((void*)(uintptr_t)vaddr):"memory");
    return true;
}

bool paging::unmap_4k(uint64_t pml4_phys,uint64_t vaddr) {
    if (!pml4_phys || (vaddr & 0xfff)) return false;
    uint64_t* pml4=(uint64_t*)(uintptr_t)pml4_phys;
    uint64_t e=pml4[idx(vaddr,4)]; if (!(e&PTE_PRESENT)) return false;
    uint64_t* pdpt=(uint64_t*)(uintptr_t)(e&ADDR_MASK);
    e=pdpt[idx(vaddr,3)]; if (!(e&PTE_PRESENT)) return false;
    uint64_t* pd=(uint64_t*)(uintptr_t)(e&ADDR_MASK);
    e=pd[idx(vaddr,2)]; if (!(e&PTE_PRESENT)) return false;
    uint64_t* pt=(uint64_t*)(uintptr_t)(e&ADDR_MASK);
    pt[idx(vaddr,1)] = 0;
    asm volatile("invlpg (%0)"::"r"((void*)(uintptr_t)vaddr):"memory");
    return true;
}

uint64_t paging::read_cr3(){uint64_t x; asm volatile("mov %%cr3,%0":"=r"(x)); return x & ADDR_MASK;}
void paging::switch_pml4(uint64_t pml4_phys){asm volatile("mov %0,%%cr3"::"r"(pml4_phys&ADDR_MASK):"memory");}

static bool walk_leaf(uint64_t pml4_phys, uint64_t vaddr, uint64_t*& out_pte);
static void own_frame(void* p);

/* All-or-nothing: on failure, unmap and free every page this call mapped, so a
 * failed brk/mmap does not leave half-mapped ranges that make the next attempt fail. */
bool paging::map_user_range(uint64_t pml4,uint64_t base,size_t len,uint64_t flags){
    if (!len || base+len<base) return false;
    uint64_t start=base&PAGE_MASK, end=(base+len+0xfffULL)&PAGE_MASK;
    if (end<start) return false;
    uint64_t a=start;
    for(;a<end;a+=0x1000){
        void* p=alloc_page();
        if(!p || !map_4k(pml4,a,(uint64_t)(uintptr_t)p,flags|PTE_USER)){
            if(p) dma::free(p);
            SERLOG("BLOCKOS-MAP fail va=0x%llx done=%llu of=%llu p=%d\n",(unsigned long long)a,(unsigned long long)((a-start)>>12),(unsigned long long)((end-start)>>12),p?1:0);
            for(uint64_t r=start;r<a;r+=0x1000){
                uint64_t* pte=nullptr;
                if(walk_leaf(pml4,r,pte) && pte){
                    void* f=(void*)(uintptr_t)(*pte & ADDR_MASK);
                    unmap_4k(pml4,r);
                    dma::free(f);
                }
            }
            return false;
        }
        own_frame(p);
    }
    return true;
}

static bool walk_leaf(uint64_t pml4_phys, uint64_t vaddr, uint64_t*& out_pte) {
    if (!pml4_phys || (vaddr & ~0x00007fffffffffffULL)) return false;
    uint64_t* pml4 = (uint64_t*)(uintptr_t)(pml4_phys & ADDR_MASK);
    uint64_t e = pml4[idx(vaddr, 4)];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return false;
    uint64_t* pdpt = (uint64_t*)(uintptr_t)(e & ADDR_MASK);
    e = pdpt[idx(vaddr, 3)];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return false;
    uint64_t* pd = (uint64_t*)(uintptr_t)(e & ADDR_MASK);
    e = pd[idx(vaddr, 2)];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return false;
    uint64_t* pt = (uint64_t*)(uintptr_t)(e & ADDR_MASK);
    e = pt[idx(vaddr, 1)];
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) return false;
    out_pte = pt + idx(vaddr, 1);
    return true;
}

uint16_t paging::g_alloc_owner = 0;
const char* (*g_map_name_lookup)(uint64_t, uint64_t*) = nullptr;
static uint16_t g_frame_owner[262144];   /* one slot per 4 KB frame of the 1 GB kernel heap */
static int frame_slot(uint64_t phys){ uint64_t b=allocator::heap_begin(); if(phys<b) return -1; uint64_t i=(phys-b)>>12; return i<262144?(int)i:-1; }
static void own_frame(void* p){ int i=frame_slot((uint64_t)(uintptr_t)p); if(i>=0) g_frame_owner[i]=paging::g_alloc_owner; }
bool paging::unmap_free(uint64_t pml4, uint64_t va, uint16_t pid){
    uint64_t* pte=nullptr; uint64_t phys=0;
    if(walk_leaf(pml4,va&PAGE_MASK,pte) && pte && (*pte & PTE_PRESENT)) phys=*pte & ADDR_MASK;
    bool ok=unmap_4k(pml4,va&PAGE_MASK);
    int i=phys?frame_slot(phys):-1;
    if(i>=0 && pid && g_frame_owner[i]==pid){ g_frame_owner[i]=0; dma::free((void*)(uintptr_t)phys); }
    return ok;
}
void paging::free_owned_frames(uint16_t pid){
    if(!pid) return;
    uint64_t b=allocator::heap_begin();
    for(uint64_t i=0;i<262144;i++) if(g_frame_owner[i]==pid){ g_frame_owner[i]=0; dma::free((void*)(uintptr_t)(b+(i<<12))); }
}
uint64_t paging::pte_of(uint64_t pml4, uint64_t va){ uint64_t* pte=nullptr; if(!walk_leaf(pml4,va&PAGE_MASK,pte)) return 0; return *pte; }

bool paging::protect_user_range(uint64_t pml4, uint64_t base, size_t len, uint64_t flags) {
    if (!pml4 || !len) return false;
    if (base > 0x00007fffffffffffULL) return false;
    uint64_t end_addr = base + (uint64_t)len;
    if (end_addr < base || end_addr > 0x0000800000000000ULL) return false;

    uint64_t first = base & PAGE_MASK;
    uint64_t last = (end_addr - 1ULL) & PAGE_MASK;

    // Validate the complete range first so a failure cannot leave only part
    // of the requested region with changed permissions.
    for (uint64_t page = first;; page += 0x1000ULL) {
        uint64_t* pte = nullptr;
        if (!walk_leaf(pml4, page, pte)) return false;
        if (page == last) break;
        if (page > last - 0x1000ULL) return false;
    }

    const uint64_t leaf_flags = PTE_WRITABLE | PTE_USER | PTE_PWT | PTE_PCD | PTE_NX;
    for (uint64_t page = first;; page += 0x1000ULL) {
        uint64_t* pte = nullptr;
        if (!walk_leaf(pml4, page, pte)) return false;
        uint64_t old = *pte;
        uint64_t next = (old & ADDR_MASK) | PTE_PRESENT | (flags & leaf_flags);
        next |= PTE_USER;
        *pte = next;

        if (page == last) break;
        if (page > last - 0x1000ULL) return false;
    }

    if ((paging::read_cr3() & ADDR_MASK) == (pml4 & ADDR_MASK)) {
        for (uint64_t page = first;; page += 0x1000ULL) {
            asm volatile("invlpg (%0)" :: "r"((void*)(uintptr_t)page) : "memory");
            if (page == last) break;
            if (page > last - 0x1000ULL) break;
        }
    }
    return true;
}

static bool user_page(uint64_t v,bool write){
    uint64_t cr3=paging::read_cr3(); if(!cr3) return false;
    uint64_t* pml4=(uint64_t*)(uintptr_t)cr3; uint64_t e=pml4[idx(v,4)]; if(!(e&PTE_PRESENT)||!(e&PTE_USER)) return false;
    uint64_t* pdpt=(uint64_t*)(uintptr_t)(e&ADDR_MASK); e=pdpt[idx(v,3)]; if(!(e&PTE_PRESENT)||!(e&PTE_USER)) return false;
    uint64_t* pd=(uint64_t*)(uintptr_t)(e&ADDR_MASK); e=pd[idx(v,2)]; if(!(e&PTE_PRESENT)||!(e&PTE_USER)) return false;
    uint64_t* pt=(uint64_t*)(uintptr_t)(e&ADDR_MASK); e=pt[idx(v,1)]; if(!(e&PTE_PRESENT)||!(e&PTE_USER)) return false;
    return !write || (e&PTE_WRITABLE);
}

bool paging::is_user_range(uint64_t addr,size_t len,bool write){
    if (!len || addr+len<addr) return false;
    uint64_t end=addr+len-1;
    if (end>0x00007fffffffffffULL) return false;
    /* Check exactly the pages [addr, end]. The old loop also probed the page
     * after `end`, so a buffer ending on the last mapped page (e.g. a local at
     * the top of the user stack) wrongly failed with EFAULT. */
    for(uint64_t p=addr&PAGE_MASK; p<=(end&PAGE_MASK); p+=0x1000){ if(!user_page(p,write)) return false; }
    return true;
}

bool paging::init_paging(){ return paging::read_cr3()!=0; }

/*
 * Build the kernel's own identity map and switch to it.
 *
 * The firmware's page tables are not ours: some of their pages are mapped
 * read-only, so writing a page-table entry faults. This builds a fresh table
 * tree from the allocator heap (plain RW memory we own):
 *   PML4[0] -> PDPT -> one PD per GB -> 512 x 2 MB entries
 * covering physical 0 .. max_phys. The 32-bit MMIO hole (>= 3 GB) is mapped
 * uncacheable so device registers behave. User mappings later split these
 * 2 MB pages on demand (see table()).
 */
bool paging::install_kernel_identity_map(uint64_t max_phys) {
    const uint64_t GB = 1ULL << 30;
    const uint64_t MB2 = 1ULL << 21;
    const uint64_t MMIO_START = 0xC0000000ULL;

    uint64_t gigs = (max_phys + GB - 1) / GB;
    if (gigs == 0) gigs = 1;
    if (gigs > 64) return false;   /* 64 GB is far beyond this kernel's targets */

    uint64_t* pml4 = (uint64_t*)alloc_page();
    uint64_t* pdpt = (uint64_t*)alloc_page();
    if (!pml4 || !pdpt) return false;

    pml4[0] = ((uint64_t)(uintptr_t)pdpt & ADDR_MASK) | PTE_PRESENT | PTE_WRITABLE;

    for (uint64_t g = 0; g < gigs; ++g) {
        uint64_t* pd = (uint64_t*)alloc_page();
        if (!pd) return false;
        pdpt[g] = ((uint64_t)(uintptr_t)pd & ADDR_MASK) | PTE_PRESENT | PTE_WRITABLE;
        for (uint64_t i = 0; i < 512; ++i) {
            uint64_t phys = g * GB + i * MB2;
            uint64_t f = PTE_PRESENT | PTE_WRITABLE | (1ULL << 7); /* PS = 2 MB */
            if (phys >= MMIO_START) f |= PTE_PWT | PTE_PCD;
            pd[i] = phys | f;
        }
    }

    switch_pml4((uint64_t)(uintptr_t)pml4);
    return true;
}

bool paging::map_mmio_range(uint64_t phys_base, size_t len) {
    if (!phys_base || !len) return false;
    uint64_t cr3 = read_cr3();
    if (!cr3) return false;
    uint64_t start = phys_base & PAGE_MASK;
    uint64_t end = (phys_base + len + 0xFFFULL) & PAGE_MASK;
    for (uint64_t p = start; p < end; p += 0x1000ULL) {
        if (!map_4k(cr3, p, p, PTE_WRITABLE | PTE_PWT | PTE_PCD))
            return false;
    }
    return true;
}

/*
 * Program x86-64 IA32_PAT MSR (0x277) so PAT index 1 (PWT=1, PCD=0, PAT=0) is
 * Write-Combining (WC = 0x01) instead of Write-Through (WT = 0x04), then map
 * the GOP framebuffer physical range as WC in the kernel identity map.
 * This turns uncacheable (UC) VRAM writes into burst-combined writes (10-50x faster
 * in both bare-metal and hypervisors like VirtualBox, VMware, Hyper-V, QEMU).
 */
static void setup_pat_wc() {
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 16)) == 0) return; /* CPUID.01h:EDX.PAT[16] */

    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x277u));
    /* PAT0=WB(06), PAT1=WC(01), PAT2=UC-(07), PAT3=UC(00) */
    lo = (lo & ~0x0000FF00u) | 0x00000100u;
    __asm__ volatile("wrmsr" :: "a"(lo), "d"(hi), "c"(0x277u) : "memory");
}

bool paging::mark_framebuffer_wc(uint64_t phys_base, size_t len) {
    if (!phys_base || !len) return false;
    setup_pat_wc();
    uint64_t cr3 = read_cr3();
    if (!cr3) return false;
    uint64_t start = phys_base & PAGE_MASK;
    uint64_t end = (phys_base + len + 0xFFFULL) & PAGE_MASK;
    for (uint64_t p = start; p < end; p += 0x1000ULL) {
        if (!map_4k(cr3, p, p, PTE_WRITABLE | PTE_PWT)) /* PWT=1, PCD=0 -> PAT1 (WC) */
            return false;
    }
    return true;
}

/* Maps only the pages of [base,base+len) that are not present yet (used by mprotect for
 * lazily reserved PROT_NONE ranges). Already-present pages keep their frames. */
bool paging::map_user_missing(uint64_t pml4, uint64_t base, size_t len, uint64_t flags) {
    if (!len || base+len<base) return false;
    uint64_t start=base&PAGE_MASK, end=(base+len+0xfffULL)&PAGE_MASK;
    for(uint64_t a=start;a<end;a+=0x1000){
        uint64_t* pte=nullptr;
        if(walk_leaf(pml4,a,pte) && pte && (*pte & PTE_PRESENT)) continue;
        void* p=alloc_page();
        if(!p) return false;
        if(!map_4k(pml4,a,(uint64_t)(uintptr_t)p,flags|PTE_USER)){ dma::free(p); return false; }
        own_frame(p);
    }
    return true;
}
