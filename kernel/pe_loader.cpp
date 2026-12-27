#include "pe_loader.hpp"
#include "kernel/allocator.hpp"
#include "drivers/serial.hpp"
#include "vfs.hpp"
#include "arch/86_64x/paging.hpp"
#include "arch/86_64x/irq.hpp"
#include "kernel/syscall/syscall_numbers.hpp"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

void (*pe_loader::g_console_out)(const char*) = nullptr;

namespace {
void log(const char* s) { serial::write_string(s); }

#define PEFAIL() do{ char b_[64]; snprintf(b_, sizeof b_, "PE-FAIL line %d\n", __LINE__); log(b_); }while(0)

constexpr uint64_t PAGE = 0x1000;
constexpr uint64_t PF_RW = 4 | 2;          /* user | writable; code is executable (no NX) */
constexpr uint64_t SHIM_BASE = 0x0000000100E00000ULL;
constexpr uint64_t EXE_PREFERRED = 0x0000000140000000ULL;
constexpr uint64_t DLL_POOL_BASE = 0x0000000160000000ULL;
constexpr uint64_t DLL_POOL_STEP = 0x0000000010000000ULL;
constexpr int MAX_IMAGES = 16;

/* Shim page layout: one 0x40-byte stub per API entry, then strings and the argv/envp arrays. */
constexpr uint64_t STUB_STRIDE = 0x40;
constexpr uint64_t SHIM_STR_CMDLINE = 0xA00;
constexpr uint64_t SHIM_ARGV = 0xB00;
constexpr uint64_t SHIM_ENV = 0xB20;
constexpr uint64_t HEAP_BASE = 0x0000000200000000ULL;

/* How a stub reaches the kernel: through the generic SYS_wincall, or straight to a native syscall. */
enum StubKind : uint8_t { STUB_WIN = 0, STUB_EXIT = 1, STUB_ABORT = 2 };

/* The implemented Windows API surface. Index == enum value == stub slot. */
enum Fn : int {
    Fn_GetStdHandle, Fn_WriteFile, Fn_ReadFile, Fn_CloseHandle, Fn_CreateFileA, Fn_GetFileSize,
    Fn_VirtualAlloc, Fn_VirtualFree, Fn_GetProcessHeap, Fn_HeapAlloc, Fn_HeapFree,
    Fn_GetLastError, Fn_SetLastError, Fn_GetCommandLineA, Fn_GetModuleHandleA, Fn_GetTickCount,
    Fn_Sleep, Fn_ExitProcess, Fn_lstrlenA,
    Fn_printf, Fn_puts, Fn_putchar, Fn_malloc, Fn_free, Fn_calloc, Fn_realloc,
    Fn_strlen, Fn_strcmp, Fn_strcpy, Fn_memcpy, Fn_memset, Fn_memcmp,
    Fn_exit, Fn_abort, Fn__initterm, Fn___getmainargs,
    Fn_COUNT
};

struct ApiEntry { const char* dll; const char* name; StubKind kind; };
const ApiEntry g_api[Fn_COUNT] = {
    {"kernel32.dll","GetStdHandle",STUB_WIN}, {"kernel32.dll","WriteFile",STUB_WIN}, {"kernel32.dll","ReadFile",STUB_WIN},
    {"kernel32.dll","CloseHandle",STUB_WIN}, {"kernel32.dll","CreateFileA",STUB_WIN}, {"kernel32.dll","GetFileSize",STUB_WIN},
    {"kernel32.dll","VirtualAlloc",STUB_WIN}, {"kernel32.dll","VirtualFree",STUB_WIN}, {"kernel32.dll","GetProcessHeap",STUB_WIN},
    {"kernel32.dll","HeapAlloc",STUB_WIN}, {"kernel32.dll","HeapFree",STUB_WIN},
    {"kernel32.dll","GetLastError",STUB_WIN}, {"kernel32.dll","SetLastError",STUB_WIN}, {"kernel32.dll","GetCommandLineA",STUB_WIN},
    {"kernel32.dll","GetModuleHandleA",STUB_WIN}, {"kernel32.dll","GetTickCount",STUB_WIN},
    {"kernel32.dll","Sleep",STUB_WIN}, {"kernel32.dll","ExitProcess",STUB_EXIT}, {"kernel32.dll","lstrlenA",STUB_WIN},
    {"msvcrt.dll","printf",STUB_WIN}, {"msvcrt.dll","puts",STUB_WIN}, {"msvcrt.dll","putchar",STUB_WIN},
    {"msvcrt.dll","malloc",STUB_WIN}, {"msvcrt.dll","free",STUB_WIN}, {"msvcrt.dll","calloc",STUB_WIN}, {"msvcrt.dll","realloc",STUB_WIN},
    {"msvcrt.dll","strlen",STUB_WIN}, {"msvcrt.dll","strcmp",STUB_WIN}, {"msvcrt.dll","strcpy",STUB_WIN},
    {"msvcrt.dll","memcpy",STUB_WIN}, {"msvcrt.dll","memset",STUB_WIN}, {"msvcrt.dll","memcmp",STUB_WIN},
    {"msvcrt.dll","exit",STUB_EXIT}, {"msvcrt.dll","abort",STUB_ABORT}, {"msvcrt.dll","_initterm",STUB_WIN},
    {"msvcrt.dll","__getmainargs",STUB_WIN},
};

struct Image {
    char     name[64];      /* lower-case file name, e.g. "hello.dll" */
    uint8_t* mem;           /* kernel buffer, page-rounded size */
    uint64_t size;          /* page-rounded size */
    uint64_t base;          /* user virtual address */
    uint64_t entry;         /* absolute entry point (exe only) */
    uint32_t exp_rva, exp_size;
    bool     used;
};

Image g_images[MAX_IMAGES];
int g_image_count = 0;
uint64_t g_dll_next = DLL_POOL_BASE;
char g_exe_dir[256] = "";   /* directory of the program, searched first for DLLs */

/* Per-program runtime state (one PE program runs at a time). */
uint64_t g_pml4 = 0;
uint64_t g_heap_next = HEAP_BASE;     /* bump pointer for heap, VirtualAlloc and malloc */
uint64_t g_heap_mapped = HEAP_BASE;   /* heap pages below this are mapped */
uint32_t g_last_error = 0;
uint64_t g_args[6];                   /* arguments of the current API call */
uint64_t g_sp = 0;                    /* user stack pointer at the call (points at the return address) */
struct FileH {
    bool used;
    const uint8_t* data; uint64_t size, pos;   /* read view (for writable handles: the write buffer) */
    bool writable;
    char path[256];
    uint8_t* wbuf; uint64_t wcap;               /* write buffer, flushed to the VFS on CloseHandle */
};
FileH g_files[16];

/* Bounds-checked little-endian reads from the file buffer. */
bool rd(const uint8_t* b, size_t n, uint64_t off, size_t len) { return off <= n && len <= n - off; }
uint16_t rd16(const uint8_t* b, size_t n, uint64_t off) { return rd(b, n, off, 2) ? (uint16_t)(b[off] | (b[off + 1] << 8)) : 0; }
uint32_t rd32(const uint8_t* b, size_t n, uint64_t off) {
    if (!rd(b, n, off, 4)) return 0;
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) | ((uint32_t)b[off + 2] << 16) | ((uint32_t)b[off + 3] << 24);
}
uint64_t rd64(const uint8_t* b, size_t n, uint64_t off) {
    if (!rd(b, n, off, 8)) return 0;
    return (uint64_t)rd32(b, n, off) | ((uint64_t)rd32(b, n, off + 4) << 32);
}

