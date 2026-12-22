// Copyright 2018 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/dom/abort_controller.h"

#include "base/record_replay.h"
#include "third_party/blink/renderer/bindings/core/v8/v8_throw_dom_exception.h"
#include "third_party/blink/renderer/core/dom/abort_signal.h"
#include "third_party/blink/renderer/core/execution_context/execution_context.h"
#include "third_party/blink/renderer/platform/bindings/exception_code.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/heap/visitor.h"

namespace blink {

namespace {

void RecordReplayDetachFromController(AbortSignal* signal) {
  // The replay keeps the signal alive through a collection the recording's GC
  // made together with the controller's. The signal's sources then settle
  // its dependents (see DependentSignalCompositionManager).
  if (AbortSignal* alive = RecordReplayGCRelease::RecordedAlive(signal)) {
    alive->DetachFromController();
  }
}

}  // namespace

AbortController* AbortController::Create(ScriptState* script_state) {
  return MakeGarbageCollected<AbortController>(
      MakeGarbageCollected<AbortSignal>(ExecutionContext::From(script_state),
                                        AbortSignal::SignalType::kController));
}

AbortController::AbortController(AbortSignal* signal) : signal_(signal) {
  // Replay: collecting the controller settles its signal, after which the
  // signal takes no abort algorithms, so that happens at the GC poll after the
  // recording's GC collected the controller, on both sides.
  if (recordreplay::IsRecordingOrReplaying("leak-references",
                                           "AbortController")) {
    record_replay_release_id_ = RecordReplayGCRelease::Track(
        v8::Isolate::TryGetCurrent(), this,
        BindOnce(&RecordReplayDetachFromController,
                 WrapWeakPersistent(signal)));
  }
}

AbortController::~AbortController() = default;

void AbortController::Dispose() {
  if (RecordReplayGCRelease::OnCollected(record_replay_release_id_)) {
    return;
  }
  signal_->DetachFromController();
}

void AbortController::abort(ScriptState* script_state) {
  v8::Local<v8::Value> dom_exception = V8ThrowDOMException::CreateOrEmpty(
      script_state->GetIsolate(), DOMExceptionCode::kAbortError,
      "signal is aborted without reason");
  CHECK(!dom_exception.IsEmpty());
  ScriptValue reason(script_state->GetIsolate(), dom_exception);
  abort(script_state, reason);
}

void AbortController::abort(ScriptState* script_state, ScriptValue reason) {
  signal_->SignalAbort(script_state, reason, AbortSignal::SignalAbortPassKey());
}

void AbortController::Trace(Visitor* visitor) const {
  visitor->Trace(signal_);
  ScriptWrappable::Trace(visitor);
}

}  // namespace blink
