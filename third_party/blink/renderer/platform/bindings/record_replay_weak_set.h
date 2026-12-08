// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_SET_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_BINDINGS_RECORD_REPLAY_WEAK_SET_H_

#include <algorithm>
#include <optional>
#include <tuple>
#include <utility>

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
// - A member pinned because its release can't be tracked stays until it is
//   forgotten.
// - A tracked member is collected when recording, and kept alive when
//   replaying until the GC poll after the recording's GC collected it (see
//   RecordReplayGCRelease). That poll hands it to TakeReleased(), and the owner
//   removes it from its collection.
template <typename T>
class RecordReplayWeakMembers final
    : public GarbageCollected<RecordReplayWeakMembers<T>> {
  USING_PRE_FINALIZER(RecordReplayWeakMembers, Dispose);

 public:
  // Lets the GC collect the member, or pins it where the release can't be
  // tracked.
  void Track(v8::Isolate* isolate, T* value) {
    Forget(value);
    count_++;
    if (int id = RecordReplayGCRelease::TrackRelease(
            isolate, std::make_unique<MemberRelease>(this, value))) {
      ids_.insert(value, id);
    } else {
      strong_.insert(value, ++last_pin_);
    }
  }

  // Whether the member is tracked or pinned.
  bool Contains(T* value) const {
    return ids_.Contains(value) || strong_.Contains(value);
  }

  // Whether any member is tracked or pinned on either side. Unlike the owner's
  // collection, this is the same on both: it changes only where the owner adds
  // or forgets a member and at GC polls.
  bool HasMembers() const { return count_; }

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
    released_.erase(value);
    retained_.erase(value);
    auto pinned = strong_.find(value);
    if (pinned != strong_.end()) {
      strong_.erase(pinned);
      count_--;
    }
    auto it = ids_.find(value);
    if (it != ids_.end()) {
      int id = it->value;
      ids_.erase(it);
      if (RecordReplayGCRelease::CanUntrack()) {
        RecordReplayGCRelease::Untrack(id);
        count_--;
      } else {
        // Untracking here would delete the release, whose unlink then
        // wouldn't count the member out. The release stays instead, as with
        // Clear(), and the next poll runs its unlink on both sides.
        RecordReplayGCRelease::OnCollected(id);
        RecordReplayGCRelease::DropKeepAlive(id);
      }
    }
  }

  // Leaves the releases to run as usual, as some of these members are
  // collected when recording but not when replaying, and untracking a release
  // changes the GC polls on one side only. Their releases then do nothing, so
  // the replay no longer keeps the members alive for them, and the next poll
  // deletes them.
  void Clear() {
    generation_++;
    if (recordreplay::IsRecording()) {
      for (const auto& entry : ids_) {
        RecordReplayGCRelease::OnCollected(entry.value);
      }
    } else if (recordreplay::IsReplaying()) {
      for (const auto& entry : ids_) {
        RecordReplayGCRelease::DropKeepAlive(entry.value);
      }
    }
    ids_.clear();
    strong_.clear();
    released_.clear();
    retained_.clear();
    count_ = 0;
    on_released_pending_ = false;
  }

  // Runs the releases of the members the recording's GC collected, and
  // returns those the owner's collection still has. That is none when
  // recording, where the GC already dropped them. Without members there is
  // nothing to release, and the poll is left to the next reader.
  HeapHashSet<WeakMember<T>> TakeReleased() {
    if (count_) {
      RecordReplayGCRelease::ForcePoll(v8::Isolate::TryGetCurrent());
    }
    return TakePolled();
  }

  bool HasOnReleased() const { return !!on_released_; }
  // Only members tracked afterwards run it.
  void SetOnReleased(base::RepeatingClosure on_released) {
    DCHECK(ids_.empty());
    on_released_ = std::move(on_released);
  }

  // Like TakeReleased(), for an owner which just took those of its other
  // members, whose poll ran these releases too.
  HeapHashSet<WeakMember<T>> TakePolled() { return std::move(released_); }

  // Puts `copy` in the order its members were tracked, which both sides share,
  // by their release ids, which V8 hands out in that order. A member pinned
  // where its release couldn't be tracked has none, and goes in front in the
  // order it was pinned instead. A member a poll released has neither and
  // goes first, for the owner to drop.
  template <typename Copy>
  void SortByInsertion(Copy& copy) const {
    if (copy.size() < 2) {
      return;
    }
    // Inline, as this runs for each loop over a set while recording, and the
    // sets are usually small.
    Vector<OrderEntry, 16> order;
    order.reserve(copy.size());
    bool sorted = true;
    for (wtf_size_t i = 0; i < copy.size(); i++) {
      OrderEntry entry{0, 0, i};
      auto it = ids_.find(copy[i]);
      if (it != ids_.end()) {
        entry.release_id = it->value;
      } else if (auto pinned = strong_.find(copy[i]); pinned != strong_.end()) {
        entry.pin = pinned->value;
      }
      sorted = sorted && (order.empty() || order.back() < entry);
      order.push_back(entry);
    }
    if (sorted) {
      return;
    }
    std::sort(order.begin(), order.end());
    // Place k takes the member at order[k].index. This follows each cycle of
    // that permutation, marking the places it fills.
    for (wtf_size_t i = 0; i < order.size(); i++) {
      T* first = copy[i];
      wtf_size_t place = i;
      while (order[place].index != i) {
        wtf_size_t from = order[place].index;
        copy[place] = copy[from];
        order[place].index = place;
        place = from;
      }
      copy[place] = first;
      order[place].index = place;
    }
  }

  void Trace(Visitor* visitor) const {
    visitor->template RegisterWeakCallbackMethod<
        RecordReplayWeakMembers,
        &RecordReplayWeakMembers::ProcessCustomWeakness>(this);
    visitor->Trace(strong_);
    visitor->Trace(released_);
    visitor->Trace(retained_);
  }

 private:
  struct OrderEntry {
    int release_id;
    int pin;
    wtf_size_t index;

    bool operator<(const OrderEntry& other) const {
      return std::tie(release_id, pin, index) <
             std::tie(other.release_id, other.pin, other.index);
    }
  };

  class MemberRelease final : public RecordReplayGCRelease::Release {
   public:
    MemberRelease(RecordReplayWeakMembers* members, T* value)
        : members_(members),
          kept_(recordreplay::IsReplaying() ? value : nullptr),
          generation_(members->generation_),
          has_on_released_(!!members->on_released_) {}

    void Unlink() override {
      RunWithoutGC([&] {
        RecordReplayWeakMembers::Unlink(members_.Get(), kept_.Get(), id(),
                                        generation_);
      });
    }

    void Run() override {
      if (has_on_released_) {
        RunWithoutGC([&] { RunOnReleased(members_.Get(), generation_); });
      }
    }

   private:
    void DropKeepAlive() override { kept_.Clear(); }

    // The recording's GC can collect the owner together with the member,
    // while the replay keeps it alive through that, so this only changes what
    // the owner's own reads of its members find.
    WeakPersistent<RecordReplayWeakMembers> members_;
    // Null when recording, where the GC collected the member.
    Persistent<T> kept_;
    int generation_;
    bool has_on_released_;
  };

  static void Unlink(RecordReplayWeakMembers* members,
                     T* value,
                     int id,
                     int generation) {
    // Skips the release of a registration which was cleared, as the member
    // may have been added again since.
    if (!members || generation != members->generation_) {
      return;
    }
    members->count_--;
    if (value) {
      auto it = members->ids_.find(value);
      if (it != members->ids_.end() && it->value == id) {
        members->ids_.erase(it);
        members->released_.insert(value);
      }
    }
    // Also when recording, where the GC already dropped the member.
    members->on_released_pending_ = true;
  }

  // Runs the owner's callback once per poll which releases its members, after
  // the poll unlinked every collected object, so that it finds the owner's
  // other collections the same on both sides.
  static void RunOnReleased(RecordReplayWeakMembers* members, int generation) {
    // Only the owner keeps `members` alive, and nothing keeps the owner alive
    // for this release.
    RecordReplayWeakMembers* alive =
        RecordReplayGCRelease::RecordedAliveIfKept(members);
    if (!alive) {
      if (members) {
        members->on_released_pending_ = false;
      }
      return;
    }
    if (generation != alive->generation_ || !alive->on_released_pending_) {
      return;
    }
    alive->on_released_pending_ = false;
    alive->on_released_.Run();
  }

  // Notes the members the GC collected, whose releases then run at the next
  // GC poll.
  void ProcessCustomWeakness(const LivenessBroker& info) {
    ids_.erase_if([&](const auto& entry) {
      if (info.IsHeapObjectAlive(entry.key)) {
        return false;
      }
      RecordReplayGCRelease::OnCollected(entry.value);
      return true;
    });
  }

  // The members' releases do nothing once the GC collected this, which lets
  // the next poll delete them.
  void Dispose() {
    for (const auto& entry : ids_) {
      RecordReplayGCRelease::OnCollected(entry.value);
    }
  }

  // The release ids of the tracked members. The GC doesn't clear the keys, so
  // that ProcessCustomWeakness() finds those it collected.
  HashMap<UntracedMember<T>, int> ids_;
  // The pinned members, by the order they were pinned in, which both sides
  // share.
  HeapHashMap<Member<T>, int> strong_;
  int last_pin_ = 0;
  HeapHashSet<WeakMember<T>> released_;
  // Each entry dies with its member.
  HeapHashMap<WeakMember<T>, Member<RecordReplayRetainedBase>> retained_;
  base::RepeatingClosure on_released_;
  // The members tracked or pinned, less those forgotten or released since.
  wtf_size_t count_ = 0;
  // Whether this poll unlinked a member, for RunOnReleased().
  bool on_released_pending_ = false;
  // Counts the calls to Clear(), whose releases then do nothing.
  int generation_ = 0;
};

