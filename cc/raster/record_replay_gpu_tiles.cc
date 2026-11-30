// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/raster/record_replay_gpu_tiles.h"

#include <stdlib.h>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <variant>
#include <vector>

#include "base/compiler_specific.h"
#include "base/memory/ref_counted.h"
#include "base/no_destructor.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "cc/paint/display_item_list.h"
#include "cc/paint/draw_image.h"
#include "cc/paint/image_provider.h"
#include "cc/paint/paint_op.h"
#include "cc/paint/paint_op_buffer_iterator.h"
#include "cc/paint/paint_shader.h"
#include "cc/paint/record_replay_gpu_pixels.h"
#include "cc/paint/record_replay_image_capture.h"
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

struct TileNotes {
  TileRaster last;
  // With RECORD_REPLAY_GPU_TILE_HISTORY only: every raster since the last full
  // one.
  std::vector<TileRaster> history;
};

bool KeepingTileHistory() {
  // The recording's environment is what a replay reads, so both keep the same
  // notes.
  static const bool keeping = !!getenv("RECORD_REPLAY_GPU_TILE_HISTORY");
  return keeping;
}

// Pixels written to a canvas as they are (putImageData). Only a replay copies
// them, but the entry is noted in both, so that the records around it are
// released at the same points.
struct WrittenPixels {
  sk_sp<SkImage> image;
  SkIPoint at;
};

// Empty once folded.
using CanvasEntry = std::variant<std::monostate, PaintRecord, WrittenPixels>;

// What a canvas's shared image holds after |entry|, given what it held after
// |prev|. Copy-on-write copies share nodes, so a history is a tree whose
// leaves are the canvases' current content.
class CanvasNode : public base::RefCountedThreadSafe<CanvasNode> {
 public:
  CanvasNode(scoped_refptr<CanvasNode> prev,
             CanvasEntry entry,
             const gfx::Size& size,
             size_t cost)
      : prev(std::move(prev)), entry(std::move(entry)), size(size), cost(cost) {}

  // These are guarded by the lock in Tiles.
  scoped_refptr<CanvasNode> prev;
  CanvasEntry entry;
  gfx::Size size;
  // What this entry and those before it back to the last fold cost.
  size_t cost;
  // Whether this node is where its history was folded, which released |prev|
  // and |entry|. A replay has their pixels in |pixels| then.
  bool folded = false;
  // When replaying only: the canvas's pixels after this entry, for a fold or
  // cached by the last draw.
  SkBitmap pixels;

 private:
  friend class base::RefCountedThreadSafe<CanvasNode>;
  ~CanvasNode();
};

// Releases the nodes only |node| holds one by one rather than recursively, as
// a history can be long.
void ReleaseChain(scoped_refptr<CanvasNode> node) {
  while (node && node->HasOneRef()) {
    scoped_refptr<CanvasNode> prev = std::move(node->prev);
    node = std::move(prev);
  }
}

bool HasReplayPixels(const CanvasEntry& entry) {
  const WrittenPixels* written = std::get_if<WrittenPixels>(&entry);
  return written && written->image;
}

// Releases an entry outside the lock. Only a replay copies written pixels,
// which it frees in an isolated draw.
void ReleaseEntry(CanvasEntry entry) {
  if (HasReplayPixels(entry)) {
    RecordReplayScopedIsolatedDraw isolated("RecordReplayReleaseCanvasEntry");
    std::get<WrittenPixels>(entry).image.reset();
  }
}

CanvasNode::~CanvasNode() {
  if (!pixels.isNull() || HasReplayPixels(entry)) {
    RecordReplayScopedIsolatedDraw isolated("~CanvasNode");
    pixels.reset();
    if (HasReplayPixels(entry)) {
      std::get<WrittenPixels>(entry).image.reset();
    }
  }
  ReleaseChain(std::move(prev));
}

// A history is folded once what it holds since the last fold costs more than
// this, and at most this much is rastered again for a draw.
size_t CanvasHistoryBudget(const gfx::Size& size) {
  constexpr size_t kMinBudget = 8 * 1024 * 1024;
  return std::max(kMinBudget, 2 * 4 * size.Area64());
}

size_t ImageCost(const PaintImage& image) {
  return 4 * static_cast<size_t>(std::max(image.width(), 0)) *
         static_cast<size_t>(std::max(image.height(), 0));
}

