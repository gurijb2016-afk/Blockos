#include "safety.hpp"
#include <stdio.h>
#include <stddef.h>

static int fails = 0;
static int checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

struct State { uint32_t mode; int32_t setpoint; uint64_t counter; };

static void flip(uint8_t* p, size_t bit) { p[bit / 8] ^= (uint8_t)(1u << (bit % 8)); }

int main() {
    // --- watchdog ---
    safety::Watchdog w(1000);
    CHECK(!w.expired(0));                 // not armed: never expires
    w.arm(100);
    CHECK(!w.expired(1099));              // just under timeout
    CHECK(w.expired(1100));               // exactly at timeout
    w.kick(1050);
    CHECK(!w.expired(2049));
    CHECK(w.expired(2050));
    w.kick(3000);
    CHECK(!w.expired(3999));
    CHECK(w.expired(4000));
    CHECK(w.expired(0));                  // clock moved backwards: fail-safe expired
    w.disarm();
    CHECK(!w.expired(99999999));

    // --- CRC ---
    CHECK(safety::crc32("123456789", 9) == 0xCBF43926u);  // standard CRC-32 check value

    // --- guarded record: normal round trip ---
    State s{0xA5u, -42, 7};
    safety::GuardedRecord<State> r;
    r.store(s);
    State o{};
    CHECK(r.load(o));
    CHECK(o.mode == 0xA5u && o.setpoint == -42 && o.counter == 7);

    // --- single bit flip in every bit of the value and CRC of every copy: always recovered ---
    using Slot = safety::GuardedRecord<State>::Slot;
    const size_t value_bits = sizeof(State) * 8;
    const size_t crc_off = offsetof(Slot, crc);
    size_t flip_cases = 0, flip_bad = 0;
    for (size_t c = 0; c < safety::GuardedRecord<State>::kCopies; ++c) {
        for (size_t b = 0; b < value_bits + 32; ++b) {
            safety::GuardedRecord<State> g;
            g.store(s);
            size_t bit = b < value_bits ? b : (crc_off * 8 + (b - value_bits));
            // value bits are at offset 0; CRC bits are at crc_off (placed after padding)
            if (b < value_bits) flip(g.raw_copy(c), bit);
            else flip(g.raw_copy(c) + crc_off, b - value_bits);
            State x{};
            bool ok = g.load(x);
            ++flip_cases;
            if (!(ok && x.mode == 0xA5u && x.setpoint == -42 && x.counter == 7)) ++flip_bad;
        }
    }
    CHECK(flip_bad == 0);
    printf("single-bit flips: %zu cases, %zu wrong\n", flip_cases, flip_bad);

    // --- two copies corrupted: third copy still recovers, and both bad copies are rewritten ---
    {
        safety::GuardedRecord<State> g;
        g.store(s);
        flip(g.raw_copy(0), 3);
        flip(g.raw_copy(1), 17);
        State x{};
        CHECK(g.load(x));
        CHECK(x.mode == 0xA5u && x.setpoint == -42 && x.counter == 7);
        // after repair, corrupting only copy 2 must still be recoverable
        flip(g.raw_copy(2), 5);
        State y{};
        CHECK(g.load(y));
        CHECK(y.mode == 0xA5u && y.setpoint == -42 && y.counter == 7);
    }

    // --- all three copies corrupted: load must report failure, not return garbage ---
    {
        safety::GuardedRecord<State> g;
        g.store(s);
        flip(g.raw_copy(0), 0);
        flip(g.raw_copy(1), 9);
        flip(g.raw_copy(2), 40);
        State x{};
        CHECK(!g.load(x));
    }

    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
