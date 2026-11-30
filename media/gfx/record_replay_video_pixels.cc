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
#include "third_party/libyuv/include/libyuv/convert_argb.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkYUVAPixmaps.h"

namespace media {

namespace {

struct VideoPlanes : public base::RefCountedThreadSafe<VideoPlanes> {
  SkYUVAInfo info;
  int num_planes = 0;
  std::array<std::vector<uint8_t>, 3> data;
  std::array<int, 3> strides = {};

 private:
  friend class base::RefCountedThreadSafe<VideoPlanes>;
  ~VideoPlanes() = default;
};

const libyuv::YuvConstants* MatrixFor(SkYUVColorSpace color_space) {
  switch (color_space) {
    case kJPEG_Full_SkYUVColorSpace:
      return &libyuv::kYuvJPEGConstants;
    case kRec601_Limited_SkYUVColorSpace:
      return &libyuv::kYuvI601Constants;
    case kRec709_Full_SkYUVColorSpace:
      return &libyuv::kYuvF709Constants;
    case kRec709_Limited_SkYUVColorSpace:
      return &libyuv::kYuvH709Constants;
    case kBT2020_8bit_Full_SkYUVColorSpace:
      return &libyuv::kYuvV2020Constants;
    case kBT2020_8bit_Limited_SkYUVColorSpace:
      return &libyuv::kYuv2020Constants;
    default:
      return nullptr;
  }
}

bool ConvertPlanes(scoped_refptr<VideoPlanes> planes, SkBitmap* bitmap) {
  const SkISize size = planes->info.dimensions();
  // libyuv's ARGB is B, G, R, A in memory.
  if (!bitmap->tryAllocPixels(SkImageInfo::Make(
          size, kBGRA_8888_SkColorType, kOpaque_SkAlphaType))) {
    return false;
  }
  const libyuv::YuvConstants* matrix =
      MatrixFor(planes->info.yuvColorSpace());
  uint8_t* dst = static_cast<uint8_t*>(bitmap->getPixels());
  const int dst_stride = bitmap->rowBytes();
  if (planes->num_planes == 3) {
    return !libyuv::I420ToARGBMatrix(
        planes->data[0].data(), planes->strides[0], planes->data[1].data(),
        planes->strides[1], planes->data[2].data(), planes->strides[2], dst,
        dst_stride, matrix, size.width(), size.height());
  }
  return !libyuv::NV12ToARGBMatrix(
      planes->data[0].data(), planes->strides[0], planes->data[1].data(),
      planes->strides[1], dst, dst_stride, matrix, size.width(),
      size.height());
}

}  // namespace

void RecordReplayNoteVideoPixels(const gpu::Mailbox& mailbox,
                                 const SkYUVAPixmaps& pixmaps) {
  if (!cc::RecordReplayKeepingGpuPixels()) {
    return;
  }
  const SkYUVAInfo& info = pixmaps.yuvaInfo();
  const bool kept_config =
      info.planeConfig() == SkYUVAInfo::PlaneConfig::kY_U_V ||
      info.planeConfig() == SkYUVAInfo::PlaneConfig::kY_UV;
  if (!kept_config || info.subsampling() != SkYUVAInfo::Subsampling::k420 ||
      !MatrixFor(info.yuvColorSpace())) {
    cc::RecordReplayForgetGpuPixels(mailbox);
    return;
  }
  cc::RecordReplayScopedIsolatedDraw isolated("RecordReplayNoteVideoPixels");
  auto planes = base::MakeRefCounted<VideoPlanes>();
  planes->info = info;
  planes->num_planes = info.numPlanes();
  for (int i = 0; i < planes->num_planes; i++) {
    const SkPixmap& plane = pixmaps.plane(i);
    // Y, U and V have one byte per pixel, and NV12's UV plane two.
    const size_t pixel_bytes = plane.info().bytesPerPixel();
    if (pixel_bytes != (i == 1 && planes->num_planes == 2 ? 2u : 1u)) {
      cc::RecordReplayForgetGpuPixels(mailbox);
      return;
    }
    const size_t row_bytes = plane.width() * pixel_bytes;
    planes->strides[i] = row_bytes;
    planes->data[i].resize(row_bytes * plane.height());
    for (int y = 0; y < plane.height(); y++) {
      UNSAFE_BUFFERS(memcpy(planes->data[i].data() + y * row_bytes,
                            plane.addr(0, y), row_bytes));
    }
  }
  cc::RecordReplayNoteGpuPixels(
      mailbox, base::BindRepeating(&ConvertPlanes, std::move(planes)));
}

}  // namespace media
