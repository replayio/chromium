// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_

#include <array>
#include <memory>
#include <string_view>
#include <utility>

#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"
#include "base/record_replay.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "third_party/blink/renderer/platform/bindings/v8_per_isolate_data.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/member.h"
#include "third_party/blink/renderer/platform/heap/persistent.h"
#include "third_party/blink/renderer/platform/heap/prefinalizer.h"
#include "third_party/blink/renderer/platform/heap/visitor.h"
#include "third_party/blink/renderer/platform/platform_export.h"
#include "third_party/blink/renderer/platform/wtf/functional.h"
#include "third_party/blink/renderer/platform/wtf/thread_safe_ref_counted.h"
#include "v8/include/replayio.h"
#include "v8/include/v8-isolate.h"

namespace blink {

// A worker can pass a reference to another thread. Its last holder can
// report collection there until the worker disconnects at isolate teardown.
class PLATFORM_EXPORT RecordReplayWorkerGCNotifier final
    : public ThreadSafeRefCounted<RecordReplayWorkerGCNotifier> {
 public:
  void OnCollected(int id);

 private:
  friend class RecordReplayGCRelease;
  explicit RecordReplayWorkerGCNotifier(v8::Isolate* isolate)
      : isolate_(isolate) {}
  void Disconnect();

  // Disconnect waits for any in-flight notification before V8 clears
  // the releases. Only the recording sends notifications.
  base::Lock lock_;
  raw_ptr<v8::Isolate> isolate_ GUARDED_BY(lock_);
};

// Runs what the GC does when it collects an object at a point which replays,
// when recording or replaying.
//
// Finalizers and weak callbacks run at whichever GC collects an object, and a
// replay's collections don't happen at the recording's points. An object whose
// collection has effects other code sees can use this instead, as
// FinalizationRegistries do (see v8/src/replay/finalization-registry.h):
//
// - Where the object is made, Track() keeps the release, a callback doing what
//   collecting the object would. It must not keep the object alive, but can
//   hold it weakly.
// - When the GC collects the object, its pre-finalizer or weak callback calls
//   OnCollected(), which only notes the collection when recording.
// - At the isolate's next GC poll, the release runs on both sides for every
//   object the recording's GC collected. The replay keeps each object alive
//   until then, so a release which holds the object weakly finds it collected
//   when recording and alive when replaying.
//
// The GC poll runs at microtask checkpoints which had work to do. Code which
// reads state the GC changes can call ForcePoll() first, which runs the
// releases at once, also inside script.
//
// A poll unlinks every collected object before it runs any release (see
// v8::replayio::ReplayGCRelease), so releases find the same weak collections
// on both sides. No GC runs during either, as one would leave what it
// collects in the collections when replaying but not when recording.
//
// V8 keeps the releases (v8::replayio::ReplayGCRelease). This only adapts
// them to Blink's callbacks and drops them when the isolate's per-isolate data
// is destroyed.
class PLATFORM_EXPORT RecordReplayGCRelease final
    : public V8PerIsolateData::UserData {
 public:
  // Returns the id to pass to OnCollected(), or 0 when the object is left to
  // the GC: when not recording or replaying, or at a point which does not
  // replay.
  template <typename T>
  static int Track(v8::Isolate* isolate,
                   T* object,
                   base::OnceClosure release) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      return 0;
    }
    base::OnceClosure keep_alive;
    if (recordreplay::IsReplaying()) {
      keep_alive = blink::BindOnce([](T*) {}, WrapPersistent(object));
    }
    return TrackClosures(isolate, std::move(release), std::move(keep_alive),
                         TypeLabel<T>());
  }

  // Like Track(), for something which isn't on Blink's heap, and so is neither
  // kept alive when replaying nor collected by the GC. Whatever destroys it
  // calls OnCollected() instead.
  static int TrackWithoutKeepAlive(v8::Isolate* isolate,
                                   base::OnceClosure release,
                                   const char* label = __builtin_FUNCTION()) {
    return TrackClosures(isolate, std::move(release), base::OnceClosure(),
                         label);
  }

  // For a successful TrackWithoutKeepAlive() on a worker while recording.
  // The notifier is shared by the worker's cross-thread objects.
  static scoped_refptr<RecordReplayWorkerGCNotifier> GetWorkerNotifier(
      v8::Isolate* isolate);

  // A release with state of its own instead of callbacks, which takes less
  // memory per object. When replaying it keeps its object alive itself, until
  // DropKeepAlive() or its deletion.
  class PLATFORM_EXPORT Release : public v8::replayio::ReplayGCRelease {
   public:
    int id() const { return id_; }

   protected:
    // Releases can allocate on Blink's heap, which must not start a GC. They
    // don't allocate on V8's.
    static void RunWithoutGC(base::FunctionRef<void()> callable);

   private:
    friend class RecordReplayGCRelease;

    // See RecordReplayGCRelease::DropKeepAlive().
    void DropKeepAlive() override = 0;

    int id_ = 0;
  };

  // Keep the type in one space-separated assert field. Extract it at
  // compile time so tracking never formats or allocates a string.
  template <typename T>
  static const char* TypeLabel() {
    static constexpr std::string_view signature = __PRETTY_FUNCTION__;
    static constexpr auto label = [] {
      constexpr std::string_view prefix = "[T = ";
      static_assert(signature.contains(prefix) && signature.ends_with(']'));
      constexpr size_t start = signature.find(prefix) + prefix.size();
      constexpr auto name =
          signature.substr(start, signature.size() - start - 1);
      std::array<char, name.size() + 1> result{};
      for (size_t i = 0; i < name.size(); ++i) {
        result[i] = name[i] == ' ' ? '_' : name[i];
      }
      return result;
    }();
    return label.data();
  }

  // Like Track(), for a Release.
  static int TrackRelease(v8::Isolate* isolate,
                          std::unique_ptr<Release> release,
                          const char* label);

  // For a release which holds an object weakly besides the one it tracks, such
  // as that object's owner. The recording's GC can collect it together with
  // the tracked one, while the replay keeps it alive through that. Returns it
  // where the recording found it alive, and null otherwise.
  template <typename U>
  static U* RecordedAlive(U* object) {
    if (!recordreplay::RecordReplayValue("RecordReplayGCRelease::RecordedAlive",
                                         !!object)) {
      return nullptr;
    }
    CHECK(object);
    return object;
  }

  // Like RecordedAlive(), for an object which nothing keeps alive for the
  // release when replaying, such as one whose context was destroyed. The
  // replay can then have collected it while the recording found it alive.
  // Nothing reaches it any longer, so the release skipping it changes nothing
  // either side sees.
  template <typename U>
  static U* RecordedAliveIfKept(U* object) {
    return recordreplay::RecordReplayValue(
               "RecordReplayGCRelease::RecordedAliveIfKept", !!object)
               ? object
               : nullptr;
  }

  // Returns whether the release runs at the GC poll instead.
  static bool OnCollected(int id);

  // Cancels the release. V8 retires the id at the next poll if the
  // recording cancels it where events are unavailable.
  static void Untrack(int id);

  // A weak collection can count a member out immediately only at a point
  // which replays. Elsewhere it must leave the unlink to the next poll.
  static bool CanUntrackImmediately();

  // Lets the replay's GC collect the object before its release runs, for a
  // release which no longer needs it alive. Unlike Untrack(), this keeps the
  // release, so that both sides have the same releases at each GC poll.
  static void DropKeepAlive(int id);

  static void ForcePoll(v8::Isolate* isolate);
  // Like ForcePoll(), for the current thread's isolate. Cheaper without
  // recording, where it doesn't look the isolate up.
  static void ForcePoll();

  // Whether the GC's atomic pause runs, where an owner's weak processing
  // removes what the GC collected, and nothing can allocate.
  static bool InGC();

  explicit RecordReplayGCRelease(v8::Isolate* isolate);

  // V8PerIsolateData::UserData:
  void WillBeDestroyed() override;

 private:
  static int TrackClosures(v8::Isolate* isolate,
                           base::OnceClosure release,
                           base::OnceClosure keep_alive,
                           const char* label);

  const raw_ptr<v8::Isolate> isolate_;
  scoped_refptr<RecordReplayWorkerGCNotifier> worker_notifier_;
};

