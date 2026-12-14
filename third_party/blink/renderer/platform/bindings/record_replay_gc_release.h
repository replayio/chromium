// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_

#include <array>
#include <string_view>

#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/ref_counted.h"
#include "base/record_replay.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "third_party/blink/renderer/platform/bindings/v8_per_isolate_data.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/persistent.h"
#include "third_party/blink/renderer/platform/heap/prefinalizer.h"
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
    return TrackPhase(isolate, object, base::OnceClosure(), std::move(release));
  }

  // Like Track(), for something which isn't on Blink's heap, and so is neither
  // kept alive when replaying nor collected by the GC. Whatever destroys it
  // calls OnCollected() instead.
  static int TrackWithoutKeepAlive(v8::Isolate* isolate,
                                   base::OnceClosure release,
                                   const char* label = __builtin_FUNCTION()) {
    return TrackClosures(isolate, base::OnceClosure(), std::move(release),
                         base::OnceClosure(), label);
  }

  // For a successful TrackWithoutKeepAlive() on a worker while recording.
  // The notifier is shared by the worker's cross-thread objects.
  static scoped_refptr<RecordReplayWorkerGCNotifier> GetWorkerNotifier(
      v8::Isolate* isolate);

  // A release with state of its own instead of callbacks, for an owner which
  // tracks many objects. When replaying it keeps its object alive itself, until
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

  // Like Track(), for a release which also removes the object from a weak
  // collection when replaying: `unlink` runs before the poll runs any release,
  // and `release` once it unlinked every collected object.
  template <typename T>
  static int TrackUnlinkAndRelease(v8::Isolate* isolate,
                                   T* object,
                                   base::OnceClosure unlink,
                                   base::OnceClosure release) {
    return TrackPhase(isolate, object, std::move(unlink), std::move(release));
  }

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

  // Drops the release of an object which no longer needs it. Returns false
  // where V8 keeps the id until a GC poll names it, which then has to be noted
  // as OnCollected() does.
  static bool Untrack(int id);

  // Whether Untrack() removes the id. Elsewhere V8 deletes only the release,
  // so neither its unlink nor its release runs.
  static bool CanUntrack();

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
  template <typename T>
  static int TrackPhase(v8::Isolate* isolate,
                        T* object,
                        base::OnceClosure unlink,
                        base::OnceClosure release) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      return 0;
    }
    base::OnceClosure keep_alive;
    if (recordreplay::IsReplaying()) {
      keep_alive = blink::BindOnce([](T*) {}, WrapPersistent(object));
    }
    return TrackClosures(isolate, std::move(unlink), std::move(release),
                         std::move(keep_alive), TypeLabel<T>());
  }

  static int TrackClosures(v8::Isolate* isolate,
                           base::OnceClosure unlink,
                           base::OnceClosure release,
                           base::OnceClosure keep_alive,
                           const char* label);

  const raw_ptr<v8::Isolate> isolate_;
  scoped_refptr<RecordReplayWorkerGCNotifier> worker_notifier_;
};

