// AnimCommandSystem bad-buffer guard (Cube City freeze / ACSsqtBlend null-output crash, 2026-12-01).
//
// A freeze dump showed an ACSsqtBlend compose op
// (cmd 8, 31-bone face rig) whose output pose-buffer index pointed past its ACS's buffer pool:
//   pool header = [[Data+0]] = { table, 0, count }, count = 20; the op asked for index 21.
// table[21] is 0, so the job wrote through a null SQTOutput (the 16:30 crash); the same command also
// carried a junk dependency (830DDCE8, a static non-job) that made JobScheduler::AddTree spin forever.
//
// This hook sits on SQTProcessEngine::EnQueueCmd (0x828D6598), where the command is turned into an op:
//  - output index >= pool count: log the command, ACS, skeleton and guest call stack, and drop the
//    command. The caller only
//    uses the return value as "the job producing this buffer", so we return the engine's current job.
//  - dependency that is not a live job (backend chain broken): zeroed for this call only, logged.
// cvar skate3_anim_cmd_guard (default on).

#include "generated/skate3_init.h"
#include "skate3_mod_menu_host.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <string>

REXCVAR_DEFINE_BOOL(skate3_anim_cmd_guard, true, "Skate 3",
                    "Drop animation commands whose pose buffer index is past the buffer pool, and strip "
                    "dependencies that are not live jobs (Cube City freeze / sqtBlend null output)");

namespace {
std::atomic<uint64_t> g_dropped{0};
std::atomic<uint64_t> g_deps{0};
std::atomic<uint64_t> g_inputs{0};

uint32_t Load32(uint8_t* base, uint32_t a) {
  return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + a));
}
void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  *reinterpret_cast<uint32_t*>(base + a) = __builtin_bswap32(v);
}

bool InImage(uint32_t a) { return a >= 0x82000000u && a < 0x84000000u; }
bool InCode(uint32_t a) { return a >= 0x82000000u && a < 0x83000000u && (a & 3) == 0; }
bool InGuest(uint32_t a) { return a >= 0x40000000u && a < 0xF0000000u && (a & 3) == 0; }
bool Readable(uint32_t a) { return InGuest(a) || (InImage(a) && (a & 3) == 0); }

// Same chain as skate3_job_tree_guard: scheduler->backends[[job+28]]->vtable[40] must be code.
bool LiveJob(uint8_t* base, uint32_t sched, uint32_t job) {
  if (!InGuest(job) || !InGuest(sched)) return false;
  const uint32_t idx = Load32(base, job + 28);
  if (idx >= 16) return false;
  const uint32_t be = Load32(base, sched + idx * 4);
  if (!InGuest(be) && !InImage(be)) return false;
  const uint32_t vt = Load32(base, be);
  if (!InImage(vt)) return false;
  return InCode(Load32(base, vt + 40));
}

// The scheduler AnimCommandSystem::Flush hands to AddTree (sub_824741C0: [[0x830CFE04]+8]).
uint32_t Scheduler(uint8_t* base) {
  const uint32_t g = Load32(base, 0x830CFE04u);
  return InGuest(g) ? Load32(base, g + 8) : 0;
}

// Pool header {table, 0, count}; returns count, or ~0u if the header can't be read.
uint32_t PoolCount(uint8_t* base, uint32_t data, uint32_t off) {
  if (!Readable(data)) return ~0u;
  const uint32_t hdr = Load32(base, data + off);
  if (!Readable(hdr)) return ~0u;
  return Load32(base, hdr + 8);
}

std::string GuestStack(uint8_t* base, const PPCContext& ctx) {
  std::string s = fmt::format("{:08X}", uint32_t(ctx.lr));
  uint32_t sp = ctx.r1.u32;
  // Each frame link is read only where the host has the page mapped readable: the outermost link
  // points just past the stack's top, which is unmapped on Linux.
  auto readable = [base](uint32_t a) {
    const auto r = skate3::mod_menu::host::Query(base + a);
    return r.valid && r.readable && r.end >= uint64_t(reinterpret_cast<uintptr_t>(base + a)) + 4;
  };
  for (int i = 0; i < 16 && InGuest(sp) && readable(sp); ++i) {
    const uint32_t up = Load32(base, sp);
    // Stay inside this thread's stack: a frame link that jumps more than 1 MB is not one (and the
    // memory past it may be unmapped on the host).
    if (!InGuest(up) || up <= sp || up - sp > 0x100000) break;
    if (!readable(up - 8)) break;
    const uint32_t lr = Load32(base, up - 8);
    if (InCode(lr)) s += fmt::format(" {:08X}", lr);
    sp = up;
  }
  return s;
}

bool ShouldLog(uint64_t n) { return n <= 16 || (n & (n - 1)) == 0; }

// The engine's current job, i.e. what EnQueueCmd returns when it doesn't start a new one.
uint32_t CurrentJob(uint8_t* base, uint32_t engine) {
  const uint32_t e4 = Load32(base, engine + 4);
  const uint32_t jobs = Load32(base, e4 + 4);
  const uint32_t idx = __builtin_bswap16(*reinterpret_cast<const uint16_t*>(base + e4 + 32));
  return Load32(base, jobs + idx * 4);
}
}  // namespace

