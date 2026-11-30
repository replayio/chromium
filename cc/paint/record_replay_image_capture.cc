// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/paint/record_replay_image_capture.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "base/compiler_specific.h"
#include "base/no_destructor.h"
#include "base/record_replay.h"
#include "base/record_replay_isolated_draw_asserts.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/draw_image.h"
#include "cc/paint/paint_filter.h"
#include "cc/paint/record_replay_gpu_pixels.h"
#include "cc/paint/record_replay_isolated_draw.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkColorSpace.h"
#include "third_party/skia/include/core/SkImage.h"

#include <string.h>

namespace cc {

namespace {

// Only used on the compositor thread, which sends frames
// (AsyncLayerTreeFrameSink::SubmitCompositorFrame serializes them) and draws
// them, so nothing here is locked. Capturing is per thread: other threads
// serialize paint ops too (canvas, raster workers) while a frame is sent.
constinit thread_local bool g_capturing_images = false;

using CapturedImageKey = std::pair<PaintImage::Id, PaintImage::ContentId>;

struct CapturedImage {
  sk_sp<SkImage> image;
  // Whether the frame being sent captured the image.
  bool captured = false;
};

std::map<CapturedImageKey, CapturedImage>& CapturedImages() {
  static base::NoDestructor<std::map<CapturedImageKey, CapturedImage>> images;
  return *images;
}

bool HasPixels(const sk_sp<SkImage>& image, const SkPixmap& pixmap) {
  SkPixmap pixels;
  if (!image->peekPixels(&pixels) || pixels.info() != pixmap.info()) {
    return false;
  }
  size_t row_bytes = pixmap.info().minRowBytes();
  for (int y = 0; y < pixmap.height(); y++) {
    if (UNSAFE_BUFFERS(memcmp(pixels.addr(0, y), pixmap.addr(0, y), row_bytes))) {
      return false;
    }
  }
  return true;
}

// Filters of the frame being sent and drawn, which the frame keeps alive.
std::set<const PaintFilter*>& UnsentFilters() {
  static base::NoDestructor<std::set<const PaintFilter*>> filters;
  return *filters;
}

CapturedImageKey KeyFor(const PaintImage& image) {
  return {image.stable_id(),
          image.GetContentIdForFrame(PaintImage::kDefaultFrameIndex)};
}

}  // namespace

void RecordReplaySetCapturingImages(bool capturing) {
  g_capturing_images = capturing;
}

bool RecordReplayCapturingImages() {
  return g_capturing_images;
}

void RecordReplayCaptureImage(const PaintImage& image,
                              const SkPixmap& pixmap) {
  // Copying the pixels emits no recorded events of its own; new images get IDs
  // from the range for isolated draws.
  RecordReplayScopedIsolatedDraw isolated("RecordReplayCaptureImage");
  CapturedImage& captured = CapturedImages()[KeyFor(image)];
  captured.captured = true;
  // Frames mostly send the images the previous frame sent. The key's content
  // ID changes with the pixels of the frame PaintOpWriter serializes (the
  // default one), so the earlier copy has the same pixels: keeping it saves
  // copying them again, and draws find what they cached for the image.
  if (captured.image) {
    if (recordreplay::IsolatedDrawAssertsEnabled() &&
        !HasPixels(captured.image, pixmap)) {
      recordreplay::IsolatedDrawAssertAlways("captured image changed", &image);
    }
    return;
  }
  captured.image = SkImages::RasterFromPixmapCopy(pixmap);
}

sk_sp<SkImage> RecordReplayFindCapturedImage(const PaintImage& image) {
  // A capture that the frame being drawn didn't send is the previous frame's.
  auto it = CapturedImages().find(KeyFor(image));
  if (it == CapturedImages().end() || !it->second.captured) {
    return nullptr;
  }
  return it->second.image;
}

namespace {

constexpr size_t kMaxUploadedImageBytes = 512 * 1024 * 1024;

struct UploadedImages {
  // Taken by the threads that upload images and by the threads that draw,
  // when replaying only, so it isn't ordered.
  base::Lock lock;
  struct Entry {
    sk_sp<SkImage> image;
    uint64_t last_upload;
  };
  std::map<CapturedImageKey, Entry> images GUARDED_BY(lock);
  size_t bytes GUARDED_BY(lock) = 0;
  uint64_t uploads GUARDED_BY(lock) = 0;
  // Images are dropped once the copies exceed this. When the images that are
  // still drawn keep them over the budget, it is raised so that every upload
  // doesn't look for what to drop again.
  size_t eviction_bytes GUARDED_BY(lock) = kMaxUploadedImageBytes;
  // How many uploads of each image the GPU image decode cache holds. Draws can
  // use those without uploading them again, and so without a capture, so
  // their copies are never dropped.
  std::map<PaintImage::Id, size_t> gpu_uploads GUARDED_BY(lock);
};

UploadedImages& GetUploadedImages() {
  static base::NoDestructor<UploadedImages> images;
  return *images;
}

std::atomic<RecordReplayLiveImagesCollector> g_live_images_collector{nullptr};

size_t ImageBytes(const sk_sp<SkImage>& image) {
  return image->imageInfo().computeMinByteSize();
}

// In the isolated draw of a capture.
void EvictUploadedImages() {
  std::set<CapturedImageKey> live;
  if (RecordReplayLiveImagesCollector collector =
          g_live_images_collector.load(std::memory_order_relaxed)) {
    collector(&live);
  }
  std::vector<sk_sp<SkImage>> evicted;
  UploadedImages& uploaded = GetUploadedImages();
  base::AutoLock lock(uploaded.lock);
  std::vector<std::pair<uint64_t, CapturedImageKey>> unused;
  for (const auto& [key, entry] : uploaded.images) {
    if (!live.count(key) && !uploaded.gpu_uploads.count(key.first)) {
      unused.emplace_back(entry.last_upload, key);
    }
  }
  std::sort(unused.begin(), unused.end());
  for (const auto& [last_upload, key] : unused) {
    if (uploaded.bytes <= kMaxUploadedImageBytes * 3 / 4) {
      break;
    }
    auto it = uploaded.images.find(key);
    uploaded.bytes -= ImageBytes(it->second.image);
    evicted.push_back(std::move(it->second.image));
    uploaded.images.erase(it);
  }
  uploaded.eviction_bytes =
      std::max(kMaxUploadedImageBytes, uploaded.bytes + uploaded.bytes / 2);
}

void CaptureUploadedImage(const PaintImage& image, sk_sp<SkImage> copy) {
  sk_sp<SkImage> replaced;
  bool evict;
  {
    UploadedImages& uploaded = GetUploadedImages();
    base::AutoLock lock(uploaded.lock);
    uploaded.gpu_uploads[image.stable_id()]++;
    if (!copy) {
      return;
    }
    UploadedImages::Entry& entry = uploaded.images[KeyFor(image)];
    entry.last_upload = ++uploaded.uploads;
    // A larger decode is kept over a smaller one. An animated image's frames
    // share the key, and the latest one uploaded replaces the others.
    if (entry.image && entry.image->width() >= copy->width() &&
        entry.image->height() >= copy->height() &&
        (entry.image->width() > copy->width() ||
         entry.image->height() > copy->height())) {
      return;
    }
    if (entry.image) {
      uploaded.bytes -= ImageBytes(entry.image);
    }
    uploaded.bytes += ImageBytes(copy);
    replaced = std::move(entry.image);
    entry.image = std::move(copy);
    evict = uploaded.bytes > uploaded.eviction_bytes;
  }
  if (evict) {
    EvictUploadedImages();
  }
}

}  // namespace

void RecordReplayReleaseUploadedImage(PaintImage::Id id) {
  RecordReplayScopedIsolatedDraw isolated("RecordReplayReleaseUploadedImage");
  UploadedImages& uploaded = GetUploadedImages();
  base::AutoLock lock(uploaded.lock);
  auto it = uploaded.gpu_uploads.find(id);
  if (it != uploaded.gpu_uploads.end() && !--it->second) {
    uploaded.gpu_uploads.erase(it);
  }
}

RecordReplayImageKey RecordReplayImageKeyFor(const PaintImage& image) {
  return KeyFor(image);
}

void RecordReplaySetLiveImagesCollector(
    RecordReplayLiveImagesCollector collector) {
  g_live_images_collector.store(collector, std::memory_order_relaxed);
}

void RecordReplayCaptureUploadedImage(const PaintImage& image,
                                      const SkPixmap& pixmap) {
  RecordReplayScopedIsolatedDraw isolated("RecordReplayCaptureUploadedImage");
  CaptureUploadedImage(image, SkImages::RasterFromPixmapCopy(pixmap));
}

void RecordReplayCaptureUploadedYuvImage(const PaintImage& image,
                                         const SkYUVAInfo& info,
                                         base::span<const SkPixmap> planes,
                                         sk_sp<SkColorSpace> color_space) {
  RecordReplayScopedIsolatedDraw isolated(
      "RecordReplayCaptureUploadedYuvImage");
  SkBitmap bitmap;
  if (!RecordReplayConvertYuv(info, planes, &bitmap)) {
    CaptureUploadedImage(image, nullptr);
    return;
  }
  bitmap.setColorSpace(std::move(color_space));
  bitmap.setImmutable();
  CaptureUploadedImage(image, bitmap.asImage());
}

ImageProvider::ScopedResult RecordReplayUploadedImageContent(
    const DrawImage& draw_image) {
  const PaintImage& paint_image = draw_image.paint_image();
  sk_sp<SkImage> image;
  {
    UploadedImages& uploaded = GetUploadedImages();
    base::AutoLock lock(uploaded.lock);
    auto it = uploaded.images.find(KeyFor(paint_image));
    if (it != uploaded.images.end()) {
      image = it->second.image;
    }
  }
  SkSize scale_adjustment = SkSize::Make(1, 1);
  if (image) {
    // The upload can be decoded smaller than the image is.
    if (paint_image.width() > 0 && paint_image.height() > 0) {
      scale_adjustment = SkSize::Make(
          static_cast<float>(image->width()) / paint_image.width(),
          static_cast<float>(image->height()) / paint_image.height());
    }
  } else if (!paint_image.IsLazyGenerated() &&
             !paint_image.IsTextureBacked() &&
             !paint_image.IsPaintWorklet() &&
             !paint_image.IsDeferredPaintRecord()) {
    // An image made from pixels in memory has them already, so reading them
    // decodes nothing.
    image = paint_image.GetSwSkImage();
    if (image && (image->isLazyGenerated() || image->isTextureBacked())) {
      image = nullptr;
    }
  }
  if (!image) {
    return ImageProvider::ScopedResult();
  }
  return ImageProvider::ScopedResult(DecodedDrawImage(
      std::move(image), nullptr, SkSize::Make(0, 0), scale_adjustment,
      draw_image.filter_quality(), /*is_budgeted=*/true));
}

void RecordReplayNoteUnsentFilter(const PaintFilter* filter) {
  // Like a capture, noting a filter is the send's own work while replaying.
  RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteUnsentFilter");
  UnsentFilters().insert(filter);
}

bool RecordReplayIsUnsentFilter(const PaintFilter* filter) {
  return UnsentFilters().count(filter);
}

void RecordReplayClearCapturedImages() {
  UnsentFilters().clear();
  auto& images = CapturedImages();
  for (auto it = images.begin(); it != images.end();) {
    if (it->second.captured && it->second.image) {
      it->second.captured = false;
      ++it;
    } else {
      it = images.erase(it);
    }
  }
}

}  // namespace cc
