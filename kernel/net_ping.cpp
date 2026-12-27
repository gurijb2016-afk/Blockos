#include "net_ping.hpp"
#include "net/net.hpp"
#include "net/icmp.hpp"
#include "irq.hpp"
#include "drivers/serial.hpp"
#include "pe_loader.hpp"
#include <string.h>


namespace {

using blockos::net::IPv4Address;

/* Upper bound on polling iterations per wait, so a stopped timer cannot hang the kernel. */
constexpr uint64_t kSpinLimit = 20000000ULL;

void say(const char* s) {
    size_t n = strlen(s);
    serial::write(s, n);
    if (pe_loader::g_console_out) pe_loader::g_console_out(s);
}

void say_uint(uint64_t v) {
    char buf[24]; size_t k = 0;
    do { buf[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < sizeof(buf) - 1);
    char out[25]; size_t m = 0;
    while (k) out[m++] = buf[--k];
    out[m] = 0;
    say(out);
}

}  // namespace

int64_t net_ping_syscall(uint32_t ip_be) {
    if (!blockos::net::is_initialized()) blockos::net::init();
    blockos::net::IPv4Address dst{};
    dst.b[0] = (uint8_t)(ip_be >> 24);
    dst.b[1] = (uint8_t)(ip_be >> 16);
    dst.b[2] = (uint8_t)(ip_be >> 8);
    dst.b[3] = (uint8_t)ip_be;

    const uint16_t id = 0x4253;   /* 'BS' */
    static const char payload[] = "BlockOS-ping-0123456789";
    int received = 0;

    say("PING ");
    for (int i = 0; i < 4; ++i) { say_uint(dst.b[i]); if (i < 3) say("."); }
    say(" 24 data bytes\n");

    for (uint16_t seq = 1; seq <= 4; ++seq) {
        blockos::net::g_ping_state = { true, id, seq, false };
        const uint64_t t0 = timer_uptime_ms();
        uint64_t spins = 0;

        /* The first send to a host triggers ARP; keep polling (which takes the ARP reply) and retry. */
        bool sent_ok = false;
        while (!sent_ok && timer_uptime_ms() - t0 < 1000 && spins < kSpinLimit) {
            sent_ok = blockos::net::icmp_echo_request(dst, id, seq, payload, sizeof(payload));
            if (!sent_ok) { blockos::net::poll(); ++spins; }
        }
        if (!sent_ok) say("send failed\n");

        while (sent_ok && !blockos::net::g_ping_state.replied && timer_uptime_ms() - t0 < 1000 && spins < kSpinLimit) {
            blockos::net::poll();
            ++spins;
        }

        const uint64_t rtt = timer_uptime_ms() - t0;
        if (blockos::net::g_ping_state.replied) {
            ++received;
            say("Reply from ");
            for (int i = 0; i < 4; ++i) { say_uint(dst.b[i]); if (i < 3) say("."); }
            say(": seq="); say_uint(seq);
            say(" time="); say_uint(rtt); say("ms\n");
        } else {
            say("Request timed out, seq="); say_uint(seq); say("\n");
        }
        blockos::net::g_ping_state.armed = false;

        while (timer_uptime_ms() - t0 < 1000 && spins < 2 * kSpinLimit) {
            blockos::net::poll();
            ++spins;
        }
    }

    say("--- ping statistics: 4 sent, "); say_uint((uint64_t)received); say(" received ---\n");
    return received;
}
