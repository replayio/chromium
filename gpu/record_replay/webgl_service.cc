// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// This file belongs to a native module, NOT the recorded renderer. In
// particular, linking this into the renderer and using AutoPassThroughEvents
// would not isolate GL loading, worker threads, or driver state from replay.
#include "base/record_replay_webgl.h"

#include <map>
#include <memory>
#include <string>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/containers/span.h"
#include "base/feature_list.h"
#include "base/memory/ref_counted.h"
#include "base/no_destructor.h"
#include "base/time/time.h"
#include "gpu/command_buffer/common/buffer.h"
#include "gpu/command_buffer/common/cmd_buffer_common.h"
#include "gpu/command_buffer/common/context_creation_attribs.h"
#include "gpu/command_buffer/service/command_buffer_service.h"
#include "gpu/command_buffer/service/context_group.h"
#include "gpu/command_buffer/service/decoder_client.h"
#include "gpu/command_buffer/service/gles2_cmd_decoder.h"
#include "gpu/command_buffer/service/gpu_tracer.h"
#include "gpu/command_buffer/service/service_utils.h"
#include "gpu/command_buffer/service/shared_image/shared_image_manager.h"
#include "gpu/config/gpu_driver_bug_workarounds.h"
#include "gpu/config/gpu_feature_info.h"
#include "gpu/config/gpu_preferences.h"
#include "ui/gl/gl_bindings.h"
#include "ui/gl/gl_context.h"
#include "ui/gl/gl_share_group.h"
#include "ui/gl/gl_surface.h"
#include "ui/gl/init/gl_factory.h"

#if BUILDFLAG(IS_OZONE)
#include "ui/ozone/public/ozone_platform.h"
#endif

namespace {

using recordreplay::WebGLReplayOperation;
using recordreplay::WebGLReplayRequest;
using recordreplay::WebGLReplayStatus;

// The proxy owns this mapping. Dispatch is synchronous, so no native worker
// retains a read/write in flight across a dispatch boundary. The backend must
// additionally pin these mappings across calls until unregister/context destroy.
class BorrowedBuffer final : public gpu::BufferBacking {
 public:
  explicit BorrowedBuffer(base::span<uint8_t> memory) : memory_(memory) {}
  const void* GetMemory() const override { return memory_.data(); }
  base::span<const uint8_t> as_byte_span() const override { return memory_; }
  uint32_t GetSize() const override {
    return static_cast<uint32_t>(memory_.size());
  }

