// ds2-nx (2026-12-02): Dark Souls II's occlusion queries answered under Renut's renderer.
//
// The game culls its map with a hierarchy of boxes (the 0x82FB module): a box is drawn under a Direct3D occlusion query
// and what it holds is drawn again only when more than 10 samples passed. D3DQuery_Issue (sub_829E8020) asks for the
// counts with Xenos commands, which Renut does not run: every query stayed "not ready" for ever
// (ds2_occlusion_census: 0 answered), so nothing was ever culled that way and the game polled the same queries every
// frame (6 % of the main thread's running samples in the combat session of 2026-11-27).
//
// ds2_occlusion_queries = 2, from renut_nx_ultimate_base's ports 395 (Gears-NX) and 491 (pgr3-nx): the GPU's samples-passed
// counter reported into a ring of pairs at BEGIN and END, in the render thread's stream, in order with the draws; GetData
// (ds2_native_hot.cpp, NativeGetData) answers END minus BEGIN once both reports are in, in the game's samples (the render
// scale squared taken out), and "not ready" until then, which this game takes in its stride: it keeps the last state and
// asks again next frame. Visible instead of a count: a query whose box was not drawn (its shaders being compiled), one
// recorded into a command buffer, one with nothing in for a second.
// The answer lives here and not in the game's counters: nothing is written to guest memory behind the game's back.
#include "renut_engine/gpu/ds2_occlusion.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/latched_switch.h>
#include <rex/ppc.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video_internal.h"
#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/log.h"

#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

