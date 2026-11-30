// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_RASTER_RECORD_REPLAY_GPU_TILES_H_
#define CC_RASTER_RECORD_REPLAY_GPU_TILES_H_

#include "base/memory/scoped_refptr.h"
#include "cc/cc_export.h"
#include "cc/raster/raster_source.h"
#include "cc/paint/paint_record.h"
#include "cc/paint/scroll_offset_map.h"
#include "gpu/command_buffer/common/mailbox.h"
#include "ui/gfx/geometry/axis_transform2d.h"
#include "ui/gfx/geometry/rect.h"

class SkBitmap;
class SkPixmap;

namespace cc {

class ImageProvider;

// A renderer recorded with GPU raster (RECORD_REPLAY_GPU_RASTER) rasters its
// tiles in the GPU process, which a replay doesn't have, so a replay's
// in-process draw has no pixels for them. What each tile's shared image was
// rastered from is kept instead, and a draw rasters it again in software.
//
// Tiles are noted and forgotten on the compositor thread, when recording and
// when replaying, so the raster sources they hold are released by the same
// thread at the same points in both, whichever reference is the last.

// Notes that |mailbox| was rastered from |raster_source|: all of it, or only
// |playback_rect| on top of what it had when |partial| is set.
CC_EXPORT void RecordReplayNoteGpuTile(
    const gpu::Mailbox& mailbox,
    scoped_refptr<RasterSource> raster_source,
    const gfx::Rect& content_rect,
    const gfx::Rect& playback_rect,
    bool partial,
    const gfx::AxisTransform2d& raster_transform,
    const RasterSource::PlaybackSettings& settings);

// The shared image is gone.
CC_EXPORT void RecordReplayForgetGpuTile(const gpu::Mailbox& mailbox);

// An accelerated 2D canvas rasters what it records into its shared image in
// the GPU process too. Its records are noted the same way, on the main thread:
// |clear| when the image is cleared first, and a copy-on-write copies the notes
// of the image it copies.
CC_EXPORT void RecordReplayNoteGpuCanvasRecord(const gpu::Mailbox& mailbox,
                                               PaintRecord record,
                                               bool clear);
// Pixels written to the canvas's image as they are, at |x|, |y|. They
// replace everything it had when |replaces_all| is set.
CC_EXPORT void RecordReplayNoteGpuCanvasPixels(const gpu::Mailbox& mailbox,
                                               const SkPixmap& pixmap,
                                               int x,
                                               int y,
                                               bool replaces_all);
CC_EXPORT void RecordReplayCopyGpuCanvas(const gpu::Mailbox& from,
                                         const gpu::Mailbox& to);

// In an isolated draw when replaying: rasters what |mailbox| was rastered
// from into |bitmap|, allocated at |size|, taking images from
// |image_provider|, or copies the pixels it was given
// (RecordReplayNoteGpuPixels). Returns false for a mailbox that is none of
// those.
CC_EXPORT bool RecordReplayRasterGpuResource(const gpu::Mailbox& mailbox,
                                         const gfx::Size& size,
                                         ImageProvider* image_provider,
                                         SkBitmap* bitmap);

}  // namespace cc

#endif  // CC_RASTER_RECORD_REPLAY_GPU_TILES_H_
