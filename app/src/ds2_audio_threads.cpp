// Dark Souls II: the priority of FMOD's mixer thread on the Switch.
//
// The game's sound is FMOD Ex 4.40 (docs/ds2-notes.md): a software mixer on its own thread, "FMOD mixer thread", that
// hands XAudio2 one block of 256 samples (5.33 ms) at a time. FMOD asks the system for a high priority for it
// (FMOD_OS_Thread_Create, sub_82853228, calls SetThreadPriority and picks its hardware thread by the thread's name),
// but on the Switch every guest thread runs at 0x3B, the only priority Horizon time-slices (sdk/src/system/
// xthread.cpp, SwitchPriorityFor): the mixer takes turns, 10 ms at a time, with the game's main thread and the other
// busy guest threads, on three cores the renderer's threads also use. When its turn comes late the block goes out
// late and XAudio2 plays a gap: the "robotic", dragging sound of the twentieth build's console session
// (2026-10-13), where the XMA data was ready more than two blocks late in 20 to 50 % of the ten-second windows.
// nfsmw-nx had the same symptom with its own audio server thread and fixed it the same way
// (docs/audio-and-video.md, "Robotic audio": priority 0x2D, "the one that helped most").
//
// Every FMOD thread starts in FMOD::Thread::callback, sub_8285C200 (the routine FMOD::Thread::initThread,
// sub_8285C480, gives CreateThread: lis r11,-32125; addi r4,r11,-16592), with r3 = the Thread object, whose name
// initThread copied to offset 5 (addi r3,r31,5; strncpy 256). The hook reads the name on the new thread itself and
// raises that thread; the mixer blocks between blocks (it waits for XAudio2), so above the time-sliced band it takes
// the CPU when it has a block to mix and gives it back.

#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>

#include <rex/audio/audio_system.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/kernel/xboxkrnl/threading.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

#if REX_PLATFORM_SWITCH
#include <switch.h>
#endif

REXCVAR_DEFINE_INT32(ds2_audio_mixer_priority, REX_PLATFORM_SWITCH != 0 ? 0x2D : 0, "DS2",
                     "Switch: Horizon priority of FMOD's mixer thread (0x1C-0x3A; the renderer's ring runs at 0x2C, "
                     "the SDK's audio threads at 0x2B). 0 = the guest threads' own, 0x3B, where it takes turns with "
                     "the game's busy threads and its blocks go out late (robotic sound). Default 45 (0x2D)")
    .range(0, 0x3B);
REXCVAR_DEFINE_INT32(ds2_audio_stream_priority, 0, "DS2",
                     "Switch: the same for \"FMOD stream thread\" (it feeds the streamed sounds to the mixer). 0 = "
                     "left with the guest threads; to try if music or voices still break up with the mixer raised")
    .range(0, 0x3B);

namespace {

void Raise(const char* name, int32_t priority) {
  if (priority <= 0) {
    REXLOG_INFO("[audio] {} started: priority left with the guest threads", name);
    return;
  }
#if REX_PLATFORM_SWITCH
  const Result result = svcSetThreadPriority(CUR_THREAD_HANDLE, uint32_t(priority));
  REXLOG_INFO("[audio] {}: Horizon priority {:#x} {}", name, priority,
              R_SUCCEEDED(result) ? "set" : "REFUSED by the system");
#else
  REXLOG_INFO("[audio] {}: priority {:#x} asked for (Switch only: nothing changed here)", name, priority);
#endif
}

// Set on FMOD's mixer thread (the hook below): its sleeps between passes become waits for the end of XAudio2's.
thread_local bool t_mixer_thread = false;

}  // namespace

// FMOD::Thread::callback(void* thread).
REX_EXTERN(__imp__sub_8285C200);
REX_HOOK_RAW(sub_8285C200) {
  const uint32_t thread = ctx.r3.u32;
  if (thread >= 0x10000 && thread < 0xFFFF0000u - 261) {
    char name[32] = {};
    std::memcpy(name, base + thread + 5, sizeof(name) - 1);
    const std::string_view text(name);
    if (text == "FMOD mixer thread") {
      t_mixer_thread = true;
      Raise(name, REXCVAR_GET(ds2_audio_mixer_priority));
    } else if (text == "FMOD stream thread") {
      Raise(name, REXCVAR_GET(ds2_audio_stream_priority));
    } else {
      REXLOG_INFO("[audio] FMOD thread \"{}\" started (priority left as it is)", name);
    }
  }
  __imp__sub_8285C200(ctx, base);
}

