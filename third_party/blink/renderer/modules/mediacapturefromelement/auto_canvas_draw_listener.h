// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_
#define THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_

#include <memory>

#include "base/memory/ref_counted.h"
#include "base/time/time.h"
#include "third_party/blink/renderer/core/html/canvas/canvas_draw_listener.h"
#include "third_party/blink/renderer/modules/mediacapturefromelement/canvas_capture_handler.h"
#include "third_party/blink/renderer/modules/modules_export.h"
#include "third_party/blink/renderer/platform/heap/garbage_collected.h"
#include "third_party/blink/renderer/platform/heap/member.h"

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
  // handler at a GC poll (see record_replay_token_).
  bool RecordReplayCollectible() const;

  void Trace(Visitor*) const override;

 protected:
  // While recording or replaying, stops what the listener's collection stops
  // upstream (see record_replay_token_).
  virtual void RecordReplayStop();

  std::unique_ptr<CanvasCaptureHandler> handler_;
  bool frame_capture_requested_;
  base::TimeTicks last_frame_time_;

 private:
  class RecordReplayToken;
  using RecordReplayDisposedHandler =
      base::RefCountedData<std::unique_ptr<CanvasCaptureHandler>>;
  static void RecordReplayRelease(scoped_refptr<RecordReplayDisposedHandler>,
                                  AutoCanvasDrawListener*);

  // While recording or replaying, the GC collecting the listener destroys its
  // handler at the GC poll after the recording's GC collected it, on both
  // sides, instead of while sweeping: the handler's capture source reads
  // whether it is still alive when its track stops, which happens at that poll
  // too (see MediaStreamComponentImpl). When recording, the token's
  // pre-finalizer hands the handler to the release. The replay keeps the
  // listener alive until the release stops it. Null where the release can't be
  // tracked, and then the track keeps itself alive instead.
  Member<RecordReplayToken> record_replay_token_;
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIACAPTUREFROMELEMENT_AUTO_CANVAS_DRAW_LISTENER_H_
