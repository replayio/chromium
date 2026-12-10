// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/record_replay_webgl.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "base/test/task_environment.h"
#include "gpu/command_buffer/common/gles2_cmd_format.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/khronos/GLES2/gl2.h"

extern "C" recordreplay::WebGLReplayStatus ReplayWebGLServiceDispatch(
    const recordreplay::WebGLReplayRequest* request);

namespace {

using recordreplay::WebGLReplayOperation;
using recordreplay::WebGLReplayRequest;
using recordreplay::WebGLReplayStatus;

static_assert(std::is_standard_layout_v<WebGLReplayRequest>);
static_assert(std::is_trivially_copyable_v<WebGLReplayRequest>);
static_assert(sizeof(WebGLReplayRequest) == 40);

TEST(WebGLReplayService, RejectsIncompatibleABI) {
  EXPECT_EQ(ReplayWebGLServiceDispatch(nullptr),
            WebGLReplayStatus::kInvalidRequest);
  WebGLReplayRequest request;
  ++request.version;
  EXPECT_EQ(ReplayWebGLServiceDispatch(&request),
            WebGLReplayStatus::kInvalidRequest);
  request.version = recordreplay::kWebGLReplayVersion;
  --request.size;
  EXPECT_EQ(ReplayWebGLServiceDispatch(&request),
            WebGLReplayStatus::kInvalidRequest);
}

class WebGLReplayServiceTest : public testing::Test {
 protected:
  WebGLReplayStatus Call(WebGLReplayOperation operation,
                        int32_t argument = 0,
                        void* memory = nullptr,
                        uint32_t size = 0) {
    WebGLReplayRequest request;
    request.operation = operation;
    request.context_id = 17;
    request.argument = argument;
    request.memory = reinterpret_cast<uintptr_t>(memory);
    request.memory_size = size;
    return ReplayWebGLServiceDispatch(&request);
  }

  void TearDown() override {
    EXPECT_EQ(Call(WebGLReplayOperation::kResetService),
              WebGLReplayStatus::kSuccess);
  }

  base::test::TaskEnvironment task_environment_;
};

// This is a real SwiftShader test, not a mock decoder test. It deliberately
// fails if the build/package cannot load the software implementation.
TEST_F(WebGLReplayServiceTest, WritesResultIntoOriginalTransferBuffer) {
  ASSERT_EQ(Call(WebGLReplayOperation::kCreateContext, /*passthrough=*/1),
            WebGLReplayStatus::kSuccess);
  std::array<uint32_t, 64> ring{};
  std::array<uint32_t, 4> result{};
  gpu::gles2::cmds::GetIntegerv command;
  command.Init(GL_MAX_TEXTURE_SIZE, /*params_shm_id=*/51, 0);
  std::memcpy(ring.data(), &command, sizeof(command));
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, ring.data(),
                 sizeof(ring)),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 51, result.data(),
                 sizeof(result)),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kSetGetBuffer, 43),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kFlush,
                 sizeof(command) / sizeof(gpu::CommandBufferEntry)),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(result[0], sizeof(GLint));
  EXPECT_GT(result[1], 0u);
  EXPECT_EQ(result[2], 0u);
  EXPECT_EQ(result[3], 0u);
  // Destroying the selected ring must drop its borrowed mapping before the
  // renderer can reuse the ID/address. A new ring starts at get offset zero.
  ASSERT_EQ(Call(WebGLReplayOperation::kDestroyBuffer, 43),
            WebGLReplayStatus::kSuccess);
  result.fill(0);
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, ring.data(),
                 sizeof(ring)),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kSetGetBuffer, 43),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kFlush,
                 sizeof(command) / sizeof(gpu::CommandBufferEntry)),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(result[0], sizeof(GLint));
  EXPECT_GT(result[1], 0u);
  EXPECT_EQ(Call(WebGLReplayOperation::kDestroyBuffer, 51),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(Call(WebGLReplayOperation::kDestroyContext),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(Call(WebGLReplayOperation::kFlush, 0),
            WebGLReplayStatus::kInvalidRequest);
}

TEST_F(WebGLReplayServiceTest, RejectsDuplicateIDsAndInvalidMappings) {
  ASSERT_EQ(Call(WebGLReplayOperation::kCreateContext, /*passthrough=*/1),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(Call(WebGLReplayOperation::kCreateContext, 1),
            WebGLReplayStatus::kInvalidRequest);
  EXPECT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, nullptr, 4096),
            WebGLReplayStatus::kInvalidRequest);
  std::array<uint32_t, 64> ring{};
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, ring.data(),
                 sizeof(ring)),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, ring.data(),
                 sizeof(ring)),
            WebGLReplayStatus::kInvalidRequest);
  EXPECT_EQ(Call(WebGLReplayOperation::kSetGetBuffer, 44),
            WebGLReplayStatus::kInvalidRequest);
  EXPECT_EQ(Call(WebGLReplayOperation::kDestroyBuffer, 44),
            WebGLReplayStatus::kInvalidRequest);
}