bool iequals(const char* a, const char* b) {
    for (;; ++a, ++b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return false;
        if (!ca) return true;
    }
}



Image* find_image(const char* name) {
    for (int i = 0; i < g_image_count; ++i)
        if (g_images[i].used && iequals(g_images[i].name, name)) return &g_images[i];
    return nullptr;
}

bool overlaps(uint64_t base, uint64_t size) {
    for (int i = 0; i < g_image_count; ++i) {
        const Image& im = g_images[i];
        if (im.used && base < im.base + im.size && im.base < base + size) return true;
    }
    return false;
}

/* Resolves one import (dll!fn) to an absolute user address. */
bool resolve(const char* dll, const char* fn, uint64_t* out, int depth);
bool resolve_export(const char* dll, const char* fn, uint32_t ordinal, bool byname, uint64_t* out, int depth);

/* Reads a PE file, builds its image in a kernel buffer (sections copied,
 * relocations applied, imports resolved) and records it. */
bool build_image(const char* name, const uint8_t* buf, size_t size, bool is_exe, uint64_t* entry_out, int depth) {
    if (depth > 8) { PEFAIL(); return false; }
    if (!pe_loader::is_pe(buf, size)) { PEFAIL(); return false; }
    if (g_image_count >= MAX_IMAGES) { PEFAIL(); return false; }

    uint64_t pe = rd32(buf, size, 0x3c);
    uint64_t coff = pe + 4;
    uint16_t nsec = rd16(buf, size, coff + 2);
    uint16_t optsz = rd16(buf, size, coff + 16);
    uint64_t opt = coff + 20;
    uint64_t image_base = rd64(buf, size, opt + 24);
    uint32_t entry_rva = rd32(buf, size, opt + 16);
    uint32_t image_size = rd32(buf, size, opt + 56);
    uint32_t headers_size = rd32(buf, size, opt + 60);
    uint32_t ndd = rd32(buf, size, opt + 108);
    uint64_t dd = opt + 112;
    if (image_size == 0 || image_size > 0x10000000u || headers_size > image_size) { PEFAIL(); return false; }
    if (ndd < 6) { PEFAIL(); return false; }
    uint32_t exp_rva = rd32(buf, size, dd + 0), exp_size = rd32(buf, size, dd + 4);
    uint32_t imp_rva = rd32(buf, size, dd + 8), imp_size = rd32(buf, size, dd + 12);
    uint32_t rel_rva = rd32(buf, size, dd + 40), rel_size = rd32(buf, size, dd + 44);
    (void)imp_size;

    uint64_t psize = (image_size + PAGE - 1) & ~(PAGE - 1);
    uint64_t base = image_base;
    if (is_exe && base == 0) base = EXE_PREFERRED;
    if (!is_exe && (base == 0 || base < 0x1000)) base = g_dll_next;
    if (overlaps(base, psize)) {
        if (is_exe) { PEFAIL(); return false; }
        base = g_dll_next;
        while (overlaps(base, psize)) base += DLL_POOL_STEP;
    }
    if (!is_exe) g_dll_next = base + ((psize + DLL_POOL_STEP - 1) & ~(DLL_POOL_STEP - 1));

    uint8_t* mem = (uint8_t*)allocator::alloc((size_t)psize, PAGE);
    if (!mem) { PEFAIL(); return false; }
    memset(mem, 0, (size_t)psize);

    /* headers */
    uint64_t hcopy = headers_size < size ? headers_size : size;
    memcpy(mem, buf, (size_t)hcopy);

    /* sections */
    uint64_t sec = opt + optsz;
    for (uint16_t i = 0; i < nsec; ++i, sec += 40) {
        uint32_t vsize = rd32(buf, size, sec + 8);
        uint32_t va = rd32(buf, size, sec + 12);
        uint32_t rawsz = rd32(buf, size, sec + 16);
        uint32_t rawptr = rd32(buf, size, sec + 20);
        if (rawsz == 0) continue;
        uint64_t n = vsize && vsize < rawsz ? vsize : rawsz;
        if (!rd(buf, size, rawptr, (size_t)n)) { allocator::free(mem); { PEFAIL(); return false; } }
        if ((uint64_t)va + n > psize) { allocator::free(mem); { PEFAIL(); return false; } }
        memcpy(mem + va, buf + rawptr, (size_t)n);
    }

    /* base relocations (only when loaded away from ImageBase) */
    uint64_t delta = base - image_base;
    if (delta != 0 && rel_rva && rel_size) {
        uint64_t p = rel_rva, end = (uint64_t)rel_rva + rel_size;
        while (p + 8 <= end) {
            uint32_t page = rd32(mem, psize, p) ;
            uint32_t bsz = rd32(mem, psize, p + 4);
            if (bsz < 8) break;
            for (uint32_t k = 8; k + 2 <= bsz; k += 2) {
                uint16_t e = rd16(mem, psize, p + k);
                uint32_t type = e >> 12;
                uint32_t off = e & 0xfff;
                if (type == 10 && page + off + 8 <= psize) {   /* IMAGE_REL_BASED_DIR64 */
                    uint64_t v; memcpy(&v, mem + page + off, 8); v += delta; memcpy(mem + page + off, &v, 8);
                }
            }
            p += bsz;
        }
    }

    /* record the image before resolving imports, so cyclic DLL imports find it */
    Image& im = g_images[g_image_count++];
    memset(&im, 0, sizeof(im));
    size_t nl = strlen(name); if (nl >= sizeof(im.name)) nl = sizeof(im.name) - 1;
    for (size_t i = 0; i < nl; ++i) im.name[i] = (name[i] >= 'A' && name[i] <= 'Z') ? (char)(name[i] + 32) : name[i];
    im.mem = mem; im.size = psize; im.base = base; im.used = true;
    im.exp_rva = exp_rva; im.exp_size = exp_size;
    im.entry = base + entry_rva;

    /* imports */
    if (imp_rva) {
        uint64_t d = imp_rva;
        for (;; d += 20) {
            uint32_t oft = rd32(mem, psize, d), ft = rd32(mem, psize, d + 16), nm = rd32(mem, psize, d + 12);
            if (!oft && !ft && !nm) break;
            if (nm >= psize) { allocator::free(mem); { PEFAIL(); return false; } }
            const char* dll = (const char*)(mem + nm);
            uint32_t ilt = oft ? oft : ft;
            for (uint64_t t = 0;; t += 8) {
                uint64_t v = rd64(mem, psize, ilt + t);
                if (!v) break;
                uint64_t addr = 0;
                bool ok;
                if (v & (1ULL << 63)) {                       /* import by ordinal */
                    ok = resolve_export(dll, nullptr, (uint32_t)(v & 0xffff), false, &addr, depth + 1);
                } else {
                    uint32_t hn = (uint32_t)(v & 0x7fffffffULL);
                    if (hn + 2 >= psize) { allocator::free(mem); { PEFAIL(); return false; } }
                    ok = resolve(dll, (const char*)(mem + hn + 2), &addr, depth + 1);
                }
                if (!ok) {
                    log("PE-LOADER unresolved import\n");
                    allocator::free(mem); { PEFAIL(); return false; }
                }
                uint64_t slot = (uint64_t)ft + t;
                if (slot + 8 > psize) { allocator::free(mem); { PEFAIL(); return false; } }
                memcpy(mem + slot, &addr, 8);
            }
        }
    }

    if (is_exe) *entry_out = im.entry;
    (void)exp_size;
    return true;
}

