#include "net.hpp"
#include "arp.hpp"
#include "udp.hpp"
#include "tcp.hpp"
#include "icmp.hpp"
#include "ipv4.hpp"
#include "ipv6.hpp"
#include "ethernet.hpp"
#include "../drivers/virtio_net_driver.hpp"
#include "../drivers/pci.hpp"
#include "../drivers/net/intel_e1000.hpp"

// NIC backend selection. The e1000 path is the verified ping path under QEMU; virtio-net is kept
// for reference but its TX completion does not work yet (see notes). Comment out to use virtio-net.
#define BLOCKOS_NET_E1000 1
#if defined(BLOCKOS_NET_E1000)
namespace nicsel {
bool init() {
    for (uint8_t s = 0; s < 32; ++s) {
        uint16_t v = pci_cfg_read16(0, s, 0, 0x00);
        uint16_t d = pci_cfg_read16(0, s, 0, 0x02);
        if (v == 0x8086 && (d == 0x100E || d == 0x100F || d == 0x10D3 || d == 0x153A)) {
            return intel_e1000::init(0, s, 0);
        }
    }
    return false;
}
bool get_mac(uint8_t m[6]) {
    if (!intel_e1000::ready()) return false;
    intel_e1000::get_mac(m);
    return true;
}
bool send(const void* d, unsigned l) { return intel_e1000::send(static_cast<const uint8_t*>(d), l); }
int recv(void* b, unsigned c) {
    size_t n = 0;
    if (!intel_e1000::receive(static_cast<uint8_t*>(b), c, &n)) return 0;
    return static_cast<int>(n);
}
}
#define NIC_INIT() nicsel::init()
#define NIC_GET_MAC(m) nicsel::get_mac(m)
#define NIC_SEND(d, l) nicsel::send((d), (l))
#define NIC_RECV(b, c) nicsel::recv((b), (c))
#else
#define NIC_INIT() virtio_net::init()
#define NIC_GET_MAC(m) virtio_net::get_mac_address(m)
#define NIC_SEND(d, l) virtio_net::send_packet((d), (l))
#define NIC_RECV(b, c) virtio_net::receive_packet((b), (c))
#endif

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace blockos::net {

uint64_t g_rx_frames = 0;   /* frames pulled from the NIC by poll() (diagnostics) */

namespace {

MacAddress g_mac{};
IPv4Address g_ip{{10, 0, 2, 15}};
IPv4Address g_mask{{255, 255, 255, 0}};
IPv4Address g_gw{{10, 0, 2, 2}};

bool g_initialized = false;

} // namespace


// ------------------------------------------------------------
// MAC address
// ------------------------------------------------------------

MacAddress mac_address()
{
    return g_mac;
}


void set_mac_address(
    const uint8_t mac[6]
)
{
    if (mac == nullptr)
        return;

    memcpy(
        g_mac.b,
        mac,
        6
    );
}


// ------------------------------------------------------------
// IPv4 configuration
// ------------------------------------------------------------

IPv4Address ip_address()
{
    return g_ip;
}


IPv4Address netmask()
{
    return g_mask;
}


IPv4Address gateway()
{
    return g_gw;
}


void set_ip_address(
    const IPv4Address& ip
)
{
    g_ip = ip;
}


void set_netmask(
    const IPv4Address& mask
)
{
    g_mask = mask;
}


void set_gateway(
    const IPv4Address& gw
)
{
    g_gw = gw;
}


// ------------------------------------------------------------
// Network initialization
// ------------------------------------------------------------

void init()
{
    if (g_initialized)
        return;

    // --------------------------------------------------------
    // Initialize VirtIO network device
    // --------------------------------------------------------

    if (!NIC_INIT())
    {
        return;
    }

    // --------------------------------------------------------
    // Get MAC address
    // --------------------------------------------------------

    uint8_t mac[6]{};

    if (!NIC_GET_MAC(mac))
    {
        return;
    }

    set_mac_address(mac);

    // --------------------------------------------------------
    // Initialize protocol layers
    // --------------------------------------------------------

    arp_init();
    udp_init();
    tcp_init();
    ipv6_init();

    g_initialized = true;
}


// ------------------------------------------------------------
// Network polling
// ------------------------------------------------------------

void poll()
{
    if (!g_initialized)
        return;

    uint8_t packet[2048];

    for (;;)
    {
        int received =
            NIC_RECV(
                packet,
                sizeof(packet)
            );

        if (received <= 0)
            break;

        ++g_rx_frames;
        ethernet_receive(
            packet,
            static_cast<size_t>(received)
        );
    }

    tcp_tick();
}


// ------------------------------------------------------------
// Main packet entry point
// ------------------------------------------------------------

void receive_packet(
    const void* packet,
    size_t len
)
{
    if (packet == nullptr || len == 0)
        return;

    ethernet_receive(
        packet,
        len
    );
}


// ------------------------------------------------------------
// Send raw Ethernet frame
// ------------------------------------------------------------

bool ethernet_send(
    const MacAddress& destination,
    uint16_t ethertype,
    const void* payload,
    size_t payload_len
)
{
    if (payload == nullptr && payload_len != 0)
        return false;

    constexpr size_t ETH_HEADER_SIZE = 14;
    constexpr size_t ETH_MAX_FRAME   = 1514;

    if (payload_len + ETH_HEADER_SIZE > ETH_MAX_FRAME)
        return false;

    uint8_t frame[ETH_MAX_FRAME];

    // Destination MAC
    memcpy(
        frame + 0,
        destination.b,
        6
    );

    // Source MAC
    memcpy(
        frame + 6,
        g_mac.b,
        6
    );

    // EtherType - network byte order
    frame[12] =
        static_cast<uint8_t>(
            (ethertype >> 8) & 0xFF
        );

    frame[13] =
        static_cast<uint8_t>(
            ethertype & 0xFF
        );

    if (payload_len != 0)
    {
        memcpy(
            frame + ETH_HEADER_SIZE,
            payload,
            payload_len
        );
    }

    return NIC_SEND(
        frame,
        static_cast<unsigned>(
            ETH_HEADER_SIZE + payload_len
        )
    );
}


// ------------------------------------------------------------
// Declared in net.hpp and used by arp/ipv4/ipv6/icmp/dhcp
// ------------------------------------------------------------

uint16_t checksum(const void* data, size_t len)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t sum = 0;

    while (len > 1)
    {
        sum += static_cast<uint32_t>((p[0] << 8) | p[1]);
        p += 2;
        len -= 2;
    }

    if (len == 1)
        sum += static_cast<uint32_t>(p[0] << 8);

    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);

    // Returned in host order of the big-endian sum; callers store it with htons-free
    // byte layout identical to the on-wire representation.
    uint16_t result = static_cast<uint16_t>(~sum);
    return htons(result);
}


void set_ipv4(const IPv4Address& ip,
              const IPv4Address& mask,
              const IPv4Address& gw)
{
    g_ip   = ip;
    g_mask = mask;
    g_gw   = gw;
}


bool send_frame(const uint8_t dst[6],
                uint16_t ethertype,
                const void* payload,
                size_t payload_len)
{
    if (dst == nullptr)
        return false;

    MacAddress destination{};
    memcpy(destination.b, dst, 6);

    return ethernet_send(destination, ethertype, payload, payload_len);
}


void input_frame(const void* frame, size_t len)
{
    receive_packet(frame, len);
}


// ------------------------------------------------------------
// Network state
// ------------------------------------------------------------

bool is_initialized()
{
    return g_initialized;
}

} // namespace blockos::net
