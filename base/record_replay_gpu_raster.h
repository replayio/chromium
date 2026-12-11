// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_RECORD_REPLAY_GPU_RASTER_H_
#define BASE_RECORD_REPLAY_GPU_RASTER_H_

namespace recordreplay {

// Whether this run asks recorded renderers to raster and composite through the
// GPU process, which isn't recorded, instead of in software on their own
// threads (RECORD_REPLAY_GPU_RASTER or RECORD_REPLAY_WEBGL). It is env-derived like
// RecordsAllContent(), so the browser and GPU processes see it too, and a
// replay reads the recorded environment, so it agrees with its recording.
bool GpuRasterRequested();

// Experimental WebGL recording/replay. Shared by Blink's context-creation
// guard and the command-buffer proxy so they cannot select different paths.
// RECORD_REPLAY_WEBGL also enables the GPU-raster prerequisites above.
bool WebGLReplayRequested();

// Whether this process is recorded or replayed with GpuRasterRequested().
bool IsRecordingOrReplayingWithGpuRaster();

}  // namespace recordreplay

#endif  // BASE_RECORD_REPLAY_GPU_RASTER_H_
