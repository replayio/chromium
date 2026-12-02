// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_
#define CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_

#include <memory>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "cc/paint/image_provider.h"
#include "cc/paint/paint_export.h"
#include "gpu/command_buffer/common/mailbox.h"

namespace cc {

// Event-free raster (RECORD_REPLAY_EVENT_FREE_RASTER, a prototype). A recorded
// renderer rasters its tiles in software on a raster worker, and the pixels
// only ever reach the display compositor, which isn't recorded, and replay's
// in-process draw, which runs only when the recorder asks for a paint's pixels.
// So the pixel work runs with recorded events disallowed while recording, and
// a replay skips it: it notes what each tile was rastered from and rasters it
// when a draw first reads the tile.
//
// What raster does that recorded threads can see stays in the recorded run in
// both modes: the image decode cache is asked for every image the raster
// draws, by a walk of the same display list that draws nothing.
CC_PAINT_EXPORT bool RecordReplayEventFreeRaster();

// The decoded images and paint worklet records a raster asks for, taken from
// another image provider ahead of the raster, and handed out to the raster in
// place of that provider. The decode cache's locks on them are released when
// this is destroyed.
class CC_PAINT_EXPORT RecordReplayPrefetchedImageProvider
    : public ImageProvider {
 public:
  RecordReplayPrefetchedImageProvider();
  ~RecordReplayPrefetchedImageProvider() override;

  // Asks |source| for |draw_image| and keeps the result.
  void Prefetch(ImageProvider* source, const DrawImage& draw_image);
  // Replaces the decoded images with copies that don't depend on the decode
  // cache's memory, and drops the cache's locks.
  void DetachFromDecodeCache();

  ScopedResult GetRasterContent(const DrawImage& draw_image) override;

  size_t misses() const { return misses_; }

 private:
  struct Entry;
  std::vector<std::unique_ptr<Entry>> entries_;
  size_t misses_ = 0;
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

// What a tile was rastered from, rastered again into the tile's memory.
class CC_PAINT_EXPORT RecordReplayRasterNote {
 public:
  virtual ~RecordReplayRasterNote() = default;
  virtual void RasterInto(void* memory, size_t stride) = 0;
};

// Notes, keyed by the tile's shared image, are kept when replaying only, and
// only touched with recorded events disallowed.
CC_PAINT_EXPORT void RecordReplaySetRasterNote(
    const gpu::Mailbox& mailbox,
    std::unique_ptr<RecordReplayRasterNote> note);
CC_PAINT_EXPORT void RecordReplayForgetRasterNote(const gpu::Mailbox& mailbox);
// Rasters a note the tile has that wasn't rastered yet. Called by the
// in-process draw before it reads a tile's memory.
CC_PAINT_EXPORT void RecordReplayRasterNoteInto(const gpu::Mailbox& mailbox,
                                                void* memory,
                                                size_t stride);

}  // namespace cc

#endif  // CC_PAINT_RECORD_REPLAY_RASTER_NOTES_H_
