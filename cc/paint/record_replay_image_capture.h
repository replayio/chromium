// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_PAINT_RECORD_REPLAY_IMAGE_CAPTURE_H_
#define CC_PAINT_RECORD_REPLAY_IMAGE_CAPTURE_H_

#include <set>
#include <utility>

#include "base/containers/span.h"
#include "cc/paint/image_provider.h"
#include "cc/paint/paint_export.h"
#include "cc/paint/paint_image.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkPixmap.h"

class SkColorSpace;
class SkYUVAInfo;

namespace cc {

class DrawImage;
class PaintFilter;

// When replaying, Replay draws a compositor frame in-process after the frame
// has been sent to the GPU process, and only if the recorder asks for its
// pixels. The images in the frame's filters are captured as the send
// serializes them (PaintOpWriter), so that drawing never decodes images
// itself: decoding fills caches that recorded threads share.
CC_PAINT_EXPORT void RecordReplaySetCapturingImages(bool capturing);
CC_PAINT_EXPORT bool RecordReplayCapturingImages();
// Images are keyed by their stable ID and the content ID of their default
// frame, which is what PaintOpWriter serializes.
CC_PAINT_EXPORT void RecordReplayCaptureImage(const PaintImage& image,
                                              const SkPixmap& pixmap);
CC_PAINT_EXPORT sk_sp<SkImage> RecordReplayFindCapturedImage(
    const PaintImage& image);
// Drops the images the frame that was sent last didn't capture, and forgets
// its unsent filters.
CC_PAINT_EXPORT void RecordReplayClearCapturedImages();

// A renderer recorded with GPU raster uploads the images it decodes to the
// GPU process. When replaying, each upload's pixels are kept too, at the
// largest size uploaded, for the draw to raster tiles and canvases with. An
// image uploaded as YUV planes is converted to RGB if
// RecordReplayCanConvertYuv() accepts it, and an HDR image's gain map is
// dropped, which draws its SDR base image. The copies are made in an isolated
// draw.
//
// Past a byte budget, the least recently uploaded images that no kept tile or
// canvas history can draw any more, and that the GPU image decode cache no
// longer holds, are dropped. The others are kept even over the budget, so a
// replay's memory grows with what the page keeps on screen and in its
// canvases. An image is found by its stable ID and content ID, so an animated
// image is drawn with the last frame uploaded, which can be newer than the
// frame a tile was rastered with.
using RecordReplayImageKey = std::pair<PaintImage::Id, PaintImage::ContentId>;
CC_PAINT_EXPORT RecordReplayImageKey
RecordReplayImageKeyFor(const PaintImage& image);
// Adds the keys of the images that kept tiles and canvas histories can draw.
// It is called without the store's lock held.
using RecordReplayLiveImagesCollector =
    void (*)(std::set<RecordReplayImageKey>* keys);
CC_PAINT_EXPORT void RecordReplaySetLiveImagesCollector(
    RecordReplayLiveImagesCollector collector);
// The GPU image decode cache dropped an upload of the image.
CC_PAINT_EXPORT void RecordReplayReleaseUploadedImage(PaintImage::Id id);
CC_PAINT_EXPORT void RecordReplayCaptureUploadedImage(const PaintImage& image,
                                                      const SkPixmap& pixmap);
CC_PAINT_EXPORT void RecordReplayCaptureUploadedYuvImage(
    const PaintImage& image,
    const SkYUVAInfo& info,
    base::span<const SkPixmap> planes,
    sk_sp<SkColorSpace> color_space);
// What a replay's draw of a GPU-raster recording rasters |draw_image| with:
// the uploaded copy, scaled to the image's size, or the pixels of an image
// that has them in memory already. Empty for any other image.
CC_PAINT_EXPORT ImageProvider::ScopedResult RecordReplayUploadedImageContent(
    const DrawImage& draw_image);

// A filter the send couldn't serialize reaches viz as no filter at all
// (paint_filter_mojom_traits.cc), and has to be drawn as none. A filter that
// serializes but that viz fails to read would reject the whole frame instead;
// no filter type is known to do that.
CC_PAINT_EXPORT void RecordReplayNoteUnsentFilter(const PaintFilter* filter);
CC_PAINT_EXPORT bool RecordReplayIsUnsentFilter(const PaintFilter* filter);

}  // namespace cc

#endif  // CC_PAINT_RECORD_REPLAY_IMAGE_CAPTURE_H_
