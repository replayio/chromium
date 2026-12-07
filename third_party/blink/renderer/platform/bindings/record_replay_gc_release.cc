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

class Release final : public v8::replayio::ReplayGCRelease {
 public:
  Release(base::OnceClosure unlink,
          base::OnceClosure release,
          base::OnceClosure keep_alive)
      : unlink_(std::move(unlink)),
        release_(std::move(release)),
        keep_alive_(std::move(keep_alive)) {}

  ~Release() override {
    if (owner_) {
      owner_->keep_alives().erase(id_);
    }
  }

  // Lets RecordReplayGCRelease::DropKeepAlive() find the keep-alive.
  void Register(RecordReplayGCRelease* owner, int id) {
    if (keep_alive_) {
      owner_ = owner;
      id_ = id;
      owner->keep_alives().Set(id, &keep_alive_);
    }
  }

  void Unlink() override { RunWithoutGC(std::move(unlink_)); }
  void Run() override { RunWithoutGC(std::move(release_)); }

 private:
  // Releases can allocate on Blink's heap, which must not start a GC. They
  // don't allocate on V8's.
  static void RunWithoutGC(base::OnceClosure closure) {
    if (closure) {
      ThreadState::GCForbiddenScope gc_forbidden(ThreadState::Current());
      std::move(closure).Run();
    }
  }

  base::OnceClosure unlink_;
  base::OnceClosure release_;
  // When replaying: keeps the object alive until this is deleted.
  base::OnceClosure keep_alive_;
  WeakPersistent<RecordReplayGCRelease> owner_;
  int id_ = 0;
};

}  // namespace

RecordReplayGCRelease::RecordReplayGCRelease(v8::Isolate* isolate)
    : isolate_(isolate) {}

// static
int RecordReplayGCRelease::TrackRelease(v8::Isolate* isolate,
                                        base::OnceClosure unlink,
                                        base::OnceClosure release,
                                        base::OnceClosure keep_alive) {
  if (!isolate) {
    return 0;
  }
  V8PerIsolateData* data = V8PerIsolateData::From(isolate);
  if (!data) {
    return 0;
  }
  auto owned = std::make_unique<Release>(std::move(unlink), std::move(release),
                                         std::move(keep_alive));
  Release* tracked = owned.get();
  int id = v8::replayio::TrackReplayGCRelease(isolate, std::move(owned),
                                              "RecordReplayGCRelease");
  // V8 deleted the release when it returned no id.
  if (!id) {
    return 0;
  }
  auto* owner = static_cast<RecordReplayGCRelease*>(data->GetUserData(kKey));
  if (!owner) {
    owner = MakeGarbageCollected<RecordReplayGCRelease>(isolate);
    data->SetUserData(kKey, owner);
  }
  tracked->Register(owner, id);
  return id;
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
void RecordReplayGCRelease::Untrack(int id) {
  if (v8::Isolate* isolate = v8::Isolate::TryGetCurrent()) {
    v8::replayio::UntrackReplayGCRelease(isolate, id);
  }
}

// static
void RecordReplayGCRelease::DropKeepAlive(int id) {
  v8::Isolate* isolate = v8::Isolate::TryGetCurrent();
  V8PerIsolateData* data = isolate ? V8PerIsolateData::From(isolate) : nullptr;
  auto* owner =
      data ? static_cast<RecordReplayGCRelease*>(data->GetUserData(kKey))
           : nullptr;
  if (!id || !owner) {
    return;
  }
  auto it = owner->keep_alives_.find(id);
  if (it != owner->keep_alives_.end()) {
    base::OnceClosure* keep_alive = it->value;
    owner->keep_alives_.erase(it);
    keep_alive->Reset();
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
