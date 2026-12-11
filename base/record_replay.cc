// Copyright (c) 2021 Record Replay Inc.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/record_replay.h"
#include "base/record_replay_gpu_raster.h"
#include "base/json/json_writer.h"
#include "base/no_destructor.h"
#include "base/synchronization/lock.h"
#include "base/synchronization/waitable_event.h"
#include "base/values.h"

#include <stdarg.h>

#include <atomic>
#include <sstream>

#if BUILDFLAG(IS_WIN)
#include <windows.h>
#endif

namespace recordreplay {

#define ForEachV8API(Macro)                                             \
  Macro(V8IsRecordingOrReplaying,                                       \
        (const char* feature, const char* subfeature),                  \
        (feature, subfeature), bool, false)                             \
  Macro(V8IsRecording, (), (), bool, false)                             \
  Macro(V8IsReplaying, (), (), bool, false)                             \
  Macro(V8GetRecordingId, (), (), char*, nullptr)                       \
  Macro(V8RecordReplayValue,                                            \
        (const char* why, uintptr_t value), (why, value), uintptr_t, value) \
  Macro(V8RecordReplayCreateOrderedLock,                                \
        (const char* name), (name), size_t, 0)                          \
  Macro(V8RecordReplayNewBookmark, (), (), uint64_t, 0)                 \
  Macro(V8RecordReplayAreEventsDisallowed,                              \
        (const char* why), (why), bool, false)                          \
  Macro(V8RecordReplayAreEventsPassedThrough,                           \
        (const char* why), (why), bool, false)                          \
  Macro(V8RecordReplayHasDivergedFromRecording, (), (), bool, false)    \
  Macro(V8RecordReplayUpdateDependencyGraph, (), (), bool, false)       \
  Macro(V8RecordReplayNewDependencyGraphNode,                           \
        (const char* json), (json), int, 0)                             \
  Macro(V8RecordReplayAllowSideEffects, (), (), bool, true)             \
  Macro(V8RecordReplayPointerId, (const void* ptr), (ptr), int, 0)      \
  Macro(V8RecordReplayIdPointer, (int id), (id), void*, nullptr)        \
  Macro(V8RecordReplayFeatureEnabled,                                   \
        (const char* feature, const char* subfeature),                  \
        (feature, subfeature), bool, true)                              \
  Macro(V8RecordReplayHasDisabledFeatures, (), (), bool, false)         \
  Macro(V8RecordReplayAreAssertsDisabled, (), (), bool, false)          \
  Macro(V8IsMainThread, (), (), bool, false)                            \
  Macro(V8RecordReplayIsInReplayCode,                                   \
        (const char* why), (why), bool, false)                          \
  Macro(V8RecordReplayHasAsserts, (), (), bool, false)                  \
  Macro(V8RecordReplayHadMismatch, (), (), bool, false)                 \
  Macro(V8RecordReplayEnableWebAssemblyTrapHandler, (), (), bool, false)

#define ForEachV8APIVoid(Macro)                                         \
  Macro(V8RecordReplayAssertVA,                                         \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayAssertMaybeEventsDisallowedVA,                    \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayAssertBytes,                                      \
        (const char* why, const void* buf, size_t size),                \
        (why, buf, size))                                               \
  Macro(V8RecordReplayPrintVA,                                          \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayDiagnosticVA,                                     \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayCommandDiagnosticVA,                              \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayCommandDiagnosticTraceVA,                         \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayWarning,                                          \
        (const char* kind, const RecordReplayWarningField* fields,      \
         size_t count),                                                 \
        (kind, fields, count))                                          \
  Macro(V8RecordReplayTrace,                                            \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayCrash,                                            \
        (const char* format, va_list args),                             \
        (format, args))                                                 \
  Macro(V8RecordReplayBytes,                                            \
        (const char* why, void* buf, size_t size),                      \
        (why, buf, size))                                               \
  Macro(V8RecordReplayOrderedLock, (int lock), (lock))                  \
  Macro(V8RecordReplayOrderedUnlock, (int lock), (lock))                \
  Macro(V8RecordReplayNewCheckpoint, (), ())                            \
  Macro(V8RecordReplayNewCheckpointFlushed, (), ())                     \
  Macro(V8RecordReplaySetScriptAlive, (bool alive), (alive))            \
  Macro(V8RecordReplayOnAnnotation,                                     \
        (const char* kind, const char* contents),                       \
        (kind, contents))                                               \
  Macro(V8RecordReplayOnNetworkRequest,                                 \
    (const char* id, const char* kind, uint64_t bookmark),              \
    (id, kind, bookmark))                                               \
  Macro(V8RecordReplayOnNetworkRequestEvent, (const char* id), (id))    \
  Macro(V8RecordReplayOnNetworkStreamStart,                             \
        (const char* id, const char* kind, const char* parentId),       \
        (id, kind, parentId))                                           \
  Macro(V8RecordReplayOnNetworkStreamData,                              \
        (const char* id, size_t offset, size_t length, uint64_t bookmark), \
        (id, offset, length, bookmark))                                 \
  Macro(V8RecordReplayOnNetworkStreamEnd,                               \
        (const char* id, size_t length), (id, length))                  \
  Macro(V8RecordReplayBeginDisallowEvents, (), ())                      \
  Macro(V8RecordReplayBeginDisallowEventsWithLabel,                     \
        (const char* label), (label))                                   \
  Macro(V8RecordReplayEndDisallowEvents, (), ())                        \
  Macro(V8RecordReplayBeginPassThroughEvents, (), ())                   \
  Macro(V8RecordReplayEndPassThroughEvents, (), ())                     \
  Macro(V8RecordReplayRegisterPointer,                                  \
        (const char* name, const void* ptr), (name, ptr))               \
  Macro(V8RecordReplayUnregisterPointer, (const void* ptr), (ptr))      \
  Macro(V8RecordReplayBrowserEvent,                                     \
        (const char* name, const char* payload), (name, payload))       \
  Macro(V8RecordReplayOnEvent,                                          \
        (const char* event, bool before), (event, before))              \
  Macro(V8RecordReplayOnMouseEvent,                                     \
        (const char* kind, size_t clientX, size_t clientY, bool synthetic),\
        (kind, clientX, clientY, synthetic))                            \
  Macro(V8RecordReplayOnKeyEvent,                                       \
        (const char* kind, const char* key, bool synthetic),            \
        (kind, key, synthetic))                                         \
  Macro(V8RecordReplayOnNavigationEvent,                                \
        (const char* kind, const char* url), (kind, url))               \
  Macro(V8RecordReplayAddDependencyGraphEdge,                           \
        (int source, int target, const char* json), (source, target, json)) \
  Macro(V8RecordReplayBeginDependencyExecution, (int node), (node))     \
  Macro(V8RecordReplayEndDependencyExecution, (), ())                   \
  Macro(V8RecordReplayAddOrderedSRWLock,                                \
        (const char* name, void* lock), (name, lock))                   \
  Macro(V8RecordReplayRemoveOrderedSRWLock, (void* lock), (lock))       \
  Macro(V8RecordReplayMaybeTerminate,                                   \
        (void (*callback)(void*), void* data), (callback, data))        \
  Macro(V8RecordReplayFinishRecording, (), ())                          \
  Macro(V8RecordReplayMaybeFinishRecording, (), ())                     \
  Macro(V8RecordReplayGetCurrentJSStack,                                \
        (std::string* stackTrace), (stackTrace))                        \
  Macro(V8RecordReplayEnterReplayCode, (), ())                          \
  Macro(V8RecordReplayExitReplayCode, (), ())                           \
  Macro(V8RecordReplayBeginPauseUnsafeRegion, (), ())                   \
  Macro(V8RecordReplayEndPauseUnsafeRegion, (), ())                     \
  Macro(V8RecordReplayBeginAssertBufferAllocations,                     \
    (const char* issueLabel), (issueLabel))                             \
  Macro(V8RecordReplayEndAssertBufferAllocations, (), ())
  

#if BUILDFLAG(IS_WIN)

#define DefineFunction(Name, Formals, Args, ReturnType, DefaultValue) \
  static ReturnType (*g##Name) Formals;                               \
  static inline ReturnType Name Formals {                             \
    return g##Name ? g##Name Args : DefaultValue;                     \
  }
ForEachV8API(DefineFunction)
#undef DefineFunction

#define DefineFunctionVoid(Name, Formals, Args) \
  static void (*g##Name) Formals;               \
  static inline void Name Formals {             \
    if (g##Name)                                \
      g##Name Args;                             \
  }
ForEachV8APIVoid(DefineFunctionVoid)
#undef DefineFunctionVoid

static void InitializationError(const char* format, ...) {
  {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
  }

#if BUILDFLAG(IS_WIN)
  // Additionally write the message to a new file. Capturing the output written to
  // stderr by browser subprocesses on windows is surprisingly difficult.
  const char* dir = getenv("RECORD_REPLAY_LOG_DIRECTORY");
  char file[1024];
  snprintf(file, sizeof(file), "%s\\record_replay_initialization_error.txt", dir ? dir : ".");
  FILE* f = fopen(file, "w");
  if (f) {
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    va_end(args);
    fclose(f);
  }
#endif

  CHECK(0);
}

void InitBindings() {
  HMODULE module;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			  reinterpret_cast<LPCSTR>(InitBindings),
			  &module)) {
    InitializationError("GetModuleHandleExA failed %d, crashing...\n", (int)GetLastError());
  }

#define LoadFunction(Name, Formals, Args, ReturnType, DefaultValue)           \
  g##Name = reinterpret_cast<ReturnType(*)Formals>(GetProcAddress(module, #Name)); \
  if (!g##Name) {                                                             \
    InitializationError("Could not find V8 export %s, crashing...\n", #Name); \
  }
ForEachV8API(LoadFunction)
#undef LoadFunction

#define LoadFunctionVoid(Name, Formals, Args)                                 \
  g##Name = reinterpret_cast<void(*)Formals>(GetProcAddress(module, #Name)); \
  if (!g##Name) {                                                             \
    InitializationError("Could not find V8 export %s, crashing...\n", #Name); \
  }
ForEachV8APIVoid(LoadFunctionVoid)
#undef LoadFunctionVoid
}

#else // !BUILD_FLAG(IS_WIN)

// Weak fallback definitions for the V8* driver entry points. //base is linked
// by host tools (e.g. root_store_tool) that do NOT link //v8, so without
// fallbacks the link fails with undefined references to V8*. When //v8 is in
// the link, the strong definitions from v8 override these weak ones.
#define DefineFunction(Name, Formals, Args, ReturnType, DefaultValue) \
  extern "C" __attribute__((weak)) ReturnType Name Formals {          \
    return DefaultValue;                                              \
  }
ForEachV8API(DefineFunction)
#undef DefineFunction

#define DefineFunctionVoid(Name, Formals, Args)              \
  extern "C" __attribute__((weak)) void Name Formals {}
ForEachV8APIVoid(DefineFunctionVoid)
#undef DefineFunctionVoid

#endif // !BUILD_FLAG(IS_WIN)

bool IsRecordingOrReplaying(const char* feature, const char* subfeature) {
  return V8IsRecordingOrReplaying(feature, subfeature);
}

bool RecordsAllContent() {
  static const bool records_all_content =
      !RecordingDisabled() && !!getenv("RECORD_ALL_CONTENT");
  return records_all_content;
}

bool GpuRasterRequested() {
  static const bool requested =
      !RecordingDisabled() &&
      (getenv("RECORD_REPLAY_GPU_RASTER") || WebGLReplayRequested());
  return requested;
}

bool WebGLReplayRequested() {
  static const bool requested =
      !RecordingDisabled() && !!getenv("RECORD_REPLAY_WEBGL");
  return requested;
}

bool IsRecordingOrReplayingWithGpuRaster() {
  return GpuRasterRequested() && IsRecordingOrReplaying();
}

bool RecordingDisabled() {
  static const bool disabled = !!getenv("RECORD_REPLAY_DONT_RECORD");
  return disabled;
}

bool IsRecording() {
  return V8IsRecording();
}

bool IsReplaying() {
  return V8IsReplaying();
}

char* GetRecordingId() {
  return V8GetRecordingId();
}

bool HadMismatch() {
  return V8RecordReplayHadMismatch();
}

bool HasAsserts() {
  return V8RecordReplayHasAsserts();
}

// Set for a thread that is running its thread-local destructors as it exits.
// The driver no longer has the thread by then, and warns of an assert from it.
static thread_local bool gThreadExiting = false;

void NoteThreadExiting() {
  gThreadExiting = true;
}

void Assert(const char* format, ...) {
#ifndef NACL_TC_REV
  if (gThreadExiting) {
    return;
  }
  va_list ap;
  va_start(ap, format);
  V8RecordReplayAssertVA(format, ap);
  va_end(ap);
#endif
}

void AssertMaybeEventsDisallowed(const char* format, ...) {
#ifndef NACL_TC_REV
  if (gThreadExiting || AreEventsPassedThrough() ||
      HasDivergedFromRecording()) {
    return;
  }
  va_list ap;
  va_start(ap, format);
  V8RecordReplayAssertMaybeEventsDisallowedVA(format, ap);
  va_end(ap);
#endif
}

void Diagnostic(const char* format, ...) {
#ifndef NACL_TC_REV
  va_list ap;
  va_start(ap, format);
  V8RecordReplayDiagnosticVA(format, ap);
  va_end(ap);
#endif
}

void CommandDiagnostic(const char* format, ...) {
#ifndef NACL_TC_REV
  va_list ap;
  va_start(ap, format);
  V8RecordReplayCommandDiagnosticVA(format, ap);
  va_end(ap);
#endif
}

void CommandDiagnosticTrace(const char* format, ...) {
#ifndef NACL_TC_REV
  va_list ap;
  va_start(ap, format);
  V8RecordReplayCommandDiagnosticTraceVA(format, ap);
  va_end(ap);
#endif
}

void Warning(const char* kind,
             std::initializer_list<RecordReplayWarningField> fields) {
  Warning(kind, fields.begin(), fields.size());
}

void Warning(const char* kind,
             const RecordReplayWarningField* fields,
             size_t count) {
#ifndef NACL_TC_REV
  V8RecordReplayWarning(kind, fields, count);
#endif
}

void Trace(const char* format, ...) {
#ifndef NACL_TC_REV
  va_list ap;
  va_start(ap, format);
  V8RecordReplayTrace(format, ap);
  va_end(ap);
#endif
}

void AssertBytes(const char* why, const void* buf, size_t size) {
  V8RecordReplayAssertBytes(why, buf, size);
}

bool AreAssertsDisabled() {
  return V8RecordReplayAreAssertsDisabled();
}

void Print(const char* format, ...) {
#ifndef NACL_TC_REV
  va_list ap;
  va_start(ap, format);
  V8RecordReplayPrintVA(format, ap);
  va_end(ap);
#endif
}

uintptr_t RecordReplayValue(const char* why, uintptr_t v) {
  return V8RecordReplayValue(why, v);
}

uintptr_t RecordReplayValueIfAllowed(const char* why, uintptr_t v) {
  if (!IsRecordingOrReplaying() || AreEventsDisallowed() ||
      AreEventsPassedThrough() || HasDivergedFromRecording()) {
    return v;
  }
  return RecordReplayValue(why, v);
}

void RecordReplayBytes(const char* why, void* buf, size_t size) {
  V8RecordReplayBytes(why, buf, size);
}

void RecordReplayString(const char* why, std::string& str) {
  size_t length = RecordReplayValue(why, str.length());
  str.resize(length);
  if (length) {
    RecordReplayBytes(why, &str[0], length);
  }
}

int CreateOrderedLock(const char* name) {
  return (int)V8RecordReplayCreateOrderedLock(name);
}

void OrderedLock(int lock) {
  V8RecordReplayOrderedLock(lock);
}

void OrderedUnlock(int lock) {
  V8RecordReplayOrderedUnlock(lock);
}

// The lock AutoOrderedRelease takes. Made on the main thread as the process
// starts, before any other thread exists.
static int gRefCountLock;

void Initialize() {
  if (IsRecordingOrReplaying() && !gRefCountLock) {
    gRefCountLock = CreateOrderedLock("ref counts");
  }
}

AutoOrderedRelease::AutoOrderedRelease()
    : id_(gRefCountLock && !AreEventsDisallowed() &&
                  !AreEventsPassedThrough() && !HasDivergedFromRecording()
              ? gRefCountLock
              : 0) {
  if (id_) {
    OrderedLock(id_);
  }
}

AutoOrderedRelease::~AutoOrderedRelease() {
  if (id_) {
    OrderedUnlock(id_);
  }
}

void NewCheckpoint() {
  V8RecordReplayNewCheckpoint();
}

void NewCheckpointFlushed() {
  V8RecordReplayNewCheckpointFlushed();
}

void SetScriptAlive(bool alive) {
  V8RecordReplaySetScriptAlive(alive);
}

uint64_t NewBookmark() {
  return V8RecordReplayNewBookmark();
}

void OnAnnotation(const char* kind, const char* contents) {
  V8RecordReplayOnAnnotation(kind, contents);
}

void OnNetworkRequest(const char* id, const char* kind, uint64_t bookmark) {
  V8RecordReplayOnNetworkRequest(id, kind, bookmark);
}

void OnNetworkRequestEvent(const char* id) {
  V8RecordReplayOnNetworkRequestEvent(id);
}

void OnNetworkStreamStart(const char* id, const char* kind, const char* parentId) {
  V8RecordReplayOnNetworkStreamStart(id, kind, parentId);
}

void OnNetworkStreamData(const char* id, size_t offset, size_t length, uint64_t bookmark) {
  V8RecordReplayOnNetworkStreamData(id, offset, length, bookmark);
}

void OnNetworkStreamEnd(const char* id, size_t length) {
  V8RecordReplayOnNetworkStreamEnd(id, length);
}

bool AreEventsDisallowed(const char* why) {
  return V8RecordReplayAreEventsDisallowed(why);
}

void BeginDisallowEvents() {
  V8RecordReplayBeginDisallowEvents();
}

void BeginDisallowEventsWithLabel(const char* label) {
  V8RecordReplayBeginDisallowEventsWithLabel(label);
}

void EndDisallowEvents() {
  V8RecordReplayEndDisallowEvents();
}

bool AreEventsPassedThrough(const char* why) {
  return V8RecordReplayAreEventsPassedThrough(why);
}

void BeginPassThroughEvents() {
  V8RecordReplayBeginPassThroughEvents();
}

void EndPassThroughEvents() {
  V8RecordReplayEndPassThroughEvents();
}

bool FeatureEnabled(const char* feature, const char* subfeature) {
  return V8RecordReplayFeatureEnabled(feature, subfeature);
}

bool HasDisabledFeatures() {
  return V8RecordReplayHasDisabledFeatures();
}

void GetCurrentJSStack(std::string* stackTrace) {
  return V8RecordReplayGetCurrentJSStack(stackTrace);
}

void BrowserEvent(const char* name, const base::DictValue& info) {
  std::string json;
  base::JSONWriter::Write(info, &json);
  V8RecordReplayBrowserEvent(name, json.c_str());
}

bool HasDivergedFromRecording() {
  return V8RecordReplayHasDivergedFromRecording();
}

bool EnableWebAssemblyTrapHandler() {
  return V8RecordReplayEnableWebAssemblyTrapHandler();
}

bool AllowSideEffects() {
  return V8RecordReplayAllowSideEffects();
}

static base::Lock& InFlightSyncCallLock() {
  // The empty name states that this lock is never ordered (see
  // LockImpl::LockImpl). It is taken only when replaying, so it guards nothing
  // a recording contains, and nothing recorded or ordered may run under it
  // before the divergence. What runs under it today keeps to that: the
  // vector's own accesses and its allocation (the driver does not order
  // mutexes taken inside malloc), the atomic load in
  // HasDivergedFromRecording(), and WaitableEvent::Signal(), whose ordered
  // kernel lock is only ever taken from here after the divergence, where the
  // driver ignores acquire ordering.
  static base::NoDestructor<base::Lock> lock("");
  return *lock;
}

static std::vector<base::WaitableEvent*>& InFlightSyncCalls() {
  static base::NoDestructor<std::vector<base::WaitableEvent*>> events;
  return *events;
}

void ListInFlightSyncCall(base::WaitableEvent* event) {
  base::AutoLock locked(InFlightSyncCallLock());
  InFlightSyncCalls().push_back(event);
  // Read under the lock SignalInFlightSyncCalls takes, so a divergence that
  // happens while this call is being made is seen either here or there.
  if (HasDivergedFromRecording()) {
    event->Signal();
  }
}

void UnlistInFlightSyncCall(base::WaitableEvent* event) {
  base::AutoLock locked(InFlightSyncCallLock());
  std::erase(InFlightSyncCalls(), event);
}

void SignalInFlightSyncCalls() {
  CHECK(HasDivergedFromRecording());
  base::AutoLock locked(InFlightSyncCallLock());
  for (base::WaitableEvent* event : InFlightSyncCalls()) {
    event->Signal();
  }
}

void RegisterPointer(const char* name, const void* ptr) {
  V8RecordReplayRegisterPointer(name, ptr);
}

void UnregisterPointer(const void* ptr) {
  V8RecordReplayUnregisterPointer(ptr);
}

int PointerId(const void* ptr) {
  return V8RecordReplayPointerId(ptr);
}

void* IdPointer(int id) {
  return V8RecordReplayIdPointer(id);
}

void OnEvent(const char* aEvent, bool aBefore) {
  V8RecordReplayOnEvent(aEvent, aBefore);
}
void OnMouseEvent(const char* kind,
                  size_t clientX,
                  size_t clientY,
                  bool synthetic) {
  V8RecordReplayOnMouseEvent(kind, clientX, clientY, synthetic);
}
void OnKeyEvent(const char* kind,
                const char* key,
                bool synthetic) {
  V8RecordReplayOnKeyEvent(kind, key, synthetic);
}
void OnNavigationEvent(const char* kind, const char* url) {
  V8RecordReplayOnNavigationEvent(kind, url);
}

AutoLockMaybeEventsDisallowed::AutoLockMaybeEventsDisallowed(
        base::Lock& lock)
    : lock_(lock) {
  if (AreEventsDisallowed()) {
    AutoPassThroughEvents pt;
    lock.Acquire();
  } else {
    lock.Acquire();
  }
}

AutoLockMaybeEventsDisallowed::~AutoLockMaybeEventsDisallowed() {
  lock_->Release();
}

AutoUnlockMaybeEventsDisallowed::AutoUnlockMaybeEventsDisallowed(base::Lock& lock) : lock_(lock) {
  lock_->Release();
}

AutoUnlockMaybeEventsDisallowed::~AutoUnlockMaybeEventsDisallowed() {
  if (AreEventsDisallowed()) {
    AutoPassThroughEvents pt;
    lock_->Acquire();
  } else {
    lock_->Acquire();
  }
}

bool DependencyGraphEnabled() {
  return V8RecordReplayUpdateDependencyGraph();
}

int NewDependencyGraphNode(const char* json) {
  return V8RecordReplayNewDependencyGraphNode(json);
}

void AddDependencyGraphEdge(int source, int target, const char* json) {
  V8RecordReplayAddDependencyGraphEdge(source, target, json);
}

void BeginDependencyExecution(int node) {
  V8RecordReplayBeginDependencyExecution(node);
}

void EndDependencyExecution() {
  V8RecordReplayEndDependencyExecution();
}

AutoMarkerDependencyExecution::AutoMarkerDependencyExecution(const char* reason, const char* name) {
  if (DependencyGraphEnabled()) {
    base::DictValue info;
    info.Set("kind", "marker");
    info.Set("reason", reason);
    info.Set("name", name);
    std::string json;
    base::JSONWriter::Write(info, &json);
    int node_id = NewDependencyGraphNode(json.c_str());
    BeginDependencyExecution(node_id);
  }
}

AutoMarkerDependencyExecution::~AutoMarkerDependencyExecution() {
  if (DependencyGraphEnabled())
    EndDependencyExecution();
}

bool IsMainThread() {
  return V8IsMainThread();
}

static int gNextMainThreadId = 1;

static bool CheckNewId(const char* name) {
  if (!IsRecordingOrReplaying()) {
    // Don't track anything.
    return false;
  }
  if (HasDivergedFromRecording()) {
    // Everything is allowed when explicitly diverged.
    return true;
  }
  if (AreEventsDisallowed()) {
    // IDs can be created when events are disallowed when our own scripts
    // create URL objects. This would be nice to improve.
    if (!IsInReplayCode()) {
      Warning("NewIdWithEventsDisallowed", {{"name", name}});
    }
    return false;
  }
  Assert("NewId %s", name);
  return true;
}

int NewIdMainThread(const char* name) {
  if (!CheckNewId(name)) {
    return 0;
  }
  if (!V8IsMainThread()) {
    UNSAFE_TODO(fprintf(stderr, "NewIdMainThread not main thread: %s\n", name));
    CHECK(V8IsMainThread());
  }
  return gNextMainThreadId++;
}

static std::atomic<int> gNextAnyThreadId{1};

int NewIdAnyThread(const char* name) {
  if (!CheckNewId(name)) {
    return 0;
  }
  return (int)RecordReplayValue("NewId", (uintptr_t)gNextAnyThreadId++);
}

void Crash(const char* format, ...) {
  va_list args;
  va_start(args, format);
  V8RecordReplayCrash(format, args);
  va_end(args);
}

bool IsInReplayCode(const char* why) {
  return V8RecordReplayIsInReplayCode(why);
}

void EnterReplayCode() {
  V8RecordReplayEnterReplayCode();
}

void ExitReplayCode() {
  V8RecordReplayExitReplayCode();
}

void BeginPauseUnsafeRegion() {
  V8RecordReplayBeginPauseUnsafeRegion();
}

void EndPauseUnsafeRegion() {
  V8RecordReplayEndPauseUnsafeRegion();
}

bool AreEventsUnavailable(const char* why) {
  return AreEventsDisallowed(why) || HasDivergedFromRecording();
}

static size_t gMaxOldSpaceMb;

void SetMaxOldSpaceMb(size_t mb) {
  gMaxOldSpaceMb = mb;
}

size_t MaxOldSpaceMb() {
  return gMaxOldSpaceMb;
}

AutoMarkReplayCode::AutoMarkReplayCode() {
  V8RecordReplayEnterReplayCode();
}

AutoMarkReplayCode::~AutoMarkReplayCode() {
  V8RecordReplayExitReplayCode();
}

AutoAssertBufferAllocations::AutoAssertBufferAllocations(const char* issueLabel) {
  V8RecordReplayBeginAssertBufferAllocations(issueLabel);
}
AutoAssertBufferAllocations::~AutoAssertBufferAllocations() {
  V8RecordReplayEndAssertBufferAllocations();
}

void AddOrderedSRWLock(const char* name, void* lock) {
  V8RecordReplayAddOrderedSRWLock(name, lock);
}

void RemoveOrderedSRWLock(void* lock) {
  V8RecordReplayRemoveOrderedSRWLock(lock);
}

// The main thread's registration, which only the main thread reads or writes.
static void (*gMainThreadWakeCallback)(void*);
static void* gMainThreadWakeData;

void MaybeTerminate(void (*callback)(void*), void* data) {
  if (IsMainThread()) {
    gMainThreadWakeCallback = callback;
    gMainThreadWakeData = data;
  }
  V8RecordReplayMaybeTerminate(callback, data);
}

void WaitForReply(base::WaitableEvent& reply_event) {
  // Where events are unavailable or passed through, the recording can't be
  // finished here, and the recorder's callback isn't ordered with the thread
  // calling it. A reply the IO thread delivers then never comes once it is
  // finishing, and the renderer is killed with the recording unfinished.
  if (!IsRecordingOrReplaying() || !IsMainThread() ||
      AreEventsUnavailable() || AreEventsPassedThrough()) {
    reply_event.Wait();
    return;
  }
  void (*outer_callback)(void*) = gMainThreadWakeCallback;
  void* outer_data = gMainThreadWakeData;
  base::WaitableEvent quit_event;
  MaybeTerminate(
      [](void* data) { static_cast<base::WaitableEvent*>(data)->Signal(); },
      &quit_event);
  base::WaitableEvent* events[] = {&reply_event, &quit_event};
  const size_t woken = base::WaitableEvent::WaitMany(events);
  // Puts back the registration of a wait this one is nested in, and finishes
  // the recording without returning if that was asked for.
  MaybeTerminate(outer_callback, outer_data);
  if (woken == 1) {
    // Not reached: the callback only runs once a finish has been asked for,
    // and the check on entry rules out every state where it is declined. Kept
    // in case that changes, since the caller reads the reply once reply_event
    // is signalled and the wait can't end before it is.
    reply_event.Wait();
  }
}

void FinishRecording() {
  V8RecordReplayFinishRecording();
}

void MaybeFinishRecording() {
  if (!IsRecordingOrReplaying() || !IsMainThread()) {
    return;
  }
  V8RecordReplayMaybeFinishRecording();
}

std::vector<std::string> *gPseudoStack = nullptr;

static std::vector<std::string>* GetPseudoStack() {
  if (!gPseudoStack) {
    gPseudoStack = new std::vector<std::string>();
  }
  return gPseudoStack;
}

size_t PushPseudoStackFrame(const char* name) {
  std::vector<std::string>* pseudoStack = GetPseudoStack();
  pseudoStack->push_back(name);
  return pseudoStack->size();
}
void PopPseudoStackFrame(const char* name, size_t id) {
  CHECK(gPseudoStack != nullptr);
  CHECK(gPseudoStack->size() == id);
  CHECK(gPseudoStack->back() == name);
  gPseudoStack->pop_back();
}
const std::vector<std::string>& ReadPseudoStack() {
  return *GetPseudoStack();
}

std::string ReadPseudoStackString() {
  if (!gPseudoStack) {
    return std::string();
  }
  std::ostringstream out;
  size_t idx = 0;
  for (auto& frame : *gPseudoStack) {
    out << (idx > 0 ? " => " : "") << frame;
    idx++;
  }
  return out.str();
}

} // namespace recordreplay
