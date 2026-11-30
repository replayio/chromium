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
#include "ui/gfx/geometry/size.h"

class SkBitmap;
class SkPixmap;

namespace cc {

class ImageProvider;

// A renderer recorded with GPU raster (RECORD_REPLAY_GPU_RASTER) rasters its
// tiles and accelerated canvases in the GPU process, which a replay doesn't
// have, so a replay's in-process draw has no pixels for them. What each shared
// image was rastered from is kept instead, and a draw rasters it again in
// software.
//
// Notes hold references to recorded objects (raster sources, paint records and
// the images and canvases those draw), so they are taken and released at the
// same points when recording and when replaying, whichever reference is the
// last. Only pixels made from them are kept by a replay alone, in isolated
// draws.
//
// A screenshot is only ever taken of the paint that is finishing (older paints
// are painted again by replaying to them), so the notes describe what each
// shared image holds now, never what it held earlier.
//
// Limitations:
// - Pixels are rastered by Skia on the CPU rather than by the GPU process, so
//   they can differ slightly from what the recording showed (antialiasing,
//   blending, image filtering), though not in content.
// - Nothing notes what WebGL, WebGPU, GPU-decoded video or an OffscreenCanvas
//   on a worker rasters. Those draw as nothing, also where a 2D canvas draws
//   them.
// - A single-buffered (desynchronized) canvas changes its shared image in
//   place, without copy-on-write, so a canvas that drew it earlier draws what
//   it holds now.
// - Folding a canvas's history costs a replay the software raster of what the
//   canvas drew, whether or not the replay takes screenshots.

// Notes that |mailbox| was rastered from |raster_source|: all of it, or only
// |playback_rect| on top of what it had when |partial| is set.
//
// Only the last raster of a tile is kept, and a draw rasters all of the tile
// from it. cc rasters a tile partially only on top of the tile's previous
// content (TryAcquireResourceForPartialRaster checks the content ID), and
// invalidates every rect whose content changed, so the last raster source has
// what the tile shows everywhere. Images are the exception: a checker-imaged
// image a tile was rastered without, or an animated image's frame, is drawn
// from what the replay has for the image, which can be newer than what the
// GPU process drew. RECORD_REPLAY_GPU_TILE_HISTORY, set when recording, keeps
// every raster since a tile's last full one, and a replay draws the tiles whose
// last raster rasters differently from that history in magenta.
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

// An accelerated 2D canvas of |size| rasters what it records into its shared
// image in the GPU process too, on the main thread. Its history is every
// record and pixel write since it was last cleared: |clear| when the image is
// cleared first, and |replaces_all| when written pixels cover all of it.
//
// A canvas that is never cleared would keep its history forever, so it is
// folded once what it holds since the last fold costs more than a budget,
// counted from what the recording has: the bytes of its records and written
// pixels, and the pixels of the images its records draw. When replaying, the
// history is rastered into a bitmap at a fold, in an isolated draw, and in
// both modes it is released there. Folding the entry before the one being
// noted rather than the new one makes sure the images its raster uploads have
// been uploaded (and kept by the replay) first.
CC_EXPORT void RecordReplayNoteGpuCanvasRecord(const gpu::Mailbox& mailbox,
                                               PaintRecord record,
                                               bool clear,
                                               const gfx::Size& size);
// Pixels written to the canvas's image as they are, at |x|, |y|.
CC_EXPORT void RecordReplayNoteGpuCanvasPixels(const gpu::Mailbox& mailbox,
                                               const SkPixmap& pixmap,
                                               int x,
                                               int y,
                                               bool replaces_all,
                                               const gfx::Size& size);
// A copy-on-write copied |from|'s content into |to|. The copy shares its
// history.
CC_EXPORT void RecordReplayCopyGpuCanvas(const gpu::Mailbox& from,
                                         const gpu::Mailbox& to);
// The canvas's shared image is gone.
CC_EXPORT void RecordReplayForgetGpuCanvas(const gpu::Mailbox& mailbox);

// In an isolated draw when replaying: rasters what |mailbox| was rastered
// from into |bitmap|, allocated at |size| (a canvas's own size), taking images
// from |image_provider|, or copies the pixels it was given
// (RecordReplayNoteGpuPixels). An image drawn from another tile or canvas
// (drawImage() of an accelerated canvas, say) is rastered the same way. Returns
// false for a mailbox that is none of those, which includes WebGL and WebGPU
// canvases and videos decoded on the GPU.
CC_EXPORT bool RecordReplayRasterGpuResource(const gpu::Mailbox& mailbox,
                                             const gfx::Size& size,
                                             ImageProvider* image_provider,
                                             SkBitmap* bitmap);

}  // namespace cc

#endif  // CC_RASTER_RECORD_REPLAY_GPU_TILES_H_