size_t RecordCost(const PaintRecord& record) {
  size_t cost = record.bytes_used();
  for (const PaintOp& op : record) {
    if (op.GetType() == PaintOpType::kDrawImage) {
      cost += ImageCost(static_cast<const DrawImageOp&>(op).image);
    } else if (op.GetType() == PaintOpType::kDrawImageRect) {
      cost += ImageCost(static_cast<const DrawImageRectOp&>(op).image);
    }
  }
  return cost;
}

struct Tiles {
  // Taken by the compositor thread for tiles, the main thread for canvases,
  // and the threads that release notes, when recording and when replaying.
  // What only a replay does with the notes (folding a canvas's history,
  // drawing) is done in isolated draws with it held, so that the lock also
  // serializes those rasters, and it isn't ordered.
  base::Lock lock;
  std::map<gpu::Mailbox, TileNotes> tiles GUARDED_BY(lock);
  std::map<gpu::Mailbox, scoped_refptr<CanvasNode>> canvases GUARDED_BY(lock);
};

Tiles& GetTiles() {
  static base::NoDestructor<Tiles> tiles;
  return *tiles;
}

bool RasterResourceLocked(const gpu::Mailbox& mailbox,
                          const gfx::Size& size,
                          ImageProvider* image_provider,
                          int depth,
                          SkBitmap* bitmap);

// Draws the images that are other tiles' or canvases' shared images (a canvas
// drawn into another, say) from their notes, and takes other images from
// |images|.
class ResolvingImageProvider : public ImageProvider {
 public:
  ResolvingImageProvider(ImageProvider* images, int depth)
      : images_(images), depth_(depth) {}

  ScopedResult GetRasterContent(const DrawImage& draw_image) override {
    const PaintImage& image = draw_image.paint_image();
    if (!image.RecordReplayHasMailbox()) {
      return images_->GetRasterContent(draw_image);
    }
    // A canvas can't draw itself, only an earlier copy of itself, so this
    // only guards against what isn't expected.
    constexpr int kMaxDepth = 8;
    SkBitmap bitmap;
    if (depth_ >= kMaxDepth ||
        !RasterResourceLocked(image.GetMailbox(),
                              gfx::Size(image.width(), image.height()),
                              images_, depth_ + 1, &bitmap)) {
      return ScopedResult();
    }
    bitmap.setImmutable();
    SkSize scale_adjustment = SkSize::Make(1, 1);
    if (image.width() > 0 && image.height() > 0) {
      scale_adjustment =
          SkSize::Make(static_cast<float>(bitmap.width()) / image.width(),
                       static_cast<float>(bitmap.height()) / image.height());
    }
    return ScopedResult(DecodedDrawImage(
        bitmap.asImage(), nullptr, SkSize::Make(0, 0), scale_adjustment,
        draw_image.filter_quality(), /*is_budgeted=*/true));
  }

  bool RecordReplaySnapshotsAllFilters() const override {
    return images_->RecordReplaySnapshotsAllFilters();
  }

 private:
  const raw_ptr<ImageProvider> images_;
  const int depth_;
};

// What a fold rasters a canvas's history with.
class UploadedImageProvider : public ImageProvider {
 public:
  ScopedResult GetRasterContent(const DrawImage& draw_image) override {
    return RecordReplayUploadedImageContent(draw_image);
  }
};

void RasterTile(const TileRaster& raster,
                const gfx::Rect& playback_rect,
                ImageProvider* image_provider,
                SkCanvas* canvas) {
  RasterSource::PlaybackSettings settings;
  settings.use_lcd_text = raster.use_lcd_text;
  settings.image_provider = image_provider;
  settings.raster_inducing_scroll_offsets =
      &raster.raster_inducing_scroll_offsets;
  raster.raster_source->PlaybackToCanvas(
      canvas,
      raster.raster_source->GetContentSize(raster.raster_transform.scale()),
      raster.content_rect, playback_rect, raster.raster_transform, settings);
}

bool SamePixels(const SkBitmap& a, const SkBitmap& b) {
  if (a.info() != b.info()) {
    return false;
  }
  const size_t row_bytes = a.info().minRowBytes();
  for (int y = 0; y < a.height(); y++) {
    if (UNSAFE_BUFFERS(memcmp(a.getAddr(0, y), b.getAddr(0, y), row_bytes))) {
      return false;
    }
  }
  return true;
}