// The crackle (2026-12-09/10): one 256-sample block now and then that holds the sound of the block that should come
// 4 blocks (one round of FMOD's ring) later. FMOD's Xenon output plays a ring of 4 blocks through one looping
// XAudio2 source voice, and its mixer thread runs polled (FMOD's 0x400000 init flag is not set: sub_82877B10 takes
// the branch with no semaphore and a ~1 ms sleep): each pass (OutputPolled::threadFunc, sub_82877D58) asks the
// output for its play position (getposition, sub_828E9D38: the voice's GetState SamplesPlayed modulo the ring's
// length, output+708) and mixes the next round into every block the cursor has left behind. If XAudio2 counts a
// block as played before its pass has finished reading it (its thread preempted in the middle of the pass, which
// the Switch's three time-sliced cores make common), the mixer overwrites that block too early and the pass reads
// the next round's sound there: a hard step at each end, the click. Reporting the position one block behind leaves
// FMOD two blocks of the ring ahead of the player instead of three and never lets it touch the block being read.
REXCVAR_DEFINE_INT32(ds2_fmod_position_lag, 256, "DS2",
                     "Samples the play position FMOD's mixer is told lags behind XAudio2's (one 256-sample block by "
                     "default), so that it never rewrites the block being played: the crackle of 2026-12-10. 0 = "
                     "the game's own position")
    .range(0, 768);

// The native wake-up (2026-12-10 night). XAudio2's whole pass runs inside the client callback the Audio Worker calls
// (it ends with XAudioSubmitRenderDriverFrame), so the host knows when a pass is reading the ring: the position is
// put one block back only while a pass is in flight (FMOD keeps its three blocks of lead the rest of the time), and
// the mixer, instead of polling every millisecond, sleeps until the end of the next pass. In polled mode a pass of
// FMOD's mixer has nothing to do until the position moves, which only a pass of XAudio2 does: the wait is bounded by
// 20 ms (about four blocks) only so that the mixer never stays asleep if the passes stop (the voice stopped).
REXCVAR_DEFINE_BOOL(ds2_fmod_mixer_sync, true, "DS2",
                    "FMOD's mixer woken at the end of each XAudio2 pass instead of every millisecond, and told the "
                    "play position ds2_fmod_position_lag samples behind only while a pass is reading the ring. "
                    "false = the lag always, and the game's 1 ms polling");

namespace {

std::atomic<uint32_t> g_pass_running{0};
std::atomic<uint64_t> g_passes_done{0};
std::mutex g_pass_mutex;
std::condition_variable g_pass_done;
thread_local uint64_t t_passes_seen = 0;  // the mixer's: g_passes_done when it last asked for the position

void BeforePass(size_t) {
  g_pass_running.store(1);
}

void AfterPass(size_t) {
  g_pass_running.store(0);
  {
    std::lock_guard<std::mutex> lock(g_pass_mutex);
    g_passes_done.fetch_add(1);
  }
  g_pass_done.notify_all();
}

struct InstallPassHooks {
  InstallPassHooks() {
    rex::audio::SetHookBeforeFrame(BeforePass);
    rex::audio::SetHookAfterFrame(AfterPass);
  }
} g_install_pass_hooks;

}  // namespace

