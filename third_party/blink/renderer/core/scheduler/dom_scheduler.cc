// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/scheduler/dom_scheduler.h"

#include "third_party/blink/public/common/scheduler/task_attribution_id.h"
#include "third_party/blink/renderer/bindings/core/v8/idl_types.h"
#include "third_party/blink/renderer/bindings/core/v8/script_promise.h"
#include "third_party/blink/renderer/bindings/core/v8/script_promise_resolver.h"
#include "third_party/blink/renderer/bindings/core/v8/v8_scheduler_post_task_callback.h"
#include "third_party/blink/renderer/bindings/core/v8/v8_scheduler_post_task_options.h"
#include "third_party/blink/renderer/bindings/core/v8/v8_task_priority.h"
#include "third_party/blink/renderer/core/dom/abort_signal.h"
#include "third_party/blink/renderer/core/execution_context/execution_context.h"
#include "third_party/blink/renderer/core/frame/web_feature.h"
#include "third_party/blink/renderer/core/record_replay/deterministic_retainer.h"
#include "third_party/blink/renderer/core/scheduler/dom_task.h"
#include "third_party/blink/renderer/core/scheduler/dom_task_continuation.h"
#include "third_party/blink/renderer/core/scheduler/dom_task_signal.h"
#include "third_party/blink/renderer/core/scheduler/scheduler_task_context.h"
#include "third_party/blink/renderer/core/scheduler/task_attribution_info_impl.h"
#include "third_party/blink/renderer/core/scheduler/task_attribution_task_state.h"
#include "third_party/blink/renderer/platform/bindings/enumeration_base.h"
#include "third_party/blink/renderer/platform/bindings/exception_code.h"
#include "third_party/blink/renderer/platform/instrumentation/use_counter.h"
#include "third_party/blink/renderer/platform/scheduler/public/frame_or_worker_scheduler.h"
#include "third_party/blink/renderer/platform/scheduler/public/main_thread_scheduler.h"
#include "third_party/blink/renderer/platform/scheduler/public/task_attribution_tracker.h"
#include "third_party/blink/renderer/platform/scheduler/public/thread_scheduler.h"
#include "third_party/blink/renderer/platform/scheduler/public/web_scheduling_priority.h"
#include "third_party/blink/renderer/platform/scheduler/public/web_scheduling_queue_type.h"
#include "third_party/blink/renderer/platform/scheduler/public/web_scheduling_task_queue.h"
#include "third_party/blink/renderer/platform/wtf/std_lib_extras.h"
#include "third_party/blink/renderer/platform/wtf/text/atomic_string.h"