bool RasterTileLocked(const TileNotes& notes,
                      const gfx::Size& size,
                      ImageProvider* image_provider,
                      SkBitmap* bitmap) {
  if (!bitmap->tryAllocN32Pixels(size.width(), size.height())) {
    return false;
  }
  bitmap->eraseColor(SK_ColorTRANSPARENT);
  SkCanvas canvas(*bitmap);
  RasterTile(notes.last, notes.last.content_rect, image_provider, &canvas);
  if (notes.history.empty()) {
    return true;
  }
  SkBitmap history;
  if (!history.tryAllocN32Pixels(size.width(), size.height())) {
    return true;
  }
  history.eraseColor(SK_ColorTRANSPARENT);
  SkCanvas history_canvas(history);
  for (const TileRaster& raster : notes.history) {
    RasterTile(raster, raster.playback_rect, image_provider, &history_canvas);
  }
  if (!SamePixels(*bitmap, history)) {
    bitmap->eraseColor(SK_ColorMAGENTA);
  }
  return true;
}

void ApplyCanvasEntry(const CanvasEntry& entry,
                      SkCanvas* canvas,
                      const PlaybackParams& params) {
  if (const PaintRecord* record = std::get_if<PaintRecord>(&entry)) {
    record->Playback(canvas, params);
    return;
  }
  if (const WrittenPixels* written = std::get_if<WrittenPixels>(&entry)) {
    // Written pixels replace what the canvas had, whatever its state.
    SkPaint paint;
    paint.setBlendMode(SkBlendMode::kSrc);
    canvas->save();
    canvas->resetMatrix();
    canvas->drawImage(written->image, written->at.x(), written->at.y(),
                      SkSamplingOptions(), &paint);
    canvas->restore();
  }
}

// Rasters the history up to |node|, starting from the latest pixels a replay
// has for it, and keeps the result on |node|.
bool RasterCanvasLocked(CanvasNode* node,
                        ImageProvider* image_provider,
                        int depth,
                        SkBitmap* bitmap) {
  std::vector<CanvasNode*> entries;
  CanvasNode* start = node;
  while (start->pixels.isNull() && !start->folded && start->prev) {
    entries.push_back(start);
    start = start->prev.get();
  }
  if (start->pixels.isNull()) {
    if (start->folded) {
      // The fold couldn't allocate its pixels.
      return false;
    }
    entries.push_back(start);
  }
  if (entries.empty()) {
    *bitmap = node->pixels;
    return true;
  }
  for (const CanvasNode* entry : entries) {
    if (std::holds_alternative<WrittenPixels>(entry->entry) &&
        !HasReplayPixels(entry->entry)) {
      return false;
    }
  }
  if (!bitmap->tryAllocN32Pixels(node->size.width(), node->size.height())) {
    return false;
  }
  bitmap->eraseColor(SK_ColorTRANSPARENT);
  SkCanvas canvas(*bitmap);
  if (!start->pixels.isNull()) {
    SkPaint paint;
    paint.setBlendMode(SkBlendMode::kSrc);
    canvas.drawImage(start->pixels.asImage(), 0, 0, SkSamplingOptions(),
                     &paint);
  }
  ResolvingImageProvider resolving(image_provider, depth);
  PlaybackParams params(&resolving);
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    ApplyCanvasEntry((*it)->entry, &canvas, params);
  }
  bitmap->setImmutable();
  // Only the latest pixels of a history are kept, besides its fold's.
  if (start != node && !start->folded) {
    start->pixels.reset();
  }
  node->pixels = *bitmap;
  return true;
}

bool RasterResourceLocked(const gpu::Mailbox& mailbox,
                          const gfx::Size& size,
                          ImageProvider* image_provider,
                          int depth,
                          SkBitmap* bitmap) {
  Tiles& tiles = GetTiles();
  tiles.lock.AssertAcquired();
  auto tile = tiles.tiles.find(mailbox);
  if (tile != tiles.tiles.end()) {
    ResolvingImageProvider resolving(image_provider, depth);
    return RasterTileLocked(tile->second, size, &resolving, bitmap);
  }
  auto canvas = tiles.canvases.find(mailbox);
  if (canvas != tiles.canvases.end()) {
    return RasterCanvasLocked(canvas->second.get(), image_provider, depth,
                              bitmap);
  }
  return RecordReplayGetGpuPixels(mailbox, bitmap);
}

