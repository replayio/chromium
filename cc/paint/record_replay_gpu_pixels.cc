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
#include "third_party/skia/include/core/SkYUVAInfo.h"
#include "third_party/libyuv/include/libyuv/convert_argb.h"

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

const libyuv::YuvConstants* YuvMatrixFor(SkYUVColorSpace color_space) {
  switch (color_space) {
    case kJPEG_Full_SkYUVColorSpace:
      return &libyuv::kYuvJPEGConstants;
    case kRec601_Limited_SkYUVColorSpace:
      return &libyuv::kYuvI601Constants;
    case kRec709_Full_SkYUVColorSpace:
      return &libyuv::kYuvF709Constants;
    case kRec709_Limited_SkYUVColorSpace:
      return &libyuv::kYuvH709Constants;
    case kBT2020_8bit_Full_SkYUVColorSpace:
      return &libyuv::kYuvV2020Constants;
    case kBT2020_8bit_Limited_SkYUVColorSpace:
      return &libyuv::kYuv2020Constants;
    default:
      return nullptr;
  }
}

}  // namespace

bool RecordReplayCanConvertYuv(const SkYUVAInfo& info,
                               base::span<const SkPixmap> planes) {
  if (!YuvMatrixFor(info.yuvColorSpace()) ||
      info.origin() != kTopLeft_SkEncodedOrigin) {
    return false;
  }
  using Config = SkYUVAInfo::PlaneConfig;
  using Subsampling = SkYUVAInfo::Subsampling;
  int chroma_pixel_bytes;
  switch (info.planeConfig()) {
    case Config::kY_U_V:
    case Config::kY_V_U:
      chroma_pixel_bytes = 1;
      break;
    case Config::kY_UV:
    case Config::kY_VU:
      // libyuv only has 4:2:0 conversions for interleaved chroma.
      if (info.subsampling() != Subsampling::k420) {
        return false;
      }
      chroma_pixel_bytes = 2;
      break;
    default:
      return false;
  }
  if (info.subsampling() != Subsampling::k420 &&
      info.subsampling() != Subsampling::k422 &&
      info.subsampling() != Subsampling::k444) {
    return false;
  }
  const int chroma_planes = chroma_pixel_bytes == 1 ? 2 : 1;
  if (planes.size() <= static_cast<size_t>(chroma_planes) ||
      planes[0].info().bytesPerPixel() != 1) {
    return false;
  }
  for (int i = 1; i <= chroma_planes; i++) {
    if (planes[i].info().bytesPerPixel() != chroma_pixel_bytes) {
      return false;
    }
  }
  return true;
}

bool RecordReplayConvertYuv(const SkYUVAInfo& info,
                            base::span<const SkPixmap> planes,
                            SkBitmap* bitmap) {
  if (!RecordReplayCanConvertYuv(info, planes)) {
    return false;
  }
  const SkISize size = info.dimensions();
  // libyuv's ARGB is B, G, R, A in memory.
  if (!bitmap->tryAllocPixels(SkImageInfo::Make(size, kBGRA_8888_SkColorType,
                                                 kOpaque_SkAlphaType))) {
    return false;
  }
  const libyuv::YuvConstants* matrix = YuvMatrixFor(info.yuvColorSpace());
  auto* dst = static_cast<uint8_t*>(bitmap->getPixels());
  const int dst_stride = bitmap->rowBytes();
  const int width = size.width();
  const int height = size.height();
  auto plane = [&](int i) {
    return static_cast<const uint8_t*>(planes[i].addr());
  };
  auto stride = [&](int i) { return static_cast<int>(planes[i].rowBytes()); };
  using Config = SkYUVAInfo::PlaneConfig;
  using Subsampling = SkYUVAInfo::Subsampling;
  const Config config = info.planeConfig();
  int result;
  if (config == Config::kY_UV) {
    result = libyuv::NV12ToARGBMatrix(plane(0), stride(0), plane(1), stride(1),
                                      dst, dst_stride, matrix, width, height);
  } else if (config == Config::kY_VU) {
    result = libyuv::NV21ToARGBMatrix(plane(0), stride(0), plane(1), stride(1),
                                      dst, dst_stride, matrix, width, height);
  } else {
    const bool vu = config == Config::kY_V_U;
    const int u = vu ? 2 : 1;
    const int v = vu ? 1 : 2;
    switch (info.subsampling()) {
      case Subsampling::k420:
        result = libyuv::I420ToARGBMatrix(plane(0), stride(0), plane(u),
                                          stride(u), plane(v), stride(v), dst,
                                          dst_stride, matrix, width, height);
        break;
      case Subsampling::k422:
        result = libyuv::I422ToARGBMatrix(plane(0), stride(0), plane(u),
                                          stride(u), plane(v), stride(v), dst,
                                          dst_stride, matrix, width, height);
        break;
      default:
        result = libyuv::I444ToARGBMatrix(plane(0), stride(0), plane(u),
                                          stride(u), plane(v), stride(v), dst,
                                          dst_stride, matrix, width, height);
        break;
    }
  }
  return result == 0;
}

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
