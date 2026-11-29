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

// A canvas that is never cleared is drawn from its last records only.
constexpr size_t kMaxRecordsPerCanvas = 64;

struct CanvasRecords {
  std::vector<PaintRecord> records;
};

struct Tiles {
  // Only taken by the compositor thread when recording. The draw that reads
  // the tiles when replaying runs on the same thread, but in an isolated draw,
  // so the lock is not ordered.
  base::Lock lock;
  std::map<gpu::Mailbox, std::vector<TileRaster>> rasters GUARDED_BY(lock);
  std::map<gpu::Mailbox, CanvasRecords> canvases GUARDED_BY(lock);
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

void RecordReplayNoteGpuCanvasRecord(const gpu::Mailbox& mailbox,
                                     PaintRecord record,
                                     bool clear) {
  std::vector<PaintRecord> replaced;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  CanvasRecords& canvas = tiles.canvases[mailbox];
  if (clear) {
    replaced = std::move(canvas.records);
    canvas.records.clear();
  } else if (canvas.records.size() == kMaxRecordsPerCanvas) {
    replaced.push_back(std::move(canvas.records.front()));
    canvas.records.erase(canvas.records.begin());
  }
  canvas.records.push_back(std::move(record));
}

void RecordReplayCopyGpuCanvas(const gpu::Mailbox& from,
                               const gpu::Mailbox& to) {
  CanvasRecords replaced;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  auto it = tiles.canvases.find(from);
  CanvasRecords copy;
  if (it != tiles.canvases.end()) {
    copy = it->second;
  }
  replaced = std::move(tiles.canvases[to]);
  tiles.canvases[to] = std::move(copy);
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

static bool RasterGpuCanvas(const CanvasRecords& canvas,
                            const gfx::Size& size,
                            ImageProvider* image_provider,
                            SkBitmap* bitmap) {
  if (!bitmap->tryAllocN32Pixels(size.width(), size.height())) {
    return false;
  }
  bitmap->eraseColor(SK_ColorTRANSPARENT);
  SkCanvas sk_canvas(*bitmap);
  PlaybackParams params(image_provider);
  for (const PaintRecord& record : canvas.records) {
    record.Playback(&sk_canvas, params);
  }
  return true;
}

bool RecordReplayRasterGpuResource(const gpu::Mailbox& mailbox,
                                   const gfx::Size& size,
                                   ImageProvider* image_provider,
                                   SkBitmap* bitmap) {
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  auto it = tiles.rasters.find(mailbox);
  if (it == tiles.rasters.end() || it->second.empty()) {
    auto canvas = tiles.canvases.find(mailbox);
    if (canvas == tiles.canvases.end()) {
      return false;
    }
    return RasterGpuCanvas(canvas->second, size, image_provider, bitmap);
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
