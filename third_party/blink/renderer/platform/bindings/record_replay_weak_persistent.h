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
#include "third_party/blink/renderer/platform/wtf/functional.h"
#include "v8/include/v8-isolate.h"

namespace blink {

// A WeakPersistent whose target goes away at the same point on both sides
// while recording or replaying, once Track() tracks it.
//
// A WeakPersistent is cleared by whichever GC collects its target, and a
// replay's collections don't happen at the recording's points, so code which
// reads one in a task can find the target on one side only. Once tracked:
//
// - The recording's GC collects the target as usual, and the handle notes the
//   collection itself, so the target's class needs no pre-finalizer for it.
// - The replay keeps the target alive until the GC poll after the recording's
//   GC collected it (see RecordReplayGCRelease). That poll clears the handle on
//   both sides, and then runs the release Track() was given, which does what
//   losing the target means to the handle's owner.
// - Get() runs the releases due first, so it finds the target on both sides or
//   on neither. Read it with Get() only at points which replay.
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
  // poll after the recording's GC collected it, on both sides, after the
  // handle was cleared. Returns whether the target is tracked.
  bool Track(v8::Isolate* isolate,
             base::OnceClosure release = base::OnceClosure()) {
    DCHECK(!watcher_);
    T* target = weak_.Get();
    if (!target || !recordreplay::IsRecordingOrReplaying()) {
      return false;
    }
    auto* watcher = MakeGarbageCollected<Watcher>(target);
    int id = RecordReplayGCRelease::Track(
        isolate, target,
        blink::BindOnce(&Watcher::RunRelease, WrapWeakPersistent(watcher),
                        std::move(release)));
    if (!id) {
      return false;
    }
    watcher->set_id(id);
    watcher_ = watcher;
    weak_.Clear();
    return true;
  }

  T* Get() const {
    if (watcher_) {
      RecordReplayGCRelease::ForcePoll();
    }
    return Peek();
  }

  // Get() without running the releases due, which gives what the GC left on
  // this side. For code which runs in the GC or must not record anything, such
  // as a destructor's checks.
  T* Peek() const { return watcher_ ? watcher_->target() : weak_.Get(); }

  bool IsTracked() const { return !!watcher_; }

  // Clears the handle and drops its release. Inside the GC, a tracked handle
  // is left to its release instead: there the GC collecting the target is what
  // clears it, and the release does that at the poll on both sides.
  void Clear() {
    if (watcher_ && RecordReplayGCRelease::InGC()) {
      return;
    }
    Untrack();
    weak_.Clear();
  }

  // Drops the release, leaving a plain WeakPersistent to the target.
  void Untrack() {
    if (!watcher_) {
      return;
    }
    weak_ = watcher_->target();
    watcher_->Untrack();
    watcher_.Clear();
  }

 private:
  class Watcher final : public GarbageCollected<Watcher> {
   public:
    explicit Watcher(T* target) : target_(target) {}

    T* target() const { return target_; }
    void set_id(int id) { id_ = id; }

    void Untrack() {
      RecordReplayGCRelease::Untrack(id_);
      id_ = 0;
      target_ = nullptr;
    }

    // Null where the handle was destroyed or untracked, which drops the
    // release, unless that happened where events are unavailable.
    static void RunRelease(Watcher* watcher, base::OnceClosure release) {
      if (!watcher) {
        return;
      }
      watcher->id_ = 0;
      watcher->target_ = nullptr;
      if (release) {
        std::move(release).Run();
      }
    }

    void Trace(Visitor* visitor) const {
      visitor->template RegisterWeakCallbackMethod<
          Watcher, &Watcher::ProcessCustomWeakness>(this);
    }

   private:
    // Only the recording's GC collects a tracked target, as the replay keeps
    // it alive until the release ran.
    void ProcessCustomWeakness(const LivenessBroker& info) {
      if (target_ && !info.IsHeapObjectAlive(target_)) {
        target_ = nullptr;
        RecordReplayGCRelease::OnCollected(id_);
        id_ = 0;
      }
    }

    UntracedMember<T> target_;
    int id_ = 0;
  };

  WeakPersistent<T> weak_;
  Persistent<Watcher> watcher_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_PERSISTENT_H_
