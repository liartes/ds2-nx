// ds2-nx (2026-11-22): the frame dump, first level (ds2_framedump.h).
#include "renut_engine/gpu/render/ds2_framedump.h"
#include <rex/latched_switch.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>

#include "renut_engine/gpu/log.h"

REXCVAR_DEFINE_INT32(ds2_framedump_frames, 8, "DS2",
                     "Frame dump (ZL + ZR + Minus held 1 s, ds2_framedump_at_s, or a file dumps/request): the frames "
                     "recorded in a row (every draw, clear and resolve as text, in dumps/<number>/)")
    .range(1, 120);
REXCVAR_DEFINE_INT32(ds2_framedump_delay_s, 3, "DS2",
                     "Frame dump: the seconds between the request and the first recorded frame (the camera settles "
                     "after the buttons)")
    .range(0, 30);
REXCVAR_DEFINE_BOOL(ds2_framedump_request_file, false, "DS2",
                    "Frame dump: look for a file dumps/request next to the game once a second (a file stat on the SD "
                    "from the render thread); off by default since 2026-11-23, ZL + ZR + Minus and ds2_framedump_at_s "
                    "still work")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ds2_framedump_at_s, 0, "DS2",
                     "Frame dump: a recording asked for at this many seconds after the first frame (0 = none)")
    .range(0, 100000);

