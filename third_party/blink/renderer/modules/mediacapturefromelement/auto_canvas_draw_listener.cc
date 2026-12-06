// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/modules/mediacapturefromelement/auto_canvas_draw_listener.h"

#include <memory>

#include "base/record_replay.h"
#include "media/base/limits.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/graphics/web_graphics_context_3d_provider_wrapper.h"
#include "third_party/skia/include/core/SkImage.h"

namespace blink {

// Reports the collection of its listener while recording (see
// AutoCanvasDrawListener::record_replay_token_).
class AutoCanvasDrawListener::RecordReplayToken final
    : public GarbageCollected<RecordReplayToken> {
  USING_PRE_FINALIZER(RecordReplayToken, Dispose);

 public:
  RecordReplayToken(AutoCanvasDrawListener* listener,
                    int release_id,
                    scoped_refptr<RecordReplayDisposedHandler> disposed_handler)
      : listener_(listener),
        release_id_(release_id),
        disposed_handler_(std::move(disposed_handler)) {}

  // The listener dies with the token, and is swept after this runs.
  void Dispose() {
    if (RecordReplayGCRelease::OnCollected(release_id_) &&
        recordreplay::IsRecording()) {
      disposed_handler_->data = std::move(listener_->handler_);
    }
  }

  void Trace(Visitor*) const {}

 private:
  // Untraced, as the token dies with the listener.
  UntracedMember<AutoCanvasDrawListener> listener_;
  const int release_id_;
  scoped_refptr<RecordReplayDisposedHandler> disposed_handler_;
};

AutoCanvasDrawListener::AutoCanvasDrawListener(
    std::unique_ptr<CanvasCaptureHandler> handler)
    : handler_(std::move(handler)), frame_capture_requested_(true) {
  if (!recordreplay::IsRecordingOrReplaying("leak-references",
                                            "AutoCanvasDrawListener")) {
    return;
  }
  auto disposed_handler = base::MakeRefCounted<RecordReplayDisposedHandler>();
  int release_id = RecordReplayGCRelease::Track(
      v8::Isolate::TryGetCurrent(), this,
      blink::BindOnce(&AutoCanvasDrawListener::RecordReplayRelease,
                      disposed_handler, WrapWeakPersistent(this)));
  if (release_id) {
    record_replay_token_ = MakeGarbageCollected<RecordReplayToken>(
        this, release_id, std::move(disposed_handler));
  }
}

bool AutoCanvasDrawListener::RecordReplayCollectible() const {
  return record_replay_token_;
}

// static
void AutoCanvasDrawListener::RecordReplayRelease(
    scoped_refptr<RecordReplayDisposedHandler> disposed_handler,
    AutoCanvasDrawListener* listener) {
  // Only the replay finds the listener, which the recording's GC collected.
  if (listener) {
    listener->RecordReplayStop();
  }
  disposed_handler->data.reset();
}

void AutoCanvasDrawListener::RecordReplayStop() {
  handler_.reset();
}

void AutoCanvasDrawListener::Trace(Visitor* visitor) const {
  visitor->Trace(record_replay_token_);
  CanvasDrawListener::Trace(visitor);
}

CanvasDrawListener::NewFrameCallback
AutoCanvasDrawListener::GetNewFrameCallback() {
  last_frame_time_ = base::TimeTicks::Now();
  return handler_->GetNewFrameCallback();
}

bool AutoCanvasDrawListener::CanDiscardAlpha() const {
  return handler_->CanDiscardAlpha();
}

bool AutoCanvasDrawListener::NeedsNewFrame() const {
  if (!frame_capture_requested_ || !handler_->NeedsNewFrame()) {
    return false;
  }

  if (last_frame_time_.is_null()) {
    return true;
  }

  base::TimeDelta elapsed = base::TimeTicks::Now() - last_frame_time_;
  return elapsed >= base::Seconds(1.0 / media::limits::kMaxFramesPerSecond);
}

void AutoCanvasDrawListener::RequestFrame() {
  frame_capture_requested_ = true;
}

}  // namespace blink
