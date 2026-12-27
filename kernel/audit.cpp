#include "audit.hpp"
#include "drivers/serial.hpp"
#include <stdio.h>

namespace audit {
namespace {
Ring g_ring;
}

void log(Event t, uint32_t pid, uint64_t a0, uint64_t a1) {
    g_ring.push(t, pid, a0, a1);
    char b[160];
    snprintf(b, sizeof b, "BLOCKOS-AUDIT seq=%llu type=%u pid=%u a0=%llx a1=%llx\n",
             (unsigned long long)g_ring.total(), (unsigned)t, (unsigned)pid,
             (unsigned long long)a0, (unsigned long long)a1);
    serial::write_string(b);
}

} // namespace audit
