#pragma once
#include <stdint.h>

/* ICMP echo to an IPv4 address (4 requests, one per second). ip_be is a.b.c.d packed as 0xAABBCCDD.
 * Prints each reply to the serial log and the kernel console. Returns the number of replies. */
int64_t net_ping_syscall(uint32_t ip_be);
