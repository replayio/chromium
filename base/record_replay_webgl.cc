// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/record_replay_webgl.h"

#include <stdlib.h>

#include "base/check.h"
#include "base/compiler_specific.h"
#include "base/debug/alias.h"
#include "base/record_replay.h"
#include "base/record_replay_gpu_raster.h"

extern "C" NOINLINE recordreplay::WebGLReplayStatus
RecordReplayWebGLDispatch(const recordreplay::WebGLReplayRequest* request) {
  // Keep a real external call for the replay runtime's symbol binding.
  base::debug::Alias(request);
  // NOINLINE alone does not prevent interprocedural constant-return folding.
  // The caller must inspect the value returned by the backend replacement.
  volatile auto status = recordreplay::WebGLReplayStatus::kUnavailable;
  return status;
}

namespace recordreplay {

bool WebGLReplayRequested() {
  static const bool requested = getenv("RECORD_REPLAY_WEBGL") != nullptr;
  return requested && GpuRasterRequested();
}

void ReplayWebGL(const WebGLReplayRequest& request) {
  if (!IsReplaying()) {
    return;
  }
  // A pass-through/disallow-events scope is deliberately insufficient here:
  // ANGLE needs native loading, allocation, TLS, workers, and checkpoint hooks.
  const auto status = RecordReplayWebGLDispatch(&request);
  CHECK(status == WebGLReplayStatus::kSuccess)
      << "Native WebGL replay failed: operation="
      << static_cast<uint32_t>(request.operation)
      << " status=" << static_cast<uint32_t>(status);
}

}  // namespace recordreplay
