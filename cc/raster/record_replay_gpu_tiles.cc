// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/raster/record_replay_gpu_tiles.h"

#include <map>
#include <utility>
#include <variant>
#include <vector>

#include "base/no_destructor.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/image_provider.h"
#include "cc/paint/record_replay_gpu_pixels.h"
#include "cc/paint/record_replay_isolated_draw.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkPaint.h"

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

// Pixels written to a canvas as they are (putImageData). Only a replay copies
// them, but the entry is noted in both, so that the records around it are
// released at the same points.
struct WrittenPixels {
  sk_sp<SkImage> image;
  SkIPoint at;
};

using CanvasEntry = std::variant<PaintRecord, WrittenPixels>;

struct CanvasRecords {
  std::vector<CanvasEntry> records;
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

static void NoteGpuCanvasEntry(const gpu::Mailbox& mailbox,
                               CanvasEntry entry,
                               bool clear) {
  std::vector<CanvasEntry> replaced;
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
  canvas.records.push_back(std::move(entry));
}

void RecordReplayNoteGpuCanvasRecord(const gpu::Mailbox& mailbox,
                                     PaintRecord record,
                                     bool clear) {
  NoteGpuCanvasEntry(mailbox, std::move(record), clear);
}

void RecordReplayNoteGpuCanvasPixels(const gpu::Mailbox& mailbox,
                                     const SkPixmap& pixmap,
                                     int x,
                                     int y,
                                     bool replaces_all) {
  WrittenPixels pixels{nullptr, SkIPoint::Make(x, y)};
  if (RecordReplayKeepingGpuPixels()) {
    RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteGpuCanvasPixels");
    pixels.image = SkImages::RasterFromPixmapCopy(pixmap);
  }
  NoteGpuCanvasEntry(mailbox, std::move(pixels), replaces_all);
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
  for (const CanvasEntry& entry : canvas.records) {
    if (const PaintRecord* record = std::get_if<PaintRecord>(&entry)) {
      record->Playback(&sk_canvas, params);
      continue;
    }
    const WrittenPixels& pixels = std::get<WrittenPixels>(entry);
    if (!pixels.image) {
      return false;
    }
    // Written pixels replace what the canvas had, whatever its state.
    SkPaint paint;
    paint.setBlendMode(SkBlendMode::kSrc);
    sk_canvas.save();
    sk_canvas.resetMatrix();
    sk_canvas.drawImage(pixels.image, pixels.at.x(), pixels.at.y(),
                        SkSamplingOptions(), &paint);
    sk_canvas.restore();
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
      return RecordReplayGetGpuPixels(mailbox, bitmap);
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
