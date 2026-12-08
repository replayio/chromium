// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"

#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/thread_state.h"
#include "third_party/blink/renderer/platform/heap/thread_state_scopes.h"
#include "v8/include/cppgc/heap-state.h"

namespace blink {

namespace {

constexpr V8PerIsolateData::UserData::Key kKey =
    V8PerIsolateData::UserData::Key::kRecordReplayGCRelease;

// A release made of callbacks, for Track() and its variants.
class ClosureRelease final : public RecordReplayGCRelease::Release {
 public:
  ClosureRelease(base::OnceClosure unlink,
                 base::OnceClosure release,
                 base::OnceClosure keep_alive)
      : unlink_(std::move(unlink)),
        release_(std::move(release)),
        keep_alive_(std::move(keep_alive)) {}

  void Unlink() override { RunClosure(unlink_); }
  void Run() override { RunClosure(release_); }

 private:
  static void RunClosure(base::OnceClosure& closure) {
    if (closure) {
      RunWithoutGC([&] { std::move(closure).Run(); });
    }
  }

  void DropKeepAlive() override { keep_alive_.Reset(); }

  base::OnceClosure unlink_;
  base::OnceClosure release_;
  // When replaying: keeps the object alive until this is deleted.
  base::OnceClosure keep_alive_;
};

}  // namespace

RecordReplayGCRelease::Release::~Release() {
  if (owner_) {
    owner_->releases_.erase(id_);
  }
}

// static
void RecordReplayGCRelease::Release::RunWithoutGC(
    base::FunctionRef<void()> callable) {
  ThreadState::GCForbiddenScope gc_forbidden(ThreadState::Current());
  callable();
}

RecordReplayGCRelease::RecordReplayGCRelease(v8::Isolate* isolate)
    : isolate_(isolate) {}

// static
int RecordReplayGCRelease::TrackRelease(v8::Isolate* isolate,
                                        std::unique_ptr<Release> release) {
  if (!isolate) {
    return 0;
  }
  V8PerIsolateData* data = V8PerIsolateData::From(isolate);
  if (!data) {
    return 0;
  }
  Release* tracked = release.get();
  int id = v8::replayio::TrackReplayGCRelease(isolate, std::move(release),
                                              "RecordReplayGCRelease");
  // V8 deleted the release when it returned no id.
  if (!id) {
    return 0;
  }
  tracked->id_ = id;
  // On both sides, so that both clear V8's releases at the same teardown.
  auto* owner = static_cast<RecordReplayGCRelease*>(data->GetUserData(kKey));
  if (!owner) {
    owner = MakeGarbageCollected<RecordReplayGCRelease>(isolate);
    data->SetUserData(kKey, owner);
  }
  if (recordreplay::IsReplaying()) {
    tracked->owner_ = owner;
    owner->releases_.Set(id, tracked);
  }
  return id;
}

// static
int RecordReplayGCRelease::TrackClosures(v8::Isolate* isolate,
                                         base::OnceClosure unlink,
                                         base::OnceClosure release,
                                         base::OnceClosure keep_alive) {
  return TrackRelease(isolate, std::make_unique<ClosureRelease>(
                                   std::move(unlink), std::move(release),
                                   std::move(keep_alive)));
}

// static
bool RecordReplayGCRelease::OnCollected(int id) {
  if (!id) {
    return false;
  }
  if (v8::Isolate* isolate = v8::Isolate::TryGetCurrent()) {
    v8::replayio::NoteReplayGCReleaseCollected(isolate, id);
  }
  return true;
}

// static
bool RecordReplayGCRelease::Untrack(int id) {
  v8::Isolate* isolate = v8::Isolate::TryGetCurrent();
  if (!id || !isolate) {
    return true;
  }
  v8::replayio::UntrackReplayGCRelease(isolate, id);
  return CanUntrack();
}

// static
bool RecordReplayGCRelease::CanUntrack() {
  // UntrackReplayGCRelease() removes the id only at a point which replays.
  return !recordreplay::AreEventsDisallowed() &&
         !recordreplay::AreEventsPassedThrough() &&
         !recordreplay::HasDivergedFromRecording();
}

// static
void RecordReplayGCRelease::DropKeepAlive(int id) {
  if (!id || !recordreplay::IsReplaying()) {
    return;
  }
  v8::Isolate* isolate = v8::Isolate::TryGetCurrent();
  V8PerIsolateData* data = isolate ? V8PerIsolateData::From(isolate) : nullptr;
  auto* owner =
      data ? static_cast<RecordReplayGCRelease*>(data->GetUserData(kKey))
           : nullptr;
  if (!owner) {
    return;
  }
  auto it = owner->releases_.find(id);
  if (it != owner->releases_.end()) {
    Release* release = it->value;
    owner->releases_.erase(it);
    release->owner_ = nullptr;
    release->DropKeepAlive();
  }
}

// static
void RecordReplayGCRelease::ForcePoll(v8::Isolate* isolate) {
  // Only the releases, not V8's GC poll: that one also clears WeakRefs, which
  // only happens between script jobs, and a task nested in script (e.g. one a
  // paused debugger runs) has to see the releases too.
  if (isolate) {
    v8::replayio::PollReplayGCReleases(isolate);
  }
}

// static
void RecordReplayGCRelease::ForcePoll() {
  if (recordreplay::IsRecordingOrReplaying()) {
    ForcePoll(v8::Isolate::TryGetCurrent());
  }
}

// static
bool RecordReplayGCRelease::InGC() {
  return cppgc::subtle::HeapState::IsInAtomicPause(
      ThreadState::Current()->heap_handle());
}

void RecordReplayGCRelease::WillBeDestroyed() {
  v8::replayio::ClearReplayGCReleases(isolate_);
}

}  // namespace blink