// A weak set, HeapHashSet<WeakMember<T>> unless `Set` says otherwise, whose
// members, while recording or replaying, leave it at the first
// RecordReplayLive() or RecordReplayDropReleased() after the recording's GC
// collected them, instead of whenever a GC does (see RecordReplayWeakMembers).
// Without recording it is a plain weak set.
//
// Code which reads the members while recording or replaying drops the released
// ones first, or the replay also finds members the recording's GC collected.
// RecordReplayLive() visits them in the set's order for a linked set. Any
// other set's order can differ between the sides, as a GC leaves empty slots
// for what it collects while the replay erases them at the GC poll, which can
// also shrink the table. Its copies go by the order in which the members were
// inserted instead (see RecordReplayDropReleased()).
template <typename T, typename Set = HeapHashSet<WeakMember<T>>>
class RecordReplayWeakSet {
  DISALLOW_NEW();

 public:
  using iterator = typename Set::iterator;
  using const_iterator = typename Set::const_iterator;

  RecordReplayWeakSet() = default;
  // The releases of the members refer to `members_`, not to the set, so they
  // move along with it.
  RecordReplayWeakSet(RecordReplayWeakSet&& other)
      : set_(std::move(other.set_)), members_(std::move(other.members_)) {
    other.set_.clear();
    other.members_ = nullptr;
  }

