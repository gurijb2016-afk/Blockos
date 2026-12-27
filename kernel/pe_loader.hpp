#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * PE64 (Windows x64) loader.
 *
 * Loads a PE32+ executable and every DLL it imports into one user address
 * space. Imports from kernel32.dll (GetStdHandle, WriteFile, ExitProcess) are
 * resolved to small machine-code stubs that issue native BlockOS syscalls.
 * Other DLLs are read from the VFS and their exports are resolved by name.
 */
namespace pe_loader {

// True if buf holds a PE32+ x86-64 image (MZ header, PE signature, AMD64 machine).
bool is_pe(const uint8_t* buf, size_t size);

// Loads the executable at buf (path is used to find sibling DLLs) and its
// imported DLLs into pml4. On success *entry_out is the absolute entry point.
// The caller builds the stack and starts the thread at *entry_out.
bool load_pe_into(uint64_t pml4, const char* path, const uint8_t* buf, size_t size, uint64_t* entry_out);

// Handles SYS_wincall from a PE program's kernel32/msvcrt stub.
// idx: API slot; a0..a3: Win64 register args; sp: user stack pointer at the stub's return address.
uint64_t win_call(uint64_t idx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t sp);

// Where PE program output goes besides the serial port (set by the kernel's console).
extern void (*g_console_out)(const char* text);

}