bool resolve(const char* dll, const char* fn, uint64_t* out, int depth) {
    if (iequals(dll, "kernel32.dll") || iequals(dll, "msvcrt.dll")) {
        for (int i = 0; i < Fn_COUNT; ++i) {
            if (iequals(g_api[i].dll, dll) && strcmp(g_api[i].name, fn) == 0) {
                *out = SHIM_BASE + (uint64_t)i * STUB_STRIDE;
                return true;
            }
        }
        return false;
    }
    return resolve_export(dll, fn, 0, true, out, depth);
}

/* Looks up one export of a DLL by name (byname) or by ordinal. Follows forwarder exports ("DLL.Func"). */
bool resolve_export(const char* dll, const char* fn, uint32_t ordinal, bool byname, uint64_t* out, int depth) {
    if (depth > 8) return false;
    Image* im = find_image(dll);
    if (!im) {
        /* not loaded yet: find the file next to the program, then in the system DLL directory */
        static const char* dirs[] = { "", "/bin/", "/system/bin/", "/usr/lib/", "/system/lib/" };
        uint32_t sz = 0; const uint8_t* b = nullptr;
        for (int di = -1; di < 4; ++di) {
            char path[320];
            if (di < 0) snprintf(path, sizeof(path), "%s%s", g_exe_dir, dll);
            else snprintf(path, sizeof(path), "%s%s", dirs[di + 1], dll);
            b = vfs::read_file(path, &sz);
            if (b && sz) break;
        }
        if (!b || !sz) { PEFAIL(); return false; }
        if (!build_image(dll, b, sz, false, nullptr, depth)) { PEFAIL(); return false; }
        im = find_image(dll);
        if (!im) { PEFAIL(); return false; }
    }
    if (!im->exp_rva || im->exp_size == 0) { PEFAIL(); return false; }
    const uint8_t* m = im->mem;
    uint64_t ed = im->exp_rva;
    uint32_t ord_base = rd32(m, im->size, ed + 16);
    uint32_t nfuncs = rd32(m, im->size, ed + 20);
    uint32_t nnames = rd32(m, im->size, ed + 24);
    uint32_t funcs = rd32(m, im->size, ed + 28);
    uint32_t names = rd32(m, im->size, ed + 32);
    uint32_t ords = rd32(m, im->size, ed + 36);
    uint32_t index = UINT32_MAX;
    if (byname) {
        for (uint32_t i = 0; i < nnames; ++i) {
            uint32_t nrva = rd32(m, im->size, names + 4ULL * i);
            if (nrva >= im->size) continue;
            if (strcmp((const char*)(m + nrva), fn) != 0) continue;
            index = rd16(m, im->size, ords + 2ULL * i);
            break;
        }
    } else if (ordinal >= ord_base && ordinal - ord_base < nfuncs) {
        index = ordinal - ord_base;
    }
    if (index == UINT32_MAX || index >= nfuncs) { PEFAIL(); return false; }
    uint32_t frva = rd32(m, im->size, funcs + 4ULL * index);
    if (frva >= im->exp_rva && frva < im->exp_rva + im->exp_size) {
        /* forwarder: "TARGETDLL.Function" (or "TARGETDLL.#ordinal") */
        const char* fw = (const char*)(m + frva);
        char tdll[64]; size_t k = 0;
        while (fw[k] && fw[k] != '.' && k < sizeof(tdll) - 5) { tdll[k] = fw[k]; ++k; }
        if (!fw[k]) { PEFAIL(); return false; }
        tdll[k] = 0;
        strcat(tdll, ".dll");
        const char* target = fw + k + 1;
        if (target[0] == '#') return resolve_export(tdll, nullptr, (uint32_t)strtoul(target + 1, nullptr, 10), false, out, depth + 1);
        return resolve(tdll, target, out, depth + 1);
    }
    *out = im->base + frva;
    return true;
}