namespace renut::gpu::framedump {
namespace {

using Clock = std::chrono::steady_clock;

struct Recording_ {
  uint32_t number = 0;
  uint32_t frame_events = 0;  // events of the current frame
  uint64_t first_frame = 0;
  std::string frames;  // every line, with the frame headers
  std::vector<std::pair<uint64_t, std::string>> constants;
  std::unordered_set<uint64_t> constant_hashes;
  size_t constant_bytes = 0;
  uint32_t events = 0;
};

std::atomic<bool> g_requested{false};
const char *g_why = "";
bool g_waiting = false;           // asked for, waiting for the delay
Clock::time_point g_start_at{};   // the first recorded frame from then
bool g_active = false;
uint64_t g_frame = UINT64_MAX;    // the frame seen last
uint32_t g_frames_done = 0;
Recording_ g_rec;
uint32_t g_number = 0;
uint32_t g_finished = 0;  // TakeFinished
Clock::time_point g_first_seen{};
bool g_at_done = false;
Clock::time_point g_request_file_checked{};
constexpr size_t kConstantBytesMax = 24u << 20;

// On the render thread, once the frames are recorded: a std::thread cannot be made here on the Switch (it threw
// system_error and the game stopped, hDump 2026-11-22), and a hitch after the dump does not matter.
void Write(Recording_ rec) {
  {
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path("dumps") / fmt::format("{:03}", rec.number);
    std::filesystem::create_directories(dir, ec);
    if (FILE *f = std::fopen((dir / "frames.txt").string().c_str(), "wb")) {
      std::fwrite(rec.frames.data(), 1, rec.frames.size(), f);
      std::fclose(f);
    }
    // One write: line by line, newlib's 1 KB buffer made it take tens of seconds on the SD card (the game was closed
    // before the end, hDump2 2026-11-22).
    std::string all;
    all.reserve(rec.constant_bytes + rec.constants.size() * 18);
    for (const auto &[hash, text] : rec.constants) {
      all += fmt::format("{:016X}", hash);
      all += text;
      all += '\n';
    }
    if (FILE *f = std::fopen((dir / "constants.txt").string().c_str(), "wb")) {
      std::fwrite(all.data(), 1, all.size(), f);
      std::fclose(f);
    }
    RGPU_INFO("[framedump] {} written: {} events, {} constant sets ({} KB), {}", dir.string(), rec.events,
              rec.constants.size(), rec.constant_bytes / 1024, ec ? ec.message() : std::string("ok"));
  }
}

uint32_t NextNumber() {
  if (!g_number) {
    std::error_code ec;
    for (uint32_t n = 1; n < 1000; ++n) {
      if (!std::filesystem::exists(std::filesystem::path("dumps") / fmt::format("{:03}", n), ec)) {
        g_number = n;
        break;
      }
    }
    if (!g_number)
      g_number = 999;
    return g_number;
  }
  return ++g_number;
}

}  // namespace

void Request(const char *why) {
  g_why = why;
  g_requested.store(true, std::memory_order_release);
}

bool Recording(uint64_t frame) {
  if (frame == g_frame)
    return g_active;
  // A new frame.
  g_frame = frame;
  const auto now = Clock::now();
  if (g_first_seen == Clock::time_point{})
    g_first_seen = now;
  if (!g_at_done) {
    const int32_t at = REXCVAR_GET(ds2_framedump_at_s);
    if (at <= 0) {
      g_at_done = true;
    } else if (now - g_first_seen >= std::chrono::seconds(at)) {
      g_at_done = true;
      Request("ds2_framedump_at_s");
    }
  }
  // dumps/request, once a second, only with ds2_framedump_request_file (ds2-nx 2026-11-23, the CPU study's lead 4: a
  // file stat on the SD from the render thread, which can wait tens of ms while the game streams or saves).
  static std::atomic<int8_t> request_file_latch_{0};
  const bool request_file = rex::LatchedFlag(request_file_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_framedump_request_file)); });
  if (request_file && now - g_request_file_checked >= std::chrono::seconds(1)) {
    g_request_file_checked = now;
    std::error_code ec;
    if (std::filesystem::exists("dumps/request", ec)) {
      std::filesystem::remove("dumps/request", ec);
      Request("dumps/request");
    }
  }
  if (g_active) {
    if (++g_frames_done >= uint32_t(REXCVAR_GET(ds2_framedump_frames))) {
      g_active = false;
      RGPU_INFO("[framedump] {} frames recorded from frame {} ({})", g_frames_done, g_rec.first_frame, g_why);
      g_finished = g_rec.number;
      Write(std::move(g_rec));
      g_rec = Recording_{};
    }
  }
  if (!g_active && g_requested.exchange(false, std::memory_order_acq_rel)) {
    g_waiting = true;
    g_start_at = now + std::chrono::seconds(REXCVAR_GET(ds2_framedump_delay_s));
    RGPU_INFO("[framedump] asked for ({}): recording in {} s", g_why, REXCVAR_GET(ds2_framedump_delay_s));
  }
  if (g_waiting && now >= g_start_at) {
    g_waiting = false;
    g_active = true;
    g_frames_done = 0;
    g_rec = Recording_{};
    g_rec.number = NextNumber();
    g_rec.first_frame = frame;
    g_rec.frames.reserve(4u << 20);
  }
  if (g_active) {
    g_rec.frame_events = 0;
    g_rec.frames += fmt::format("F {} at {:.3f}\n", frame,
                                std::chrono::duration<double>(now - g_first_seen).count());
  }
  return g_active;
}

uint32_t FrameEvents() {
  return g_active ? g_rec.frame_events : 0;
}

uint32_t TakeFinished() {
  const uint32_t n = g_finished;
  g_finished = 0;
  return n;
}

std::string Dir(uint32_t number) {
  return (std::filesystem::path("dumps") / fmt::format("{:03}", number)).string();
}

void Line(std::string &&text) {
  if (!g_active)
    return;
  g_rec.frames += text;
  g_rec.frames += '\n';
  ++g_rec.events;
  ++g_rec.frame_events;
}

bool HaveConstants(uint64_t hash) {
  return !g_active || g_rec.constant_bytes >= kConstantBytesMax || g_rec.constant_hashes.count(hash) != 0;
}

void Constants(uint64_t hash, std::string &&text) {
  if (!g_active || !g_rec.constant_hashes.insert(hash).second)
    return;
  g_rec.constant_bytes += text.size();
  g_rec.constants.emplace_back(hash, std::move(text));
}

}  // namespace renut::gpu::framedump
