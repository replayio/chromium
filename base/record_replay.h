// Copyright (c) 2021 Record Replay Inc.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// API for interacting with the record/replay driver.

#ifndef BASE_RECORD_REPLAY_H_
#define BASE_RECORD_REPLAY_H_

#include "base/check.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/raw_ref.h"
#include "base/memory/scoped_refptr.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"

#include "v8/include/replayio-macros.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace base {
  class DictValue;
  class WaitableEvent;
}

namespace recordreplay {

// Creates what this file needs made on the main thread before any other
// thread exists (see AutoOrderedRelease). Called once the driver is attached.
void Initialize();

// Whether the calling thread is the one the driver attached on.
bool IsMainThread();

bool IsRecordingOrReplaying(const char* feature = nullptr,
                            const char* subfeature = nullptr);

// Whether recording is turned off for this run, which overrides every way a
// recording can be asked for.
//
// This and RecordsAllContent() are inline because the macOS launcher
// (chrome/app/chrome_exe_main_mac.cc) calls them and does not link //base.
inline bool RecordingDisabled() {
  static const bool disabled = !!getenv("RECORD_REPLAY_DONT_RECORD");
  return disabled;
}

// Whether this run records every page it loads, which it says only in the
// environment that every process inherits. A recording started from the
// toolbar instead marks the one renderer it records on that process's command
// line, so neither input on its own answers whether some process records.
// Unlike IsRecordingOrReplaying(), both of these are env-derived and so stay
// correct in the browser process, which never loads the driver.
inline bool RecordsAllContent() {
  static const bool records_all_content =
      !RecordingDisabled() && !!getenv("RECORD_ALL_CONTENT");
  return records_all_content;
}

bool IsRecording();
bool IsReplaying();
char* GetRecordingId();
void FinishRecording();

// On the main thread: finishes the recording if another thread has asked for
// that (see FinishRecording()) and events are allowed. The main thread calls
// this each time it selects a task and when it runs out of work, as the task
// that asks for it can be posted from outside the recording, and then runs
// with events disallowed, where a recording's end can't be written.
void MaybeFinishRecording();

// Lets a main thread blocked waiting on another thread finish the recording
// when that is requested: |callback(data)| must wake the wait, which then calls
// MaybeTerminate() again, with nullptr or the registration it replaced, to
// finish the recording if requested and to drop its own callback.
void MaybeTerminate(void (*callback)(void*), void* data);

// Waits for |reply_event|, which another thread signals with a reply. When the
// browser goes away, the IO thread asks the main thread to finish the
// recording and then sleeps, so a main thread waiting for a reply the IO thread
// delivers, or one the browser no longer sends, would never finish it, and the
// browser kills the renderer first. The same holds for a main thread waiting on
// another thread that is itself waiting for such a reply. As in
// SyncHandleRegistry::Wait, the main thread's wait is woken and the recording
// is finished from inside it. Other threads only hold up the finish through a
// main thread waiting on them, so they wait as upstream does, and so does
// the main thread where events are unavailable or passed through, since no
// recording can be finished there. When this wait is nested in another one
// that can be woken, such as SyncHandleRegistry::Wait, the outer wait can be
// woken again once this one returns.
void WaitForReply(base::WaitableEvent& reply_event);

void Print(const char* format, ...);
void Diagnostic(const char* format, ...);
void CommandDiagnostic(const char* format, ...);
void CommandDiagnosticTrace(const char* format, ...);
// Adds a warning about unexpected behavior to the recording. kind names the
// condition, fields hold the details that differ between occurrences.
void Warning(const char* kind,
             std::initializer_list<RecordReplayWarningField> fields = {});
// Same as above, for a field list built at runtime.
void Warning(const char* kind,
             const RecordReplayWarningField* fields,
             size_t count);
void Trace(const char* format, ...);

bool HadMismatch();
bool HasAsserts();
// Assert text starts with a static label without whitespace, such as
// "Class::Method.step", followed by space-separated values, written key=value
// where a value needs a name. Why strings follow the same label rules.
void Assert(const char* format, ...);
void AssertMaybeEventsDisallowed(const char* format, ...);
void AssertBytes(const char* why, const void* buf, size_t size);
bool AreAssertsDisabled();

// The calling thread is exiting and running its thread-local destructors:
// its asserts are skipped from here on, as the driver no longer has the thread.
void NoteThreadExiting();

uintptr_t RecordReplayValue(const char* why, uintptr_t v);
// The same, for somewhere that also runs while events are disallowed or
// passed through, or after diverging, where the value is used as it is.
uintptr_t RecordReplayValueIfAllowed(const char* why, uintptr_t v);
void RecordReplayBytes(const char* why, void* buf, size_t size);
void RecordReplayString(const char* why, std::string& text);

int CreateOrderedLock(const char* name);
void OrderedLock(int lock);
void OrderedUnlock(int lock);

struct AutoOrderedLock {
  AutoOrderedLock(int id) : id_(id) { OrderedLock(id_); }
  ~AutoOrderedLock() { OrderedUnlock(id_); }
  int id_;
};

// Orders one reference count decrement among threads. For the few kinds of
// object whose last reference any of several threads can drop, and whose
// destruction is something a recording notes (a task posted, a route closed, a
// lock taken), the thread which destroys one while recording has to be the one
// which destroys it when replaying. One lock serves all of them.
//
// Increments are not ordered, and need not be. A replay which reached zero at
// an earlier decrement than the recording did would have to make the later
// decrements through references copied from one already dropped, which is a use
// after free the code does not commit, so with the decrements replayed in their
// recorded order zero is reached at the same one. What an ordered lock over a
// copy still buys is that the copy happens at all, so that both runs make the
// same set of decrements, and that was as true when the increments were ordered
// as it is now.
//
// What this orders is the decrements, not which threads make them, and it asks
// more of a replay than the destruction itself does. Destroying an object needs
// only its last decrement to come from the thread the recording destroyed it
// on, while an ordered lock needs every decrement to come from the thread which
// made it when recording. A holder whose own destruction thread is settled by a
// race the recording says nothing about drops its reference from either thread,
// and the driver records the thread which acquires an ordered lock, so a
// decrement made there can mismatch or wait for a thread which never arrives.
// Three such holders are known and are not covered. SharedRemoteBase and the
// ThreadSafeProxy it creates each count their own references without ordering
// them above SharedRemoteBase::RemoteWrapper, which is described where that
// wrapper's decrement is ordered. The parcels a Mojo message holds above ipcz'
// NodeLink, in Parcel::remote_source_, are dropped by whichever thread
// destroys that message, which nothing settles.
//
// Ordering those holders' own counts would not close that. A count is settled
// by ordering it only if every reference to it is dropped by a thread the
// recording settles, and a SharedRemote's references are the copies the rest of
// the process keeps: temporaries at a call site, members of garbage-collected
// objects, a reference a worker thread holds for as long as it has a socket.
// Whether such a copy is taken at all can turn on a lock nobody named, as
// P2PSocketDispatcher's does, and then the two runs make different sets of
// decrements, which this lock's stream cannot absorb. Where a holder like that
// has actually cost a replay, the remedy was the one in
// ThreadSafeInterfaceEndpointClientProxy::SendMessageWithResponder: destroy the
// object on a definite thread while recording or replaying, which asks nothing
// of any count.
//
// ipcz' Router destructor passes events through so that the mutex it takes is
// not ordered, on the grounds that the thread which drops a Router's last
// reference can differ when replaying. With these decrements ordered that
// thread is reproducible, so the scope guards an acquisition the recorded
// thread was going to make anyway. OrderedMutex orders nothing of its own where
// events are disallowed, passed through or diverged, so neither that destructor
// nor ipcz' NodeLink destructor is exposed in those states, which is why the
// latter needs no such scope.
//
// Nothing is ordered where events are disallowed or passed through, or before
// Initialize(). A last reference dropped there is still settled by the race.
// The leak-references gates in RemoteWrapper::DeleteOnCorrectThread() and
// Router::CloseRoute() cover those two paths and no others.
// Initialize() is called from ChromeMain, so a process which starts some other
// way orders none of these decrements at all.
struct AutoOrderedRelease {
  AutoOrderedRelease();
  ~AutoOrderedRelease();
  AutoOrderedRelease(const AutoOrderedRelease&) = delete;
  AutoOrderedRelease& operator=(const AutoOrderedRelease&) = delete;
  int id_;
};

void InvalidateRecording(const char* why);
void NewCheckpoint();
void NewCheckpointFlushed();
void SetScriptAlive(bool alive);

uint64_t NewBookmark();
void OnAnnotation(const char* kind, const char* contents);
void OnNetworkRequest(const char* id, const char* kind, uint64_t bookmark);
void OnNetworkRequestEvent(const char* id);
void OnNetworkStreamStart(const char* id, const char* kind, const char* parentId);
void OnNetworkStreamData(const char* id, size_t offset, size_t length, uint64_t bookmark);
void OnNetworkStreamEnd(const char* id, size_t length);

void BeginPassThroughEvents();
void EndPassThroughEvents();
bool AreEventsPassedThrough(const char* why = nullptr);

void BeginDisallowEvents();
void BeginDisallowEventsWithLabel(const char* label);

void EndDisallowEvents();

// Whether we are in a code path that we have explicitely identified as
// divergent.
bool AreEventsDisallowed(const char* why = nullptr);

void EnterReplayCode();
void ExitReplayCode();

bool FeatureEnabled(const char* feature, const char* subfeature = nullptr);
bool HasDisabledFeatures();

// Gate a LeakMemory intervention and breadcrumb it into crash-report diagnostics.
inline bool EnterLeakMemory(const char* label) {
  if (!IsRecordingOrReplaying("leak-references", label))
    return false;
  Diagnostic("LeakMemory %s", label);
  return true;
}

/**
 * Get the current JS stack, if there is any.
 */
void GetCurrentJSStack(std::string* stackTrace);

void BrowserEvent(const char* msg, const base::DictValue& info);

struct AutoPassThroughEvents {
  AutoPassThroughEvents() { BeginPassThroughEvents(); }
  ~AutoPassThroughEvents() { EndPassThroughEvents(); }
};

struct AutoDisallowEvents {
  AutoDisallowEvents(const char* label) { BeginDisallowEventsWithLabel(label); }
  ~AutoDisallowEvents() { EndDisallowEvents(); }
};

// For a destructor the collector can run, or anything else that also runs
// where events are disallowed: what it does there is passed through, without
// the driver warning of each lock it takes. Where events are allowed this does
// nothing. Each use says why the code is safe to run at a point that isn't the
// same on a replay.
struct AutoPassThroughEventsIfDisallowed {
  AutoPassThroughEventsIfDisallowed()
      : active_(IsRecordingOrReplaying() && AreEventsDisallowed()) {
    if (active_)
      BeginPassThroughEvents();
  }
  ~AutoPassThroughEventsIfDisallowed() {
    if (active_)
      EndPassThroughEvents();
  }