bool map_all(uint64_t pml4) {
    for (int i = 0; i < g_image_count; ++i) {
        Image& im = g_images[i];
        if (!im.used) continue;
        for (uint64_t off = 0; off < im.size; off += PAGE) {
            void* frame = paging::alloc_page();
            if (!frame) { PEFAIL(); return false; }
            memcpy(frame, im.mem + off, PAGE);
            if (!paging::map_4k(pml4, im.base + off, (uint64_t)(uintptr_t)frame, PF_RW)) { PEFAIL(); return false; }
        }
    }
    return true;
}


/* ---- stubs ---- */

/* Writes the stub for one API slot. Win64 args: rcx,rdx,r8,r9, then stack.
 * WIN stub: saves rdi/rsi (callee-saved on Win64), sends idx and the four
 * register args to SYS_wincall, restores, returns. The fifth+ args stay on the
 * user stack; the kernel reads them from r9 (= address of the return address). */
void emit_stub(uint8_t* at, Fn fn) {
    uint8_t* p = at;
    const ApiEntry& e = g_api[fn];
    if (e.kind == STUB_EXIT) {                 /* mov rdi,rcx ; mov eax,44 ; syscall ; ud2 */
        const uint8_t c[] = { 0x48,0x89,0xCF, 0xB8,0x2C,0,0,0, 0x0F,0x05, 0x0F,0x0B };
        memcpy(p, c, sizeof(c));
        return;
    }
    if (e.kind == STUB_ABORT) {                /* mov edi,3 ; mov eax,44 ; syscall ; ud2 */
        const uint8_t c[] = { 0xBF,3,0,0,0, 0xB8,0x2C,0,0,0, 0x0F,0x05, 0x0F,0x0B };
        memcpy(p, c, sizeof(c));
        return;
    }
    uint32_t idx = (uint32_t)fn;
    uint32_t num = (uint32_t)blockos::syscall::SYS_wincall;
    const uint8_t head[] = { 0x57, 0x56, 0xBF, (uint8_t)idx, (uint8_t)(idx >> 8), (uint8_t)(idx >> 16), (uint8_t)(idx >> 24) }; /* push rdi; push rsi; mov edi,idx */
    memcpy(p, head, sizeof(head)); p += sizeof(head);
    const uint8_t mid[] = { 0x48,0x89,0xCE,                    /* mov rsi,rcx */
                            0x4D,0x89,0xC2,                    /* mov r10,r8  */
                            0x4D,0x89,0xC8,                    /* mov r8,r9   */
                            0x4C,0x8D,0x4C,0x24,0x10,          /* lea r9,[rsp+16] */
                            0xB8 };                            /* mov eax,imm32 */
    memcpy(p, mid, sizeof(mid)); p += sizeof(mid);
    *p++ = (uint8_t)num; *p++ = (uint8_t)(num >> 8); *p++ = (uint8_t)(num >> 16); *p++ = (uint8_t)(num >> 24);
    const uint8_t tail[] = { 0x0F,0x05, 0x5E, 0x5F, 0xC3 };  /* syscall ; pop rsi ; pop rdi ; ret */
    memcpy(p, tail, sizeof(tail));
}

