#pragma once
// job_queue — how a fetch/build worker (core.cpp worker()) picks its next tile job, as two separate standard steps so no
// index is carried across a removal (erase-remove idiom, then std::min_element):
//   1. every job `drop(job)` returns true for is removed; drop is called exactly once per job and may update that tile's own
//      state (e.g. back to Idle so a later frame can queue it again);
//   2. the job with the smallest rank(job) among the rest is removed and returned (the first one in queue order on ties).
// Empty optional = nothing left to do. Replaces a one-pass loop that used the starting queue size as its "none chosen" mark;
// once a stale job had been removed that mark no longer matched the size and the loop could read past the end of the queue
// (Codex source review 2026-12-10; can kill the process; fast pan/pinch makes queued jobs stale).
// Tested in CI by core-app/hostcheck/job_queue_check.cpp (empty, all stale, stale before/between/after kept jobs, ties).
#include <algorithm>
#include <optional>
#include <vector>

namespace iosmaps::core {

template <class Job, class Drop, class Rank>
std::optional<Job> takeBestJob(std::vector<Job>& jobs, Drop drop, Rank rank) {
    jobs.erase(std::remove_if(jobs.begin(), jobs.end(), drop), jobs.end());
    const auto best = std::min_element(jobs.begin(), jobs.end(),
                                       [&rank](const Job& a, const Job& b) { return rank(a) < rank(b); });
    if (best == jobs.end()) return std::nullopt;
    Job job = *best;
    jobs.erase(best);
    return job;
}

}  // namespace iosmaps::core
