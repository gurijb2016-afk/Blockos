#pragma once
#include <stdint.h>
#include <stddef.h>
#include "net.hpp"

namespace blockos::net {
void icmp_receive(const IPv4Address& src, const void* packet, size_t len);

/* One outstanding echo request. icmp_receive sets replied when the matching echo reply arrives. */
struct PingState {
    bool armed;
    uint16_t id;
    uint16_t seq;
    bool replied;
};
extern PingState g_ping_state;
bool icmp_echo_request(const IPv4Address& dst, uint16_t id, uint16_t seq,
                       const void* data, size_t len);
} // namespace blockos::net
