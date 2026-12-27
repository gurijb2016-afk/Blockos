#include "progress_watch.hpp"
#include "drivers/serial.hpp"
#include <stdio.h>

namespace progress {
namespace {
constexpr uint64_t kStallMs = 30000;
Monitor g_mon(kStallMs);
volatile bool g_armed = false;
}

void arm() {
    g_armed = true;
    g_mon.note();   // the first tick after arming records the baseline
}

void note()      { g_mon.note(); }
void note_idle() { g_mon.note_idle(); }

void tick(uint64_t now_ms) {
    if (!g_armed) return;
    if (g_mon.check(now_ms)) {
        char b[128];
        snprintf(b, sizeof b, "BLOCKOS-PROGRESS: no forward progress for %llu ms (observe only, no reset)\n",
                 (unsigned long long)kStallMs);
        serial::write_string(b);
    }
}

} // namespace progress
