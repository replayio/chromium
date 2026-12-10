// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef GPU_RECORD_REPLAY_WEBGL_SERVICE_H_
#define GPU_RECORD_REPLAY_WEBGL_SERVICE_H_

#include <stdint.h>

#include "base/memory/raw_ptr.h"

namespace recordreplay {

// Ordinary Chromium calls. The service executes in replay-managed target code
// and memory, not through a new backend binding or separately loaded module.
enum class WebGLReplayOperation : uint32_t {
  kCreateContext = 0,
  kDestroyContext = 1,
  kRegisterBuffer = 2,
  kDestroyBuffer = 3,
  kSetGetBuffer = 4,
  kFlush = 5,
  // Test cleanup, not a backend checkpoint operation.
  kResetServiceForTesting = 6,
};

enum class WebGLReplayStatus : uint32_t {
  kSuccess = 0,
  kUnavailable = 1,
  kInvalidRequest = 2,
  kContextLost = 3,
  kUnsupported = 4,
};

struct WebGLReplayRequest {
  WebGLReplayOperation operation = WebGLReplayOperation::kCreateContext;
  // ContextType for creation; zero for all other operations.
  uint32_t context_type = 0;
  uint64_t context_id = 0;
  // Original renderer transfer-buffer ID or ring put offset. For creation,
  // 0 selects the validating decoder and 1 selects the passthrough decoder.
  int32_t argument = 0;
  uint32_t memory_size = 0;
  // Borrowed renderer mapping. Submitted work must finish before this call
  // returns; unregister/context destruction must release retained references.
  raw_ptr<void> memory = nullptr;
};

// Experimental hooks remain behind the existing Blink WebGL restriction.
bool WebGLReplayRequested();
void ReplayWebGL(const WebGLReplayRequest& request);

// Executes without checking IsReplaying, also used by the software GL tests.
WebGLReplayStatus ExecuteWebGL(const WebGLReplayRequest& request);

}  // namespace recordreplay

#endif  // GPU_RECORD_REPLAY_WEBGL_SERVICE_H_
