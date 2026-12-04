/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <vector>
#include <rex/latched_switch.h>

#include <rex/chrono/clock.h>
#include <rex/stream.h>
#include <rex/system/kernel_state.h>
#include <rex/system/util/string_utils.h>  // For TranslateAnsiStringAddress
#include <rex/system/xobject.h>
// #include <rex/kernel/xboxkrnl/private.h>  // TODO: JIT only
#include <rex/system/xenumerator.h>
#include <rex/system/xevent.h>
#include <rex/system/xfile.h>
#include <rex/system/xmodule.h>
#include <rex/system/xmutant.h>
#include <rex/system/xnotifylistener.h>
#include <rex/system/xsemaphore.h>
#include <rex/system/xsymboliclink.h>
#include <rex/system/xthread.h>
#include <rex/sys_counters.h>

#include "global_lock_spin.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>

// ds2-nx (2026-11-20): what the main guest thread waits on. The stack profile (switch_profile_stacks) showed the main
// thread 28 % of its time in waits, 11.5 % in NtWaitForSingleObjectEx and 4.5 % in critical sections, but its five
// frames end before the game's. With this on, every XObject::Wait of the main guest thread is timed per object, and
// the last thread that signalled each event or semaphore is kept; every 10 s a [wait census] line lists the main
// thread's eight longest waited objects (type, handle, the guest object's address: for a critical section, the
// address of its event inside the section), with the waits' share of the 10 s and who signalled them.
REXCVAR_DEFINE_BOOL(kernel_native_object_fast, false, "Kernel",
                    "ds2-nx (2026-11-24): a guest kernel object already made is looked up without the global critical "
                    "region (with kernel_handle_lookup_own_lock, no global lock at all on a KeSetEvent / wait)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(switch_wait_census, false, "Kernel",
                    "Diagnostic: what the main guest thread waits on, per object, every 10 s ([wait census])");

// ds2-nx (2026-11-23, the CPU study's lead 10): the game's job workers (MtTaskWorkerThread) run the items of the main
// thread's parallel-fors with it: the main thread hands each worker a semaphore release, runs items itself until the
// queue is empty, then waits for them; it ran ~38 % of its time in items while the three workers used ~30 % of a core
// in all, and giving them core 3 changed nothing (the A/B runs): what costs is waking them (a host condition variable,
// a context switch) against items of microseconds. The threads named here (prefixes, comma-separated) poll their wait
// object for up to ds2_guest_wait_spin_us before they sleep on it, so a worker that has just finished takes the next
// release at once. Zero-timeout polls: the same waits, the same object state changes; alertable waits still go to the
// real wait after the polls.
REXCVAR_DEFINE_STRING(ds2_guest_wait_spin_threads, "", "Kernel",
                      "Guest thread name prefixes (comma-separated, e.g. \"MtTaskWorker\") whose waits on one object "
                      "poll it for ds2_guest_wait_spin_us before sleeping; empty = none")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ds2_guest_wait_spin_us, 0, "Kernel",
                     "The polling time of ds2_guest_wait_spin_threads' waits, microseconds (0 = off)")
    .range(0, 2000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::system {

namespace {
// The calling thread's polling time (ds2_guest_wait_spin_threads): -1 until its name is known.
thread_local int32_t t_wait_spin_us = -1;

int32_t WaitSpinUs() {
  if (t_wait_spin_us >= 0) return t_wait_spin_us;
  static std::atomic<int64_t> us_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t us = int32_t(rex::LatchedInt(us_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_guest_wait_spin_us)); }));
  static const std::string list = REXCVAR_GET(ds2_guest_wait_spin_threads);
  if (us <= 0 || list.empty()) return t_wait_spin_us = 0;
  XThread* self = XThread::GetCurrentThread();
  if (!self) return t_wait_spin_us = 0;
  const std::string& name = self->thread_name();
  if (name.empty()) return 0;  // named later: asked again at the next wait
  size_t from = 0;
  while (from < list.size()) {
    size_t to = list.find(',', from);
    if (to == std::string::npos) to = list.size();
    const std::string item = list.substr(from, to - from);
    from = to + 1;
    if (!item.empty() && name.compare(0, item.size(), item) == 0) {
      REXSYS_INFO("[threads] '{}': waits poll {} us before sleeping (ds2_guest_wait_spin_threads)", name, us);
      return t_wait_spin_us = us;
    }
  }
  return t_wait_spin_us = 0;
}
}  // namespace

