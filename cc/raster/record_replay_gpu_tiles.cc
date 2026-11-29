// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/raster/record_replay_gpu_tiles.h"

#include <map>
#include <utility>
#include <vector>

#include "base/no_destructor.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/image_provider.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkCanvas.h"

namespace cc {

namespace {

struct TileRaster {
  scoped_refptr<RasterSource> raster_source;
  gfx::Rect content_rect;
  gfx::Rect playback_rect;
  gfx::AxisTransform2d raster_transform;
  bool use_lcd_text;
  ScrollOffsetMap raster_inducing_scroll_offsets;
};

// A tile partially rastered more often than this is drawn from its last
// rasters only, which can leave parts of it out of date.
constexpr size_t kMaxRastersPerTile = 16;

struct Tiles {
  // Only taken by the compositor thread when recording. The draw that reads
  // the tiles when replaying runs on the same thread, but in an isolated draw,
  // so the lock is not ordered.
  base::Lock lock;
  std::map<gpu::Mailbox, std::vector<TileRaster>> rasters GUARDED_BY(lock);
};

Tiles& GetTiles() {
  static base::NoDestructor<Tiles> tiles;
  return *tiles;
}

}  // namespace

void RecordReplayNoteGpuTile(const gpu::Mailbox& mailbox,
                             scoped_refptr<RasterSource> raster_source,
                             const gfx::Rect& content_rect,
                             const gfx::Rect& playback_rect,
                             bool partial,
                             const gfx::AxisTransform2d& raster_transform,
                             const RasterSource::PlaybackSettings& settings) {
  TileRaster raster{std::move(raster_source),
                    content_rect,
                    playback_rect,
                    raster_transform,
                    settings.use_lcd_text,
                    settings.raster_inducing_scroll_offsets
                        ? *settings.raster_inducing_scroll_offsets
                        : ScrollOffsetMap()};
  // The rasters replaced here are released after the lock is, as their
  // destructors can run arbitrary cleanup.
  std::vector<TileRaster> replaced;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  std::vector<TileRaster>& rasters = tiles.rasters[mailbox];
  if (!partial) {
    replaced = std::move(rasters);
    rasters.clear();
  } else if (rasters.size() == kMaxRastersPerTile) {
    replaced.push_back(std::move(rasters.front()));
    rasters.erase(rasters.begin());
  }
  rasters.push_back(std::move(raster));
}

void RecordReplayForgetGpuTile(const gpu::Mailbox& mailbox) {
  std::vector<TileRaster> forgotten;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  auto it = tiles.rasters.find(mailbox);
  if (it == tiles.rasters.end()) {
    return;
  }
  forgotten = std::move(it->second);
  tiles.rasters.erase(it);
}

bool RecordReplayRasterGpuTile(const gpu::Mailbox& mailbox,
                               const gfx::Size& size,
                               ImageProvider* image_provider,
                               SkBitmap* bitmap) {
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  auto it = tiles.rasters.find(mailbox);
  if (it == tiles.rasters.end() || it->second.empty()) {
    return false;
  }
  if (!bitmap->tryAllocN32Pixels(size.width(), size.height())) {
    return false;
  }
  bitmap->eraseColor(SK_ColorTRANSPARENT);
  SkCanvas canvas(*bitmap);
  for (const TileRaster& raster : it->second) {
    RasterSource::PlaybackSettings settings;
    settings.use_lcd_text = raster.use_lcd_text;
    settings.image_provider = image_provider;
    settings.raster_inducing_scroll_offsets =
        &raster.raster_inducing_scroll_offsets;
    raster.raster_source->PlaybackToCanvas(
        &canvas,
        raster.raster_source->GetContentSize(raster.raster_transform.scale()),
        raster.content_rect, raster.playback_rect, raster.raster_transform,
        settings);
  }
  return true;
}

}  // namespace cc