// FMOD Xenon output getposition(output r3, unsigned* pcm r4).
REX_EXTERN(__imp__sub_828E9D38);
REX_HOOK_RAW(sub_828E9D38) {
  const uint32_t output = ctx.r3.u32;
  const uint32_t out = ctx.r4.u32;
  const bool sync = REXCVAR_GET(ds2_fmod_mixer_sync);
  t_passes_seen = g_passes_done.load();
  __imp__sub_828E9D38(ctx, base);
  const uint32_t lag = uint32_t(REXCVAR_GET(ds2_fmod_position_lag));
  if (lag == 0 || ctx.r3.u32 != 0 || output == 0 || out == 0) {
    return;
  }
  // Read after SamplesPlayed: a pass not running now has finished reading whatever it counted.
  if (sync && g_pass_running.load() == 0) {
    return;
  }
  const auto load = [base](uint32_t a) {
    uint32_t v;
    std::memcpy(&v, base + a, 4);
    return std::byteswap(v);
  };
  const uint32_t length = load(output + 708);
  if (length <= lag) {
    return;
  }
  const uint32_t position = load(out);
  const uint32_t lagged = std::byteswap(position >= lag ? position - lag : position + length - lag);
  std::memcpy(base + out, &lagged, 4);
}

// FMOD_OS_Time_Sleep(ms r3): on the mixer thread, the wait for the end of the next XAudio2 pass, at most 20 ms.
REX_EXTERN(__imp__sub_828531C8);
REX_HOOK_RAW(sub_828531C8) {
  const int32_t ms = ctx.r3.s32;
  if (!t_mixer_thread || ms <= 0 || !REXCVAR_GET(ds2_fmod_mixer_sync)) {
    __imp__sub_828531C8(ctx, base);
    return;
  }
  static thread_local uint64_t woken = 0, timed_out = 0;
  {
    std::unique_lock<std::mutex> lock(g_pass_mutex);
    const uint64_t seen = t_passes_seen;
    const bool ended = g_pass_done.wait_for(lock, std::chrono::milliseconds(20),
                                            [seen] { return g_passes_done.load() != seen; });
    ++(ended ? woken : timed_out);
  }
  if (((woken + timed_out) & 8191) == 0) {
    REXLOG_INFO("[audio] FMOD mixer: {} waits ended by an XAudio2 pass, {} by the 20 ms limit", woken, timed_out);
  }
  ctx.r3.u64 = 0;
}

// XAudio2's processing thread (2026-12-11). The game's XAudio2 render callback (sub_82C2B3D8, called by the Audio
// Worker with its context in r3) does not mix: it sets the event at context+76 for XAudio2's own processing thread
// and waits until that thread has rendered the frame. That thread is a guest one, so on the Switch it runs at 0x3B,
// time-sliced with the game's busy threads: at a hitch of the scene (a 362 ms frame on the Lite) each pass waited
// 2-9 ms for it, tens of times in a few seconds. It is recognised as the guest thread that waits on that event (the
// kernel's wait observer, removed once it is found) and raised to the Audio Worker's priority: no slow pass left
// on the Lite (0 against 60 on the same route), the submissions regular through the hitch.
REXCVAR_DEFINE_INT32(ds2_xaudio_engine_priority, REX_PLATFORM_SWITCH != 0 ? 0x2B : 0, "DS2",
                     "Switch: Horizon priority of XAudio2's processing thread (the Audio Worker, which waits for "
                     "it, runs at 0x2B). 0 = the guest threads' own, 0x3B. Default 43 (0x2B)")
    .range(0, 0x3B);

namespace {

std::atomic<uint32_t> g_xaudio_kick_event{0};

void RaiseXAudioThread(uint32_t object) {
  if (object == 0 || object != g_xaudio_kick_event.load(std::memory_order_relaxed)) {
    return;
  }
  rex::kernel::xboxkrnl::SetGuestWaitObserver(nullptr);
  Raise("XAudio2 processing thread", REXCVAR_GET(ds2_xaudio_engine_priority));
}

}  // namespace

// The XAudio2 render callback(context r3).
REX_EXTERN(__imp__sub_82C2B3D8);
REX_HOOK_RAW(sub_82C2B3D8) {
  if (g_xaudio_kick_event.load(std::memory_order_relaxed) == 0 && REXCVAR_GET(ds2_xaudio_engine_priority) > 0) {
    uint32_t event;
    std::memcpy(&event, base + ctx.r3.u32 + 76, 4);
    event = std::byteswap(event);
    if (event != 0) {
      g_xaudio_kick_event.store(event);
      rex::kernel::xboxkrnl::SetGuestWaitObserver(RaiseXAudioThread);
    }
  }
  __imp__sub_82C2B3D8(ctx, base);
}
