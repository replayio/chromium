// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_SET_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_SET_H_

#include "base/record_replay.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/heap/collection_support/heap_hash_map.h"
#include "third_party/blink/renderer/platform/heap/collection_support/heap_hash_set.h"
#include "third_party/blink/renderer/platform/heap/collection_support/heap_linked_hash_set.h"
#include "third_party/blink/renderer/platform/heap/collection_support/heap_vector.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/member.h"
#include "third_party/blink/renderer/platform/heap/persistent.h"
#include "third_party/blink/renderer/platform/heap/thread_state.h"
#include "third_party/blink/renderer/platform/wtf/allocator/allocator.h"
#include "third_party/blink/renderer/platform/wtf/functional.h"
#include "v8/include/cppgc/heap-state.h"
#include "v8/include/v8-isolate.h"

namespace blink {

// The values RecordReplayWeakMembers::Retain() keeps for a member, as a list
// of differently typed values.
class RecordReplayRetainedBase
    : public GarbageCollected<RecordReplayRetainedBase> {
 public:
  explicit RecordReplayRetainedBase(RecordReplayRetainedBase* next)
      : next_(next) {}

  virtual void Trace(Visitor* visitor) const { visitor->Trace(next_); }

 private:
  Member<RecordReplayRetainedBase> next_;
};

template <typename U>
class RecordReplayRetained final : public RecordReplayRetainedBase {
 public:
  RecordReplayRetained(U* value, RecordReplayRetainedBase* next)
      : RecordReplayRetainedBase(next), value_(value) {}

  void Trace(Visitor* visitor) const override {
    visitor->Trace(value_);
    RecordReplayRetainedBase::Trace(visitor);
  }

 private:
  Member<U> value_;
};

// Keeps the members of an owner's weak collection, while recording or
// replaying, from leaving it whenever a GC collects them, as the GC runs at
// different points on each side.
//
// - A pinned member stays until it is forgotten.
// - A tracked member is collected when recording, and kept alive when
//   replaying until the GC poll after the recording's GC collected it (see
//   RecordReplayGCRelease). That poll hands it to TakeReleased(), and the owner
//   removes it from its collection.
template <typename T>
class RecordReplayWeakMembers final
    : public GarbageCollected<RecordReplayWeakMembers<T>> {
 public:
  void Pin(T* value) { strong_.insert(value); }

  // Lets the GC collect the member, or pins it where the release can't be
  // tracked.
  void Track(v8::Isolate* isolate, T* value) {
    Forget(value);
    auto* token = RecordReplayGCReleaseToken::Track(
        isolate, value,
        BindOnce(&RecordReplayWeakMembers::Release, WrapWeakPersistent(this),
                 WrapWeakPersistent(value)));
    if (token) {
      tokens_.Set(value, token);
    } else {
      strong_.insert(value);
    }
  }

  // Whether the member is tracked or pinned.
  bool Contains(T* value) const {
    return tokens_.Contains(value) || strong_.Contains(value);
  }

  // Keeps `values` alive for as long as the member is, on each side.
  template <typename... Ts>
  void Retain(T* value, Ts*... values) {
    DCHECK(!retained_.Contains(value));
    RecordReplayRetainedBase* retained = nullptr;
    ((retained = MakeGarbageCollected<RecordReplayRetained<Ts>>(values,
                                                                retained)),
     ...);
    retained_.Set(value, retained);
  }

  // For a member which left the owner's collection.
  void Forget(T* value) {
    strong_.erase(value);
    released_.erase(value);
    retained_.erase(value);
    auto it = tokens_.find(value);
    if (it != tokens_.end()) {
      it->value->Untrack();
      tokens_.erase(it);
    }
  }

  // Leaves the releases to run as usual, as some of these members are
  // collected when recording but not when replaying, and untracking a release
  // changes the GC polls on one side only.
  void Clear() {
    tokens_.clear();
    strong_.clear();
    released_.clear();
    retained_.clear();
  }

  // Runs the releases of the members the recording's GC collected, and
  // returns those the owner's collection still has. That is none when
  // recording, where the GC already dropped them.
  HeapHashSet<WeakMember<T>> TakeReleased() {
    RecordReplayGCRelease::ForcePoll(v8::Isolate::TryGetCurrent());
    return TakePolled();
  }

  // Like TakeReleased(), for an owner which just took those of its other
  // members, whose poll ran these releases too.
  HeapHashSet<WeakMember<T>> TakePolled() { return std::move(released_); }

  void Trace(Visitor* visitor) const {
    visitor->Trace(tokens_);
    visitor->Trace(strong_);
    visitor->Trace(released_);
    visitor->Trace(retained_);
  }

 private:
  // The release gets the member weakly: null when recording, and alive when
  // replaying.
  static void Release(RecordReplayWeakMembers* members,
                      T* value,
                      RecordReplayGCReleaseToken* token) {
    if (!members || !value) {
      return;
    }
    // Skips the release of a registration which was cleared, as the member
    // may have been added again since.
    auto it = members->tokens_.find(value);
    if (it == members->tokens_.end() || it->value != token) {
      return;
    }
    members->tokens_.erase(it);
    members->released_.insert(value);
  }

  // Each entry dies with its member, and its token reports the collection.
  HeapHashMap<WeakMember<T>, Member<RecordReplayGCReleaseToken>> tokens_;
  HeapHashSet<Member<T>> strong_;
  HeapHashSet<WeakMember<T>> released_;
  // Each entry dies with its member.
  HeapHashMap<WeakMember<T>, Member<RecordReplayRetainedBase>> retained_;
};

// A weak set, HeapLinkedHashSet<WeakMember<T>> unless `Set` says otherwise,
// whose members, while recording or replaying, leave it at the first
// RecordReplayForEach() or RecordReplayDropReleased() after the recording's GC
// collected them, instead of whenever a GC does (see RecordReplayWeakMembers).
// Without recording it is a plain weak set.
//
// Code which reads the members while recording or replaying drops the released
// ones first, or the replay also finds members the recording's GC collected.
// RecordReplayForEach() visits them in the set's order, which is the same on
// both sides only for a linked set, as a GC clears the slots of what it
// collects while the replay erases them.
template <typename T, typename Set = HeapLinkedHashSet<WeakMember<T>>>
class RecordReplayWeakSet {
  DISALLOW_NEW();