  // Returns the set's AddResult. Tracking the member can start a GC, which can
  // move the set's table, so only its is_new_entry stays valid.
  auto insert(T* value) {
    auto result = set_.insert(value);
    // A counted set tracks a member once, from its first insert.
    if (!result.is_new_entry ||
        !recordreplay::IsRecordingOrReplaying("leak-references",
                                              "RecordReplayWeakSet")) {
      return result;
    }
    if (!members_) {
      members_ = MakeGarbageCollected<RecordReplayWeakMembers<T>>();
    }
    // Blink enters each thread's isolate for the thread's lifetime.
    members_->Track(v8::Isolate::TryGetCurrent(), value);
    return result;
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

  // While recording or replaying, runs the callback `make_on_released` returns
  // once at each GC poll which releases members the recording's GC collected,
  // after the poll unlinked every collected object. This is for an owner which
  // does something when the GC collects a member, such as from the member's
  // pre-finalizer, which then has to happen at that poll instead. It doesn't
  // run where the recording's GC collected the owner together with the member.
  // Call it before the first insert.
  template <typename MakeOnReleased>
  void RecordReplayOnReleased(MakeOnReleased make_on_released) {
    if (!members_) {
      if (!recordreplay::IsRecordingOrReplaying("leak-references",
                                                "RecordReplayWeakSet")) {
        return;
      }
      members_ = MakeGarbageCollected<RecordReplayWeakMembers<T>>();
    }
    if (!members_->HasOnReleased()) {
      members_->SetOnReleased(make_on_released());
    }
  }

  // For a counted set the member leaves it with its last erase. Returns what
  // the set's erase() does.
  auto erase(T* value) {
    if constexpr (std::is_void_v<decltype(set_.erase(value))>) {
      set_.erase(value);
      Forget(value);
    } else {
      auto erased = set_.erase(value);
      Forget(value);
      return erased;
    }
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

  // A range for a loop over the members, in place of the set itself (see
  // RecordReplayLive()).
  class LiveRange {
    STACK_ALLOCATED();

   public:
    // A member as the loop gets it, which converts to the member and has what
    // the set's own elements offer.
    class Value {
      STACK_ALLOCATED();

     public:
      explicit Value(T* value) : key(value) {}
      T* Get() const { return key; }
      T* operator->() const { return key; }
      T& operator*() const { return *key; }
      operator T*() const { return key; }

      // For a loop over a counted set, which reads its entries' keys.
      T* key;
    };

    class Iterator {
      STACK_ALLOCATED();

     public:
      Iterator(const LiveRange& range,
               std::optional<const_iterator> it,
               wtf_size_t index)
          : range_(range), it_(it), index_(index) {
        SkipLeft();
      }

      // A reference, so that loops which take the set's elements by
      // reference keep working. It lasts until the next increment.
      Value& operator*() const {
        value_ = Value(range_.copied_ ? range_.copy_[index_].Get()
                                      : LiveRange::Get(**it_));
        return value_;
      }

      Iterator& operator++() {
        if (range_.copied_) {
          ++index_;
          SkipLeft();
        } else {
          ++*it_;
        }
        return *this;
      }

      bool operator==(const Iterator& other) const {
        return range_.copied_ ? index_ == other.index_ : *it_ == *other.it_;
      }

     private:
      // Skips the members of the copy which left the set since.
      void SkipLeft() {
        while (range_.copied_ && index_ < range_.copy_.size() &&
               !range_.set_.Contains(range_.copy_[index_].Get())) {
          ++index_;
        }
      }

      const LiveRange& range_;
      // None over the copy, as an iterator of a weak set keeps its backing
      // strong while it lives, which would keep members alive that the loop
      // adds and drops.
      std::optional<const_iterator> it_;
      wtf_size_t index_;
      mutable Value value_{nullptr};
    };

    explicit LiveRange(const RecordReplayWeakSet& set)
        : set_(set.set_), copied_(set.RecordReplayHasMembers()) {
      if (copied_) {
        copy_.reserve(set_.size());
        for (const auto& element : set_) {
          copy_.push_back(Get(element));
        }
        set.RecordReplayDropReleased(copy_);
      }
    }

    Iterator begin() const {
      if (copied_) {
        return Iterator(*this, std::nullopt, 0);
      }
      return Iterator(*this, set_.begin(), 0);
    }
    Iterator end() const {
      if (copied_) {
        return Iterator(*this, std::nullopt, copy_.size());
      }
      return Iterator(*this, set_.end(), 0);
    }

   private:
    // A counted set iterates over its entries.
    static T* Get(const auto& element) {
      if constexpr (requires { element.key; }) {
        return element.key.Get();
      } else {
        return element.Get();
      }
    }

    const Set& set_;
    const bool copied_;
    HeapVector<Member<T>> copy_;
  };

  // For a loop over the members, as `for (T* value : set.RecordReplayLive())`,
  // which is a loop over the set except while recording or replaying. Both
  // sides then visit the same members in the same order: the loop runs over a
  // strong copy, made before the GC poll which releases the members the
  // recording's GC collected and ordered as RecordReplayDropReleased() orders
  // it, and skips those which left the set by their turn. Members the loop
  // adds are not visited. Over a counted set, the loop reads `entry.key` as it
  // does over the set. Call it in the loop's header, so the copy lives as long
  // as the loop.
  LiveRange RecordReplayLive() const { return LiveRange(*this); }

  // Like a loop over RecordReplayLive().
  template <typename Callable>
  void RecordReplayForEach(const Callable& callable) {
    for (T* value : RecordReplayLive()) {
      callable(value);
    }
  }

  // For an owner which copies the set itself before calling back. Both sides
  // then keep the same members in the copy. The copy must be made before this
  // runs the GC poll, so that a member the recording's GC collects while
  // copying is released by this poll. While recording or replaying, a copy of
  // a set which isn't linked is also put in the order the members were
  // inserted, which both sides share.
  template <typename Vector>
  void RecordReplayDropReleased(Vector& copy) const {
    if constexpr (!kIsLinked) {
      if (members_) {
        members_->SortByInsertion(copy);
      }
    }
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
  template <typename... Sets>
  friend void RecordReplayDropAllReleased(const Sets&... sets);

  template <typename V, typename Traits, typename Allocator>
  static std::true_type IsLinked(const LinkedHashSet<V, Traits, Allocator>*);
  static std::false_type IsLinked(const void*);
  static constexpr bool kIsLinked =
      decltype(IsLinked(static_cast<Set*>(nullptr)))::value;

  // An owner's custom weak processing removes members the GC collected. Their
  // entries in `members_` go with them, and the GC can't allocate.
  void Forget(T* value) {
    if (members_ && !RecordReplayGCRelease::InGC() && !set_.Contains(value)) {
      members_->Forget(value);
    }
  }

  // Whether the set has members while recording or replaying. Both sides find
  // the same: a set without them drops those a poll already released, which
  // leaves it empty on both.
  bool RecordReplayHasMembers() const {
    if (!members_) {
      return false;
    }
    if (members_->HasMembers()) {
      return true;
    }
    TakeReleased();
    DCHECK(set_.empty());
    return false;
  }

  HeapHashSet<WeakMember<T>> TakeReleased() const {
    if (!members_ || RecordReplayGCRelease::InGC()) {
      return {};
    }
    HeapHashSet<WeakMember<T>> released = members_->TakeReleased();
    EraseReleased(released);
    return released;
  }

  HeapHashSet<WeakMember<T>> TakePolled() const {
    return members_ ? members_->TakePolled() : HeapHashSet<WeakMember<T>>();
  }

  void EraseReleased(const HeapHashSet<WeakMember<T>>& released) const {
    for (T* value : released) {
      // A counted set, whose RemoveAll() takes a member. A plain set's takes
      // a collection.
      if constexpr (requires(const Set& set) { set.count(value); }) {
        set_.RemoveAll(value);
      } else {
        set_.erase(value);
      }
    }
  }

  mutable Set set_;
  Member<RecordReplayWeakMembers<T>> members_;
};

// For an owner which reads several of its sets together, such as to find
// whether any has members: one GC poll releases the members of all of them.
// It takes the released members of every set before erasing any, as an erase
// can allocate, and so collect members the poll then didn't release.
template <typename... Sets>
void RecordReplayDropAllReleased(const Sets&... sets) {
  if (!(sets.members_ || ...) || RecordReplayGCRelease::InGC()) {
    return;
  }
  if (((sets.members_ && sets.members_->HasMembers()) || ...)) {
    RecordReplayGCRelease::ForcePoll(v8::Isolate::TryGetCurrent());
  }
  auto released = std::make_tuple(sets.TakePolled()...);
  [&]<size_t... I>(std::index_sequence<I...>) {
    (sets.EraseReleased(std::get<I>(released)), ...);
  }(std::index_sequence_for<Sets...>());
}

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
template <typename T, typename Set = HeapHashSet<WeakMember<T>>>
class GCedRecordReplayWeakSet final
    : public GarbageCollected<GCedRecordReplayWeakSet<T, Set>>,
      public RecordReplayWeakSet<T, Set> {
 public:
  GCedRecordReplayWeakSet() = default;
  // Takes the members and their releases from `other`, which is left empty.
  explicit GCedRecordReplayWeakSet(RecordReplayWeakSet<T, Set>&& other)
      : RecordReplayWeakSet<T, Set>(std::move(other)) {}
};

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
