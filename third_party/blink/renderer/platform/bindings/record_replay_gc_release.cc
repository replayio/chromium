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
                                        std::unique_ptr<Release> release,
                                        const char* label) {
  if (!isolate) {
    return 0;
  }
  V8PerIsolateData* data = V8PerIsolateData::From(isolate);
  if (!data) {
    return 0;
  }
  Release* tracked = release.get();
  int id =
      v8::replayio::TrackReplayGCRelease(isolate, std::move(release), label);
  // V8 deleted the release when it returned no id.
  if (!id) {
    return 0;
  }
  tracked->id_ = id;
  // On both sides, so that both clear V8's releases at the same teardown.
  if (!data->GetUserData(kKey)) {
    data->SetUserData(kKey,
                      MakeGarbageCollected<RecordReplayGCRelease>(isolate));
  }
  return id;
}

// static
int RecordReplayGCRelease::TrackClosures(v8::Isolate* isolate,
                                         base::OnceClosure unlink,
                                         base::OnceClosure release,
                                         base::OnceClosure keep_alive,
                                         const char* label) {
  return TrackRelease(
      isolate,
      std::make_unique<ClosureRelease>(std::move(unlink), std::move(release),
                                       std::move(keep_alive)),
      label);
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
  if (v8::Isolate* isolate = v8::Isolate::TryGetCurrent()) {
    v8::replayio::DropReplayGCReleaseKeepAlive(isolate, id);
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

// static
scoped_refptr<RecordReplayWorkerGCNotifier>
RecordReplayGCRelease::GetWorkerNotifier(v8::Isolate* isolate) {
  auto* data = static_cast<RecordReplayGCRelease*>(
      V8PerIsolateData::From(isolate)->GetUserData(kKey));
  CHECK(data);
  if (!data->worker_notifier_) {
    data->worker_notifier_ =
        base::AdoptRef(new RecordReplayWorkerGCNotifier(isolate));
  }
  return data->worker_notifier_;
}

void RecordReplayWorkerGCNotifier::OnCollected(int id) {
  base::AutoLock locker(lock_);
  if (isolate_) {
    v8::replayio::NoteReplayGCReleaseCollected(isolate_, id);
  }
}

void RecordReplayWorkerGCNotifier::Disconnect() {
  base::AutoLock locker(lock_);
  isolate_ = nullptr;
}

void RecordReplayGCRelease::WillBeDestroyed() {
  if (worker_notifier_) {
    // A contended lock can read the clock only on the recording side.
    recordreplay::AutoPassThroughEvents pass_through;
    worker_notifier_->Disconnect();
  }
  v8::replayio::ClearReplayGCReleases(isolate_);
}

}  // namespace blink