/* ---- console and heap helpers ---- */

void emit(const char* s, size_t n) {
    if (n) serial::write(s, n);
    if (!pe_loader::g_console_out) return;
    char chunk[200];
    while (n) {
        size_t k = n < sizeof(chunk) - 1 ? n : sizeof(chunk) - 1;
        memcpy(chunk, s, k); chunk[k] = 0;
        pe_loader::g_console_out(chunk);
        s += k; n -= k;
    }
}

bool heap_ensure(uint64_t end) {
    while (g_heap_mapped < end) {
        void* pa = paging::alloc_page();
        if (!pa) return false;
        memset(pa, 0, PAGE);
        if (!paging::map_4k(g_pml4, g_heap_mapped, (uint64_t)(uintptr_t)pa, PF_RW)) return false;
        g_heap_mapped += PAGE;
    }
    return true;
}

/* Allocates n bytes, zero-filled. A 16-byte header in front records the size for realloc. */
uint64_t heap_alloc(uint64_t n) {
    if (n == 0) n = 1;
    if (n > 0x4000000ULL) return 0;
    uint64_t total = (n + 16 + 15) & ~15ULL;
    uint64_t p = g_heap_next;
    if (!heap_ensure(p + total)) return 0;
    *(uint64_t*)(uintptr_t)p = n;
    g_heap_next = p + total;
    return p + 16;
}

uint64_t heap_size(uint64_t p) { return p ? *(uint64_t*)(uintptr_t)(p - 16) : 0; }

/* Reads argument i of the current call: 0..3 are in registers, 4 and up on the user stack. */
uint64_t arg(int i) {
    if (i < 4) return g_args[i];
    uint64_t a = g_sp + 0x28 + 8ULL * (uint64_t)(i - 4);
    if (!paging::is_user_range(a, 8, false)) return 0;
    return *(uint64_t*)(uintptr_t)a;
}

/* Length of a user string, capped at max; 0 if the pointer is not readable. */
size_t user_strlen(const char* s, size_t max) {
    size_t i = 0;
    while (i < max && paging::is_user_range((uint64_t)(uintptr_t)(s + i), 1, false) && s[i]) ++i;
    return i;
}

