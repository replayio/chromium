// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/paint/record_replay_image_capture.h"

#include <map>
#include <set>
#include <utility>

#include "base/compiler_specific.h"
#include "base/no_destructor.h"
#include "base/record_replay.h"
#include "base/record_replay_isolated_draw_asserts.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/paint_filter.h"
#include "cc/paint/record_replay_isolated_draw.h"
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
  // Taken by the threads that upload images and by the compositor thread that
  // draws, when replaying only, so it isn't ordered.
  base::Lock lock;
  struct Entry {
    sk_sp<SkImage> image;
    uint64_t last_upload;
  };
  std::map<CapturedImageKey, Entry> images GUARDED_BY(lock);
  size_t bytes GUARDED_BY(lock) = 0;
  uint64_t uploads GUARDED_BY(lock) = 0;
};

UploadedImages& GetUploadedImages() {
  static base::NoDestructor<UploadedImages> images;
  return *images;
}

size_t ImageBytes(const sk_sp<SkImage>& image) {
  return image->imageInfo().computeMinByteSize();
}

}  // namespace

void RecordReplayCaptureUploadedImage(const PaintImage& image,
                                      const SkPixmap& pixmap) {
  RecordReplayScopedIsolatedDraw isolated("RecordReplayCaptureUploadedImage");
  UploadedImages& uploaded = GetUploadedImages();
  base::AutoLock lock(uploaded.lock);
  UploadedImages::Entry& entry = uploaded.images[KeyFor(image)];
  entry.last_upload = ++uploaded.uploads;
  if (entry.image && entry.image->width() >= pixmap.width() &&
      entry.image->height() >= pixmap.height()) {
    return;
  }
  if (entry.image) {
    uploaded.bytes -= ImageBytes(entry.image);
  }
  entry.image = SkImages::RasterFromPixmapCopy(pixmap);
  if (!entry.image) {
    uploaded.images.erase(KeyFor(image));
    return;
  }
  uploaded.bytes += ImageBytes(entry.image);
  while (uploaded.bytes > kMaxUploadedImageBytes && uploaded.images.size() > 1) {
    auto oldest = uploaded.images.begin();
    for (auto it = uploaded.images.begin(); it != uploaded.images.end(); ++it) {
      if (it->second.last_upload < oldest->second.last_upload) {
        oldest = it;
      }
    }
    uploaded.bytes -= ImageBytes(oldest->second.image);
    uploaded.images.erase(oldest);
  }
}

sk_sp<SkImage> RecordReplayFindUploadedImage(const PaintImage& image) {
  UploadedImages& uploaded = GetUploadedImages();
  base::AutoLock lock(uploaded.lock);
  auto it = uploaded.images.find(KeyFor(image));
  return it == uploaded.images.end() ? nullptr : it->second.image;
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