void ApplyGuestCoreLayoutAtWait();  // sa2-nx (2026-10-20): xthread.cpp, RexSetGuestThreadCoreLayout

XObject::XObject(Type type) : kernel_state_(nullptr), pointer_ref_count_(1), type_(type) {
  handles_.reserve(10);
}

XObject::XObject(KernelState* kernel_state, Type type)
    : kernel_state_(kernel_state),
      type_(type),
      pointer_ref_count_(1),
      guest_object_ptr_(0),
      allocated_guest_object_(false) {
  handles_.reserve(10);

  // TODO: Assert kernel_state != nullptr in this constructor.
  if (kernel_state) {
    kernel_state->object_table()->AddHandle(this, nullptr);
  }
}

XObject::~XObject() {
  // TODO: these are being asserted true... find out why
  // assert_true(handles_.empty());
  // assert_zero(pointer_ref_count_);

  if (allocated_guest_object_) {
    uint32_t ptr = guest_object_ptr_ - sizeof(X_OBJECT_HEADER);
    auto header = memory()->TranslateVirtual<X_OBJECT_HEADER*>(ptr);

    // Free the object creation info
    if (header->object_type_ptr) {
      memory()->SystemHeapFree(header->object_type_ptr);
    }

    memory()->SystemHeapFree(ptr);
  }
}

rex::Runtime* XObject::emulator() const {
  return kernel_state_->emulator_;
}
KernelState* XObject::kernel_state() const {
  return kernel_state_;
}
rex::memory::Memory* XObject::memory() const {
  return kernel_state_->memory();
}

XObject::Type XObject::type() const {
  return type_;
}

void XObject::RetainHandle() {
  kernel_state_->object_table()->RetainHandle(handles_[0]);
}

bool XObject::ReleaseHandle() {
  // FIXME: Return true when handle is actually released.
  return kernel_state_->object_table()->ReleaseHandle(handles_[0]) == X_STATUS_SUCCESS;
}

X_STATUS XObject::Delete() {
  if (kernel_state_ == nullptr) {
    // Fake return value for api-scanner
    return X_STATUS_SUCCESS;
  } else {
    if (!name_.empty()) {
      kernel_state_->object_table()->RemoveNameMapping(name_);
    }
    return kernel_state_->object_table()->RemoveHandle(handles_[0]);
  }
}

bool XObject::SaveObject(stream::ByteStream* stream) {
  stream->Write<uint32_t>(allocated_guest_object_);
  stream->Write<uint32_t>(guest_object_ptr_);

  stream->Write(uint32_t(handles_.size()));
  stream->Write(&handles_[0], handles_.size() * sizeof(X_HANDLE));

  return true;
}

bool XObject::RestoreObject(stream::ByteStream* stream) {
  allocated_guest_object_ = stream->Read<uint32_t>() > 0;
  guest_object_ptr_ = stream->Read<uint32_t>();

  handles_.resize(stream->Read<uint32_t>());
  stream->Read(&handles_[0], handles_.size() * sizeof(X_HANDLE));

  // Restore our pointer to our handles in the object table.
  for (size_t i = 0; i < handles_.size(); i++) {
    kernel_state_->object_table()->RestoreHandle(handles_[i], this);
  }

  return true;
}

object_ref<XObject> XObject::Restore(KernelState* kernel_state, Type type,
                                     stream::ByteStream* stream) {
  switch (type) {
    case Type::Enumerator:
      break;
    case Type::Event:
      return XEvent::Restore(kernel_state, stream);
    case Type::File:
      return XFile::Restore(kernel_state, stream);
    case Type::IOCompletion:
      break;
    case Type::Module:
      return XModule::Restore(kernel_state, stream);
    case Type::Mutant:
      return XMutant::Restore(kernel_state, stream);
    case Type::NotifyListener:
      return XNotifyListener::Restore(kernel_state, stream);
    case Type::Semaphore:
      return XSemaphore::Restore(kernel_state, stream);
    case Type::Session:
      break;
    case Type::Socket:
      break;
    case Type::SymbolicLink:
      return XSymbolicLink::Restore(kernel_state, stream);
    case Type::Thread:
      return XThread::Restore(kernel_state, stream);
    case Type::Timer:
      break;
    case Type::Undefined:
      break;
  }

  assert_always("No restore handler exists for this object!");
  return nullptr;
}

