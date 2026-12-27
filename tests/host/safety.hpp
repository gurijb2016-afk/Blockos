// BlockOS safety primitives: software watchdog and CRC-guarded triple-redundant records.
// Pure logic with no hardware access, so it builds on the host for unit tests and can later
// be compiled into the kernel. No exceptions, no heap, no libc beyond <stdint.h>/<string.h>.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace safety {

// Software watchdog driven by an external monotonic clock (nanoseconds).
// Fail-safe: a clock that runs backwards counts as expired.
class Watchdog {
public:
    explicit Watchdog(uint64_t timeout_ns) : timeout_(timeout_ns), last_(0), armed_(false) {}
    void arm(uint64_t now)   { last_ = now; armed_ = true; }
    void kick(uint64_t now)  { if (armed_) last_ = now; }
    void disarm()            { armed_ = false; }
    bool armed() const       { return armed_; }
    bool expired(uint64_t now) const {
        if (!armed_) return false;
        if (now < last_) return true;          // clock went backwards: treat as a fault
        return now - last_ >= timeout_;
    }
private:
    uint64_t timeout_;
    uint64_t last_;
    bool armed_;
};

// CRC-32 (IEEE 802.3, reflected, polynomial 0xEDB88320).
inline uint32_t crc32(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// Three copies of T, each stored with its own CRC.
// load() returns the first copy whose CRC matches, then rewrites every bad copy from it.
// It fails only when all three copies are bad. Limitation: a store interrupted between
// copies leaves mixed generations that all pass CRC; callers must serialize store().
template <typename T>
class GuardedRecord {
public:
    struct Slot {
        T value;
        uint32_t crc;
    };

    static constexpr size_t kCopies = 3;

    void store(const T& v) {
        for (size_t i = 0; i < kCopies; ++i) {
            copy_[i].value = v;
            copy_[i].crc = crc32(&copy_[i].value, sizeof(T));
        }
    }

    bool load(T& out) {
        bool ok[kCopies];
        int src = -1;
        for (size_t i = 0; i < kCopies; ++i) {
            ok[i] = crc32(&copy_[i].value, sizeof(T)) == copy_[i].crc;
            if (ok[i] && src < 0) src = (int)i;
        }
        if (src < 0) return false;
        out = copy_[src].value;
        for (size_t i = 0; i < kCopies; ++i)
            if (!ok[i]) copy_[i] = copy_[src];   // scrub the bad copy
        return true;
    }

    // Test hook: raw bytes of one copy, used to inject bit flips.
    uint8_t* raw_copy(size_t i) { return reinterpret_cast<uint8_t*>(&copy_[i]); }

private:
    Slot copy_[kCopies];
};

} // namespace safety
