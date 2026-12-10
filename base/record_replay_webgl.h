// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_RECORD_REPLAY_WEBGL_H_
#define BASE_RECORD_REPLAY_WEBGL_H_

#include <stdint.h>

#include "base/base_export.h"

namespace recordreplay {

// This ABI is shared with a separately loaded, native Chromium GPU service.
// No Chromium objects, callbacks, allocator ownership, or native service handles
// may cross it. The backend dispatches calls on one unrecorded service thread.
inline constexpr uint32_t kWebGLReplayVersion = 1;

enum class WebGLReplayOperation : uint32_t {
  kCreateContext = 0,
  kDestroyContext = 1,
  kRegisterBuffer = 2,
  kDestroyBuffer = 3,
  kSetGetBuffer = 4,
  kFlush = 5,
  // Native lifecycle operation, never sent by the recorded renderer. Destroys
  // all contexts before the backend reconstructs a checkpoint's native state.
  kResetService = 6,
  // One-way native shutdown. Further use requires loading a fresh module.
  kShutdownService = 7,
};

enum class WebGLReplayStatus : uint32_t {
  kSuccess = 0,
  kUnavailable = 1,
  kInvalidRequest = 2,
  kContextLost = 3,
  kUnsupported = 4,
};

struct WebGLReplayRequest {
  uint32_t version = kWebGLReplayVersion;
  uint32_t size = sizeof(WebGLReplayRequest);
  WebGLReplayOperation operation = WebGLReplayOperation::kCreateContext;
  // ContextType for creation; zero for all other operations.
  uint32_t context_type = 0;
  uint64_t context_id = 0;
  // Original renderer transfer-buffer ID or ring put offset. For creation,
  // 0 selects the validating decoder and 1 selects the passthrough decoder.
  int32_t argument = 0;
  uint32_t memory_size = 0;
  // Borrowed mapping, valid until kDestroyBuffer or kDestroyContext. A native
  // worker must finish using it before returning from each dispatch. Backend
  // checkpoint restore must invalidate/rebind all such addresses.
  uint64_t memory = 0;
};

// Experimental opt-in, recorded as part of the environment. Requires GPU raster
// recording as well. A runtime without the native service must fail explicitly.
BASE_EXPORT bool WebGLReplayRequested();
BASE_EXPORT void ReplayWebGL(const WebGLReplayRequest& request);

}  // namespace recordreplay

// Backend binding point. Its ordinary implementation returns kUnavailable.
// Replay must intercept it and call ReplayWebGLServiceDispatch in a native
// module, not execute the module through the recorded linker or pthread layer.
extern "C" BASE_EXPORT recordreplay::WebGLReplayStatus
RecordReplayWebGLDispatch(const recordreplay::WebGLReplayRequest* request);

#endif  // BASE_RECORD_REPLAY_WEBGL_H_
