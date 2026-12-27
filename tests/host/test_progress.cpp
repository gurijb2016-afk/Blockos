#include "../../kernel/progress_watch.hpp"
#include <stdio.h>
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
int main() {
    progress::Monitor m(1000);
    CHECK(!m.check(0));              // baseline
    CHECK(!m.check(999));            // not yet stalled
    CHECK(m.check(1000));            // stall reported at threshold
    CHECK(!m.check(5000));           // reported only once per episode
    m.note();
    CHECK(!m.check(5001));           // progress clears the episode
    CHECK(!m.check(5999));
    CHECK(m.check(6001));            // new stall reported again
    m.note_idle();                   // idle counts as progress: no report while waiting
    CHECK(!m.check(6500));
    CHECK(!m.check(7400));
    CHECK(m.check(7500));            // 1000 ms after the last idle event: stall reported
    // steady idle: many events every 100 ms never stall
    progress::Monitor h(1000); uint64_t t = 0; int false_alarm = 0;
    for (int i = 0; i < 100000; ++i) { t += 100; h.note_idle(); if (h.check(t)) ++false_alarm; }
    CHECK(false_alarm == 0);
    // clock going backwards must not underflow into a false stall
    progress::Monitor b(1000);
    CHECK(!b.check(5000));
    CHECK(!b.check(100));            // now < last: no report, no wrap
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
