// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/paint/record_replay_gpu_pixels.h"

#include <map>
#include <utility>

#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/record_replay.h"
#include "base/record_replay_gpu_raster.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/record_replay_isolated_draw.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkPaint.h"

namespace cc {

namespace {

struct GpuPixels {
  // Taken when replaying only, by the threads that upload and by the draw, so
  // it isn't ordered. Producers run outside it.
  base::Lock lock;
  std::map<gpu::Mailbox, RecordReplayGpuPixelsProducer> producers
      GUARDED_BY(lock);
};

GpuPixels& GetGpuPixels() {
  static base::NoDestructor<GpuPixels> pixels;
  return *pixels;
}

bool DrawScaled(const sk_sp<SkImage>& image,
                const gfx::Size& size,
                SkBitmap* bitmap) {
  if (!bitmap->tryAllocN32Pixels(size.width(), size.height())) {
    return false;
  }
  bitmap->eraseColor(SK_ColorTRANSPARENT);
  SkCanvas canvas(*bitmap);
  SkPaint paint;
  paint.setBlendMode(SkBlendMode::kSrc);
  canvas.drawImageRect(image, SkRect::MakeIWH(size.width(), size.height()),
                       SkSamplingOptions(SkFilterMode::kLinear), &paint);
  return true;
}

}  // namespace

bool RecordReplayKeepingGpuPixels() {
  return recordreplay::IsReplaying() &&
         recordreplay::IsRecordingOrReplayingWithGpuRaster();
}

void RecordReplayNoteGpuPixels(const gpu::Mailbox& mailbox,
                               const SkPixmap& pixmap,
                               const gfx::Size& size) {
  if (!RecordReplayKeepingGpuPixels()) {
    return;
  }
  RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteGpuPixels");
  sk_sp<SkImage> image = SkImages::RasterFromPixmapCopy(pixmap);
  if (!image) {
    RecordReplayForgetGpuPixels(mailbox);
    return;
  }
  RecordReplayNoteGpuPixels(mailbox,
                            base::BindRepeating(&DrawScaled, image, size));
}

void RecordReplayNoteGpuPixels(const gpu::Mailbox& mailbox,
                               RecordReplayGpuPixelsProducer producer) {
  if (!RecordReplayKeepingGpuPixels()) {
    return;
  }
  RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteGpuPixels");
  RecordReplayGpuPixelsProducer replaced;
  GpuPixels& pixels = GetGpuPixels();
  base::AutoLock lock(pixels.lock);
  RecordReplayGpuPixelsProducer& entry = pixels.producers[mailbox];
  replaced = std::move(entry);
  entry = std::move(producer);
}

void RecordReplayForgetGpuPixels(const gpu::Mailbox& mailbox) {
  if (!RecordReplayKeepingGpuPixels()) {
    return;
  }
  RecordReplayScopedIsolatedDraw isolated("RecordReplayForgetGpuPixels");
  RecordReplayGpuPixelsProducer forgotten;
  GpuPixels& pixels = GetGpuPixels();
  base::AutoLock lock(pixels.lock);
  auto it = pixels.producers.find(mailbox);
  if (it == pixels.producers.end()) {
    return;
  }
  forgotten = std::move(it->second);
  pixels.producers.erase(it);
}

bool RecordReplayGetGpuPixels(const gpu::Mailbox& mailbox, SkBitmap* bitmap) {
  RecordReplayGpuPixelsProducer producer;
  {
    GpuPixels& pixels = GetGpuPixels();
    base::AutoLock lock(pixels.lock);
    auto it = pixels.producers.find(mailbox);
    if (it == pixels.producers.end()) {
      return false;
    }
    producer = it->second;
  }
  return producer.Run(bitmap);
}

}  // namespace cc
