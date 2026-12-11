// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_RECORD_REPLAY_GPU_RASTER_H_
#define BASE_RECORD_REPLAY_GPU_RASTER_H_

namespace recordreplay {

// Recorded renderers raster and composite through the unrecorded GPU process
// by default. RecordingDisabled() is env-derived, so the browser and GPU
// processes agree even though they do not load the recording driver.
bool GpuRasterRequested();

// Whether this process is recorded or replayed with GpuRasterRequested().
bool IsRecordingOrReplayingWithGpuRaster();

}  // namespace recordreplay

#endif  // BASE_RECORD_REPLAY_GPU_RASTER_H_