 private:
  const bool active_;
};

// Whether we have intentionally diverged from recording at a pause point.
// After diverging, we:
// 1. Cannot interact with the recording stream any longer.
// 2. Are guaranteed that no runToPoint will follow.
// 
// The above two constraints allow us to execute arbitrary code without fear
// of causing downstream divergences.
bool HasDivergedFromRecording();
bool AllowSideEffects();

// Enables V8's WebAssembly trap handler when recording or replaying, with the
// driver offering faults to it. Returns whether it is enabled.
bool EnableWebAssemblyTrapHandler();

// The completion event of a cross-process synchronous mojo call, listed for as
// long as the call is in flight. Replies come from the recording, so a diverged
// child gets none: a thread already inside such a call waits on an event
// nothing will ever signal, and the sequence it is on runs nothing else
// meanwhile. Once the divergence has happened ListInFlightSyncCall signals the
// event as it lists it, so a call started afterwards returns unanswered instead
// of blocking, and a call made as the divergence happens is released by
// whichever side reaches it first.
void ListInFlightSyncCall(base::WaitableEvent* event);
void UnlistInFlightSyncCall(base::WaitableEvent* event);

// Releases every listed call, so the sequences blocked in them run tasks again.
// Their callers see the call as having got no reply, which is the only answer a
// diverged child has.
//
// This exists for the repaint in
// components/viz/service/display/record_replay_render.cc, its only caller: a
// repaint is what a diverged replay is asked for, and it needs the compositor
// sequence to run its commit. That sequence can be blocked in one of these
// calls from a draw it began before the divergence. Every listed call goes and
// not the compositor's alone, because a repaint needs the raster workers and
// pending-tree activation too, and releasing one sequence's calls brings the
// hang back.
//
// Whether "no reply" is a safe answer is the callee's to know, and only
// GpuChannelHost::VerifyFlush and ClientDiscardableSharedMemoryManager say so
// today. A callee that mishandles it needs its own handling, the way they have
// it.
// CommandBufferProxyImpl::WaitForGetOffsetInRange and WaitForTokenInRange are
// the known examples: both reach OnGpuSyncReplyError(), which loses the GPU
// context, and a diverged renderer cannot make a replacement frame sink, so a
// repaint there draws nothing instead of hanging. Neither has been seen on
// this path.
//
// Same-sequence sync calls are never listed, and a divergence can still strand
// them: they wait through controller_->SyncWatch() on the sequence's own sync
// handle registry, not on a completion event this could signal.
void SignalInFlightSyncCalls();

void RegisterPointer(const char* name, const void* ptr);
void UnregisterPointer(const void* ptr);
int PointerId(const void* ptr);
void* IdPointer(int id);

void OnEvent(const char* aEvent, bool aBefore);
void OnMouseEvent(const char* kind, size_t clientX, size_t clientY, bool synthetic);
void OnKeyEvent(const char* kind, const char* key, bool synthetic);
void OnNavigationEvent(const char* kind, const char* url);

// Create new identifiers, as with RegisterPointer/PointerId but with less
// overhead and requiring manual storage.
int NewIdMainThread(const char* name);
int NewIdAnyThread(const char* name);

// Crash instantly with given reason.
void Crash(const char* format, ...);

// Return whether record/replay specific scripts are executing.
bool IsInReplayCode(const char* why = nullptr);

// Return whether we are in a divergent code segment where we cannot
// read/write the recording stream.
bool AreEventsUnavailable(const char* why = nullptr);

// Set/get the V8 old space size limit in MB requested by the driver via
// REPLAY_RECORD_MAX_OLD_SPACE_MB / REPLAY_REPLAY_MAX_OLD_SPACE_MB, or 0 if
// V8's default limit should be used.
void SetMaxOldSpaceMb(size_t mb);
size_t MaxOldSpaceMb();


// Mark main thread code, like a style recalc or layout, that a pause's commands
// can't run inside without re-entering it. Regions nest, and a pause whose point
// is inside one keeps replaying until the outermost one ends.
void BeginPauseUnsafeRegion();
void EndPauseUnsafeRegion();

struct AutoPauseUnsafeRegion {
  AutoPauseUnsafeRegion() { BeginPauseUnsafeRegion(); }
  ~AutoPauseUnsafeRegion() { EndPauseUnsafeRegion(); }
};

// Mark a region where record/replay specific scripts are executing.
struct AutoMarkReplayCode {
  AutoMarkReplayCode();
  ~AutoMarkReplayCode();
};

// stl comparator that uses pointer IDs to compare elements when recording/replaying,
// giving a deterministic sort order.
struct CompareByPointerId {
  template <typename T>
  bool operator()(const T* a, const T* b) const {
    if (IsRecordingOrReplaying("pointer-ids")) {
      int ida = PointerId(a);
      int idb = PointerId(b);
      CHECK(ida && idb);
      return ida < idb;
    }
    return (uintptr_t)a < (uintptr_t)b;
  }

