// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_
#define THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_

#include <memory>

#include "base/time/time.h"
#include "third_party/blink/renderer/core/html/canvas/canvas_draw_listener.h"
#include "third_party/blink/renderer/modules/mediacapturefromelement/canvas_capture_handler.h"
#include "third_party/blink/renderer/modules/modules_export.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"

namespace blink {

class MODULES_EXPORT AutoCanvasDrawListener
    : public GarbageCollected<AutoCanvasDrawListener>,
      public CanvasDrawListener {
 public:
  explicit AutoCanvasDrawListener(std::unique_ptr<CanvasCaptureHandler>);
  ~AutoCanvasDrawListener() override = default;

  NewFrameCallback GetNewFrameCallback() override;
  bool CanDiscardAlpha() const final;
  bool NeedsNewFrame() const final;
  void RequestFrame() final;

  // Whether, while recording or replaying, the GC collecting this stops its
  // handler at a GC poll. The track keeps itself alive otherwise.
  bool RecordReplayCollectible() const {
    return record_replay_handler_.IsTracked();
  }

  void Trace(Visitor*) const override;

 protected:
  // Stops what else stops with the listener. Only the replay needs it, which
  // still has the listener when its handler is released.
  virtual void RecordReplayStop() {}

  std::unique_ptr<CanvasCaptureHandler> handler_;
  bool frame_capture_requested_;
  base::TimeTicks last_frame_time_;

 private:
  // While recording or replaying, the handler of a collected listener is
  // destroyed at the GC poll: its capture source reads whether it is still
  // alive when its track stops, which happens at that poll too (see
  // MediaStreamComponentImpl).
  static void RecordReplayTakeHandler(
      AutoCanvasDrawListener* listener,
      std::unique_ptr<CanvasCaptureHandler>& taken);
  RecordReplayGCReleasedResources<
      AutoCanvasDrawListener,
      std::unique_ptr<CanvasCaptureHandler>,
      &AutoCanvasDrawListener::RecordReplayTakeHandler>
      record_replay_handler_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_