// Tracks an object and notes its collection itself, so the object's class needs
// no pre-finalizer or weak callback for it. Held by a traced Member of the
// object it tracks, or of something which refers to that object weakly, or by a
// Persistent off Blink's heap.
//
// RecordReplayWeakPersistent, RecordReplayWeakMember and
// RecordReplayGCReleasedResources build on this.
template <typename T>
class RecordReplayGCWatcher final
    : public GarbageCollected<RecordReplayGCWatcher<T>> {
  USING_PRE_FINALIZER(RecordReplayGCWatcher, Dispose);

 public:
  // What the poll runs for the object. V8 owns it, and it keeps the object
  // alive when replaying. The base class only clears target().
  class Release : public RecordReplayGCRelease::Release {
   public:
    explicit Release(T* target)
        : kept_(recordreplay::IsReplaying() ? target : nullptr) {}
    ~Release() override { Detach(); }

    void Unlink() final {
      if (watcher_) {
        watcher_->target_ = nullptr;
      }
    }
    void Run() override {}

    // Runs when recording, inside the GC which collects the object and before
    // its destructor, and must not allocate on Blink's heap. Only for a watcher
    // its own object holds.
    virtual void OnTargetCollected(T*) {}

   protected:
    // Null when recording, where the GC collected the object.
    T* kept() const { return kept_.Get(); }

    // Makes Untrack() do nothing from here on.
    void Detach() {
      if (watcher_) {
        watcher_->release_ = nullptr;
        watcher_ = nullptr;
      }
    }

   private:
    friend class RecordReplayGCWatcher;

    void DropKeepAlive() final { kept_.Clear(); }

    // Not a WeakPersistent, as the watcher's pre-finalizer clears it.
    UntracedMember<RecordReplayGCWatcher> watcher_;
    Persistent<T> kept_;
  };

  // Returns nullptr when the object is left to the GC (see
  // RecordReplayGCRelease::Track()). Only when recording or replaying.
  static RecordReplayGCWatcher* Track(v8::Isolate* isolate,
                                      T* target,
                                      std::unique_ptr<Release> release) {
    auto* watcher = MakeGarbageCollected<RecordReplayGCWatcher>();
    Release* tracked = release.get();
    tracked->watcher_ = watcher;
    if (!RecordReplayGCRelease::TrackRelease(
            isolate, std::move(release),
            RecordReplayGCRelease::TypeLabel<T>())) {
      return nullptr;
    }
    watcher->target_ = target;
    watcher->release_ = tracked;
    return watcher;
  }

  // The same for a callback, which can be null.
  static RecordReplayGCWatcher* Track(v8::Isolate* isolate,
                                      T* target,
                                      base::OnceClosure release) {
    return Track(isolate, target,
                 std::make_unique<ClosureRelease>(target, std::move(release)));
  }

  // Null once the GC collected the object when recording, and from the poll
  // after that on both sides, before that poll runs any release.
  T* target() const { return target_.Get(); }

  // Drops the release (see RecordReplayGCRelease::Untrack()).
  void Untrack() {
    target_ = nullptr;
    if (release_) {
      int id = release_->id();
      release_->watcher_ = nullptr;
      release_ = nullptr;
      RecordReplayGCRelease::Untrack(id);
    }
  }

  // For the pre-finalizer of an object which holds its own watcher, as the
  // order in which the GC runs the two isn't specified.
  void OnCollected() {
    T* target = target_.Get();
    target_ = nullptr;
    if (!target || !release_) {
      return;
    }
    RecordReplayGCRelease::OnCollected(release_->id());
    if (recordreplay::IsRecording()) {
      release_->OnTargetCollected(target);
    }
  }

  void Trace(Visitor* visitor) const {
    visitor->template RegisterWeakCallbackMethod<
        RecordReplayGCWatcher, &RecordReplayGCWatcher::ProcessCustomWeakness>(
        this);
  }

 private:
  class ClosureRelease final : public Release {
   public:
    ClosureRelease(T* target, base::OnceClosure closure)
        : Release(target), closure_(std::move(closure)) {}
    // Before the closure goes, which can hold the last reference to what holds
    // the watcher. That would untrack this while V8 deletes it.
    ~ClosureRelease() override { this->Detach(); }

    void Run() override {
      if (closure_) {
        this->RunWithoutGC([&] { std::move(closure_).Run(); });
      }
    }

   private:
    base::OnceClosure closure_;
  };

  // The watcher can outlive the object, such as one held by a Persistent.
  void ProcessCustomWeakness(const LivenessBroker& info) {
    if (target_ && !info.IsHeapObjectAlive(target_)) {
      OnCollected();
    }
  }

  // The GC collected the watcher with its object, or with what referred to the
  // object weakly. Nothing would report the object's collection after that, so
  // this does, and the replay stops keeping the object alive.
  void Dispose() {
    OnCollected();
    // The release and this can each go first from here on.
    if (release_) {
      release_->watcher_ = nullptr;
      release_ = nullptr;
    }
  }

  // Untraced, for custom weak processing.
  UntracedMember<T> target_;
  // Null once V8 deleted it.
  raw_ptr<Release> release_ = nullptr;
};

