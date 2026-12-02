// Copyright 2021 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/platform/context_lifecycle_notifier.h"

#include <algorithm>

#include "base/record_replay.h"
#include "third_party/blink/renderer/platform/bindings/script_forbidden_scope.h"
#include "third_party/blink/renderer/platform/context_lifecycle_observer.h"

namespace blink {

ContextLifecycleNotifier::~ContextLifecycleNotifier() {
  // `NotifyContextDestroyed()` must be called prior to destruction.
  DCHECK(context_destroyed_);
}

bool ContextLifecycleNotifier::IsContextDestroyed() const {
  return context_destroyed_;
}

void ContextLifecycleNotifier::AddContextLifecycleObserver(
    ContextLifecycleObserver* observer) {
  observers_.AddObserver(observer);

  if (recordreplay::IsRecordingOrReplaying("leak-references",
                                           "ContextLifecycleNotifier")) {
    if (!replay_members_) {
      replay_members_ =
          MakeGarbageCollected<RecordReplayWeakMembers<ContextLifecycleObserver>>();
    }
    replay_members_->Pin(observer);
  }
}

void ContextLifecycleNotifier::RemoveContextLifecycleObserver(
    ContextLifecycleObserver* observer) {
  DCHECK(observers_.HasObserver(observer));
  observers_.RemoveObserver(observer);

  if (replay_members_) {
    replay_members_->Forget(observer);
  }
}

void ContextLifecycleNotifier::RecordReplayLetCollect(
    v8::Isolate* isolate,
    ContextLifecycleObserver* observer) {
  if (replay_members_) {
    replay_members_->Track(isolate, observer);
  }
}

void ContextLifecycleNotifier::NotifyContextDestroyed() {
  context_destroyed_ = true;

  ScriptForbiddenScope forbid_script;
  if (recordreplay::IsRecordingOrReplaying()) {
    RecordReplayNotifyContextDestroyed();
    return;
  }
  observers_.ForEachObserver([](ContextLifecycleObserver* observer) {
    observer->NotifyContextDestroyed();
  });
  observers_.Clear();
}

HeapVector<Member<ContextLifecycleObserver>>
ContextLifecycleNotifier::RecordReplaySnapshot() {
  // Reserves the copy first, as a GC while iterating clears the slots of the
  // observers it collects.
  wtf_size_t count = 0;
  observers_.ForEachObserver([&](ContextLifecycleObserver*) { count++; });
  HeapVector<Member<ContextLifecycleObserver>> observers;
  observers.reserve(count);
  observers_.ForEachObserver([&](ContextLifecycleObserver* observer) {
    observers.push_back(observer);
  });
  if (replay_members_) {
    HeapHashSet<WeakMember<ContextLifecycleObserver>> released =
        replay_members_->TakeReleased();
    if (!released.empty()) {
      for (ContextLifecycleObserver* observer : released) {
        observers_.RemoveObserver(observer);
      }
      EraseIf(observers, [&](ContextLifecycleObserver* observer) {
        return released.Contains(observer);
      });
    }
  }
  // The list's order depends on which observers the GC removed.
  std::sort(observers.begin(), observers.end(),
            recordreplay::CompareMemberByPointerId<
                Member<ContextLifecycleObserver>>());
  return observers;
}

void ContextLifecycleNotifier::RecordReplayNotifyContextDestroyed() {
  // Where events are disallowed, e.g. a page destroyed in a GC, no GC poll
  // runs, so a tracked observer the recording's GC collected is notified when
  // replaying only.
  HeapVector<Member<ContextLifecycleObserver>> observers =
      RecordReplaySnapshot();
  for (ContextLifecycleObserver* observer : observers) {
    // An earlier callback may have removed it.
    if (!observers_.HasObserver(observer)) {
      continue;
    }
    if (!recordreplay::AreEventsDisallowed()) {
      recordreplay::Assert(
          "ContextLifecycleNotifier::NotifyContextDestroyed #1 %d",
          recordreplay::PointerId(observer));
    }
    observer->NotifyContextDestroyed();
  }
  observers_.Clear();
  if (replay_members_) {
    replay_members_->Clear();
  }
}

void ContextLifecycleNotifier::Trace(Visitor* visitor) const {
  visitor->Trace(observers_);
  visitor->Trace(replay_members_);
}

}  // namespace blink