// Adds the images |buffer| draws directly, in nested records and in image and
// record shaders. Images in filters aren't found, which leaves those to be
// dropped once the GPU image decode cache drops them too.
void AddImageKeys(const PaintOpBuffer& buffer,
                  std::set<const PaintOpBuffer*>* buffers,
                  std::set<RecordReplayImageKey>* keys) {
  if (!buffers->insert(&buffer).second) {
    return;
  }
  for (const PaintOp& op : buffer) {
    if (op.GetType() == PaintOpType::kDrawImage) {
      keys->insert(RecordReplayImageKeyFor(
          static_cast<const DrawImageOp&>(op).image));
    } else if (op.GetType() == PaintOpType::kDrawImageRect) {
      keys->insert(RecordReplayImageKeyFor(
          static_cast<const DrawImageRectOp&>(op).image));
    } else if (op.GetType() == PaintOpType::kDrawRecord) {
      AddImageKeys(static_cast<const DrawRecordOp&>(op).record.buffer(),
                   buffers, keys);
    }
    if (!op.IsPaintOpWithFlags()) {
      continue;
    }
    const PaintShader* shader =
        static_cast<const PaintOpWithFlags&>(op).flags.getShader();
    if (!shader) {
      continue;
    }
    if (shader->shader_type() == PaintShader::Type::kImage) {
      keys->insert(RecordReplayImageKeyFor(shader->paint_image()));
    } else if (const PaintRecord* record = shader->paint_record()) {
      AddImageKeys(record->buffer(), buffers, keys);
    }
  }
}

// RecordReplayLiveImagesCollector: in the isolated draw of an image capture.
// It only reads the notes.
void CollectLiveImages(std::set<RecordReplayImageKey>* keys) {
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  std::set<const PaintOpBuffer*> buffers;
  auto add_tile = [&](const TileRaster& raster) {
    if (const DisplayItemList* list =
            raster.raster_source->GetDisplayItemList().get()) {
      AddImageKeys(list->paint_op_buffer(), &buffers, keys);
    }
  };
  for (const auto& [mailbox, notes] : tiles.tiles) {
    add_tile(notes.last);
    for (const TileRaster& raster : notes.history) {
      add_tile(raster);
    }
  }
  std::set<const CanvasNode*> nodes;
  for (const auto& [mailbox, head] : tiles.canvases) {
    for (const CanvasNode* node = head.get();
         node && !node->folded && nodes.insert(node).second;
         node = node->prev.get()) {
      if (const PaintRecord* record = std::get_if<PaintRecord>(&node->entry)) {
        AddImageKeys(record->buffer(), &buffers, keys);
      }
    }
  }
}

void NoteGpuCanvasEntry(const gpu::Mailbox& mailbox,
                        CanvasEntry entry,
                        size_t cost,
                        bool clear,
                        const gfx::Size& size) {
  const bool keeping_pixels = RecordReplayKeepingGpuPixels();
  if (keeping_pixels) {
    RecordReplaySetLiveImagesCollector(&CollectLiveImages);
  }
  scoped_refptr<CanvasNode> replaced;
  scoped_refptr<CanvasNode> folded;
  CanvasEntry folded_entry;
  {
    Tiles& tiles = GetTiles();
    base::AutoLock lock(tiles.lock);
    scoped_refptr<CanvasNode>& head = tiles.canvases[mailbox];
    scoped_refptr<CanvasNode> prev = clear ? nullptr : head;
    if (prev && prev->cost > 0 &&
        prev->cost + cost > CanvasHistoryBudget(size)) {
      if (keeping_pixels) {
        RecordReplayScopedIsolatedDraw isolated("RecordReplayFoldGpuCanvas");
        UploadedImageProvider images;
        SkBitmap bitmap;
        if (!RasterCanvasLocked(prev.get(), &images, /*depth=*/0, &bitmap)) {
          prev->pixels.reset();
        }
      }
      folded = std::move(prev->prev);
      folded_entry = std::exchange(prev->entry, CanvasEntry());
      prev->cost = 0;
      prev->folded = true;
    }
    const size_t total = (prev ? prev->cost : 0) + cost;
    replaced = std::move(head);
    head = base::MakeRefCounted<CanvasNode>(std::move(prev), std::move(entry),
                                            size, total);
  }
  ReleaseEntry(std::move(folded_entry));
  ReleaseChain(std::move(folded));
  ReleaseChain(std::move(replaced));
}

}  // namespace

