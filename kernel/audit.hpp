// BlockOS security audit log: fixed ring buffer of security-relevant events plus an immediate
// serial line per event. No heap, no exceptions. The Ring type is pure logic and host-testable.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace audit {

enum class Event : uint8_t {
    MmapRefused = 1,    // mmap rejected a range (EINVAL/ENOMEM)
    MunmapRefused = 2,  // munmap rejected a range outside the user half
    ExecStart = 3,      // execve accepted a path; arg0/arg1 hold its first 16 bytes
};

struct Record {
    uint64_t seq;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t pid;
    Event type;
};

constexpr size_t kCapacity = 256;

// Overwrites the oldest record when full. Zero-initialised storage is a valid empty ring
// (no constructors are run for kernel globals), so no constructor is needed.
class Ring {
public:
    void push(Event t, uint32_t pid, uint64_t a0, uint64_t a1) {
        Record& r = buf_[head_ % kCapacity];
        r.seq = ++seq_;
        r.arg0 = a0;
        r.arg1 = a1;
        r.pid = pid;
        r.type = t;
        ++head_;
    }
    size_t size() const { return head_ < kCapacity ? head_ : kCapacity; }
    // i = 0 is the oldest retained record.
    const Record& at(size_t i) const { return buf_[(head_ - size() + i) % kCapacity]; }
    uint64_t total() const { return seq_; }

private:
    Record buf_[kCapacity];
    size_t head_ = 0;
    uint64_t seq_ = 0;
};

// Kernel glue: records into the global ring and writes one serial line.
void log(Event t, uint32_t pid, uint64_t a0, uint64_t a1);

} // namespace audit