/* printf-style formatting: %d %i %u %x %X %c %s %p %% with width, '-' and '0' flags, l/ll/z size. */
uint64_t do_printf(const char* fmt, int first_arg) {
    char out[1024];
    size_t n = 0;
    int ai = first_arg;
    auto put = [&](char c) { if (n < sizeof(out) - 1) out[n++] = c; };
    if (!paging::is_user_range((uint64_t)(uintptr_t)fmt, 1, false)) return 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') { put(*p); continue; }
        ++p;
        if (*p == '%') { put('%'); continue; }
        bool zero = false, left = false, wide = false;
        int width = 0, lcount = 0;
        while (*p == '-' || *p == '0') { if (*p == '0') zero = true; else left = true; ++p; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); ++p; }
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') { if (*p == 'l') ++lcount; if (*p == 'z' || *p == 'j' || *p == 't') wide = true; ++p; }
        if (lcount >= 2) wide = true;
        char conv = *p;
        if (!conv) break;
        char tmp[80]; size_t tl = 0; const char* sp = tmp; bool numeric = false; bool done = false;
        auto utoa = [&](uint64_t v, unsigned base, bool upper) {
            char rev[72]; size_t k = 0;
            do { unsigned d = (unsigned)(v % base); rev[k++] = (char)(d < 10 ? '0' + d : (upper ? 'A' : 'a') + d - 10); v /= base; } while (v && k < sizeof(rev));
            tl = 0; while (k) tmp[tl++] = rev[--k];
        };
        switch (conv) {
            case 'd': case 'i': {
                int64_t v = (int64_t)arg(ai++);
                if (!wide) v = (int32_t)v;
                bool neg = v < 0;
                uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
                utoa(u, 10, false);
                if (neg) { memmove(tmp + 1, tmp, tl); tmp[0] = '-'; ++tl; }
                numeric = true; break;
            }
            case 'u': { uint64_t v = arg(ai++); if (!wide) v = (uint32_t)v; utoa(v, 10, false); numeric = true; break; }
            case 'x': case 'X': { uint64_t v = arg(ai++); if (!wide) v = (uint32_t)v; utoa(v, 16, conv == 'X'); numeric = true; break; }
            case 'p': { uint64_t v = arg(ai++); utoa(v, 16, false); memmove(tmp + 2, tmp, tl); tmp[0] = '0'; tmp[1] = 'x'; tl += 2; break; }
            case 'c': { tmp[0] = (char)arg(ai++); tl = 1; break; }
            case 's': {
                const char* s2 = (const char*)(uintptr_t)arg(ai++);
                if (!s2) { s2 = "(null)"; }
                size_t len = user_strlen(s2, 1024);
                size_t padn = width > (int)len ? (size_t)width - len : 0;
                if (!left) for (size_t k = 0; k < padn; ++k) put(' ');
                for (size_t k = 0; k < len; ++k) put(s2[k]);
                if (left) for (size_t k = 0; k < padn; ++k) put(' ');
                done = true; break;
            }
            default: tmp[0] = '?'; tl = 1; break;
        }
        if (done) continue;
        {
            size_t len = sp == tmp ? tl : strlen(sp);
            size_t padn = width > (int)len ? (size_t)width - len : 0;
            if (!left) for (size_t k = 0; k < padn; ++k) put(numeric && zero ? '0' : ' ');
            for (size_t k = 0; k < len; ++k) put(sp == tmp ? tmp[k] : sp[k]);
            if (left) for (size_t k = 0; k < padn; ++k) put(' ');
        }
    }
    emit(out, n);
    return n;
}

uint64_t win_file_read(uint64_t h, uint64_t buf, uint64_t want, uint64_t* got) {
    if (h < 0x100 || h - 0x100 >= 16) return 0;
    FileH& fh = g_files[h - 0x100];
    if (!fh.used) return 0;
    uint64_t left = fh.size - fh.pos;
    uint64_t n = want < left ? want : left;
    if (n && paging::is_user_range(buf, n, true)) memcpy((void*)(uintptr_t)buf, fh.data + fh.pos, n);
    fh.pos += n;
    if (got && paging::is_user_range((uint64_t)(uintptr_t)got, 4, true)) *(uint32_t*)(uintptr_t)got = (uint32_t)n;
    return 1;
}

}  // namespace

