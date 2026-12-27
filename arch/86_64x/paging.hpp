#pragma once
#include <stdint.h>
#include <stddef.h>

namespace paging {
bool init_paging();
bool install_kernel_identity_map(uint64_t max_phys);
bool map_mmio_range(uint64_t phys_base, size_t len);
bool mark_framebuffer_wc(uint64_t phys_base, size_t len);
void* alloc_page();
uint64_t create_pml4();
uint64_t create_user_pml4();
uint64_t clone_current_pml4();
/* fork(): new tables plus private copies of every writable user page. */
uint64_t clone_for_fork(uint64_t src_pml4);
bool map_4k(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags);
bool unmap_4k(uint64_t pml4_phys, uint64_t vaddr);
void switch_pml4(uint64_t pml4_phys);
uint64_t read_cr3();
bool is_user_range(uint64_t addr, size_t len, bool write);
bool map_user_range(uint64_t pml4_phys, uint64_t base, size_t len, uint64_t flags);
bool protect_user_range(uint64_t pml4_phys, uint64_t base, size_t len, uint64_t flags);
bool map_user_missing(uint64_t pml4_phys, uint64_t base, size_t len, uint64_t flags);
uint64_t pte_of(uint64_t pml4_phys, uint64_t va);
/* Frame ownership: frames mapped by map_user_range/map_user_missing while g_alloc_owner is set
 * are tagged with that pid; only tagged frames are freed by unmap_free and free_owned_frames. */
extern uint16_t g_alloc_owner;
bool unmap_free(uint64_t pml4_phys, uint64_t va, uint16_t pid);
void free_owned_frames(uint16_t pid);
uint64_t count_shared_user_leaves(uint64_t a, uint64_t b);
uint64_t count_shared_tables(uint64_t a, uint64_t b);
void destroy_user_space(uint64_t pml4_phys);
}
