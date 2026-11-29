// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_RASTER_RECORD_REPLAY_GPU_TILES_H_
#define CC_RASTER_RECORD_REPLAY_GPU_TILES_H_

#include "base/memory/scoped_refptr.h"
#include "cc/cc_export.h"
#include "cc/raster/raster_source.h"
#include "cc/paint/scroll_offset_map.h"
#include "gpu/command_buffer/common/mailbox.h"
#include "ui/gfx/geometry/axis_transform2d.h"
#include "ui/gfx/geometry/rect.h"

class SkBitmap;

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

// In an isolated draw when replaying: rasters what |mailbox| was rastered
// from into |bitmap|, allocated at |size|, taking images from
// |image_provider|. Returns false for a mailbox that isn't a noted tile.
CC_EXPORT bool RecordReplayRasterGpuTile(const gpu::Mailbox& mailbox,
                                         const gfx::Size& size,
                                         ImageProvider* image_provider,
                                         SkBitmap* bitmap);

}  // namespace cc

#endif  // CC_RASTER_RECORD_REPLAY_GPU_TILES_H_