// Releases an object's resources whose teardown other code sees, such as GPU
// resources whose destruction messages the GPU process, at the GC poll instead
// of at the GC which collects the object. `Resources` is movable and its
// destructor frees what it holds, and `Take` moves them out of the object.
//
// When recording, the GC which collects the object has `Take` move the
// resources into the release, so the object's own teardown finds nothing left
// to free. When replaying, the release takes them from the object, which the
// replay keeps alive until then.
//
// The object traces this. If it has a pre-finalizer, that calls OnCollected()
// before its own teardown.
//
// The isolate's teardown drops releases without running them, with the
// resources they took. An object collected afterwards frees its own.
template <typename T, typename Resources, void (*Take)(T*, Resources&)>
class RecordReplayGCReleasedResources final {
  DISALLOW_NEW();

 public:
  // `resources` can already hold what freeing the resources needs alive.
  void Track(v8::Isolate* isolate,
             T* object,
             Resources resources = Resources()) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      return;
    }
    DCHECK(!watcher_);
    watcher_ = RecordReplayGCWatcher<T>::Track(
        isolate, object,
        std::make_unique<Release>(object, std::move(resources)));
  }

  bool IsTracked() const { return !!watcher_; }

  // Leaves the resources to the object, for one which no longer has them.
  void Untrack() {
    if (watcher_) {
      watcher_->Untrack();
      watcher_ = nullptr;
    }
  }

  void OnCollected() {
    if (watcher_) {
      watcher_->OnCollected();
    }
  }

  void Trace(Visitor* visitor) const { visitor->Trace(watcher_); }

 private:
  class Release final : public RecordReplayGCWatcher<T>::Release {
   public:
    Release(T* object, Resources resources)
        : RecordReplayGCWatcher<T>::Release(object),
          resources_(std::move(resources)) {}

    void OnTargetCollected(T* object) override { Take(object, resources_); }

    void Run() override {
      this->RunWithoutGC([&] {
        if (T* object = this->kept()) {
          Take(object, resources_);
        }
        Resources released = std::move(resources_);
      });
    }

   private:
    Resources resources_;
  };

  Member<RecordReplayGCWatcher<T>> watcher_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_