REXCVAR_DEFINE_INT32(ds2_occlusion_queries, 0, "DS2/GPU",
                     "The game's occlusion queries (it culls what is behind walls with them): 0 = never answered, "
                     "nothing is culled and the game polls them for ever, 1 = always visible, 2 = the GPU's own counts "
                     "(deko3d; elsewhere as 1)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace ds2::occlusion {
namespace {
using namespace renut::gpu;

constexpr uint32_t kPairs = 4096;  // ~50 queries a frame: a pair comes back ~80 frames later
constexpr uint32_t kVisible = 1000;  // what the SDK's emulated GPU answers
constexpr uint64_t kStaleNs = 1'000'000'000ull;

std::unique_ptr<plume::RenderQueryPool> g_pool;                // render thread
std::atomic<volatile uint64_t*> g_words{nullptr};              // its memory: 2 words a report (count, timestamp)
std::atomic<bool> g_pool_asked{false};
std::atomic<float> g_ratio[kPairs];                            // of each ended pair; < 0: no draw in it
float g_draw_ratio = -1.0f;                                    // render thread

struct Query {
  uint32_t pair = 0;
  bool ended = false, has_pair = false;
  uint64_t begun_ns = 0;
};
std::mutex g_mutex;
std::unordered_map<uint32_t, Query> g_queries;  // by query object
uint32_t g_next = 0;
// Read's answers, by why (Report): the GPU's count, then the visible ones: no query known, no pair, no draw, stale.
std::atomic<uint64_t> g_why[6];
enum Why { kCount, kPendingWhy, kUnknown, kNoPair, kNoDraw, kStale };
Answer Tell(Why why, Answer answer = Answer::kIn) {
  g_why[why].fetch_add(1, std::memory_order_relaxed);
  return answer;
}

uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint32_t Be(const u8* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

bool RealOn() {
#if defined(PLUME_DEKO3D)
  return Mode() == 2 && IsDeko3D();
#else
  return false;
#endif
}

void ReportLocked(uint32_t index) {
#if defined(PLUME_DEKO3D)
  auto& s = State();
  if (g_pool && Video::EnsureCommandListLocked())
    plume::Deko3DReportSamplesPassed(s.command_list, g_pool.get(), index);
#else
  (void)index;
#endif
}

void MakePool() {
  if (g_pool_asked.exchange(true)) return;
  render_thread::Queue([] {
#if defined(PLUME_DEKO3D)
    auto& s = State();
    g_pool = s.device ? s.device->createQueryPool(kPairs * 2) : nullptr;
    if (g_pool) g_words.store(plume::Deko3DQueryPoolWords(g_pool.get()), std::memory_order_release);
    RGPU_INFO("[occlusion] a ring of {} report pairs {} (ds2_occlusion_queries)", kPairs, g_pool ? "made" : "NOT made");
#endif
  });
}

}  // namespace

bool g_open = false;

// D3DQuery_Issue(query, flags), on the game's thread after the game's own: 2 = BEGIN, 1 = END.
void Count(uint32_t query, uint32_t flags) {
  if (!RealOn()) return;
  const u8* q = GuestPtr<u8>(query);
  if (!q || Be(q + 4) != 9 || !(flags & 3)) return;
  const uint32_t device_va = Be(q);
  const bool begin = (flags & 2) != 0;
  volatile uint64_t* words = g_words.load(std::memory_order_acquire);
  if (!words) MakePool();
  const bool counted = words && !IsRecordingCommandBuffer(device_va);
  uint32_t index = 0;
  if (counted) FlushDeferredVertices(device_va);
  {
    std::lock_guard lock(g_mutex);
    Query& e = g_queries[query];
    if (begin) {
      e = Query{};
      e.begun_ns = NowNs();
      if (!counted) return;
      e.pair = g_next++ % kPairs;
      e.has_pair = true;
      volatile uint64_t* w = words + size_t(e.pair) * 4;
      w[0] = w[1] = w[2] = w[3] = 0;
      index = e.pair * 2;
    } else {
      if (!e.has_pair || e.ended) return;
      if (!counted) {  // begun on a device, ended in a command buffer: no count
        e.has_pair = false;
        return;
      }
      e.ended = true;
      index = e.pair * 2 + 1;
    }
  }
  render_thread::Queue([index, begin] {
    ReportLocked(index);
    if (begin) g_draw_ratio = -1.0f;
    else g_ratio[index / 2].store(g_draw_ratio, std::memory_order_release);
    g_open = begin;
  });
}
void NoteDraw(float ratio) { g_draw_ratio = ratio; }

int Mode() {
  static const int mode = banjo::renut_gpu::Active() ? REXCVAR_GET(ds2_occlusion_queries) : 0;
  return mode;
}

Answer Read(uint32_t query, uint32_t& samples) {
  samples = kVisible;
  if (!RealOn()) return Answer::kIn;
  Query e;
  {
    std::lock_guard lock(g_mutex);
    const auto it = g_queries.find(query);
    if (it == g_queries.end()) return Tell(kUnknown);
    e = it->second;
  }
  if (!e.has_pair || !e.ended) return Tell(kNoPair);
  volatile uint64_t* w = g_words.load(std::memory_order_acquire) + size_t(e.pair) * 4;
  if (!w[1] || !w[3])
    return NowNs() - e.begun_ns < kStaleNs ? Tell(kPendingWhy, Answer::kPending) : Tell(kStale);
  const uint64_t a = w[0], b = w[2];
  // The ratio is stored with the END report's recording, before the GPU can have written that report.
  const float ratio = g_ratio[e.pair].load(std::memory_order_acquire);
  if (b < a || !(ratio > 0.0f)) return Tell(kNoDraw);
  samples = uint32_t(std::min(double(b - a) / double(ratio) + 0.5, double(0x7FFFFFFF)));
  return Tell(kCount);
}

std::string Report() {
  auto take = [](Why w) { return g_why[w].exchange(0, std::memory_order_relaxed); };
  return fmt::format("{} the GPU's count, {} not in yet; visible: {} unknown, {} without a pair, {} without a draw, {} stale",
                     take(kCount), take(kPendingWhy), take(kUnknown), take(kNoPair), take(kNoDraw), take(kStale));
}

// The particles' layer. The game records its draws and plays them later; the queries are issued at that time, the effects' own one
// right before and after its particles: a query issued while the layer's surface is bound.
std::atomic<uint32_t> g_layer_color{0}, g_layer_depth{0};
void SetParticleLayer(uint32_t color, uint32_t depth) {
  if (g_layer_color.load(std::memory_order_relaxed) == color && g_layer_depth.load(std::memory_order_relaxed) == depth) return;
  g_layer_depth.store(depth, std::memory_order_relaxed);
  g_layer_color.store(color, std::memory_order_release);
  RGPU_INFO("[particle layer] the game's surfaces: {:08X}, depth {:08X}", color, depth);
}

void Issued(uint32_t query, uint32_t flags) {
  const uint32_t layer = g_layer_color.load(std::memory_order_acquire);
  const u8* q = layer ? GuestPtr<u8>(query) : nullptr;
  const uint32_t device = q && Be(q + 4) == 9 ? Be(q) : 0;
  const u8* d = device ? GuestPtr<u8>(device) : nullptr;
  const bool particles = d && Be(d + d3d::kDeviceOffsetRenderTargets) == layer;
  if (particles && (flags & 2)) {  // before the count begins
    FlushDeferredVertices(device);
    render_thread::Queue([layer, depth = g_layer_depth.load(std::memory_order_relaxed)] { BeginParticleLayerLocked(layer, depth); });
  }
  Count(query, flags);
  if (particles && (flags & 3) == 1) {  // after it has ended
    FlushDeferredVertices(device);
    render_thread::Queue([] { EndParticleLayerLocked(); });
  }
}

}  // namespace ds2::occlusion