/* Called from the SYS_wincall syscall. rdi=idx, a0..a3 from rsi/rdx/r10/r8, sp = r9. */
uint64_t pe_loader::win_call(uint64_t idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t sp) {
    if (idx >= (uint64_t)Fn_COUNT) return 0;
    g_args[0] = a0; g_args[1] = a1; g_args[2] = a2; g_args[3] = a3;
    g_sp = sp;
    switch ((Fn)idx) {
        case Fn_GetStdHandle: {
            int32_t id = (int32_t)(uint32_t)a0;
            if (id == -11) return 1;
            if (id == -12) return 2;
            if (id == -10) return 0;
            return (uint64_t)-1;
        }
        case Fn_WriteFile: {
            uint64_t buf = a1, n = (uint32_t)arg(2), wr = arg(3);
            if (a0 == 1 || a0 == 2) {
                if (n && paging::is_user_range(buf, n, false)) emit((const char*)(uintptr_t)buf, n);
            } else {
                if (a0 < 0x100 || a0 - 0x100 >= 16 || !g_files[a0 - 0x100].used || !g_files[a0 - 0x100].writable) return 0;
                FileH& fh = g_files[a0 - 0x100];
                if (n && !paging::is_user_range(buf, n, false)) return 0;
                if (fh.pos + n > fh.wcap) {
                    uint64_t ncap = (fh.pos + n) * 2 + 4096;
                    if (ncap > 16ULL * 1024 * 1024) return 0;
                    uint8_t* nb = (uint8_t*)allocator::alloc((size_t)ncap, 16);
                    if (!nb) return 0;
                    if (fh.size) memcpy(nb, fh.wbuf, (size_t)fh.size);
                    fh.wbuf = nb; fh.wcap = ncap; fh.data = nb;
                }
                if (n) memcpy(fh.wbuf + fh.pos, (const void*)(uintptr_t)buf, (size_t)n);
                fh.pos += n;
                if (fh.pos > fh.size) fh.size = fh.pos;
            }
            if (wr && paging::is_user_range(wr, 4, true)) *(uint32_t*)(uintptr_t)wr = (uint32_t)n;
            return 1;
        }
        case Fn_ReadFile: {
            uint64_t got = arg(3);
            return win_file_read(a0, a1, (uint32_t)a2, got ? (uint64_t*)(uintptr_t)got : nullptr);
        }
        case Fn_CloseHandle: {
            if (a0 >= 0x100 && a0 - 0x100 < 16) {
                FileH& fh = g_files[a0 - 0x100];
                if (fh.used && fh.writable) vfs::write_file(fh.path, fh.wbuf, (uint32_t)fh.size);
                fh.used = false;
            }
            return 1;
        }
        case Fn_CreateFileA: {
            const char* name = (const char*)(uintptr_t)a0;
            size_t len = user_strlen(name, 255);
            char path[256];
            if (!len) return (uint64_t)-1;
            memcpy(path, name, len); path[len] = 0;
            bool want_write = (a1 & 0x40000000u) != 0;
            uint32_t disp = (uint32_t)arg(4);            /* 1 CREATE_NEW, 2 CREATE_ALWAYS, 3 OPEN_EXISTING, 4 OPEN_ALWAYS, 5 TRUNCATE_EXISTING */
            uint32_t sz = 0;
            const uint8_t* data = nullptr;
            bool exists_ok = false;
            if (!(want_write && (disp == 2 || disp == 5 || disp == 1))) {
                data = vfs::read_file(path, &sz);
                exists_ok = data && sz;
                if (!exists_ok && (disp == 3 || !want_write)) return (uint64_t)-1;
            }
            if (want_write && disp == 1 && data) return (uint64_t)-1;
            for (int i = 0; i < 16; ++i) {
                if (g_files[i].used) continue;
                FileH& fh = g_files[i];
                memset(&fh, 0, sizeof(fh));
                fh.used = true;
                memcpy(fh.path, path, len + 1);
                fh.writable = want_write;
                if (want_write) {
                    fh.wcap = sz ? sz + 4096 : 4096;
                    fh.wbuf = (uint8_t*)allocator::alloc((size_t)fh.wcap, 16);
                    if (!fh.wbuf) { fh.used = false; return (uint64_t)-1; }
                    if (sz && data) memcpy(fh.wbuf, data, sz);
                    fh.size = sz && exists_ok && disp != 2 && disp != 5 ? sz : 0;
                    fh.data = fh.wbuf;
                    if (disp == 2 || disp == 5) fh.size = 0;
                } else {
                    fh.data = data; fh.size = sz;
                }
                return 0x100 + (uint64_t)i;
            }
            return (uint64_t)-1;
        }
        case Fn_GetFileSize: {
            if (a0 < 0x100 || a0 - 0x100 >= 16 || !g_files[a0 - 0x100].used) return (uint64_t)-1;
            uint64_t hi = a1;
            if (hi && paging::is_user_range(hi, 4, true)) *(uint32_t*)(uintptr_t)hi = 0;
            return (uint32_t)g_files[a0 - 0x100].size;
        }
        case Fn_VirtualAlloc: {
            uint64_t sz = (a1 + PAGE - 1) & ~(PAGE - 1);
            if (sz == 0 || sz > 0x4000000ULL) return 0;
            uint64_t p = (g_heap_next + PAGE - 1) & ~(PAGE - 1);
            if (!heap_ensure(p + sz)) return 0;
            g_heap_next = p + sz;
            return p;
        }
        case Fn_VirtualFree: return 1;
        case Fn_GetProcessHeap: return 0x1000;
        case Fn_HeapAlloc: return heap_alloc(a2);
        case Fn_HeapFree: return 1;
        case Fn_GetLastError: return g_last_error;
        case Fn_SetLastError: g_last_error = (uint32_t)a0; return 0;
        case Fn_GetCommandLineA: return SHIM_BASE + SHIM_STR_CMDLINE;
        case Fn_GetModuleHandleA: {
            if (a0 == 0) { Image* m = find_image("program.exe"); return m ? m->base : 0; }
            size_t len = user_strlen((const char*)(uintptr_t)a0, 255);
            char nm[256]; memcpy(nm, (const char*)(uintptr_t)a0, len); nm[len] = 0;
            Image* m = find_image(nm);
            return m ? m->base : 0;
        }
        case Fn_GetTickCount: return (uint32_t)timer_uptime_ms();
        case Fn_Sleep: return 0;
        case Fn_ExitProcess: return 0;               /* direct stub; never reached */
        case Fn_lstrlenA: return user_strlen((const char*)(uintptr_t)a0, 1 << 20);

        case Fn_printf: return do_printf((const char*)(uintptr_t)a0, 1);
        case Fn_puts: {
            const char* s = (const char*)(uintptr_t)a0;
            size_t len = user_strlen(s, 1 << 16);
            emit(s, len); emit("\n", 1);
            return len + 1;
        }
        case Fn_putchar: { char c = (char)a0; emit(&c, 1); return (uint8_t)c; }
        case Fn_malloc: return heap_alloc(a0);
        case Fn_free: return 0;
        case Fn_calloc: return heap_alloc(a0 * a1);
        case Fn_realloc: {
            uint64_t old = heap_size(a0);
            uint64_t np = heap_alloc(a1);
            if (!np) return 0;
            if (a0) memcpy((void*)(uintptr_t)np, (const void*)(uintptr_t)a0, old < a1 ? old : a1);
            return np;
        }
        case Fn_strlen: return user_strlen((const char*)(uintptr_t)a0, 1 << 20);
        case Fn_strcmp: {
            const unsigned char* x = (const unsigned char*)(uintptr_t)a0;
            const unsigned char* y = (const unsigned char*)(uintptr_t)a1;
            for (size_t i = 0;; ++i) {
                if (x[i] != y[i]) return (uint64_t)(int64_t)((int)x[i] - (int)y[i]);
                if (!x[i]) return 0;
            }
        }
        case Fn_strcpy: {
            size_t len = user_strlen((const char*)(uintptr_t)a1, 1 << 20);
            memcpy((void*)(uintptr_t)a0, (const void*)(uintptr_t)a1, len + 1);
            return a0;
        }
        case Fn_memcpy: { if (a2) memmove((void*)(uintptr_t)a0, (const void*)(uintptr_t)a1, (size_t)a2); return a0; }
        case Fn_memset: { if (a2) memset((void*)(uintptr_t)a0, (int)(uint8_t)a1, (size_t)a2); return a0; }
        case Fn_memcmp: {
            const unsigned char* x = (const unsigned char*)(uintptr_t)a0;
            const unsigned char* y = (const unsigned char*)(uintptr_t)a1;
            for (uint64_t i = 0; i < a2; ++i) if (x[i] != y[i]) return (uint64_t)(int64_t)((int)x[i] - (int)y[i]);
            return 0;
        }
        case Fn_exit: return 0;                      /* direct stub; never reached */
        case Fn_abort: return 0;                     /* direct stub; never reached */
        case Fn__initterm: return 0;                 /* initializer tables are not run yet */
        case Fn___getmainargs: {
            if (a0 && paging::is_user_range(a0, 4, true)) *(uint32_t*)(uintptr_t)a0 = 1;
            if (a1 && paging::is_user_range(a1, 8, true)) *(uint64_t*)(uintptr_t)a1 = SHIM_BASE + SHIM_ARGV;
            if (a2 && paging::is_user_range(a2, 8, true)) *(uint64_t*)(uintptr_t)a2 = SHIM_BASE + SHIM_ENV;
            return 0;
        }
        default: return 0;
    }
}

