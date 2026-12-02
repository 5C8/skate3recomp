// EA::Jobs dangling-job guard (rexruntime.dll+0x52b9d2 crash, seen since 2026-11-17).
//
// AnimCommandSystem::EndCommandSet -> Flush -> UpdateNullJobDependencies (0x828D1448) hands a job
// from its per-slot array ([this+184]) to JobScheduler::AddTree (0x829098D0), which walks the job's
// dependency lists and calls Job::INTERNAL_AddNotReady (0x829091E0) on every job not yet visited.
// AddNotReady picks the job's backend as scheduler->backends[[job+28]] and calls its vtable slot 40
// (and then slot 56 of [job+72]). Twice on 2026-11-30 (and on 17/18/23/24/27 Nov) that target was
// the same non-code address 0x70190000: the job object was stale (finished / reused) while still
// referenced, so its backend index pointed past the backend table.
//
// The guard checks that chain before the game uses it. A job that fails it is not a live job, so
// it is skipped (nothing else can be waiting on it) and logged with its bytes and the caller.
// cvar skate3_job_tree_guard (default on).

#include "generated/skate3_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <utility>

REXCVAR_DEFINE_BOOL(skate3_job_tree_guard, true, "Skate 3",
                    "Skip EA::Jobs jobs whose backend chain is broken (stale job still referenced in "
                    "an animation job tree) instead of crashing in AddNotReady");

namespace {
std::atomic<uint64_t> g_skipped{0};

uint32_t Load32(uint8_t* base, uint32_t a) {
  return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + a));
}

bool InImage(uint32_t a) { return a >= 0x82000000u && a < 0x84000000u; }
bool InCode(uint32_t a) { return a >= 0x82000000u && a < 0x83000000u && (a & 3) == 0; }
bool InGuest(uint32_t a) { return a >= 0x40000000u && a < 0xF0000000u && (a & 3) == 0; }

struct Chain {
  uint32_t idx = 0, be = 0, vt = 0, fn = 0;
  bool ok = false;
};

// The chain AddNotReady dereferences first: scheduler->backends[[job+28]]->vtable[40].
Chain Check(uint8_t* base, uint32_t sched, uint32_t job) {
  Chain c;
  if (!InGuest(job) || !InGuest(sched)) return c;
  c.idx = Load32(base, job + 28);
  if (c.idx >= 16) return c;
  c.be = Load32(base, sched + c.idx * 4);
  if (!InGuest(c.be) && !InImage(c.be)) return c;
  c.vt = Load32(base, c.be);
  if (!InImage(c.vt)) return c;
  c.fn = Load32(base, c.vt + 40);
  c.ok = InCode(c.fn);
  return c;
}

void LearnValid(const Chain& c) {
  // Log the first few distinct healthy (index, vtable) pairs, to tighten the check later.
  static std::mutex m;
  static std::set<std::pair<uint32_t, uint32_t>> seen;
  std::lock_guard<std::mutex> lock(m);
  if (seen.size() >= 4 || !seen.insert({c.idx, c.vt}).second) return;
  REXLOG_INFO("[jobs] tree guard: healthy backend idx {} be {:08X} vtable {:08X} slot40 {:08X}", c.idx, c.be,
              c.vt, c.fn);
}

void Report(uint8_t* base, const char* where, PPCContext& ctx, uint32_t sched, uint32_t job, const Chain& c) {
  const uint64_t n = ++g_skipped;
  if (n > 16 && (n & (n - 1)) != 0) return;
  std::string bytes;
  if (InGuest(job)) {
    for (uint32_t o = 0; o < 0x60; o += 4) bytes += fmt::format("{:08X} ", Load32(base, job + o));
  }
  REXLOG_WARN("[jobs] tree guard #{}: {} skipped stale job {:08X} (sched {:08X} idx {} be {:08X} vt {:08X} "
              "fn {:08X}) lr {:08X} | job: {}",
              n, where, job, sched, c.idx, c.be, c.vt, c.fn, uint32_t(ctx.lr), bytes);
}
}  // namespace

// JobScheduler::AddTree(Job&): r3 = scheduler, r4 = root job.
extern "C" REX_FUNC(rex_EA_Jobs_JobScheduler_AddTree_QAAXAAVJob_23_Z_829098D0) {
  if (REXCVAR_GET(skate3_job_tree_guard)) {
    const Chain c = Check(base, ctx.r3.u32, ctx.r4.u32);
    if (!c.ok) {
      Report(base, "AddTree", ctx, ctx.r3.u32, ctx.r4.u32, c);
      return;
    }
    LearnValid(c);
  }
  __imp__rex_EA_Jobs_JobScheduler_AddTree_QAAXAAVJob_23_Z_829098D0(ctx, base);
}

// Job::INTERNAL_AddNotReady(JobScheduler&): r3 = job, r4 = scheduler (dependents reached by AddTree).
extern "C" REX_FUNC(rex_EA_Jobs_Job_INTERNAL_AddNotReady_QAAXAAVJobScheduler_23_Z_829091E0) {
  if (REXCVAR_GET(skate3_job_tree_guard)) {
    const Chain c = Check(base, ctx.r4.u32, ctx.r3.u32);
    if (!c.ok) {
      Report(base, "AddNotReady", ctx, ctx.r4.u32, ctx.r3.u32, c);
      return;
    }
  }
  __imp__rex_EA_Jobs_Job_INTERNAL_AddNotReady_QAAXAAVJobScheduler_23_Z_829091E0(ctx, base);
}
