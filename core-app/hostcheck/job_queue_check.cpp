// job_queue_check — CI host test (core-app.yml host-check step) of takeBestJob (app/src/main/cpp/job_queue.hpp), the tile
// worker's job picker. Cases: empty queue; all jobs stale; stale jobs before, between and after kept ones; the exact shape
// that made the old loop read past the end (a stale job followed by one live job); rank ties (first in queue order wins);
// a single live job. Also checks drop is called exactly once per job and its side effect is applied to every dropped job,
// and that the queue keeps exactly the kept jobs minus the taken one. Exit 0 = all pass.
#include "job_queue.hpp"
#include <cstdio>
#include <map>
#include <vector>

namespace {
struct J { int id; };
int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

std::vector<int> ids(const std::vector<J>& q) {
    std::vector<int> out;
    for (const J& j : q) out.push_back(j.id);
    return out;
}
}  // namespace

int main() {
    using iosmaps::core::takeBestJob;
    std::map<int, int> rank;
    std::map<int, bool> stale, reset;
    std::map<int, int> dropCalls;
    auto drop = [&](const J& j) {
        ++dropCalls[j.id];
        if (!stale[j.id]) return false;
        reset[j.id] = true;   // stands in for "tile back to Idle"
        return true;
    };
    auto rk = [&](const J& j) { return rank[j.id]; };
    auto fresh = [&] { stale.clear(); reset.clear(); dropCalls.clear(); rank.clear(); };

    {   // empty queue
        fresh();
        std::vector<J> q;
        CHECK(!takeBestJob(q, drop, rk));
        CHECK(q.empty());
    }
    {   // all stale: nothing taken, every job dropped once with its state reset
        fresh();
        std::vector<J> q{{1}, {2}, {3}};
        stale = {{1, true}, {2, true}, {3, true}};
        CHECK(!takeBestJob(q, drop, rk));
        CHECK(q.empty());
        CHECK(reset.size() == 3);
        for (int i = 1; i <= 3; ++i) CHECK(dropCalls[i] == 1);
    }
    {   // stale before, between and after the kept jobs 2 and 4; 4 has the better rank
        fresh();
        std::vector<J> q{{1}, {2}, {3}, {4}, {5}};
        stale = {{1, true}, {3, true}, {5, true}};
        rank = {{2, 5}, {4, 1}};
        const auto t = takeBestJob(q, drop, rk);
        CHECK(t && t->id == 4);
        CHECK((ids(q) == std::vector<int>{2}));
        CHECK(reset.size() == 3);
        for (int i = 1; i <= 5; ++i) CHECK(dropCalls[i] == 1);
    }
    {   // the old loop's failure shape: a stale job, then one live job
        fresh();
        std::vector<J> q{{7}, {8}};
        stale = {{7, true}};
        rank = {{8, 3}};
        const auto t = takeBestJob(q, drop, rk);
        CHECK(t && t->id == 8);
        CHECK(q.empty());
    }
    {   // rank ties: the first in queue order is taken, the rest keep their order
        fresh();
        std::vector<J> q{{10}, {11}, {12}};
        rank = {{10, 2}, {11, 1}, {12, 1}};
        const auto t = takeBestJob(q, drop, rk);
        CHECK(t && t->id == 11);
        CHECK((ids(q) == std::vector<int>{10, 12}));
    }
    {   // a single live job
        fresh();
        std::vector<J> q{{20}};
        rank = {{20, 9}};
        const auto t = takeBestJob(q, drop, rk);
        CHECK(t && t->id == 20);
        CHECK(q.empty());
    }
    if (failures) std::printf("job_queue_check: %d FAILED\n", failures);
    else std::printf("job_queue_check: all passed\n");
    return failures ? 1 : 0;
}