 private:
  base::span<uint8_t> memory_;
};

// Native traces and callbacks must never enter the recorded renderer. Original
// IPC supplies its console messages, query callbacks, and return-data messages.
class NullOutputter final : public gpu::gles2::Outputter {
 public:
  void TraceDevice(gpu::gles2::GpuTracerSource,
                   const std::string&,
                   const std::string&,
                   int64_t,
                   int64_t) override {}
  void TraceServiceBegin(gpu::gles2::GpuTracerSource,
                         const std::string&,
                         const std::string&) override {}
  void TraceServiceEnd(gpu::gles2::GpuTracerSource,
                       const std::string&,
                       const std::string&) override {}
};

class Context final : public gpu::CommandBufferServiceClient,
                      public gpu::DecoderClient {
 public:
  explicit Context(bool passthrough)
      : preferences_(Preferences(passthrough)),
        translator_cache_(preferences_),
        command_buffer_(this, nullptr) {}

  ~Context() override {
    if (decoder_) {
      const bool current = context_ && context_->MakeCurrent(surface_.get());
      decoder_->Destroy(current);
      decoder_.reset();
    }
  }

  bool Initialize(gpu::ContextType type, gl::GLDisplay* display) {
    auto feature_info = base::MakeRefCounted<gpu::gles2::FeatureInfo>(
        gpu::GpuDriverBugWorkarounds(), gpu::GpuFeatureInfo());
    group_ = base::MakeRefCounted<gpu::gles2::ContextGroup>(
        preferences_, nullptr, &translator_cache_, &completeness_cache_,
        feature_info, nullptr, gpu::GpuFeatureInfo(), &shared_image_manager_);
    share_group_ = base::MakeRefCounted<gl::GLShareGroup>();
    surface_ = gl::init::CreateOffscreenGLSurface(display, gfx::Size());
    if (!surface_) {
      return false;
    }
    context_ = gl::init::CreateGLContext(
        share_group_.get(), surface_.get(),
        gpu::GenerateGLContextAttribsForDecoder(
            type, gl::GpuPreference::kDefault, group_.get()));
    if (!context_ || !context_->MakeCurrent(surface_.get())) {
      return false;
    }
    decoder_ = gpu::gles2::GLES2Decoder::Create(
        this, &command_buffer_, &outputter_, group_.get());
    return decoder_->Initialize(surface_, context_, true, type, true) ==
           gpu::ContextResult::kSuccess;
  }

  WebGLReplayStatus Dispatch(const WebGLReplayRequest& request) {
    if (!decoder_->MakeCurrent()) {
      return WebGLReplayStatus::kContextLost;
    }
    switch (request.operation) {
      case WebGLReplayOperation::kRegisterBuffer: {
        if (request.argument <= 0 || !request.memory || !request.memory_size ||
            request.memory > UINTPTR_MAX - request.memory_size ||
            command_buffer_.GetTransferBuffer(request.argument)) {
          return WebGLReplayStatus::kInvalidRequest;
        }
        // SAFETY: The backend validates and pins the entire renderer mapping
        // before entering the native service. The ABI carries its exact size.
        auto bytes = UNSAFE_BUFFERS(base::span(
            reinterpret_cast<uint8_t*>(request.memory), request.memory_size));
        auto buffer = base::MakeRefCounted<gpu::Buffer>(
            std::make_unique<BorrowedBuffer>(bytes));
        return command_buffer_.RegisterTransferBuffer(request.argument, buffer)
                   ? WebGLReplayStatus::kSuccess
                   : WebGLReplayStatus::kInvalidRequest;
      }
      case WebGLReplayOperation::kDestroyBuffer:
        if (!command_buffer_.GetTransferBuffer(request.argument)) {
          return WebGLReplayStatus::kInvalidRequest;
        }
        if (get_buffer_id_ == request.argument) {
          // Unlike the GPU process we borrow the renderer mapping. Release the
          // selected ring reference as well before the client can unmap it.
          // All submitted commands have already completed synchronously.
          command_buffer_.SetGetBuffer(0);
          get_buffer_id_ = 0;
        }
        command_buffer_.DestroyTransferBuffer(request.argument);
        return WebGLReplayStatus::kSuccess;
      case WebGLReplayOperation::kSetGetBuffer: {
        const auto buffer = command_buffer_.GetTransferBuffer(request.argument);
        if (request.argument > 0 &&
            (!buffer || buffer->size() % sizeof(gpu::CommandBufferEntry) ||
             reinterpret_cast<uintptr_t>(buffer->memory()) %
                 alignof(gpu::CommandBufferEntry))) {
          return WebGLReplayStatus::kInvalidRequest;
        }
        command_buffer_.SetGetBuffer(request.argument);
        get_buffer_id_ = request.argument;
        return WebGLReplayStatus::kSuccess;
      }
      case WebGLReplayOperation::kFlush:
        return Flush(request.argument);
      default:
        return WebGLReplayStatus::kInvalidRequest;
    }
  }

 private:
  static gpu::GpuPreferences Preferences(bool passthrough) {
    gpu::GpuPreferences preferences;
    preferences.use_passthrough_cmd_decoder = passthrough;
    return preferences;
  }

  WebGLReplayStatus Flush(int32_t put_offset) {
    // All work is native. This timeout never controls recorded execution: a
    // failure aborts replay instead of synthesizing a different GPU observation.
    const auto deadline = base::TimeTicks::Now() + base::Seconds(30);
    do {
      if (command_buffer_.scheduled()) {
        command_buffer_.Flush(put_offset, decoder_.get());
      }
      glFinish();
      decoder_->PerformPollingWork();
      decoder_->PerformIdleWork();
      decoder_->ProcessPendingQueries(/*did_finish=*/true);
      const auto state = command_buffer_.GetState();
      if (state.error != gpu::error::kNoError) {
        return WebGLReplayStatus::kContextLost;
      }
      if (state.get_offset == put_offset && command_buffer_.scheduled() &&
          !decoder_->HasPollingWork() && !decoder_->HasPendingQueries() &&
          !decoder_->HasMoreIdleWork()) {
        return WebGLReplayStatus::kSuccess;
      }
    } while (base::TimeTicks::Now() < deadline);
    return WebGLReplayStatus::kContextLost;
  }

  CommandBatchProcessedResult OnCommandBatchProcessed() override {
    return kContinueExecution;
  }
  void OnParseError() override {}
  void OnConsoleMessage(int32_t, const std::string&) override {}
  void CacheBlob(gpu::GpuDiskCacheType,
                 const std::string&,
                 const std::string&) override {}
  void OnFenceSyncRelease(uint64_t) override {}
  void OnDescheduleUntilFinished() override {
    command_buffer_.SetScheduled(false);
  }
  void OnRescheduleAfterFinished() override {
    command_buffer_.SetScheduled(true);
  }
  void ScheduleGrContextCleanup() override {}
  void HandleReturnData(base::span<const uint8_t>) override {}

  gpu::GpuPreferences preferences_;
  gpu::gles2::ShaderTranslatorCache translator_cache_;
  gpu::gles2::FramebufferCompletenessCache completeness_cache_;
  gpu::SharedImageManager shared_image_manager_;
  NullOutputter outputter_;
  scoped_refptr<gpu::gles2::ContextGroup> group_;
  scoped_refptr<gl::GLShareGroup> share_group_;
  scoped_refptr<gl::GLSurface> surface_;
  scoped_refptr<gl::GLContext> context_;
  gpu::CommandBufferService command_buffer_;
  int32_t get_buffer_id_ = 0;
  std::unique_ptr<gpu::gles2::GLES2Decoder> decoder_;
};

class Service {
 public:
  ~Service() {
    contexts_.clear();
    if (display_) {
      gl::init::ShutdownGL(display_, /*due_to_fallback=*/false);
    }
  }

