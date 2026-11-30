// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef MEDIA_GFX_RECORD_REPLAY_VIDEO_PIXELS_H_
#define MEDIA_GFX_RECORD_REPLAY_VIDEO_PIXELS_H_

#include "gpu/command_buffer/common/mailbox.h"

class SkYUVAPixmaps;

namespace media {

// A renderer recorded with GPU raster uploads software-decoded video frames to
// the GPU process as YUV planes. A replay keeps a copy of the planes written to
// each shared image and converts them to RGB only when its in-process draw
// reads them (cc/paint/record_replay_gpu_pixels.h). Frames that
// cc::RecordReplayCanConvertYuv() rejects are drawn as nothing.
void RecordReplayNoteVideoPixels(const gpu::Mailbox& mailbox,
                                 const SkYUVAPixmaps& pixmaps);

}  // namespace media

#endif  // MEDIA_GFX_RECORD_REPLAY_VIDEO_PIXELS_H_
