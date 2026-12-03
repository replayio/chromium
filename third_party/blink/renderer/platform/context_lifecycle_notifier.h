// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_CONTEXT_LIFECYCLE_NOTIFIER_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_CONTEXT_LIFECYCLE_NOTIFIER_H_

#include "base/dcheck_is_on.h"
#include "base/record_replay.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_weak_set.h"
#include "third_party/blink/renderer/platform/heap/collection_support/heap_vector.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap_observer_list.h"

namespace blink {

class ContextLifecycleObserver;

// Notifier interface for ContextLifecycleObserver.
class PLATFORM_EXPORT ContextLifecycleNotifier : public GarbageCollectedMixin {
 public:
  virtual ~ContextLifecycleNotifier();

  void AddContextLifecycleObserver(ContextLifecycleObserver*);
  void RemoveContextLifecycleObserver(ContextLifecycleObserver*);

  void Trace(Visitor* visitor) const override;

  bool IsContextDestroyed() const;

  // While recording or replaying, the notifier keeps its observers alive, as
  // the GC removing one from the list would change who is notified on one side
  // only. This lets the GC collect an observer which nobody removes, so it
  // does not leak until the context is destroyed. It leaves the list at the GC
  // poll after the recording's GC collected it (see RecordReplayWeakMembers).
  void RecordReplayLetCollect(ContextLifecycleObserver* observer);

 protected:
  // Should be called by implementers to notify observers when the context is
  // destroyed.
  void NotifyContextDestroyed();

  const HeapObserverList<ContextLifecycleObserver>& observers() const {
    return observers_;
  }
  HeapObserverList<ContextLifecycleObserver>& observers() { return observers_; }

  // Iterates like observers().ForEachObserver(), except while recording or
  // replaying. Both sides then notify the same observers, in pointer id order.
  // The callbacks run over a copy, so an observer may remove itself, and one
  // which an earlier callback removed is skipped.
  //
  // Where events are disallowed, e.g. a page destroyed in a GC, no GC poll
  // runs, so a tracked observer the recording's GC collected is notified when
  // replaying only.
  template <typename ForEachCallable>
  void RecordReplayForEachObserver(const char* label,
                                   const ForEachCallable& callable) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      observers_.ForEachObserver(callable);
      return;
    }
    for (ContextLifecycleObserver* observer : RecordReplaySnapshot()) {
      if (observers_.HasObserver(observer)) {
        if (!recordreplay::AreEventsDisallowed()) {
          recordreplay::Assert("%s %d", label,
                               recordreplay::PointerId(observer));
        }
        callable(observer);
      }
    }
  }

 private:
  // Copies the observers strongly, then runs the GC poll and drops those whose
  // releases ran, so both sides find the same ones (see
  // RecordReplayWeakSet::RecordReplayForEach). Sorted by pointer id, as the
  // list's order depends on which observers the GC removed.
  HeapVector<Member<ContextLifecycleObserver>> RecordReplaySnapshot();

  HeapObserverList<ContextLifecycleObserver> observers_;
  bool context_destroyed_ = false;

  // While recording or replaying, keeps the observers alive, except those
  // RecordReplayLetCollect() tracks.
  Member<RecordReplayWeakMembers<ContextLifecycleObserver>> replay_members_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_CONTEXT_LIFECYCLE_NOTIFIER_H_