  // Overloads to support base::raw_ptr<T, Traits> keys (e.g. in std::set).
  // raw_ptr has an implicit conversion to T*, but template type deduction
  // does not trigger user-defined conversions, so we forward explicitly.
  template <typename T, ::base::RawPtrTraits Traits = ::base::RawPtrTraits::kEmpty>
  bool operator()(const ::base::raw_ptr<T, Traits>& a,
                  const ::base::raw_ptr<T, Traits>& b) const {
    return (*this)(a.get(), b.get());
  }
  template <typename T, ::base::RawPtrTraits Traits = ::base::RawPtrTraits::kEmpty>
  bool operator()(const ::base::raw_ptr<T, Traits>& a, const T* b) const {
    return (*this)(a.get(), b);
  }
  template <typename T, ::base::RawPtrTraits Traits = ::base::RawPtrTraits::kEmpty>
  bool operator()(const T* a, const ::base::raw_ptr<T, Traits>& b) const {
    return (*this)(a, b.get());
  }
};

// A pointer container's elements in the order their pointers were registered
// when recording or replaying, for walking a container whose own order is by
// address or by an address's hash, and so isn't a replay's.
template <typename Container>
auto SortedByPointerId(const Container& container) {
  std::vector<std::remove_cvref_t<decltype(*container.begin())>> sorted(
      container.begin(), container.end());
  if (IsRecordingOrReplaying("pointer-ids")) {
    std::sort(sorted.begin(), sorted.end(), CompareByPointerId());
  }
  return sorted;
}

// stl comparator for classes that have a RecordReplayId() method.
struct CompareByRecordReplayId {
  template <typename T>
  bool operator()(const T* a, const T* b) const {
    if (IsRecordingOrReplaying("pointer-ids")) {
      int ida = a->RecordReplayId();
      int idb = b->RecordReplayId();
      CHECK(ida && idb);
      return ida < idb;
    }
    return (uintptr_t)a < (uintptr_t)b;
  }
};

// For use with scoped_refptr and similar.
template <typename T>
struct CompareRefptrByPointerId {
  bool operator()(const T& a, const T& b) const {
    if (IsRecordingOrReplaying("pointer-ids")) {
      int ida = PointerId(a.get());
      int idb = PointerId(b.get());
      CHECK(ida && idb);
      return ida < idb;
    }
    return a < b;
  }
};

// For use with scoped_refptr and similar.
template <typename T>
struct CompareRefptrByRecordReplayId {
  bool operator()(const T& a, const T& b) const {
    if (IsRecordingOrReplaying("pointer-ids")) {
      int ida = a.get()->RecordReplayId();
      int idb = b.get()->RecordReplayId();
      CHECK(ida && idb);
      return ida < idb;
    }
    return a < b;
  }
};

// For use with blink WeakMember and Member.
template <typename T>
struct CompareMemberByPointerId {
  bool operator()(const T& a, const T& b) const {
    if (IsRecordingOrReplaying("pointer-ids")) {
      int ida = PointerId(a.Get());
      int idb = PointerId(b.Get());
      CHECK(ida && idb);
      return ida < idb;
    }
    return a < b;
  }
};

inline unsigned HashInt(uint32_t key) {
  key += ~(key << 15);
  key ^= (key >> 10);
  key += (key << 3);
  key ^= (key >> 6);
  key += ~(key << 11);
  key ^= (key >> 16);
  return key;
}

inline unsigned HashInt(uint64_t key) {
  key += ~(key << 32);
  key ^= (key >> 22);
  key += ~(key << 13);
  key ^= (key >> 8);
  key += (key << 3);
  key ^= (key >> 15);
  key += ~(key << 27);
  key ^= (key >> 31);
  return static_cast<unsigned>(key);
}

// For taking ordered locks when events might be disallowed. Passes through
// events during the acquire to avoid generating a warning.
class SCOPED_LOCKABLE AutoLockMaybeEventsDisallowed {
 public:
  AutoLockMaybeEventsDisallowed(base::Lock& lock) EXCLUSIVE_LOCK_FUNCTION(lock);
  ~AutoLockMaybeEventsDisallowed() UNLOCK_FUNCTION();