void XObject::SetAttributes(uint32_t obj_attributes_ptr) {
  if (!obj_attributes_ptr) {
    return;
  }

  auto name = util::TranslateAnsiStringAddress(
      memory(),
      memory::load_and_swap<uint32_t>(memory()->TranslateVirtual(obj_attributes_ptr + 4)));
  if (!name.empty()) {
    name_ = std::string(name);
    kernel_state_->object_table()->AddNameMapping(name_, handles_[0]);
  }
}

uint32_t XObject::TimeoutTicksToMs(int64_t timeout_ticks) {
  if (timeout_ticks > 0) {
    // Absolute time, based on January 1, 1601.
    // TODO(benvanik): convert time to relative time.
    assert_always();
    return 0;
  } else if (timeout_ticks < 0) {
    // Relative time.
    return (uint32_t)(-timeout_ticks / 10000);  // Ticks -> MS
  } else {
    return 0;
  }
}

namespace {
struct WaitStat {
  uint64_t ns = 0, count = 0;
  uint32_t type = 0, handle = 0, guest = 0;
};
std::mutex g_wc_mutex;
std::unordered_map<const rex::system::XObject*, WaitStat> g_wc_waits;    // the main thread's only
std::unordered_map<const rex::system::XObject*, std::string> g_wc_setter;  // the last one that signalled it
int64_t g_wc_last_ns = 0;
uint64_t g_wc_unknown_sets = 0;

int64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
const char* TypeName(uint32_t t) {
  static const char* const kNames[] = {"undefined", "enumerator", "event", "file", "io completion", "module",
                                       "mutant", "notify listener", "semaphore", "session", "socket",
                                       "symbolic link", "thread", "timer"};
  return t < sizeof(kNames) / sizeof(kNames[0]) ? kNames[t] : "?";
}

void ReportWaitCensus(int64_t now) {
  std::vector<std::pair<const rex::system::XObject*, WaitStat>> rows;
  std::unordered_map<const rex::system::XObject*, std::string> setters;
  {
    std::lock_guard<std::mutex> lock(g_wc_mutex);
    rows.assign(g_wc_waits.begin(), g_wc_waits.end());
    for (const auto& r : rows) {
      auto it = g_wc_setter.find(r.first);
      if (it != g_wc_setter.end()) setters[r.first] = it->second;
    }
    g_wc_waits.clear();
  }
  const double span = double(now - g_wc_last_ns);
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
  uint64_t total = 0;
  for (const auto& r : rows) total += r.second.ns;
  std::string line = fmt::format("[wait census] main thread, {:.1f} s: waits {:.1f} % of the time in {} objects:",
                                 span / 1e9, 100.0 * double(total) / span, rows.size());
  for (size_t i = 0; i < rows.size() && i < 8; ++i) {
    const WaitStat& w = rows[i].second;
    auto it = setters.find(rows[i].first);
    line += fmt::format(" | {} {:08X} @{:08X} {:.1f} % ({} waits, {:.2f} ms each; set by {})", TypeName(w.type),
                        w.handle, w.guest, 100.0 * double(w.ns) / span, w.count,
                        double(w.ns) / 1e6 / double(std::max<uint64_t>(w.count, 1)),
                        it != setters.end() ? it->second : std::string("?"));
  }
  REXSYS_INFO("{}", line);
}
}  // namespace

void XObject::NoteSetter() const {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(switch_wait_census)); });
  if (!on) return;
  XThread* t = XThread::IsInThread() ? XThread::GetCurrentThread() : nullptr;
  std::lock_guard<std::mutex> lock(g_wc_mutex);
  g_wc_setter[this] = t ? t->thread_name() : std::string("a host thread");
}

