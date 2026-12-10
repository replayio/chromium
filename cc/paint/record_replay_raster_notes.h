// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_
#define CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_

#include <memory>
#include <vector>

#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"
#include "cc/paint/image_provider.h"
#include "cc/paint/paint_export.h"
#include "gpu/command_buffer/common/mailbox.h"

class SkBitmap;

namespace cc {

class DisplayItemList;

// Event-free raster (the "event-free-raster" feature). A recorded renderer
// rasters its tiles in software on a raster worker, and the pixels only ever
// reach the display compositor, which isn't recorded, and replay's in-process
// draw, which runs only when the recorder asks for a paint's pixels. So the
// pixel work runs with recorded events disallowed while recording, and
// a replay skips it: it notes what each tile was rastered from and rasters it
// when a draw first reads the tile. A tile is always rastered in full, so a
// note never depends on what the tile held before.
//
// What raster does that recorded threads can see stays in the recorded run in
// both modes: the image decode cache is asked for every image the raster
// draws, by a walk of the same display list that draws nothing, and its locks
// are released in the same order. Both modes also keep the raster source of
// each tile's last raster until the tile is rastered again or destroyed, so
// display lists are destroyed at the same points.
//
// Limitations: each tile keeps the raster source of its last raster, in both
// modes, so a raster source no tile shows any more lives until its tiles are
// rastered again. A replay also copies each decoded image the notes draw, once
// for all the notes that draw it, and keeps the copy until the first tile
// raster after its last note was rastered, replaced or destroyed. Images inside
// paint worklet records aren't prefetched, so neither mode draws them.
//
// GPU raster keeps the same notes in both modes. During replay, their pixels
// are reconstructed in software instead of being read from the GPU process.
CC_PAINT_EXPORT bool RecordReplayEventFreeRaster();

// The decoded images and paint worklet records a raster asks for, taken from
// another image provider ahead of the raster, and handed out to the raster in
// place of that provider. The decode cache's locks on them are released by
// ReleaseDecodeCache().
class CC_PAINT_EXPORT RecordReplayPrefetchedImageProvider
    : public ImageProvider {
 public:
  RecordReplayPrefetchedImageProvider();
  ~RecordReplayPrefetchedImageProvider() override;

  // Asks |source| for |draw_image| and keeps the result.
  void Prefetch(ImageProvider* source, const DrawImage& draw_image);
  // Copies the decoded images, so that they don't depend on the decode
  // cache's memory. Replaying only, with recorded events disallowed.
  void CopyDecodedImages();
  // Drops the decode cache's locks and images, in the order they were asked
  // for. Both modes call it at the same point, with events allowed.
  void ReleaseDecodeCache();

  ScopedResult GetRasterContent(const DrawImage& draw_image) override;

 private:
  struct Entry;
  std::vector<std::unique_ptr<Entry>> entries_;
};

// An image provider that forwards to another one, keeping what it hands out in
// a RecordReplayPrefetchedImageProvider.
class CC_PAINT_EXPORT RecordReplayPrefetchingImageProvider
    : public ImageProvider {
 public:
  RecordReplayPrefetchingImageProvider(
      ImageProvider* source,
      RecordReplayPrefetchedImageProvider* prefetched);
  ~RecordReplayPrefetchingImageProvider() override;

  ScopedResult GetRasterContent(const DrawImage& draw_image) override;

 private:
  raw_ptr<ImageProvider> source_;
  raw_ptr<RecordReplayPrefetchedImageProvider> prefetched_;
};

// What a tile was rastered from. A replay that skipped the raster rasters it
// into the tile's memory.
class CC_PAINT_EXPORT RecordReplayRasterNote {
 public:
  // Destroyed with recorded events allowed.
  virtual ~RecordReplayRasterNote() = default;
  // Whether the tile's memory still lacks the note's pixels.
  virtual bool NeedsRaster() const;
  // Called with recorded events disallowed.
  virtual void RasterInto(void* memory, size_t stride);
  virtual bool RasterIntoBitmap(ImageProvider* images, SkBitmap* bitmap);
  virtual const DisplayItemList* GpuDisplayItemList() const;
};

// Notes are keyed by the tile's shared image. Notes are destroyed with
// recorded events allowed, on the compositor thread in both modes: forgetting
// one, which callers do there, destroys it, and setting one returns the note it
// replaces for the caller to destroy there.
CC_PAINT_EXPORT std::unique_ptr<RecordReplayRasterNote>
RecordReplaySetRasterNote(
    const gpu::Mailbox& mailbox,
    std::unique_ptr<RecordReplayRasterNote> note);
CC_PAINT_EXPORT void RecordReplayForgetRasterNote(const gpu::Mailbox& mailbox);
// Rasters a note that the tile's memory lacks. Called by the in-process draw,
// with recorded events disallowed, before it reads a tile's memory.
CC_PAINT_EXPORT void RecordReplayRasterNoteInto(const gpu::Mailbox& mailbox,
                                                void* memory,
                                                size_t stride);
CC_PAINT_EXPORT bool RecordReplayRasterNoteIntoBitmap(
    const gpu::Mailbox& mailbox,
    ImageProvider* images,
    SkBitmap* bitmap);
// Visits display lists with the registry lock held. The visitor must not take
// a lock used by rasterization.
CC_PAINT_EXPORT void RecordReplayForEachGpuDisplayItemList(
    base::FunctionRef<void(const DisplayItemList&)> visit);

}  // namespace cc

#endif  // CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_
