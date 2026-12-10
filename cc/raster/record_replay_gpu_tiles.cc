// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/raster/record_replay_gpu_tiles.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <variant>
#include <vector>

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
#include "cc/paint/record_replay_raster_notes.h"
#include "cc/paint/scroll_offset_map.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkPaint.h"

namespace cc {

namespace {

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

  // These are guarded by the lock in Canvases.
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

struct Canvases {
  // Taken by the main thread for canvases and the threads that release notes,
  // when recording and when replaying. What only a replay does with the notes
  // (folding a canvas's history, drawing) is done in isolated draws with it
  // held, so that the lock also serializes those rasters, and it isn't
  // ordered. A draw of a GPU tile holds it around the raster notes' lock, as
  // the tile can draw canvases.
  base::Lock lock;
  std::map<gpu::Mailbox, scoped_refptr<CanvasNode>> canvases GUARDED_BY(lock);
};

Canvases& GetCanvases() {
  static base::NoDestructor<Canvases> canvases;
  return *canvases;
}

bool RasterResourceLocked(const gpu::Mailbox& mailbox,
                          const gfx::Size& size,
                          ImageProvider* image_provider,
                          int depth,
                          SkBitmap* bitmap);

// Draws the images that are canvases' shared images (a canvas drawn into
// another, say) from their notes, and takes other images from |images|. A
// tile's shared image is never an image a record draws.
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
  Canvases& canvases = GetCanvases();
  canvases.lock.AssertAcquired();
  auto canvas = canvases.canvases.find(mailbox);
  if (canvas != canvases.canvases.end()) {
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
  std::set<const PaintOpBuffer*> buffers;
  // The raster notes' lock is released before the canvases' is taken, which a
  // draw takes first.
  RecordReplayForEachGpuDisplayItemList([&](const DisplayItemList& list) {
    AddImageKeys(list.paint_op_buffer(), &buffers, keys);
  });
  Canvases& canvases = GetCanvases();
  base::AutoLock lock(canvases.lock);
  std::set<const CanvasNode*> nodes;
  for (const auto& [mailbox, head] : canvases.canvases) {
    for (const CanvasNode* node = head.get();
         node && !node->folded && nodes.insert(node).second;
         node = node->prev.get()) {
      if (const PaintRecord* record = std::get_if<PaintRecord>(&node->entry)) {
        AddImageKeys(record->buffer(), &buffers, keys);
      }
    }
  }
}

// What a GPU tile was rastered from. Both modes keep it, so the raster
// source is released at the same points.
class GpuTileRasterNote : public RecordReplayRasterNote {
 public:
  GpuTileRasterNote(scoped_refptr<RasterSource> raster_source,
                    const gfx::Rect& content_rect,
                    const gfx::AxisTransform2d& raster_transform,
                    const RasterSource::PlaybackSettings& settings)
      : raster_source_(std::move(raster_source)),
        content_rect_(content_rect),
        raster_transform_(raster_transform),
        use_lcd_text_(settings.use_lcd_text) {
    if (settings.raster_inducing_scroll_offsets) {
      scroll_offsets_ = *settings.raster_inducing_scroll_offsets;
    }
  }

  bool RasterIntoBitmap(ImageProvider* images, SkBitmap* bitmap) override {
    RasterSource::PlaybackSettings settings;
    settings.use_lcd_text = use_lcd_text_;
    settings.image_provider = images;
    settings.raster_inducing_scroll_offsets = &scroll_offsets_;
    SkCanvas canvas(*bitmap);
    raster_source_->PlaybackToCanvas(
        &canvas, raster_source_->GetContentSize(raster_transform_.scale()),
        content_rect_, content_rect_, raster_transform_, settings);
    return true;
  }

  const DisplayItemList* GpuDisplayItemList() const override {
    return raster_source_->GetDisplayItemList().get();
  }

 private:
  scoped_refptr<RasterSource> raster_source_;
  gfx::Rect content_rect_;
  gfx::AxisTransform2d raster_transform_;
  bool use_lcd_text_;
  ScrollOffsetMap scroll_offsets_;
};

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
    Canvases& canvases = GetCanvases();
    base::AutoLock lock(canvases.lock);
    scoped_refptr<CanvasNode>& head = canvases.canvases[mailbox];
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

std::unique_ptr<RecordReplayRasterNote> RecordReplayGpuTileRasterNote(
    scoped_refptr<RasterSource> raster_source,
    const gfx::Rect& content_rect,
    const gfx::AxisTransform2d& raster_transform,
    const RasterSource::PlaybackSettings& settings) {
  if (RecordReplayKeepingGpuPixels()) {
    RecordReplaySetLiveImagesCollector(&CollectLiveImages);
  }
  return std::make_unique<GpuTileRasterNote>(
      std::move(raster_source), content_rect, raster_transform, settings);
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
    Canvases& canvases = GetCanvases();
    base::AutoLock lock(canvases.lock);
    auto it = canvases.canvases.find(from);
    scoped_refptr<CanvasNode> copy =
        it == canvases.canvases.end() ? nullptr : it->second;
    if (copy) {
      replaced = std::exchange(canvases.canvases[to], std::move(copy));
    } else if (auto old = canvases.canvases.find(to);
               old != canvases.canvases.end()) {
      replaced = std::move(old->second);
      canvases.canvases.erase(old);
    }
  }
  ReleaseChain(std::move(replaced));
}

void RecordReplayForgetGpuCanvas(const gpu::Mailbox& mailbox) {
  scoped_refptr<CanvasNode> forgotten;
  {
    Canvases& canvases = GetCanvases();
    base::AutoLock lock(canvases.lock);
    auto it = canvases.canvases.find(mailbox);
    if (it == canvases.canvases.end()) {
      return;
    }
    forgotten = std::move(it->second);
    canvases.canvases.erase(it);
  }
  ReleaseChain(std::move(forgotten));
}

bool RecordReplayRasterGpuResource(const gpu::Mailbox& mailbox,
                                   const gfx::Size& size,
                                   ImageProvider* image_provider,
                                   SkBitmap* bitmap) {
  Canvases& canvases = GetCanvases();
  base::AutoLock lock(canvases.lock);
  auto canvas = canvases.canvases.find(mailbox);
  if (canvas == canvases.canvases.end()) {
    if (!bitmap->tryAllocN32Pixels(size.width(), size.height())) {
      return false;
    }
    bitmap->eraseColor(SK_ColorTRANSPARENT);
    ResolvingImageProvider resolving(image_provider, /*depth=*/0);
    if (RecordReplayRasterNoteIntoBitmap(mailbox, &resolving, bitmap)) {
      return true;
    }
    bitmap->reset();
  }
  return RasterResourceLocked(mailbox, size, image_provider, /*depth=*/0,
                              bitmap);
}

}  // namespace cc
