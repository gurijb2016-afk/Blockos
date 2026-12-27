#include "../../kernel/audit.hpp"
#include <stdio.h>
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
int main() {
    audit::Ring r;                                   // zeroed storage is an empty ring
    CHECK(r.size() == 0 && r.total() == 0);
    r.push(audit::Event::MmapRefused, 7, 0x10, 0x20);
    CHECK(r.size() == 1 && r.total() == 1);
    CHECK(r.at(0).seq == 1 && r.at(0).pid == 7 && r.at(0).arg0 == 0x10 && r.at(0).arg1 == 0x20);
    CHECK(r.at(0).type == audit::Event::MmapRefused);
    // fill past capacity: size caps, oldest dropped, order preserved
    for (size_t i = 0; i < audit::kCapacity + 10; ++i)
        r.push(audit::Event::MunmapRefused, 1, i, 0);
    CHECK(r.size() == audit::kCapacity);
    CHECK(r.total() == audit::kCapacity + 11);
    CHECK(r.at(0).arg0 == 10);                       // first 10 pushes were overwritten
    CHECK(r.at(audit::kCapacity - 1).arg0 == audit::kCapacity + 9);
    bool ordered = true;
    for (size_t i = 1; i < r.size(); ++i) if (r.at(i).seq != r.at(i - 1).seq + 1) ordered = false;
    CHECK(ordered);
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