X_STATUS XObject::Wait(uint32_t wait_reason, uint32_t processor_mode, uint32_t alertable,
                       uint64_t* opt_timeout) {
  static std::atomic<int8_t> census_latch_{0};
  const bool census = rex::LatchedFlag(census_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(switch_wait_census)); });
  if (census && XThread::IsInThread() && XThread::GetCurrentThread()->main_thread()) {
    const int64_t t0 = NowNs();
    if (!g_wc_last_ns) g_wc_last_ns = t0;
    const X_STATUS r = WaitTimed(wait_reason, processor_mode, alertable, opt_timeout);
    const int64_t t1 = NowNs();
    {
      std::lock_guard<std::mutex> lock(g_wc_mutex);
      WaitStat& w = g_wc_waits[this];
      w.ns += uint64_t(t1 - t0);
      ++w.count;
      w.type = uint32_t(type());
      w.handle = handle();
      w.guest = guest_object();
    }
    if (t1 - g_wc_last_ns >= 10'000'000'000LL) {
      ReportWaitCensus(t1);
      g_wc_last_ns = t1;
    }
    return r;
  }
  return WaitTimed(wait_reason, processor_mode, alertable, opt_timeout);
}

X_STATUS XObject::WaitTimed(uint32_t wait_reason, uint32_t processor_mode, uint32_t alertable,
                            uint64_t* opt_timeout) {
  ApplyGuestCoreLayoutAtWait();  // sa2-nx (2026-10-20)
  REX_SYS_CENSUS(rex::syscount::kCensusWait, 1);
  auto wait_handle = GetWaitHandle();
  if (!wait_handle) {
    // Object doesn't support waiting.
    return X_STATUS_SUCCESS;
  }

  auto timeout_ms = opt_timeout ? std::chrono::milliseconds(chrono::Clock::ScaleGuestDurationMillis(
                                      TimeoutTicksToMs(*opt_timeout)))
                                : std::chrono::milliseconds::max();

  XThread::CheckTitleTermination();
  // ds2-nx (2026-11-23, ds2_guest_wait_spin_threads): a short poll first (not for a zero timeout: that is a poll).
  if (const int32_t spin_us = WaitSpinUs(); spin_us > 0 && (!opt_timeout || *opt_timeout != 0)) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(spin_us);
    do {
      if (rex::thread::Wait(wait_handle, false, std::chrono::milliseconds(0)) == rex::thread::WaitResult::kSuccess) {
        WaitCallback();
        return X_STATUS_SUCCESS;
      }
#if defined(__aarch64__)
      for (int i = 0; i < 16; ++i) asm volatile("yield" ::: "memory");
#endif
    } while (std::chrono::steady_clock::now() < until);
  }
  auto result = rex::thread::Wait(wait_handle, alertable ? true : false, timeout_ms);
  XThread::CheckTitleTermination();
  switch (result) {
    case rex::thread::WaitResult::kSuccess:
      WaitCallback();
      return X_STATUS_SUCCESS;
    case rex::thread::WaitResult::kUserCallback:
      // Or X_STATUS_ALERTED?
      return X_STATUS_USER_APC;
    case rex::thread::WaitResult::kTimeout:
      rex::thread::MaybeYield();
      return X_STATUS_TIMEOUT;
    default:
    case rex::thread::WaitResult::kAbandoned:
    case rex::thread::WaitResult::kFailed:
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

X_STATUS XObject::SignalAndWait(XObject* signal_object, XObject* wait_object, uint32_t wait_reason,
                                uint32_t processor_mode, uint32_t alertable,
                                uint64_t* opt_timeout) {
  ApplyGuestCoreLayoutAtWait();  // sa2-nx (2026-10-20)
  auto timeout_ms = opt_timeout ? std::chrono::milliseconds(chrono::Clock::ScaleGuestDurationMillis(
                                      TimeoutTicksToMs(*opt_timeout)))
                                : std::chrono::milliseconds::max();

  auto result =
      rex::thread::SignalAndWait(signal_object->GetWaitHandle(), wait_object->GetWaitHandle(),
                                 alertable ? true : false, timeout_ms);
  switch (result) {
    case rex::thread::WaitResult::kSuccess:
      wait_object->WaitCallback();
      return X_STATUS_SUCCESS;
    case rex::thread::WaitResult::kUserCallback:
      // Or X_STATUS_ALERTED?
      return X_STATUS_USER_APC;
    case rex::thread::WaitResult::kTimeout:
      rex::thread::MaybeYield();
      return X_STATUS_TIMEOUT;
    default:
    case rex::thread::WaitResult::kAbandoned:
    case rex::thread::WaitResult::kFailed:
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

X_STATUS XObject::WaitMultiple(uint32_t count, XObject** objects, uint32_t wait_type,
                               uint32_t wait_reason, uint32_t processor_mode, uint32_t alertable,
                               uint64_t* opt_timeout) {
  ApplyGuestCoreLayoutAtWait();  // sa2-nx (2026-10-20)
  std::vector<rex::thread::WaitHandle*> wait_handles(count);
  for (size_t i = 0; i < count; ++i) {
    wait_handles[i] = objects[i]->GetWaitHandle();
    assert_not_null(wait_handles[i]);
  }

  auto timeout_ms = opt_timeout ? std::chrono::milliseconds(chrono::Clock::ScaleGuestDurationMillis(
                                      TimeoutTicksToMs(*opt_timeout)))
                                : std::chrono::milliseconds::max();

  XThread::CheckTitleTermination();
  if (wait_type) {
    auto result =
        rex::thread::WaitAny(std::move(wait_handles), alertable ? true : false, timeout_ms);
    XThread::CheckTitleTermination();
    switch (result.first) {
      case rex::thread::WaitResult::kSuccess:
        objects[result.second]->WaitCallback();

        return X_STATUS(result.second);
      case rex::thread::WaitResult::kUserCallback:
        // Or X_STATUS_ALERTED?
        return X_STATUS_USER_APC;
      case rex::thread::WaitResult::kTimeout:
        rex::thread::MaybeYield();
        return X_STATUS_TIMEOUT;
      default:
      case rex::thread::WaitResult::kAbandoned:
        return X_STATUS(X_STATUS_ABANDONED_WAIT_0 + result.second);
      case rex::thread::WaitResult::kFailed:
        return X_STATUS_UNSUCCESSFUL;
    }
  } else {
    auto result =
        rex::thread::WaitAll(std::move(wait_handles), alertable ? true : false, timeout_ms);
    XThread::CheckTitleTermination();
    switch (result) {
      case rex::thread::WaitResult::kSuccess:
        for (uint32_t i = 0; i < count; i++) {
          objects[i]->WaitCallback();
        }

        return X_STATUS_SUCCESS;
      case rex::thread::WaitResult::kUserCallback:
        // Or X_STATUS_ALERTED?
        return X_STATUS_USER_APC;
      case rex::thread::WaitResult::kTimeout:
        rex::thread::MaybeYield();
        return X_STATUS_TIMEOUT;
      default:
      case rex::thread::WaitResult::kAbandoned:
      case rex::thread::WaitResult::kFailed:
        return X_STATUS_ABANDONED_WAIT_0;
    }
  }
}

uint8_t* XObject::CreateNative(uint32_t size) {
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();

  uint32_t total_size = size + sizeof(X_OBJECT_HEADER);

  auto mem = memory()->SystemHeapAlloc(total_size);
  if (!mem) {
    // Out of memory!
    return nullptr;
  }

  allocated_guest_object_ = true;
  memory()->Zero(mem, total_size);
  SetNativePointer(mem + sizeof(X_OBJECT_HEADER), true);

  auto header = memory()->TranslateVirtual<X_OBJECT_HEADER*>(mem);

  auto object_type = memory()->SystemHeapAlloc(sizeof(X_OBJECT_TYPE));
  if (object_type) {
    // Set it up in the header.
    // Some kernel method is accessing this struct and dereferencing a member
    // @ offset 0x14
    header->object_type_ptr = object_type;
  }

  return memory()->TranslateVirtual(guest_object_ptr_);
}

void XObject::SetNativePointer(uint32_t native_ptr, bool uninitialized) {
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();

  // If hit: We've already setup the native ptr with CreateNative!
  assert_zero(guest_object_ptr_);

  auto header = kernel_state_->memory()->TranslateVirtual<X_DISPATCH_HEADER*>(native_ptr);

  // Memory uninitialized, so don't bother with the check.
  if (!uninitialized) {
    assert_true(!(header->wait_list_blink & 0x1));
  }

  // Stash pointer in struct.
  // FIXME: This assumes the object has a dispatch header (some don't!)
  StashHandle(header, handle());

  guest_object_ptr_ = native_ptr;
}

object_ref<XObject> XObject::GetNativeObject(KernelState* kernel_state, void* native_ptr,
                                             int32_t as_type) {
  assert_not_null(native_ptr);
  REX_SYS_CENSUS(rex::syscount::kCensusNativeObject, 1);

  // ds2-nx (2026-11-24, the CPU study's lead 8, kernel_native_object_fast): an object already made (its signature and
  // handle in the header, StashHandle) is looked up without the kernel's global region: every KeSetEvent /
  // KeResetEvent / KeWaitForSingleObject / semaphore release on a guest object came here, 15,000-25,000 a second, 300-470
  // of them finding the region taken. The signature is read with acquire (StashHandle stores it last, with release),
  // the header read again after the lookup's retain: a header changed meanwhile (the game's memory reused, a first use
  // racing) takes the locked path below, as before.
  static std::atomic<int8_t> fast_latch_{0};
  const bool fast = rex::LatchedFlag(fast_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(kernel_native_object_fast)); });
  if (fast) {
    auto* header = reinterpret_cast<X_DISPATCH_HEADER*>(native_ptr);
    const uint32_t flink = __atomic_load_n(reinterpret_cast<const uint32_t*>(&header->wait_list_flink), __ATOMIC_ACQUIRE);
    if (rex::byte_swap(flink) == kXObjSignature) {
      const uint32_t handle = header->wait_list_blink;
      if (auto object = kernel_state->object_table()->LookupObject<XObject>(handle)) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (header->wait_list_flink == kXObjSignature && header->wait_list_blink == handle) return object;
      }
    }
  }

  // Unfortunately the XDK seems to inline some KeInitialize calls, meaning
  // we never see it and just randomly start getting passed events/timers/etc.
  // Luckily it seems like all other calls (Set/Reset/Wait/etc) are used and
  // we don't have to worry about PPC code poking the struct. Because of that,
  // we init on first use, store our handle in the struct, and dereference it
  // each time.
  // We identify this by setting wait_list_flink to a magic value. When set,
  // wait_list_blink will hold a handle to our object.

  auto global_lock = AcquireGlobalSpin(rex::thread::global_critical_region::mutex());

  auto header = reinterpret_cast<X_DISPATCH_HEADER*>(native_ptr);

  if (as_type == -1) {
    as_type = header->type;
  }

  if (header->wait_list_flink == kXObjSignature) {
    // Already initialized.
    // TODO: assert if the type of the object != as_type
    uint32_t handle = header->wait_list_blink;
    auto object = kernel_state->object_table()->LookupObject<XObject>(handle);

    // TODO(benvanik): assert nothing has been changed in the struct.
    return object;
  } else {
    // First use, create new.
    // https://www.nirsoft.net/kernel_struct/vista/KOBJECTS.html
    XObject* object = nullptr;
    switch (as_type) {
      case 0:  // EventNotificationObject
      case 1:  // EventSynchronizationObject
      {
        auto ev = new XEvent(kernel_state);
        ev->InitializeNative(native_ptr, header);
        object = ev;
      } break;
      case 2:  // MutantObject
      {
        auto mutant = new XMutant(kernel_state);
        mutant->InitializeNative(native_ptr, header);
        object = mutant;
      } break;
      case 5:  // SemaphoreObject
      {
        auto sem = new XSemaphore(kernel_state);
        auto success = sem->InitializeNative(native_ptr, header);
        // Can't report failure to the guest at late initialization:
        assert_true(success);
        object = sem;
      } break;
      case 3:   // ProcessObject
      case 4:   // QueueObject
      case 6:   // ThreadObject
      case 7:   // GateObject
      case 8:   // TimerNotificationObject
      case 9:   // TimerSynchronizationObject
      case 18:  // ApcObject
      case 19:  // DpcObject
      case 20:  // DeviceQueueObject
      case 21:  // EventPairObject
      case 22:  // InterruptObject
      case 23:  // ProfileObject
      case 24:  // ThreadedDpcObject
      default:
        assert_always();
        return NULL;
    }

    // Stash pointer in struct.
    // FIXME: This assumes the object contains a dispatch header (some don't!)
    StashHandle(header, object->handle());

    return object_ref<XObject>(object);
  }
}

}  // namespace rex::system
