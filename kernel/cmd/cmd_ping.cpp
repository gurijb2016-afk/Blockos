#include "command.hpp"
#include "irq.hpp"
#include "net/net.hpp"
#include "net/icmp.hpp"

namespace blockos::cmd
{

static bool parse_ipv4(const char* s, net::IPv4Address& out)
{
    int idx = 0, digits = 0;
    unsigned v = 0;
    for (const char* p = s;; ++p)
    {
        if (*p >= '0' && *p <= '9')
        {
            v = v * 10 + (unsigned)(*p - '0');
            if (++digits > 3 || v > 255) return false;
        }
        else if (*p == '.' || *p == 0)
        {
            if (!digits || idx >= 4) return false;
            out.b[idx++] = (uint8_t)v;
            v = 0; digits = 0;
            if (!*p) break;
        }
        else return false;
    }
    return idx == 4;
}

static void print_ip(Console& out, const net::IPv4Address& a)
{
    for (int i = 0; i < 4; ++i)
    {
        out.print_uint(a.b[i]);
        if (i < 3) out.print(".");
    }
}

extern "C" int ping_main(const Args& args, Console& out)
{
    if (args.count < 2)
    {
        out.print("usage: ping <ipv4>\n");
        return 1;
    }

    net::IPv4Address dst{};
    if (!parse_ipv4(args.at(1), dst))
    {
        out.print("ping: bad IPv4 address\n");
        return 1;
    }

    const uint16_t id = 0x4253;  /* 'BS' */
    static const char payload[] = "BlockOS-ping-0123456789";
    int sent = 0, received = 0;

    for (uint16_t seq = 1; seq <= 4; ++seq)
    {
        net::g_ping_state = { true, id, seq, false };
        const uint64_t t0 = timer_uptime_ms();
        ++sent;
        if (!net::icmp_echo_request(dst, id, seq, payload, sizeof(payload)))
            out.print("ping: send failed\n");

        while (!net::g_ping_state.replied && timer_uptime_ms() - t0 < 1000)
            net::poll();

        const uint64_t rtt = timer_uptime_ms() - t0;
        if (net::g_ping_state.replied)
        {
            ++received;
            out.print("Reply from ");
            print_ip(out, dst);
            out.print(": seq=");
            out.print_uint(seq);
            out.print(" time=");
            out.print_uint(rtt);
            out.print("ms\n");
        }
        else
        {
            out.print("Request timed out, seq=");
            out.print_uint(seq);
            out.print("\n");
        }
        net::g_ping_state.armed = false;

        while (timer_uptime_ms() - t0 < 1000)
            net::poll();
    }

    out.print("Sent ");
    out.print_uint((uint64_t)sent);
    out.print(", received ");
    out.print_uint((uint64_t)received);
    out.print("\n");
    return received ? 0 : 1;
}

} // namespace blockos::cmd