  WebGLReplayStatus Dispatch(const WebGLReplayRequest& request) {
    if (request.operation == WebGLReplayOperation::kResetService) {
      contexts_.clear();
      return WebGLReplayStatus::kSuccess;
    }
    if (request.operation == WebGLReplayOperation::kCreateContext) {
      if (!request.context_id || contexts_.contains(request.context_id) ||
          request.context_type > gpu::CONTEXT_TYPE_WEBGL2 ||
          (request.argument != 0 && request.argument != 1)) {
        return WebGLReplayStatus::kInvalidRequest;
      }
      if (!display_ && !InitializeGL()) {
        return WebGLReplayStatus::kUnavailable;
      }
      auto context = std::make_unique<Context>(request.argument != 0);
      if (!context->Initialize(
              static_cast<gpu::ContextType>(request.context_type), display_)) {
        return WebGLReplayStatus::kContextLost;
      }
      contexts_.emplace(request.context_id, std::move(context));
      return WebGLReplayStatus::kSuccess;
    }
    auto found = contexts_.find(request.context_id);
    if (found == contexts_.end()) {
      return WebGLReplayStatus::kInvalidRequest;
    }
    if (request.operation == WebGLReplayOperation::kDestroyContext) {
      contexts_.erase(found);
      return WebGLReplayStatus::kSuccess;
    }
    return found->second->Dispatch(request);
  }

 private:
  bool InitializeGL() {
    if (!base::CommandLine::InitializedForCurrentProcess()) {
      base::CommandLine::Init(0, nullptr);
    }
    if (!base::FeatureList::GetInstance()) {
      base::FeatureList::SetInstance(std::make_unique<base::FeatureList>());
    }
#if BUILDFLAG(IS_OZONE)
    // Software replay must not open a display server or a hardware device.
    base::CommandLine::ForCurrentProcess()->AppendSwitchASCII("ozone-platform",
                                                            "headless");
    ui::OzonePlatform::InitializeForGPU(ui::OzonePlatform::InitParams());
#endif
    const gl::GLImplementationParts implementation(
        gl::ANGLEImplementation::kSwiftShader);
    if (gl::GetGLImplementation() == gl::kGLImplementationNone &&
        !gl::init::InitializeStaticGLBindingsImplementation(implementation)) {
      return false;
    }
    // Never reuse a hardware implementation or fall back to one.
    if (gl::GetGLImplementationParts() != implementation) {
      return false;
    }
    display_ = gl::init::InitializeGLOneOffPlatformImplementation(
        false, true, gl::GpuPreference::kDefault);
    return display_ != nullptr;
  }

  base::ShadowingAtExitManager at_exit_;
  gl::GLDisplay* display_ = nullptr;
  std::map<uint64_t, std::unique_ptr<Context>> contexts_;
};

}  // namespace

#if defined(_WIN32)
#define WEBGL_SERVICE_EXPORT __declspec(dllexport)
#else
#define WEBGL_SERVICE_EXPORT __attribute__((visibility("default")))
#endif

extern "C" WEBGL_SERVICE_EXPORT recordreplay::WebGLReplayStatus
ReplayWebGLServiceDispatch(const recordreplay::WebGLReplayRequest* request) {
  if (!request || request->version != recordreplay::kWebGLReplayVersion ||
      request->size != sizeof(*request)) {
    return recordreplay::WebGLReplayStatus::kInvalidRequest;
  }
  // The backend initializes native base/GL platform support and serializes all
  // calls on a single native thread. This state must never enter a recording.
  static base::NoDestructor<std::unique_ptr<Service>> service;
  static bool shut_down = false;
  if (request->operation == WebGLReplayOperation::kShutdownService) {
    service->reset();
    shut_down = true;
    return WebGLReplayStatus::kSuccess;
  }
  if (shut_down) {
    return WebGLReplayStatus::kUnavailable;
  }
  if (!*service) {
    *service = std::make_unique<Service>();
  }
  return (*service)->Dispatch(*request);
}