 public:
  using iterator = typename Set::iterator;
  using const_iterator = typename Set::const_iterator;

  // Returns whether the member is new.
  bool insert(T* value) {
    // A counted set tracks a member once, from its first insert.
    if (!set_.insert(value).is_new_entry) {
      return false;
    }
    if (!recordreplay::IsRecordingOrReplaying("leak-references",
                                              "RecordReplayWeakSet")) {
      return true;
    }
    if (!members_) {
      members_ = MakeGarbageCollected<RecordReplayWeakMembers<T>>();
    }
    // Blink enters each thread's isolate for the thread's lifetime.
    members_->Track(v8::Isolate::TryGetCurrent(), value);
    return true;
  }

  // While recording or replaying, keeps `values` alive for as long as `value`
  // is, for code that holds them weakly and runs only while `value` is alive,
  // such as a callback `value` owns. The replay keeps a member alive until the
  // recording's GC collects it, so without this, the replay's GC could collect
  // values which that code finds alive when recording. The values are
  // collected together with `value`, also when they reference it, so they
  // outlive what upstream gives them only when something else keeps `value`
  // alive after nothing else references them, which includes this set while
  // `value` is pinned because its release can't be tracked.
  template <typename... Ts>
  void RecordReplayRetain(T* value, Ts*... values) {
    if (members_ && value) {
      members_->Retain(value, values...);
    }
  }

  // For a counted set the member leaves it with its last erase.
  void erase(T* value) {
    set_.erase(value);
    Forget(value);
  }

  // For a counted set.
  bool erase(iterator it) {
    if (it == set_.end()) {
      return false;
    }
    T* value = it->key;
    bool erased = set_.erase(it);
    Forget(value);
    return erased;
  }

  void RemoveAll(T* value) {
    set_.RemoveAll(value);
    Forget(value);
  }

  void clear() {
    set_.clear();
    if (members_) {
      members_->Clear();
    }
  }

  // Iterates like a range-based for loop, except while recording or
  // replaying. Both sides then call `callable` for the same members: it runs
  // over a strong copy in the set's order, made before the GC poll which
  // releases the members the recording's GC collected, and calls back for
  // those still in the set at their turn. Members a callback adds are not
  // visited.
  template <typename Callable>
  void RecordReplayForEach(const Callable& callable) {
    if (!members_) {
      for (T* value : set_) {
        callable(value);
      }
      return;
    }
    HeapVector<Member<T>> values;
    for (T* value : set_) {
      values.push_back(value);
    }
    RecordReplayDropReleased(values);
    for (T* value : values) {
      if (set_.Contains(value)) {
        callable(value);
      }
    }
  }

  // For an owner which copies the set itself before calling back. Both sides
  // then keep the same members in the copy. The copy must be made before this
  // runs the GC poll, so that a member the recording's GC collects while
  // copying is released by this poll.
  template <typename Vector>
  void RecordReplayDropReleased(Vector& copy) {
    HeapHashSet<WeakMember<T>> released = TakeReleased();
    if (released.empty()) {
      return;
    }
    EraseIf(copy, [&](const Member<T>& value) {
      return released.Contains(value);
    });
  }

  // For an owner which reads the set without calling back, such as its size.
  // Like the GC's own clearing, this changes the set also through a const
  // reference.
  void RecordReplayDropReleased() const { TakeReleased(); }

  // While replaying, an iteration which doesn't drop the released members
  // first also finds members the recording's GC collected.
  iterator begin() { return set_.begin(); }
  iterator end() { return set_.end(); }
  const_iterator begin() const { return set_.begin(); }
  const_iterator end() const { return set_.end(); }

