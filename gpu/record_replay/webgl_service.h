// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef GPU_RECORD_REPLAY_WEBGL_SERVICE_H_
#define GPU_RECORD_REPLAY_WEBGL_SERVICE_H_

#include <stdint.h>

#include "base/memory/raw_ptr.h"

namespace gpu {
struct Mailbox;
struct SharedImageInfo;
}  // namespace gpu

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
  kCreateSharedImage = 7,
  kDestroySharedImage = 8,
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
  // Borrowed only for this dispatch; creation copies metadata and upload data.
  raw_ptr<const gpu::Mailbox> mailbox = nullptr;
  raw_ptr<const gpu::SharedImageInfo> image_info = nullptr;
};

// Reconstructs WebGL output during replay; recording uses the GPU process.
void ReplayWebGL(const WebGLReplayRequest& request);

// Executes without checking IsReplaying, also used by the software GL tests.
WebGLReplayStatus ExecuteWebGL(const WebGLReplayRequest& request);

}  // namespace recordreplay

#endif  // GPU_RECORD_REPLAY_WEBGL_SERVICE_H_
