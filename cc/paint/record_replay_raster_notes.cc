// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/paint/record_replay_raster_notes.h"

#include <map>
#include <optional>

#include "base/no_destructor.h"
#include "base/record_replay.h"
#include "base/synchronization/lock.h"
#include "cc/paint/record_replay_isolated_draw.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkPixmap.h"

namespace cc {

bool RecordReplayEventFreeRaster() {
  // On unless RECORD_REPLAY_DISABLE_FEATURES names it. The driver reads that
  // from the recorded environment, so a replay agrees with its recording. A
  // replay rasters notes in its in-process draw, so it needs that draw to run
  // with recorded events disallowed too.
  static const bool enabled =
      recordreplay::IsRecordingOrReplaying("event-free-raster") &&
      recordreplay::IsRecordingOrReplaying("event-free-draw");
  return enabled;
}

struct RecordReplayPrefetchedImageProvider::Entry {
  explicit Entry(const DrawImage& draw_image)
      : stable_id(draw_image.paint_image().stable_id()),
        frame_key(FrameKeyOf(draw_image)),
        src_rect(draw_image.src_rect()),
        scale(draw_image.scale()),
        filter_quality(draw_image.filter_quality()),
        use_dark_mode(draw_image.use_dark_mode()) {}

  // A paint worklet's image has no frame key.
  static std::optional<PaintImage::FrameKey> FrameKeyOf(
      const DrawImage& draw_image) {
    if (draw_image.paint_image().IsPaintWorklet()) {
      return std::nullopt;
    }
    return draw_image.frame_key();
  }

  PaintImage::Id stable_id;
  std::optional<PaintImage::FrameKey> frame_key;
  SkIRect src_rect;
  SkSize scale;
  PaintFlags::FilterQuality filter_quality;
  bool use_dark_mode;

  // Holds the decode cache's lock on the image until ReleaseDecodeCache().
  ScopedResult source_result;
  std::optional<DecodedDrawImage> image;
  // A replay's own copy of |image|, made with recorded events disallowed.
  std::optional<DecodedDrawImage> copy;
  std::optional<PaintRecord> record;
  bool handed_out = false;