  // These also count, while replaying, members the recording's GC collected
  // which weren't dropped yet.
  iterator find(T* value) { return set_.find(value); }
  bool Contains(T* value) const { return set_.Contains(value); }
  wtf_size_t size() const { return set_.size(); }
  bool empty() const { return set_.empty(); }
  const auto& Values() const { return set_.Values(); }

  void Trace(Visitor* visitor) const {
    // A set of untraced members is weakened by its owner's custom weak
    // processing.
    if constexpr (requires(const Set& set) { set.Trace(visitor); }) {
      visitor->Trace(set_);
    }
    visitor->Trace(members_);
  }

 private:
  // An owner's custom weak processing removes members the GC collected. Their
  // entries in `members_` go with them, and the GC can't allocate.
  static bool InGC() {
    return cppgc::subtle::HeapState::IsInAtomicPause(
        ThreadState::Current()->heap_handle());
  }

  void Forget(T* value) {
    if (members_ && !InGC() && !set_.Contains(value)) {
      members_->Forget(value);
    }
  }

  HeapHashSet<WeakMember<T>> TakeReleased() const {
    if (!members_ || InGC()) {
      return {};
    }
    HeapHashSet<WeakMember<T>> released = members_->TakeReleased();
    for (T* value : released) {
      if constexpr (requires(Set& set) { set.RemoveAll(value); }) {
        set_.RemoveAll(value);
      } else {
        set_.erase(value);
      }
    }
    return released;
  }

  mutable Set set_;
  Member<RecordReplayWeakMembers<T>> members_;
};

// For an owner whose map holds its values weakly, such as a cache which
// creates a value again when the GC collected the old one. While recording or
// replaying, an entry leaves the map at the first RecordReplayDropReleased()
// after the recording's GC collected its value, instead of whenever a GC does,
// so that both sides create a value again at the same lookups (see
// RecordReplayWeakMembers). Without recording it does nothing.
template <typename T>
class RecordReplayWeakValues {
  DISALLOW_NEW();

 public:
  // For a value the map got, in place of `old_value` if that isn't null.
  void Track(T* value, T* old_value = nullptr) {
    if (!recordreplay::IsRecordingOrReplaying("leak-references",
                                              "RecordReplayWeakValues")) {
      return;
    }
    if (!members_) {
      members_ = MakeGarbageCollected<RecordReplayWeakMembers<T>>();
    }
    if (old_value) {
      members_->Forget(old_value);
    }
    // Blink enters each thread's isolate for the thread's lifetime.
    members_->Track(v8::Isolate::TryGetCurrent(), value);
  }

  // Returns the values the recording's GC collected which the owner still
  // has. That is none when recording, where the GC already cleared them.
  HeapHashSet<WeakMember<T>> TakeReleased() {
    return members_ ? members_->TakeReleased() : HeapHashSet<WeakMember<T>>();
  }

  // Erases the entries of `map` whose values the recording's GC collected,
  // and returns those values for the owner's other weak references to them.
  template <typename Map>
  HeapHashSet<WeakMember<T>> RecordReplayDropReleased(Map& map) {
    HeapHashSet<WeakMember<T>> released = TakeReleased();
    if (!released.empty()) {
      map.erase_if([&](const auto& entry) {
        return released.Contains(entry.value.Get());
      });
    }
    return released;
  }

  void Trace(Visitor* visitor) const { visitor->Trace(members_); }

 private:
  Member<RecordReplayWeakMembers<T>> members_;
};

// For a set an object which isn't garbage collected holds via a Persistent.
template <typename T>
class GCedRecordReplayWeakSet final
    : public GarbageCollected<GCedRecordReplayWeakSet<T>>,
      public RecordReplayWeakSet<T> {};

// Wraps an owner's weak set so that, while recording or replaying, each member
// stays alive for as long as the set has it, instead of leaving it whenever a
// GC collects it.
template <typename Set>
class RecordReplayPinnedSet final {
  DISALLOW_NEW();

 public:
  using T = typename Set::value_type::PointeeType;

  void insert(T* value) {
    set_.insert(value);
    if (recordreplay::IsRecordingOrReplaying("leak-references",
                                             "RecordReplayPinnedSet")) {
      pinned_.insert(value);
    }
  }

  void erase(T* value) {
    set_.erase(value);
    pinned_.erase(value);
  }

  void clear() {
    set_.clear();
    pinned_.clear();
  }

  operator const Set&() const { return set_; }

  auto begin() const { return set_.begin(); }
  auto end() const { return set_.end(); }
  bool Contains(T* value) const { return set_.Contains(value); }
  bool empty() const { return set_.empty(); }

  void Trace(Visitor* visitor) const {
    visitor->Trace(set_);
    visitor->Trace(pinned_);
  }

 private:
  Set set_;
  HeapHashSet<Member<T>> pinned_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_SET_H_
