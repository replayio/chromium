// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_PAINT_RECORD_REPLAY_GPU_PIXELS_H_
#define CC_PAINT_RECORD_REPLAY_GPU_PIXELS_H_

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "cc/paint/paint_export.h"
#include "gpu/command_buffer/common/mailbox.h"
#include "third_party/skia/include/core/SkPixmap.h"
#include "ui/gfx/geometry/size.h"

class SkBitmap;
class SkYUVAInfo;

namespace cc {

// A renderer recorded with GPU raster uploads some pixels to the GPU process
// as they are, rather than rastering them there: UI resources such as
// scrollbars, and video frames. A replay keeps a copy of what each shared image
// was last given, for the in-process draw to read.
//
// Only a replay keeps pixels, and the copies are made in an isolated draw. They
// hold no references to recorded objects, so the recording doesn't need them.
CC_PAINT_EXPORT bool RecordReplayKeepingGpuPixels();

// Turns what a shared image was given into the pixels it holds, in an isolated
// draw, allocating |bitmap|.
using RecordReplayGpuPixelsProducer = base::RepeatingCallback<bool(SkBitmap*)>;

// Notes that |mailbox| now holds |pixmap|, scaled to |size|.
CC_PAINT_EXPORT void RecordReplayNoteGpuPixels(const gpu::Mailbox& mailbox,
                                               const SkPixmap& pixmap,
                                               const gfx::Size& size);
CC_PAINT_EXPORT void RecordReplayNoteGpuPixels(
    const gpu::Mailbox& mailbox,
    RecordReplayGpuPixelsProducer producer);
CC_PAINT_EXPORT void RecordReplayForgetGpuPixels(const gpu::Mailbox& mailbox);

// Returns false for a mailbox that wasn't given pixels.
CC_PAINT_EXPORT bool RecordReplayGetGpuPixels(const gpu::Mailbox& mailbox,
                                              SkBitmap* bitmap);

// Decoded images and video frames can be uploaded as YUV planes, which a
// replay converts to RGB on the CPU. Only opaque 8-bit planes are converted:
// Y, U and V apart or with U and V interleaved, subsampled 4:2:0, 4:2:2 or
// 4:4:4, in a color space libyuv has a matrix for, and not rotated by an
// encoded origin.
CC_PAINT_EXPORT bool RecordReplayCanConvertYuv(
    const SkYUVAInfo& info,
    base::span<const SkPixmap> planes);
// Allocates |bitmap| opaque, at the size of |info|.
CC_PAINT_EXPORT bool RecordReplayConvertYuv(const SkYUVAInfo& info,
                                            base::span<const SkPixmap> planes,
                                            SkBitmap* bitmap);

}  // namespace cc

#endif  // CC_PAINT_RECORD_REPLAY_GPU_PIXELS_H_