  bool Matches(const DrawImage& draw_image) const {
    return stable_id == draw_image.paint_image().stable_id() &&
           frame_key == FrameKeyOf(draw_image) &&
           src_rect == draw_image.src_rect() &&
           scale == draw_image.scale() &&
           filter_quality == draw_image.filter_quality() &&
           use_dark_mode == draw_image.use_dark_mode();
  }
};

RecordReplayPrefetchedImageProvider::RecordReplayPrefetchedImageProvider() =
    default;

void RecordReplayPrefetchedImageProvider::Prefetch(
    ImageProvider* source,
    const DrawImage& draw_image) {
  auto entry = std::make_unique<Entry>(draw_image);
  entry->source_result = source->GetRasterContent(draw_image);
  if (entry->source_result.has_paint_record()) {
    entry->record = entry->source_result.ReleaseAsRecord();
  } else if (entry->source_result) {
    entry->image = entry->source_result.decoded_image();
  }
  entries_.push_back(std::move(entry));
}

RecordReplayPrefetchedImageProvider::~RecordReplayPrefetchedImageProvider() {
  // Copies are a replay's own memory and Skia objects.
  bool has_copies = false;
  for (auto& entry : entries_) {
    has_copies |= entry->copy.has_value();
  }
  if (has_copies && !SkRecordReplayInIsolatedDraw()) {
    RecordReplayScopedIsolatedDraw isolated("RecordReplayDropRasterImages");
    entries_.clear();
  }
}

namespace {

// A replay's copies of decoded images, keyed by the unique ID of the decode
// cache's image, which no other image reuses. Every tile an image covers
// prefetches the same decoded image, so the notes of all those tiles share one
// copy instead of each copying the whole image on every raster. A copy is
// dropped once no note holds it.
struct RecordReplayImageCopies {
  base::Lock lock;
  std::map<uint32_t, sk_sp<SkImage>> copies GUARDED_BY(lock);
};

RecordReplayImageCopies& GetImageCopies() {
  static base::NoDestructor<RecordReplayImageCopies> copies;
  return *copies;
}

sk_sp<SkImage> RecordReplayCopyImage(
    std::map<uint32_t, sk_sp<SkImage>>& copies,
    const sk_sp<SkImage>& image) {
  if (!image) {
    return nullptr;
  }
  sk_sp<SkImage>& copy = copies[image->uniqueID()];
  if (!copy) {
    SkPixmap pixmap;
    copy = image->peekPixels(&pixmap) ? SkImages::RasterFromPixmapCopy(pixmap)
                                      : image->makeRasterImage(nullptr);
  }
  return copy;
}

}  // namespace

void RecordReplayPrefetchedImageProvider::CopyDecodedImages() {
  RecordReplayScopedIsolatedDraw isolated("RecordReplayCopyRasterImages");
  RecordReplayImageCopies& shared = GetImageCopies();
  base::AutoLock lock(shared.lock);
  // Only this map hands out references to a copy, so one that only the map
  // holds can't be taken again by a note on another thread.
  std::erase_if(shared.copies, [](const auto& item) {
    return !item.second || item.second->unique();
  });
  for (auto& entry : entries_) {
    if (!entry->image || !entry->image->image()) {
      continue;
    }
    // The gainmap's pixels are in the decode cache's memory too.
    const DecodedDrawImage& decoded = *entry->image;
    entry->copy = DecodedDrawImage(
        RecordReplayCopyImage(shared.copies, decoded.image()),
        RecordReplayCopyImage(shared.copies, decoded.gainmap_image()),
        decoded.dark_mode_color_filter(), decoded.src_rect_offset(),
        decoded.scale_adjustment(), decoded.filter_quality(),
        decoded.is_budgeted());
  }
}

void RecordReplayPrefetchedImageProvider::ReleaseDecodeCache() {
  for (auto& entry : entries_) {
    entry->source_result = ScopedResult();
    entry->image.reset();
  }
}

ImageProvider::ScopedResult
RecordReplayPrefetchedImageProvider::GetRasterContent(
    const DrawImage& draw_image) {
  Entry* found = nullptr;
  for (auto& entry : entries_) {
    if (entry->Matches(draw_image)) {
      if (!entry->handed_out) {
        found = entry.get();
        break;
      }
      if (!found) {
        found = entry.get();
      }
    }
  }
  if (!found) {
    return ScopedResult();
  }
  found->handed_out = true;
  if (found->record) {
    return ScopedResult(found->record);
  }
  if (found->copy) {
    return ScopedResult(*found->copy);
  }
  if (found->image) {
    return ScopedResult(*found->image);
  }
  return ScopedResult();
}

RecordReplayPrefetchingImageProvider::RecordReplayPrefetchingImageProvider(
    ImageProvider* source,
    RecordReplayPrefetchedImageProvider* prefetched)
    : source_(source), prefetched_(prefetched) {}

RecordReplayPrefetchingImageProvider::~RecordReplayPrefetchingImageProvider() =
    default;

ImageProvider::ScopedResult
RecordReplayPrefetchingImageProvider::GetRasterContent(
    const DrawImage& draw_image) {
  // The walk that prefetches draws nothing, so it needs no content back.
  prefetched_->Prefetch(source_, draw_image);
  return ScopedResult();
}

bool RecordReplayRasterNote::NeedsRaster() const {
  return false;
}

void RecordReplayRasterNote::RasterInto(void* memory, size_t stride) {}

bool RecordReplayRasterNote::RasterIntoBitmap(ImageProvider* images,
                                              SkBitmap* bitmap) {
  return false;
}

const DisplayItemList* RecordReplayRasterNote::GpuDisplayItemList() const {
  return nullptr;
}

namespace {

struct RasterNotes {
  // Isn't ordered: what it guards never reaches recorded state. A replay holds
  // it while it rasters a note, so a raster worker setting a note, or the
  // compositor thread forgetting one, waits for that raster. The raster shares
  // no ordered-lock state with recorded threads, so it never waits for them.
  // A GPU tile's draw holds the lock of the GPU canvas notes around this one
  // (cc/raster/record_replay_gpu_tiles.cc), so nothing holding this one may
  // take that.
  base::Lock lock;
  std::map<gpu::Mailbox, std::unique_ptr<RecordReplayRasterNote>> notes
      GUARDED_BY(lock);
};

RasterNotes& GetRasterNotes() {
  static base::NoDestructor<RasterNotes> notes;
  return *notes;
}

}  // namespace

std::unique_ptr<RecordReplayRasterNote> RecordReplaySetRasterNote(
    const gpu::Mailbox& mailbox,
    std::unique_ptr<RecordReplayRasterNote> note) {
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  std::unique_ptr<RecordReplayRasterNote>& entry = notes.notes[mailbox];
  std::unique_ptr<RecordReplayRasterNote> replaced = std::move(entry);
  entry = std::move(note);
  return replaced;
}

void RecordReplayForgetRasterNote(const gpu::Mailbox& mailbox) {
  std::unique_ptr<RecordReplayRasterNote> forgotten;
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  auto it = notes.notes.find(mailbox);
  if (it != notes.notes.end()) {
    forgotten = std::move(it->second);
    notes.notes.erase(it);
  }
}

void RecordReplayRasterNoteInto(const gpu::Mailbox& mailbox,
                                void* memory,
                                size_t stride) {
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  auto it = notes.notes.find(mailbox);
  if (it != notes.notes.end() && it->second->NeedsRaster()) {
    it->second->RasterInto(memory, stride);
  }
}

bool RecordReplayRasterNoteIntoBitmap(const gpu::Mailbox& mailbox,
                                      ImageProvider* images,
                                      SkBitmap* bitmap) {
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  auto it = notes.notes.find(mailbox);
  return it != notes.notes.end() &&
         it->second->RasterIntoBitmap(images, bitmap);
}

void RecordReplayForEachGpuDisplayItemList(
    base::FunctionRef<void(const DisplayItemList&)> visit) {
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  for (const auto& [mailbox, note] : notes.notes) {
    if (const DisplayItemList* list = note->GpuDisplayItemList()) {
      visit(*list);
    }
  }
}

}  // namespace cc