namespace blink {

namespace {
WebSchedulingPriority WebSchedulingPriorityFromEnum(
    V8TaskPriority::Enum priority) {
  switch (priority) {
    case V8TaskPriority::Enum::kUserBlocking:
      return WebSchedulingPriority::kUserBlockingPriority;
    case V8TaskPriority::Enum::kUserVisible:
      return WebSchedulingPriority::kUserVisiblePriority;
    case V8TaskPriority::Enum::kBackground:
      return WebSchedulingPriority::kBackgroundPriority;
  }
  NOTREACHED();
}
V8TaskPriority::Enum V8TaskEnumFromWebSchedulingPriority(
    WebSchedulingPriority priority) {
  switch (priority) {
    case WebSchedulingPriority::kUserBlockingPriority:
      return V8TaskPriority::Enum::kUserBlocking;
    case WebSchedulingPriority::kUserVisiblePriority:
      return V8TaskPriority::Enum::kUserVisible;
    case WebSchedulingPriority::kBackgroundPriority:
      return V8TaskPriority::Enum::kBackground;
  }
  NOTREACHED();
}

// KeepAlive OwnerGraph: Retain DOMScheduler (Oilpan root) until
// ~FrameSchedulerImpl after Detach-ordered StreamTouch + CleanUpQueue.
// ContextDestroyed is too early (before frame_scheduler_.reset()).
recordreplay::DeterministicRetainer<DOMScheduler>& DomSchedulerRetainer() {
  DEFINE_STATIC_LOCAL(recordreplay::DeterministicRetainer<DOMScheduler>,
                      retainer, ("DOMScheduler"));
  return retainer;
}
}  // namespace

const char DOMScheduler::kSupplementName[] = "DOMScheduler";

DOMScheduler* DOMScheduler::scheduler(ExecutionContext& context) {
  DOMScheduler* scheduler =
      Supplement<ExecutionContext>::From<DOMScheduler>(context);
  if (!scheduler) {
    scheduler = MakeGarbageCollected<DOMScheduler>(&context);
    Supplement<ExecutionContext>::ProvideTo(context, scheduler);
  }
  return scheduler;
}

DOMScheduler::DOMScheduler(ExecutionContext* context)
    : ExecutionContextLifecycleObserver(context),
      Supplement<ExecutionContext>(*context),
      fixed_priority_task_signals_(kWebSchedulingPriorityCount) {
  if (context->IsContextDestroyed()) {
    return;
  }
  CHECK(context->GetScheduler());
  CreateFixedPriorityTaskQueues(context, WebSchedulingQueueType::kTaskQueue,
                                fixed_priority_task_queues_);
  // Only frame schedulers run the release, and the retainer's set has to stay
  // on the main thread's heap. A worker's scheduler would be left in the set
  // after the worker's heap is gone.
  if (IsMainThread()) {
    DomSchedulerRetainer().Retain(this);
  }
  // A weak reference: the retainer keeps the scheduler alive until the release
  // runs while recording/replaying, and has nothing to release otherwise.
  context->GetScheduler()->SetReplaySchedulingOwnerRelease(BindOnce(
      [](DOMScheduler* self) { DomSchedulerRetainer().Release(self); },
      WrapWeakPersistent(this)));
}

void DOMScheduler::ContextDestroyed() {
  REPLAY_ASSERT("DOMScheduler::ContextDestroyed %u %u",
                fixed_priority_task_queues_.size(),
                signal_to_task_queue_map_.size());

  // Keep queues alive until DOMScheduler itself is GC-collected.
  if (!recordreplay::EnterLeakMemory("DOMScheduler")) {
    fixed_priority_task_queues_.clear();
    signal_to_task_queue_map_.clear();
  }
}

void DOMScheduler::Trace(Visitor* visitor) const {
  visitor->Trace(fixed_priority_task_queues_);
  visitor->Trace(fixed_priority_continuation_queues_);
  visitor->Trace(fixed_priority_task_signals_);
  visitor->Trace(signal_to_task_queue_map_);
  visitor->Trace(signal_to_continuation_queue_map_);
  visitor->Trace(record_replay_task_queues_);
  visitor->Trace(record_replay_continuation_queues_);
  ScriptWrappable::Trace(visitor);
  ExecutionContextLifecycleObserver::Trace(visitor);
  Supplement<ExecutionContext>::Trace(visitor);
}

ScriptPromise<IDLAny> DOMScheduler::postTask(
    ScriptState* script_state,
    V8SchedulerPostTaskCallback* callback_function,
    SchedulerPostTaskOptions* options,
    ExceptionState& exception_state) {
  if (!GetExecutionContext() || GetExecutionContext()->IsContextDestroyed()) {
    // The bindings layer implicitly converts thrown exceptions in
    // promise-returning functions to promise rejections.
    exception_state.ThrowDOMException(DOMExceptionCode::kNotSupportedError,
                                      "Current window is detached");
    return EmptyPromise();
  }

  AbortSignal* signal_option = options->getSignalOr(nullptr);
  if (signal_option && signal_option->aborted()) {
    UseCounter::Count(GetExecutionContext(),
                      WebFeature::kSchedulerPostTaskAbortBeforeRunning);
    return ScriptPromise<IDLAny>::Reject(script_state,
                                         signal_option->reason(script_state));
  }

  DOMTaskSignal* priority_source = nullptr;
  if (options->hasPriority()) {
    // The priority option overrides the signal for priority.
    priority_source = GetFixedPriorityTaskSignal(
        script_state,
        WebSchedulingPriorityFromEnum(options->priority().AsEnum()));
  } else if (IsA<DOMTaskSignal>(signal_option)) {
    priority_source = To<DOMTaskSignal>(signal_option);
  }
  // `priority_source` will be null if no signal and no priority were provided,
  // or only a plain `AbortSignal` was provided.
  if (!priority_source) {
    priority_source =
        GetFixedPriorityTaskSignal(script_state, kDefaultPriority);
  }

  auto* task_queue =
      GetTaskQueue(priority_source, WebSchedulingQueueType::kTaskQueue);
  auto* resolver = MakeGarbageCollected<ScriptPromiseResolver<IDLAny>>(
      script_state, exception_state.GetContext());
  auto* task_context = MakeGarbageCollected<SchedulerTaskContext>(
      GetExecutionContext(), signal_option, priority_source);
  MakeGarbageCollected<DOMTask>(
      resolver, callback_function, task_context, task_queue,
      base::Milliseconds(options->delay()), NextIdForTracing());
  return resolver->Promise();
}

ScriptPromise<IDLUndefined> DOMScheduler::yield(
    ScriptState* script_state,
    ExceptionState& exception_state) {
  if (!GetExecutionContext() || GetExecutionContext()->IsContextDestroyed()) {
    exception_state.ThrowDOMException(DOMExceptionCode::kNotSupportedError,
                                      "Current window is detached");
    return EmptyPromise();
  }

  if (fixed_priority_continuation_queues_.empty()) {
    CreateFixedPriorityTaskQueues(GetExecutionContext(),
                                  WebSchedulingQueueType::kContinuationQueue,
                                  fixed_priority_continuation_queues_);
  }

  SchedulerTaskContext* task_context = GetSchedulerTaskContextForYield();
  AbortSignal* abort_source =
      task_context ? task_context->AbortSource() : nullptr;
  DOMTaskSignal* priority_source =
      task_context ? task_context->PrioritySource() : nullptr;

  if (abort_source && abort_source->aborted()) {
    return ScriptPromise<IDLUndefined>::Reject(
        script_state, abort_source->reason(script_state));
  }

  // `priority_source` will be null if there's nothing to inherit, i.e. yielding
  // from a non-postTask task.
  if (!priority_source) {
    priority_source =
        GetFixedPriorityTaskSignal(script_state, kDefaultPriority);
  }
  auto* task_queue =
      GetTaskQueue(priority_source, WebSchedulingQueueType::kContinuationQueue);
  auto* resolver = MakeGarbageCollected<ScriptPromiseResolver<IDLUndefined>>(
      script_state, exception_state.GetContext());
  MakeGarbageCollected<DOMTaskContinuation>(resolver, abort_source, task_queue,
                                            NextIdForTracing());
  return resolver->Promise();
}

SchedulerTaskContext* DOMScheduler::GetSchedulerTaskContextForYield() {
  auto* inherited_state =
      TaskAttributionTaskState::GetCurrent(GetExecutionContext()->GetIsolate());
  if (!inherited_state) {
    return nullptr;
  }

  SchedulerTaskContext* task_context =
      inherited_state->GetSchedulerTaskContext();
  if (!task_context) {
    return nullptr;
  }

  bool can_use_context = task_context->CanPropagateTo(*GetExecutionContext());
  // Record use counters for non-trival inheritance, i.e. cases where the
  // inheritance can change the scheduling in a meaningful way.
  AbortSignal* abort_source = task_context->AbortSource();
  DOMTaskSignal* priority_source = task_context->PrioritySource();
  if ((abort_source && abort_source->CanAbort()) ||
      (priority_source && (!priority_source->HasFixedPriority() ||
                           priority_source->priority().AsEnum() !=
                               V8TaskPriority::Enum::kUserVisible))) {
    UseCounter::Count(
        GetExecutionContext(),
        can_use_context
            ? WebFeature::kSchedulerYieldNonTrivialInherit
            : WebFeature::kSchedulerYieldNonTrivialInheritCrossFrameIgnored);
  }
  return can_use_context ? task_context : nullptr;
}

uint32_t DOMScheduler::asyncData(v8::Isolate* isolate) {
  // `tracker` will be null if TaskAttributionInfrastructureDisabledForTesting
  // is enabled.
  if (auto* tracker = scheduler::TaskAttributionTracker::From(isolate)) {
    // `task_state` is null if there's nothing to propagate.
    if (scheduler::TaskAttributionInfo* task_state =
            tracker->CurrentTaskState()) {
      return task_state->AsyncDataForTest();
    }
  }
  return 0;
}

void DOMScheduler::setAsyncData(v8::Isolate* isolate, uint32_t async_data) {
  if (!scheduler::TaskAttributionTracker::From(isolate)) {
    // This will be null if TaskAttributionInfrastructureDisabledForTesting is
    // enabled.
    return;
  }
  auto* task_state = MakeGarbageCollected<TaskAttributionInfoImpl>(
      /*soft_navigation_context=*/nullptr,
      /*resource_timing_context=*/nullptr,
      /*script_tool_context=*/nullptr, async_data);
  TaskAttributionTaskState::SetCurrent(isolate, task_state);
  auto* scheduler = ThreadScheduler::Current()->ToMainThreadScheduler();
  // This test API is only available on the main thread.
  CHECK(scheduler);
  // Clear `task_state` at the end of the current task since there might not be
  // a task scope on the stack to clear it.
  scheduler->ExecuteAfterCurrentTaskForTesting(
      BindOnce(
          [](v8::Isolate* isolate) {
            TaskAttributionTaskState::SetCurrent(isolate, nullptr);
          },
          Unretained(isolate)),
      ExecuteAfterCurrentTaskRestricted{});
}

void DOMScheduler::CreateFixedPriorityTaskQueues(
    ExecutionContext* context,
    WebSchedulingQueueType queue_type,
    FixedPriorityTaskQueueVector& task_queues) {
  FrameOrWorkerScheduler* scheduler = context->GetScheduler();
  for (size_t i = 0; i < kWebSchedulingPriorityCount; i++) {
    auto priority = static_cast<WebSchedulingPriority>(i);
    std::unique_ptr<WebSchedulingTaskQueue> task_queue =
        scheduler->CreateWebSchedulingTaskQueue(queue_type, priority);
    task_queues.push_back(
        MakeGarbageCollected<DOMTaskQueue>(std::move(task_queue), priority));
  }
}

DOMScheduler::DOMTaskQueue* DOMScheduler::CreateDynamicPriorityTaskQueue(
    DOMTaskSignal* signal,
    WebSchedulingQueueType queue_type) {
  FrameOrWorkerScheduler* scheduler = GetExecutionContext()->GetScheduler();
  CHECK(scheduler);
  WebSchedulingPriority priority =
      WebSchedulingPriorityFromEnum(signal->priority().AsEnum());
  std::unique_ptr<WebSchedulingTaskQueue> task_queue =
      scheduler->CreateWebSchedulingTaskQueue(queue_type, priority);
  CHECK(task_queue);
  auto* dom_task_queue =
      MakeGarbageCollected<DOMTaskQueue>(std::move(task_queue), priority);
  auto* handle = signal->AddPriorityChangeAlgorithm(BindRepeating(
      &DOMScheduler::OnPriorityChange, WrapWeakPersistent(this),
      WrapWeakPersistent(signal), WrapWeakPersistent(dom_task_queue)));
  dom_task_queue->SetPriorityChangeHandle(handle);
  dom_task_queue->RecordReplayDestroyAtRelease();
  return dom_task_queue;
}

DOMTaskSignal* DOMScheduler::GetFixedPriorityTaskSignal(
    ScriptState* script_state,
    WebSchedulingPriority priority) {
  wtf_size_t index = static_cast<wtf_size_t>(priority);
  if (!fixed_priority_task_signals_[index]) {
    auto* signal = DOMTaskSignal::CreateFixedPriorityTaskSignal(
        script_state, V8TaskEnumFromWebSchedulingPriority(priority));
    CHECK(signal->HasFixedPriority());
    fixed_priority_task_signals_[index] = signal;
  }
  return fixed_priority_task_signals_[index].Get();
}

DOMScheduler::DOMTaskQueue* DOMScheduler::GetTaskQueue(
    DOMTaskSignal* task_signal,
    WebSchedulingQueueType queue_type) {
  if (task_signal->HasFixedPriority()) {
    auto priority =
        WebSchedulingPriorityFromEnum(task_signal->priority().AsEnum());
    return queue_type == WebSchedulingQueueType::kTaskQueue
               ? fixed_priority_task_queues_[static_cast<wtf_size_t>(priority)]
               : fixed_priority_continuation_queues_[static_cast<wtf_size_t>(
                     priority)];
  } else {
    bool is_task_queue = queue_type == WebSchedulingQueueType::kTaskQueue;
    SignalToTaskQueueMap& queue_map = is_task_queue
                                          ? signal_to_task_queue_map_
                                          : signal_to_continuation_queue_map_;
    RecordReplayWeakValues<DOMTaskQueue>& record_replay_queues =
        is_task_queue ? record_replay_task_queues_
                      : record_replay_continuation_queues_;
    record_replay_queues.RecordReplayDropReleased(queue_map);
    if (queue_map.Contains(task_signal)) {
      return queue_map.at(task_signal);
    }
    // We haven't seen this task signal before, so create a task queue for it.
    auto* dom_task_queue =
        CreateDynamicPriorityTaskQueue(task_signal, queue_type);
    queue_map.insert(task_signal, dom_task_queue);
    record_replay_queues.Track(dom_task_queue);
    return dom_task_queue;
  }
}

void DOMScheduler::OnPriorityChange(DOMTaskSignal* signal,
                                    DOMTaskQueue* task_queue) {
  if (!GetExecutionContext() || GetExecutionContext()->IsContextDestroyed()) {
    return;
  }
  DCHECK(signal);
  task_queue->SetPriority(
      WebSchedulingPriorityFromEnum(signal->priority().AsEnum()));
}

DOMScheduler::DOMTaskQueue::DOMTaskQueue(
    std::unique_ptr<WebSchedulingTaskQueue> task_queue,
    WebSchedulingPriority priority)
    : web_scheduling_task_queue_(std::move(task_queue)),
      task_runner_(web_scheduling_task_queue_->GetTaskRunner()),
      priority_(priority) {
  DCHECK(task_runner_);
}

void DOMScheduler::DOMTaskQueue::Trace(Visitor* visitor) const {
  visitor->Trace(priority_change_handle_);
  visitor->Trace(record_replay_release_token_);
}

void DOMScheduler::DOMTaskQueue::RecordReplayDestroyAtRelease() {
  if (!recordreplay::IsRecordingOrReplaying("leak-references",
                                            "DOMScheduler")) {
    return;
  }
  record_replay_task_queue_ = base::MakeRefCounted<RecordReplayTaskQueue>(
      std::move(web_scheduling_task_queue_));
  // Where the release isn't tracked, the queue goes with this as usual.
  record_replay_release_token_ = RecordReplayGCReleaseToken::TrackRelease(
      v8::Isolate::TryGetCurrent(), this,
      blink::BindOnce(
          [](scoped_refptr<RecordReplayTaskQueue> queue,
             RecordReplayGCReleaseToken*) { queue->data.reset(); },
          record_replay_task_queue_));
}

WebSchedulingTaskQueue&
DOMScheduler::DOMTaskQueue::GetWebSchedulingTaskQueue() {
  return record_replay_task_queue_ ? *record_replay_task_queue_->data
                                   : *web_scheduling_task_queue_;
}

void DOMScheduler::DOMTaskQueue::SetPriority(WebSchedulingPriority priority) {
  if (priority_ == priority)
    return;
  GetWebSchedulingTaskQueue().SetPriority(priority);
  priority_ = priority;
}

DOMScheduler::DOMTaskQueue::~DOMTaskQueue() = default;

}  // namespace blink