 private:
  const base::raw_ref<base::Lock> lock_;
};

// For releasing ordered locks when events might be disallowed. Passes through
// events during the acquire to avoid generating a warning.
class SCOPED_LOCKABLE AutoUnlockMaybeEventsDisallowed {
 public:
  AutoUnlockMaybeEventsDisallowed(base::Lock& lock);
  ~AutoUnlockMaybeEventsDisallowed();

 private:
  const base::raw_ref<base::Lock> lock_;
};

// Returns whether dependency graph APIs need to be called.
bool DependencyGraphEnabled();

int NewDependencyGraphNode(const char* json);
void AddDependencyGraphEdge(int source, int target, const char* json);
void BeginDependencyExecution(int node);
void EndDependencyExecution();

struct AutoDependencyExecution {
  AutoDependencyExecution(int node) {
    BeginDependencyExecution(node);
  }
  ~AutoDependencyExecution() {
    EndDependencyExecution();
  }
};

// Helper class which creates a marker dependency node to associate with this
// region of execution. Marker nodes are general purpose for noting dependencies
// that are either uninteresting for dependency analysis or where specifying
// more specific JSON for the node is not yet implemented.
struct AutoMarkerDependencyExecution {
  // |reason| is a well known string describing why we're marking this region,
  // for example ScriptExecution for regions that can execute script or
  // LoadEventDelay for regions that can remove a load event delay from a document.
  //
  // |name| is the function whose execution region is being marked.
  AutoMarkerDependencyExecution(const char* reason, const char* name);
  ~AutoMarkerDependencyExecution();
};

// RAII class to enable recording assertions on dynamic-length buffer 
// allocations. Used to track down the allocation causing mismatched message 
// sizes when replaying.
// TODO: Merge this with the similar `AutoRecordReplayAssertBufferAllocations`
// in mojo/public/cpp/bindings/lib/buffer.cc (for main-thread only).
struct AutoAssertBufferAllocations {
  AutoAssertBufferAllocations();
  ~AutoAssertBufferAllocations();
};

// Utility macro to add RecordReplayId to a class.
// To be used in conjunction with INIT_RECORD_REPLAY_ID.
#define HAS_RECORD_REPLAY_ID() \
 private:                      \
  int record_replay_id_ = 0;   \
                               \
 public:                       \
  int RecordReplayId() const { \
    return record_replay_id_;  \
  }                            \
  static_assert(true, "require semicolon")

// Utility macro to initialize record_replay_id_ inside the ctor of a class of
// given name.
#define INIT_RECORD_REPLAY_ID(name) \
  record_replay_id_ = recordreplay::NewIdAnyThread(#name)

// Utility macro for optimized initialization of record_replay_id_ inside the
// ctor of a class of given name, in case its only used on the main thread.
#define INIT_RECORD_REPLAY_ID_MAIN_THREAD(name) \
  record_replay_id_ = recordreplay::NewIdMainThread(#name)


// This drop-in replacement for unique_ptr purposefully leaks owned memory
// in non-deterministic execution paths, so as not to perform cleanup operations
// that require deterministic execution.
// First discussed here:
// https://linear.app/replay/issue/RUN-1227/divergence-frameschedulerimpl-destroys-powermodevoter
// Playground: https://replit.com/@Domiii/Leak-Unique-Ptr#main.cpp
template <typename T>
class unique_leaky_ptr {
  std::unique_ptr<T> p;

public:
  using pointer = T*;
 
  // copy ctor
  template <typename T_>
  unique_leaky_ptr(T_&) = delete;
 
  // copy assignment
  template <typename T_>
  unique_leaky_ptr& operator=(const T_&) = delete;
 
  // move ctors
  unique_leaky_ptr(unique_leaky_ptr&& u) : unique_leaky_ptr(std::move(u.p)) {}
  template <typename T_>
  unique_leaky_ptr(T_&& u) : p(std::move(u)) {}
 
  // move assignments
  unique_leaky_ptr& operator=(unique_leaky_ptr&& u) noexcept {
    p = std::move(u.p);
  }
  template <typename T_>
  unique_leaky_ptr& operator=(T_&& val) noexcept {
    p = val;
    return *this;
  }

  // Return the stored pointer.
  pointer operator->() const noexcept { return get(); }
  pointer get() const noexcept { return p.get(); }

  // Return @c true if the stored pointer is not null.
  explicit operator bool() const noexcept {
    return !!p;
  }

  // Release ownership of any stored pointer.
  pointer release() noexcept { return p.release(); }

  // dtor
  ~unique_leaky_ptr() {
    if (AreEventsDisallowed("unique_leaky_ptr")) {
      // Leak the allocated memory before destructing `unique_ptr`
      // when inside a non-deterministic execution path.
      p.release();
    }
  }
};

/*
 * A Pseudo-stack mechanism for diagnostics.
 *
 * Try to use the `AutoPseudoStackEntry` RAII class to interface with this.
 * 
 * Usage:
 * ```
 *    // Push an entry onto the stack, it'll get popped when `entry` is destroyed.
 *    recordreplay::AutoPseudoStackEntry entry("MyString");
 *
 *    ...
 *    // At any other point in the code...
 *
 *    // Iterate over the current entries in the pseudo-stack (outermost to innermost)
 *    for (const std::string& entry : recordreplay::ReadPseudoStack()) {
 *      ...
 *    }
 * 
 *    // Get a convenient string of the form `Foo => Bar => Baz` of the current
 *    // pseudostack entries.
 *    std::string cur_stack = recordreplay::ReadPseudoStackString();
 * ```
 */
size_t PushPseudoStackFrame(const char* name);
void PopPseudoStackFrame(const char* name, size_t id);
const std::vector<std::string>& ReadPseudoStack();
std::string ReadPseudoStackString();

class AutoPseudoStackEntry {
 public:
  AutoPseudoStackEntry(const char* name)
    : name_(name), id_(PushPseudoStackFrame(name)) {}
  ~AutoPseudoStackEntry() { PopPseudoStackFrame(name_, id_); }
  
 private:
  const char* name_;
  size_t id_;
};

} // namespace recordreplay

#endif // BASE_RECORD_REPLAY_H_