void RecordReplayNoteGpuTile(const gpu::Mailbox& mailbox,
                             scoped_refptr<RasterSource> raster_source,
                             const gfx::Rect& content_rect,
                             const gfx::Rect& playback_rect,
                             bool partial,
                             const gfx::AxisTransform2d& raster_transform,
                             const RasterSource::PlaybackSettings& settings) {
  if (RecordReplayKeepingGpuPixels()) {
    RecordReplaySetLiveImagesCollector(&CollectLiveImages);
  }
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
  TileRaster replaced;
  std::vector<TileRaster> replaced_history;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  TileNotes& notes = tiles.tiles[mailbox];
  if (KeepingTileHistory()) {
    if (!partial) {
      replaced_history = std::move(notes.history);
      notes.history.clear();
    }
    notes.history.push_back(raster);
  }
  replaced = std::move(notes.last);
  notes.last = std::move(raster);
}

void RecordReplayForgetGpuTile(const gpu::Mailbox& mailbox) {
  TileNotes forgotten;
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  auto it = tiles.tiles.find(mailbox);
  if (it == tiles.tiles.end()) {
    return;
  }
  forgotten = std::move(it->second);
  tiles.tiles.erase(it);
}

void RecordReplayNoteGpuCanvasRecord(const gpu::Mailbox& mailbox,
                                     PaintRecord record,
                                     bool clear,
                                     const gfx::Size& size) {
  const size_t cost = RecordCost(record);
  NoteGpuCanvasEntry(mailbox, std::move(record), cost, clear, size);
}

void RecordReplayNoteGpuCanvasPixels(const gpu::Mailbox& mailbox,
                                     const SkPixmap& pixmap,
                                     int x,
                                     int y,
                                     bool replaces_all,
                                     const gfx::Size& size) {
  WrittenPixels pixels{nullptr, SkIPoint::Make(x, y)};
  if (RecordReplayKeepingGpuPixels()) {
    RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteGpuCanvasPixels");
    pixels.image = SkImages::RasterFromPixmapCopy(pixmap);
  }
  NoteGpuCanvasEntry(mailbox, std::move(pixels), pixmap.computeByteSize(),
                     replaces_all, size);
}

void RecordReplayCopyGpuCanvas(const gpu::Mailbox& from,
                               const gpu::Mailbox& to) {
  scoped_refptr<CanvasNode> replaced;
  {
    Tiles& tiles = GetTiles();
    base::AutoLock lock(tiles.lock);
    auto it = tiles.canvases.find(from);
    scoped_refptr<CanvasNode> copy =
        it == tiles.canvases.end() ? nullptr : it->second;
    if (copy) {
      replaced = std::exchange(tiles.canvases[to], std::move(copy));
    } else if (auto old = tiles.canvases.find(to);
               old != tiles.canvases.end()) {
      replaced = std::move(old->second);
      tiles.canvases.erase(old);
    }
  }
  ReleaseChain(std::move(replaced));
}

void RecordReplayForgetGpuCanvas(const gpu::Mailbox& mailbox) {
  scoped_refptr<CanvasNode> forgotten;
  {
    Tiles& tiles = GetTiles();
    base::AutoLock lock(tiles.lock);
    auto it = tiles.canvases.find(mailbox);
    if (it == tiles.canvases.end()) {
      return;
    }
    forgotten = std::move(it->second);
    tiles.canvases.erase(it);
  }
  ReleaseChain(std::move(forgotten));
}

bool RecordReplayRasterGpuResource(const gpu::Mailbox& mailbox,
                                   const gfx::Size& size,
                                   ImageProvider* image_provider,
                                   SkBitmap* bitmap) {
  Tiles& tiles = GetTiles();
  base::AutoLock lock(tiles.lock);
  return RasterResourceLocked(mailbox, size, image_provider, /*depth=*/0,
                              bitmap);
}

}  // namespace cc