// Tracks an object whose class has no pre-finalizer or weak callback to call
// OnCollected() from, such as an observer in another class's weak list. Store
// the token as the value of an entry keyed weakly by the object, so it is
// collected together with the object and its pre-finalizer notes that. Its
// release removes the object from that list, so it runs before the poll runs
// any release (see TrackUnlinkAndRelease()), unless TrackRelease() tracked it.
class PLATFORM_EXPORT RecordReplayGCReleaseToken final
    : public GarbageCollected<RecordReplayGCReleaseToken> {
  USING_PRE_FINALIZER(RecordReplayGCReleaseToken, Dispose);

 public:
  // Returns nullptr when the object is left to the GC (see
  // RecordReplayGCRelease::Track()). The release gets the token weakly, so it
  // is null when recording and still alive when replaying.
  using Callback = base::OnceCallback<void(RecordReplayGCReleaseToken*)>;

  template <typename T>
  static RecordReplayGCReleaseToken* Track(v8::Isolate* isolate,
                                           T* object,
                                           Callback release) {
    return TrackPhase(isolate, object, std::move(release), Callback());
  }

  // Like Track(), for a release which does more than remove the object from
  // a list, and so runs once the poll unlinked every collected object.
  template <typename T>
  static RecordReplayGCReleaseToken* TrackRelease(v8::Isolate* isolate,
                                                  T* object,
                                                  Callback release) {
    return TrackPhase(isolate, object, Callback(), std::move(release));
  }

  // Like Track(), with a second callback running as TrackRelease()'s does, if
  // `release` isn't null.
  template <typename T>
  static RecordReplayGCReleaseToken* Track(v8::Isolate* isolate,
                                           T* object,
                                           Callback unlink,
                                           Callback release) {
    return TrackPhase(isolate, object, std::move(unlink), std::move(release));
  }

  // Drops the release, and with it the replay's reference to the object, for
  // an object which no longer needs it. Where events are unavailable V8 keeps
  // the id, which the poll after the token's collection then forgets.
  void Untrack() {
    if (RecordReplayGCRelease::Untrack(release_id_)) {
      release_id_ = 0;
    }
  }

  // See RecordReplayGCRelease::DropKeepAlive().
  void DropKeepAlive() { RecordReplayGCRelease::DropKeepAlive(release_id_); }

  void Dispose() { RecordReplayGCRelease::OnCollected(release_id_); }
  void Trace(Visitor*) const {}

 private:
  template <typename T>
  static RecordReplayGCReleaseToken* TrackPhase(v8::Isolate* isolate,
                                                T* object,
                                                Callback unlink,
                                                Callback release) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      return nullptr;
    }
    auto* token = MakeGarbageCollected<RecordReplayGCReleaseToken>();
    auto bind = [token](Callback callback) {
      return callback ? blink::BindOnce(std::move(callback),
                                        WrapWeakPersistent(token))
                      : base::OnceClosure();
    };
    token->release_id_ = RecordReplayGCRelease::TrackUnlinkAndRelease(
        isolate, object, bind(std::move(unlink)), bind(std::move(release)));
    return token->release_id_ ? token : nullptr;
  }

  int release_id_ = 0;
};

// Releases an object's resources whose teardown other code sees, such as GPU
// resources whose destruction messages the GPU process, at the GC poll instead
// of at the GC which collects the object. `Resources` is movable and its
// destructor frees what it holds, and `Take` moves them out of the object.
//
// The object's pre-finalizer calls OnCollected() before its own teardown. When
// recording, `Take` moves the resources into a holder the release frees at the
// poll, so the teardown finds nothing left to free. When replaying, the release
// takes them from the object, which the replay keeps alive until then.
//
// The isolate's teardown drops releases without running them. A holder still
// waiting then frees its resources there, and an object collected afterwards
// frees them with the object, while the replay frees them in its pre-finalizer.
template <typename T, typename Resources, void (*Take)(T*, Resources&)>
class RecordReplayGCReleasedResources final {
  DISALLOW_NEW();

 public:
  void Track(v8::Isolate* isolate, T* object) {
    if (!recordreplay::IsRecordingOrReplaying()) {
      return;
    }
    DCHECK(!id_);
    auto holder = base::MakeRefCounted<base::RefCountedData<Resources>>();
    id_ = RecordReplayGCRelease::Track(
        isolate, object,
        blink::BindOnce(&RunRelease, holder, WrapWeakPersistent(object)));
    if (id_) {
      holder_ = std::move(holder);
    }
  }

  void OnCollected(T* object) {
    if (RecordReplayGCRelease::OnCollected(id_) &&
        recordreplay::IsRecording()) {
      Take(object, holder_->data);
    }
  }

 private:
  static void RunRelease(scoped_refptr<base::RefCountedData<Resources>> holder,
                         T* object) {
    if (object) {
      Take(object, holder->data);
    }
    Resources released = std::move(holder->data);
  }

  int id_ = 0;
  scoped_refptr<base::RefCountedData<Resources>> holder_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_GC_RELEASE_H_