// SQTProcessEngine::EnQueueCmd(Command*, Skeleton*, Data*, void**, void**, int):
// r3 engine, r4 command (2 BE words), r5 ACS/skeleton owner, r6 Data, r7 void** (stored into the op),
// r8 dependency list, r9 its count.
extern "C" REX_FUNC(
    rex_AnimCmdSys_SQTProcessEngine_EnQueueCmd_QAAPAXPIAVCommand_2_PAVSkeleton_2_PAVData_2_PAXPAPAXI_Z_828D6598) {
  if (!REXCVAR_GET(skate3_anim_cmd_guard) || !InGuest(ctx.r4.u32) || !Readable(ctx.r6.u32)) {
    __imp__rex_AnimCmdSys_SQTProcessEngine_EnQueueCmd_QAAPAXPIAVCommand_2_PAVSkeleton_2_PAVData_2_PAXPAPAXI_Z_828D6598(
        ctx, base);
    return;
  }
  const uint32_t engine = ctx.r3.u32, cmd = ctx.r4.u32, acs = ctx.r5.u32, data = ctx.r6.u32;
  const uint32_t w0 = Load32(base, cmd), w1 = Load32(base, cmd + 4);
  const uint32_t type = w0 >> 27;
  const uint32_t count0 = PoolCount(base, data, 0), count24 = PoolCount(base, data, 24);

  // Output index, as EnQueueCmd picks it (types 13/14 keep it in word 1).
  const uint32_t out = (type == 13 || type == 14) ? ((w1 >> 2) & 0xFFF) : ((w0 >> 15) & 0xFFF);
  const uint32_t bones = Readable(data) ? Load32(base, data + 16) : 0;
  const uint32_t skel = InGuest(acs) ? Load32(base, acs) : 0;

  if (type != 2) {
    const uint32_t in1 = (w1 >> 20) & 0xFFF, in2 = (w1 >> 8) & 0xFFF;
    const uint32_t c1 = ((w0 >> 1) & 1) ? count24 : count0, c2 = (w0 & 1) ? count24 : count0;
    if (in1 >= c1 || in2 >= c2) {
      const uint64_t n = ++g_inputs;
      if (ShouldLog(n))
        REXLOG_WARN("[anim] cmd guard: input past pool #{}: cmd {:08X} {:08X} type {} in1 {}/{} in2 {}/{} acs {:08X} "
                    "bones {} | stack {}",
                    n, w0, w1, type, in1, c1, in2, c2, acs, bones, GuestStack(base, ctx));
    }
  }

  if (count0 != ~0u && out >= count0) {
    const uint64_t n = ++g_dropped;
    if (ShouldLog(n))
      REXLOG_WARN("[anim] cmd guard #{}: dropped cmd {:08X} {:08X} type {}: output buffer {} past pool of {} "
                  "(acs {:08X} skel {:08X} bones {} data {:08X} engine {:08X}) | stack {}",
                  n, w0, w1, type, out, count0, acs, skel, bones, data, engine, GuestStack(base, ctx));
    ctx.r3.u64 = CurrentJob(base, engine);
    return;
  }

  // Dependencies that aren't live jobs: zero them for this call only (EnQueueCmd skips null entries),
  // then put the original values back - the list is the caller's memory.
  const uint32_t sched = Scheduler(base);
  // The dependency list is the 5th argument (r8: EnQueueCmd copies it to r23 and walks it with
  // lwz r8,0(r7)); r7 is the other void** argument, which it only stores into the op.
  const uint32_t list = ctx.r8.u32, ndeps = ctx.r9.u32;
  uint32_t slot[8], value[8];
  uint32_t npatched = 0;
  if (sched && InGuest(list) && ndeps > 0 && ndeps <= 64) {
    for (uint32_t i = 0; i < ndeps && npatched < 8; ++i) {
      const uint32_t dep = Load32(base, list + i * 4);
      if (dep == 0 || LiveJob(base, sched, dep)) continue;
      const uint64_t n = ++g_deps;
      if (ShouldLog(n))
        REXLOG_WARN("[anim] cmd guard: stripped non-job dependency #{} {:08X} (cmd {:08X} {:08X} type {} out {}/{} "
                    "acs {:08X} skel {:08X} bones {}) | stack {}",
                    n, dep, w0, w1, type, out, count0, acs, skel, bones, GuestStack(base, ctx));
      slot[npatched] = i;
      value[npatched] = dep;
      ++npatched;
      Store32(base, list + i * 4, 0);
    }
  }
  __imp__rex_AnimCmdSys_SQTProcessEngine_EnQueueCmd_QAAPAXPIAVCommand_2_PAVSkeleton_2_PAVData_2_PAXPAPAXI_Z_828D6598(
      ctx, base);
  for (uint32_t k = 0; k < npatched; ++k) Store32(base, list + slot[k] * 4, value[k]);
}