bool pe_loader::is_pe(const uint8_t* buf, size_t size) {
    if (!buf || size < 0x40) { PEFAIL(); return false; }
    if (buf[0] != 'M' || buf[1] != 'Z') { PEFAIL(); return false; }
    uint64_t pe = rd32(buf, size, 0x3c);
    if (pe + 0x18 > size) { PEFAIL(); return false; }
    if (rd32(buf, size, pe) != 0x00004550u) { PEFAIL(); return false; }      /* "PE\0\0" */
    if (rd16(buf, size, pe + 4) != 0x8664) { PEFAIL(); return false; }       /* AMD64 */
    if (rd16(buf, size, pe + 24) != 0x20b) { PEFAIL(); return false; }       /* PE32+ */
    return true;
}

bool pe_loader::load_pe_into(uint64_t pml4, const char* path, const uint8_t* buf, size_t size, uint64_t* entry_out) {
    /* fresh loader state for every exec */
    {
        const char* slash = path ? strrchr(path, '/') : nullptr;
        size_t dl = slash ? (size_t)(slash - path + 1) : 0;
        if (dl >= sizeof(g_exe_dir)) dl = sizeof(g_exe_dir) - 1;
        memcpy(g_exe_dir, path ? path : "", dl); g_exe_dir[dl] = 0;
    }
    memset(g_images, 0, sizeof(g_images));
    g_image_count = 0;
    g_dll_next = DLL_POOL_BASE;

    /* kernel32 shim page: machine code for the stubs, mapped at SHIM_BASE */
    {
        Image& sh = g_images[g_image_count++];
        memset(&sh, 0, sizeof(sh));
        sh.mem = (uint8_t*)allocator::alloc(PAGE, PAGE);
        if (!sh.mem) { PEFAIL(); return false; }
        memset(sh.mem, 0, PAGE);
        for (int i = 0; i < Fn_COUNT; ++i) emit_stub(sh.mem + (uint64_t)i * STUB_STRIDE, (Fn)i);
        memcpy(sh.mem + SHIM_STR_CMDLINE, "BlockOS.exe", 12);
        uint64_t argv_arr[2] = { SHIM_BASE + SHIM_STR_CMDLINE, 0 };
        memcpy(sh.mem + SHIM_ARGV, argv_arr, sizeof(argv_arr));
        uint64_t env_arr[1] = { 0 };
        memcpy(sh.mem + SHIM_ENV, env_arr, sizeof(env_arr));
        sh.size = PAGE; sh.base = SHIM_BASE; sh.used = true;
        strncpy(sh.name, "kernel32.shim", sizeof(sh.name) - 1);
        g_pml4 = pml4; g_heap_next = HEAP_BASE; g_heap_mapped = HEAP_BASE; g_last_error = 0;
        memset(g_files, 0, sizeof(g_files));
    }

    uint64_t entry = 0;
    if (!build_image("program.exe", buf, size, true, &entry, 0)) { PEFAIL(); return false; }
    if (!map_all(pml4)) { PEFAIL(); return false; }
    *entry_out = entry;
    return true;
}