TEST_F(WebGLReplayServiceTest, ReconstructsPixelsWithoutRecordedPixelData) {
  ASSERT_EQ(Call(WebGLReplayOperation::kCreateContext, /*passthrough=*/1),
            WebGLReplayStatus::kSuccess);
  // The immediate IDs are physically part of their preceding wire commands.
  struct Commands {
    gpu::gles2::cmds::GenRenderbuffersImmediate gen_renderbuffer;
    GLuint renderbuffer_id = 1;
    gpu::gles2::cmds::BindRenderbuffer bind_renderbuffer;
    gpu::gles2::cmds::RenderbufferStorage storage;
    gpu::gles2::cmds::GenFramebuffersImmediate gen_framebuffer;
    GLuint framebuffer_id = 1;
    gpu::gles2::cmds::BindFramebuffer bind_framebuffer;
    gpu::gles2::cmds::FramebufferRenderbuffer attach;
    gpu::gles2::cmds::ClearColor color;
    gpu::gles2::cmds::Clear clear;
    gpu::gles2::cmds::ReadPixels read;
    gpu::CommandBufferEntry unused;
  } commands{};
  static_assert(offsetof(Commands, renderbuffer_id) ==
                sizeof(gpu::gles2::cmds::GenRenderbuffersImmediate));
  static_assert(offsetof(Commands, framebuffer_id) ==
                offsetof(Commands, gen_framebuffer) +
                    sizeof(gpu::gles2::cmds::GenFramebuffersImmediate));
  commands.gen_renderbuffer.SetHeader(1);
  commands.gen_renderbuffer.n = 1;
  commands.bind_renderbuffer.Init(GL_RENDERBUFFER, 1);
  commands.storage.Init(GL_RENDERBUFFER, GL_RGBA4, 1, 1);
  commands.gen_framebuffer.SetHeader(1);
  commands.gen_framebuffer.n = 1;
  commands.bind_framebuffer.Init(GL_FRAMEBUFFER, 1);
  commands.attach.Init(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 1);
  commands.color.Init(1, 0, 0, 1);
  commands.clear.Init(GL_COLOR_BUFFER_BIT);
  commands.read.Init(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                     /*pixels_shm_id=*/51, 0, /*result_shm_id=*/51, 16, false);
  std::array<uint32_t, 8> output{};
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 43, &commands,
                 sizeof(commands)),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kRegisterBuffer, 51, output.data(),
                 sizeof(output)),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kSetGetBuffer, 43),
            WebGLReplayStatus::kSuccess);
  ASSERT_EQ(Call(WebGLReplayOperation::kFlush,
                 offsetof(Commands, unused) / sizeof(gpu::CommandBufferEntry)),
            WebGLReplayStatus::kSuccess);
  EXPECT_EQ(output[4], 1u);  // ReadPixels::Result::success.
  std::array<uint8_t, 4> pixel{};
  std::memcpy(pixel.data(), output.data(), pixel.size());
  EXPECT_EQ(pixel, (std::array<uint8_t, 4>{255, 0, 0, 255}));
  EXPECT_EQ(Call(WebGLReplayOperation::kDestroyContext),
            WebGLReplayStatus::kSuccess);
}

}  // namespace
