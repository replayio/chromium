// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_PERSISTENT_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_PERSISTENT_H_

#include <utility>

#include "base/functional/callback.h"
#include "base/record_replay.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/member.h"
#include "third_party/blink/renderer/platform/heap/persistent.h"
#include "third_party/blink/renderer/platform/heap/visitor.h"
#include "third_party/blink/renderer/platform/wtf/allocator/allocator.h"
#include "v8/include/v8-isolate.h"

namespace blink {

// A WeakPersistent whose target goes away at the same point on both sides
// while recording or replaying, once Track() tracks it.
//
// A WeakPersistent is cleared by whichever GC collects its target, and a
// replay's collections don't happen at the recording's points, so code which
// reads one in a task can find the target on one side only. Once tracked:
//
// - The recording's GC collects the target as usual, and clears the handle.
// - The replay keeps the target alive until the GC poll after the recording's
//   GC collected it (see RecordReplayGCRelease), and that poll clears the
//   handle. The release Track() was given then runs on both sides, and does
//   what losing the target means to the handle's owner.
// - PollAndGet() runs the releases due first, so it finds the target on both
//   sides or on neither. Use it at points which replay, such as in a task.
//
// Without recording or replaying, or where the target can't be tracked, this
// is a plain WeakPersistent. Like one, it belongs to an object off Blink's
// heap, and lives on its target's thread.
template <typename T>
class RecordReplayWeakPersistent final {
 public:
  RecordReplayWeakPersistent() = default;
  explicit RecordReplayWeakPersistent(T* target) : weak_(target) {}
  RecordReplayWeakPersistent(const RecordReplayWeakPersistent&) = delete;
  RecordReplayWeakPersistent& operator=(const RecordReplayWeakPersistent&) =
      delete;
  ~RecordReplayWeakPersistent() { Untrack(); }

  // Tracks the target, when recording or replaying. `release` runs at the GC
  // poll after the recording's GC collected it, on both sides.
  void Track(v8::Isolate* isolate,
             base::OnceClosure release = base::OnceClosure()) {
    DCHECK(!watcher_);
    T* target = weak_.Get();
    if (target && recordreplay::IsRecordingOrReplaying()) {
      watcher_ =
          RecordReplayGCWatcher<T>::Track(isolate, target, std::move(release));
    }
  }

  T* PollAndGet() const {
    if (watcher_) {
      RecordReplayGCRelease::ForcePoll();
    }
    return Get();
  }

  // Doesn't run the releases due, so it gives what the GC left on this side.
  // For code which runs in the GC or must not record anything, such as a
  // destructor's checks.
  T* Get() const { return watcher_ ? watcher_->target() : weak_.Get(); }

  // Clears the handle and drops its release. Inside the GC, a tracked handle
  // is left to its release instead: there the GC collecting the target is what
  // clears it, and the release does that at the poll on both sides.
  void Clear() {
    if (watcher_ && RecordReplayGCRelease::InGC()) {
      return;
    }
    RecordReplayGCWatcher<T>* watcher = watcher_.Get();
    watcher_.Clear();
    weak_.Clear();
    if (watcher) {
      // Last, as the release can hold the last reference to this one's owner.
      watcher->Untrack();
    }
  }

  // Drops the release, leaving a plain WeakPersistent to the target. Only for a
  // caller which holds the target, or is done with the handle.
  void Untrack() {
    RecordReplayGCWatcher<T>* watcher = watcher_.Get();
    if (!watcher) {
      return;
    }
    weak_ = watcher->target();
    watcher_.Clear();
    // Last, as in Clear().
    watcher->Untrack();
  }

 private:
  WeakPersistent<T> weak_;
  Persistent<RecordReplayGCWatcher<T>> watcher_;
};

// RecordReplayWeakPersistent for an owner on Blink's heap, which reads like the
// WeakMember it replaces. The owner traces it. An owner with custom weak
// processing can't use this, as the GC clears a WeakMember concurrently with
// that. It keeps its UntracedMember and holds a RecordReplayGCWatcher.
//
// Reading it doesn't run the releases due, as one could change what a loop
// around the read iterates. Call RecordReplayGCRelease::ForcePoll() first,
// where that loop or task starts.
template <typename T>
class RecordReplayWeakMember final {
  DISALLOW_NEW();

 public:
  RecordReplayWeakMember() = default;
  explicit RecordReplayWeakMember(T* target) : weak_(target) {}
  RecordReplayWeakMember(const RecordReplayWeakMember&) = delete;
  RecordReplayWeakMember& operator=(const RecordReplayWeakMember&) = delete;

  void Track(v8::Isolate* isolate) {
    DCHECK(!watcher_);
    T* target = weak_.Get();
    if (target && recordreplay::IsRecordingOrReplaying()) {
      watcher_ =
          RecordReplayGCWatcher<T>::Track(isolate, target, base::OnceClosure());
    }
  }

  T* Get() const { return watcher_ ? watcher_->target() : weak_.Get(); }
  operator T*() const { return Get(); }
  T* operator->() const { return Get(); }
  T& operator*() const { return *Get(); }

  void Trace(Visitor* visitor) const {
    visitor->Trace(weak_);
    visitor->Trace(watcher_);
  }

 private:
  WeakMember<T> weak_;
  Member<RecordReplayGCWatcher<T>> watcher_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_PERSISTENT_H_
