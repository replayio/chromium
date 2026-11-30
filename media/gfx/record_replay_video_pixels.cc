// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "media/gfx/record_replay_video_pixels.h"

#include <array>
#include <utility>
#include <vector>

#include "base/compiler_specific.h"
#include "base/functional/bind.h"
#include "base/memory/ref_counted.h"
#include "cc/paint/record_replay_gpu_pixels.h"
#include "cc/paint/record_replay_isolated_draw.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkYUVAPixmaps.h"

namespace media {

namespace {

struct VideoPlanes : public base::RefCountedThreadSafe<VideoPlanes> {
  SkYUVAInfo info;
  int num_planes = 0;
  std::array<std::vector<uint8_t>, SkYUVAInfo::kMaxPlanes> data;
  std::array<SkPixmap, SkYUVAInfo::kMaxPlanes> pixmaps;

 private:
  friend class base::RefCountedThreadSafe<VideoPlanes>;
  ~VideoPlanes() = default;
};

bool ConvertPlanes(scoped_refptr<VideoPlanes> planes, SkBitmap* bitmap) {
  return cc::RecordReplayConvertYuv(planes->info, planes->pixmaps, bitmap);
}

}  // namespace

void RecordReplayNoteVideoPixels(const gpu::Mailbox& mailbox,
                                 const SkYUVAPixmaps& pixmaps) {
  if (!cc::RecordReplayKeepingGpuPixels()) {
    return;
  }
  const SkYUVAInfo& info = pixmaps.yuvaInfo();
  if (!cc::RecordReplayCanConvertYuv(info, pixmaps.planes())) {
    cc::RecordReplayForgetGpuPixels(mailbox);
    return;
  }
  cc::RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteVideoPixels");
  auto planes = base::MakeRefCounted<VideoPlanes>();
  planes->info = info;
  planes->num_planes = info.numPlanes();
  for (int i = 0; i < planes->num_planes; i++) {
    const SkPixmap& plane = pixmaps.plane(i);
    const size_t row_bytes = plane.info().minRowBytes();
    planes->data[i].resize(row_bytes * plane.height());
    for (int y = 0; y < plane.height(); y++) {
      UNSAFE_BUFFERS(memcpy(planes->data[i].data() + y * row_bytes,
                            plane.addr(0, y), row_bytes));
    }
    planes->pixmaps[i] =
        SkPixmap(plane.info(), planes->data[i].data(), row_bytes);
  }
  cc::RecordReplayNoteGpuPixels(
      mailbox, base::BindRepeating(&ConvertPlanes, std::move(planes)));
}

}  // namespace media
