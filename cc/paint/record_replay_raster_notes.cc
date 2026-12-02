// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cc/paint/record_replay_raster_notes.h"

#include <cstdlib>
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
  // A replay reads the recorded environment, so it agrees with its recording.
  static const bool requested = !!getenv("RECORD_REPLAY_EVENT_FREE_RASTER");
  return requested && recordreplay::IsRecordingOrReplaying();
}

struct RecordReplayPrefetchedImageProvider::Entry {
  explicit Entry(const DrawImage& draw_image)
      : frame_key(draw_image.frame_key()),
        src_rect(draw_image.src_rect()),
        scale(draw_image.scale()),
        filter_quality(draw_image.filter_quality()),
        use_dark_mode(draw_image.use_dark_mode()) {}

  PaintImage::FrameKey frame_key;
  SkIRect src_rect;
  SkSize scale;
  PaintFlags::FilterQuality filter_quality;
  bool use_dark_mode;

  // Holds the decode cache's lock on the image until DetachFromDecodeCache().
  ScopedResult source_result;
  std::optional<DecodedDrawImage> image;
  std::optional<PaintRecord> record;
  bool handed_out = false;

  bool Matches(const DrawImage& draw_image) const {
    return frame_key == draw_image.frame_key() &&
           src_rect == draw_image.src_rect() &&
           scale == draw_image.scale() &&
           filter_quality == draw_image.filter_quality() &&
           use_dark_mode == draw_image.use_dark_mode();
  }
};

RecordReplayPrefetchedImageProvider::RecordReplayPrefetchedImageProvider() =
    default;
RecordReplayPrefetchedImageProvider::~RecordReplayPrefetchedImageProvider() =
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

void RecordReplayPrefetchedImageProvider::DetachFromDecodeCache() {
  // Copies are made in an isolated draw: they are a replay's own memory and
  // Skia work, which a recording never does.
  {
    RecordReplayScopedIsolatedDraw isolated("RecordReplayDetachRasterImages");
    for (auto& entry : entries_) {
      if (!entry->image || !entry->image->image()) {
        continue;
      }
      const DecodedDrawImage& decoded = *entry->image;
      SkPixmap pixmap;
      sk_sp<SkImage> copy;
      if (decoded.image()->peekPixels(&pixmap)) {
        copy = SkImages::RasterFromPixmapCopy(pixmap);
      } else {
        copy = decoded.image()->makeRasterImage(nullptr);
      }
      entry->image = DecodedDrawImage(
          std::move(copy), decoded.gainmap_image(),
          decoded.dark_mode_color_filter(), decoded.src_rect_offset(),
          decoded.scale_adjustment(), decoded.filter_quality(),
          decoded.is_budgeted());
    }
  }
  // The cache's locks are dropped with events allowed, where a recording that
  // rastered drops them too.
  for (auto& entry : entries_) {
    entry->source_result = ScopedResult();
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
    misses_++;
    return ScopedResult();
  }
  found->handed_out = true;
  if (found->record) {
    return ScopedResult(found->record);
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

namespace {

struct RasterNotes {
  // Taken when replaying only, with recorded events disallowed, so it isn't
  // ordered.
  base::Lock lock;
  struct Note {
    std::unique_ptr<RecordReplayRasterNote> note;
    bool rastered = false;
  };
  std::map<gpu::Mailbox, Note> notes GUARDED_BY(lock);
};

RasterNotes& GetRasterNotes() {
  static base::NoDestructor<RasterNotes> notes;
  return *notes;
}

}  // namespace

void RecordReplaySetRasterNote(const gpu::Mailbox& mailbox,
                               std::unique_ptr<RecordReplayRasterNote> note) {
  std::unique_ptr<RecordReplayRasterNote> replaced;
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  RasterNotes::Note& entry = notes.notes[mailbox];
  replaced = std::move(entry.note);
  entry.note = std::move(note);
  entry.rastered = false;
}

void RecordReplayForgetRasterNote(const gpu::Mailbox& mailbox) {
  std::unique_ptr<RecordReplayRasterNote> forgotten;
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  auto it = notes.notes.find(mailbox);
  if (it != notes.notes.end()) {
    forgotten = std::move(it->second.note);
    notes.notes.erase(it);
  }
}

void RecordReplayRasterNoteInto(const gpu::Mailbox& mailbox,
                                void* memory,
                                size_t stride) {
  RasterNotes& notes = GetRasterNotes();
  base::AutoLock lock(notes.lock);
  auto it = notes.notes.find(mailbox);
  if (it == notes.notes.end() || it->second.rastered || !it->second.note) {
    return;
  }
  it->second.note->RasterInto(memory, stride);
  it->second.rastered = true;
}

}  // namespace cc
