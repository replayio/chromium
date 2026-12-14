// Copyright 2026 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Software execution is ordinary Chromium target code. The existing backend
// supplies replay-space allocation and snapshots; no native-loader ABI is used.
#include "gpu/record_replay/webgl_service.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/check.h"
#include "base/containers/span.h"
#include "base/memory/raw_ref.h"
#include "base/memory/raw_span.h"
#include "base/memory/ref_counted.h"
#include "base/no_destructor.h"
#include "base/record_replay.h"
#include "base/synchronization/lock.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "gpu/command_buffer/common/buffer.h"
#include "gpu/command_buffer/common/cmd_buffer_common.h"
#include "gpu/command_buffer/common/context_creation_attribs.h"
#include "gpu/command_buffer/common/shared_image_info.h"
#include "gpu/command_buffer/service/command_buffer_service.h"
#include "gpu/command_buffer/service/context_group.h"
#include "gpu/command_buffer/service/decoder_client.h"
#include "gpu/command_buffer/service/gles2_cmd_decoder.h"
#include "gpu/command_buffer/service/gpu_tracer.h"
#include "gpu/command_buffer/service/memory_tracking.h"
#include "gpu/command_buffer/service/service_utils.h"
#include "gpu/command_buffer/service/shared_image/shared_image_manager.h"
#include "gpu/command_buffer/service/shared_image/gl_texture_image_backing_factory.h"
#include "gpu/command_buffer/service/shared_image/shared_image_representation.h"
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

#if BUILDFLAG(IS_LINUX)
#include <dlfcn.h>
#include <vulkan/vulkan_core.h>

namespace angle {
// Supplied by the pinned dependency patch applied by build.cjs.
void EnableReplayMode(void* vulkan_get_instance_proc_addr);
}
#endif

namespace {

using recordreplay::WebGLReplayOperation;
using recordreplay::WebGLReplayRequest;
using recordreplay::WebGLReplayStatus;

// The proxy owns this mapping. Work must finish before a dispatch returns so
// recorded progress cannot let the renderer recycle memory still in use.
class BorrowedBuffer final : public gpu::BufferBacking {
 public:
  explicit BorrowedBuffer(base::span<uint8_t> memory) : memory_(memory) {}
  const void* GetMemory() const override { return memory_.data(); }
  base::span<const uint8_t> as_byte_span() const override { return memory_; }
  uint32_t GetSize() const override {
    return static_cast<uint32_t>(memory_.size());
  }

 private:
  base::raw_span<uint8_t> memory_;
};

// Software traces and callbacks must never enter the recorded renderer. Original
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

// Mailboxes belong to the GPU channel, not an individual command buffer. Use
// one manager/share group for all replay contexts, and a separate GL context for
// allocation/deletion so these operations cannot change a decoder's GL state.
class SharedImages {
 public:
  SharedImages() : manager_(/*thread_safe=*/true), tracker_(nullptr),
                   share_group_(base::MakeRefCounted<gl::GLShareGroup>()) {}
  ~SharedImages() { Reset(); }

  bool Initialize(gl::GLDisplay* display, gpu::ContextType type,
                  gpu::gles2::ContextGroup* group,
                  const gpu::GpuPreferences& preferences) {
    if (factory_) {
      return true;
    }
    surface_ = gl::init::CreateOffscreenGLSurface(display, gfx::Size());
    if (!surface_) {
      return false;
    }
    context_ = gl::init::CreateGLContext(
        share_group_.get(), surface_.get(),
        gpu::gles2::GenerateGLContextAttribsForDecoder(
            type, gl::GpuPreference::kDefault, group));
    if (!context_ || !context_->MakeCurrent(surface_.get())) {
      return false;
    }
    factory_ = std::make_unique<gpu::GLTextureImageBackingFactory>(
        preferences, gpu::GpuDriverBugWorkarounds(), group->feature_info(),
        nullptr);
    bool success = true;
    for (auto& [mailbox, image] : images_) {
      success = Materialize(mailbox, image) && success;
    }
    gl::g_current_gl_context->glFinishFn();
    context_->ReleaseCurrent(surface_.get());
    return success;
  }

  WebGLReplayStatus Create(const WebGLReplayRequest& request) {
    if (!request.mailbox || !request.image_info ||
        (request.memory_size && !request.memory)) {
      return WebGLReplayStatus::kInvalidRequest;
    }
    // Raster-only images are not consumed by the WebGL decoder.
    if (!request.image_info->usage.HasAny(
            gpu::SHARED_IMAGE_USAGE_GLES2_READ |
            gpu::SHARED_IMAGE_USAGE_GLES2_WRITE)) {
      return WebGLReplayStatus::kSuccess;
    }
    auto [it, inserted] = images_.try_emplace(*request.mailbox,
                                            *request.image_info);
    if (!inserted) {
      return WebGLReplayStatus::kInvalidRequest;
    }
    if (request.memory_size) {
      // SAFETY: caller provides the original CPU upload span for this call.
      auto bytes = UNSAFE_BUFFERS(base::span(
          static_cast<const uint8_t*>(request.memory.get()), request.memory_size));
      it->second.pixels.assign(bytes.begin(), bytes.end());
    }
    if (!factory_) {
      return WebGLReplayStatus::kSuccess;
    }
    if (!context_->MakeCurrent(surface_.get())) {
      return WebGLReplayStatus::kContextLost;
    }
    bool success = Materialize(it->first, it->second);
    gl::g_current_gl_context->glFinishFn();
    context_->ReleaseCurrent(surface_.get());
    return success ? WebGLReplayStatus::kSuccess
                   : WebGLReplayStatus::kUnsupported;
  }

  WebGLReplayStatus Destroy(const gpu::Mailbox* mailbox) {
    if (!mailbox) {
      return WebGLReplayStatus::kInvalidRequest;
    }
    if (factory_ && !context_->MakeCurrent(surface_.get())) {
      return WebGLReplayStatus::kContextLost;
    }
    images_.erase(*mailbox);
    if (factory_) {
      context_->ReleaseCurrent(surface_.get());
    }
    return WebGLReplayStatus::kSuccess;
  }

  void Reset() {
    if (context_) {
      CHECK(context_->MakeCurrent(surface_.get()));
    }
    images_.clear();
    factory_.reset();
    if (context_) {
      context_->ReleaseCurrent(surface_.get());
    }
    context_.reset();
    surface_.reset();
  }

  gpu::SharedImageManager* manager() { return &manager_; }
  scoped_refptr<gl::GLShareGroup> share_group() { return share_group_; }

 private:
  struct Image {
    explicit Image(const gpu::SharedImageInfo& value) : info(value) {}
    gpu::SharedImageInfo info;
    std::vector<uint8_t> pixels;
    std::unique_ptr<gpu::SharedImageRepresentationFactoryRef> reference;
  };

  bool Materialize(const gpu::Mailbox& mailbox, Image& image) {
    if (!factory_->IsSupported(image.info.usage, image.info.format,
                              image.info.size, false, gfx::EMPTY_BUFFER,
                              gpu::GrContextType::kGL, image.pixels)) {
      return false;
    }
    auto backing = factory_->CreateSharedImage(mailbox, image.info, false,
                                               image.pixels);
    if (!backing) {
      return false;
    }
    image.reference = manager_.Register(std::move(backing), &tracker_);
    image.pixels.clear();
    return image.reference != nullptr;
  }

  gpu::SharedImageManager manager_;
  gpu::MemoryTypeTracker tracker_;
  scoped_refptr<gl::GLShareGroup> share_group_;
  scoped_refptr<gl::GLSurface> surface_;
  scoped_refptr<gl::GLContext> context_;
  std::unique_ptr<gpu::GLTextureImageBackingFactory> factory_;
  std::map<gpu::Mailbox, Image> images_;
};

class Context final : public gpu::CommandBufferServiceClient,
                      public gpu::DecoderClient {
  // Different requests can originate on different existing renderer threads.
  // Do not leave a GL context bound to one after releasing the service lock.
  class ScopedCurrent {
   public:
    explicit ScopedCurrent(Context& owner) : owner_(owner) {}
    ~ScopedCurrent() {
      owner_->context_->ReleaseCurrent(owner_->surface_.get());
    }

   private:
    raw_ref<Context> owner_;
  };

 public:
  Context(bool passthrough, SharedImages& images)
      : images_(images),
        preferences_(Preferences(passthrough)),
        translator_cache_(preferences_),
        command_buffer_(this, nullptr) {}

  ~Context() override {
    if (decoder_) {
      const bool current = context_ && context_->MakeCurrent(surface_.get());
      decoder_->Destroy(current);
      decoder_.reset();
      if (current) {
        context_->ReleaseCurrent(surface_.get());
      }
    }
  }

  bool Initialize(gpu::ContextType type, gl::GLDisplay* display) {
    auto feature_info = base::MakeRefCounted<gpu::gles2::FeatureInfo>(
        gpu::GpuDriverBugWorkarounds(), gpu::GpuFeatureInfo());
    group_ = base::MakeRefCounted<gpu::gles2::ContextGroup>(
        preferences_, nullptr, &translator_cache_, &completeness_cache_,
        feature_info, nullptr, gpu::GpuFeatureInfo(), images_->manager());
    share_group_ = images_->share_group();
    surface_ = gl::init::CreateOffscreenGLSurface(display, gfx::Size());
    if (!surface_) {
      return false;
    }
    context_ = gl::init::CreateGLContext(
        share_group_.get(), surface_.get(),
        gpu::gles2::GenerateGLContextAttribsForDecoder(
            type, gl::GpuPreference::kDefault, group_.get()));
    if (!context_ || !context_->MakeCurrent(surface_.get())) {
      return false;
    }
    ScopedCurrent current(*this);
    decoder_ = gpu::gles2::GLES2Decoder::Create(
        this, &command_buffer_, &outputter_, group_.get());
    return decoder_->Initialize(surface_, context_, true, type, true) ==
           gpu::ContextResult::kSuccess;
  }

  bool InitializeSharedImages(gpu::ContextType type, gl::GLDisplay* display) {
    return images_->Initialize(display, type, group_.get(), preferences_);
  }

  WebGLReplayStatus Dispatch(const WebGLReplayRequest& request) {
    if (!decoder_->MakeCurrent()) {
      return WebGLReplayStatus::kContextLost;
    }
    ScopedCurrent current(*this);
    switch (request.operation) {
      case WebGLReplayOperation::kRegisterBuffer: {
        if (request.argument <= 0 || !request.memory || !request.memory_size ||
            reinterpret_cast<uintptr_t>(request.memory.get()) >
                UINTPTR_MAX - request.memory_size ||
            command_buffer_.GetTransferBuffer(request.argument)) {
          return WebGLReplayStatus::kInvalidRequest;
        }
        // SAFETY: The proxy passes the mapping it just created and its exact
        // size, and unregisters it before releasing the renderer reference.
        auto bytes = UNSAFE_BUFFERS(base::span(
            static_cast<uint8_t*>(request.memory.get()), request.memory_size));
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
    // Failure aborts replay instead of synthesizing a different recorded GPU
    // observation. This scope uses the existing pass-through clock binding.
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

  raw_ref<SharedImages> images_;
  gpu::GpuPreferences preferences_;
  gpu::gles2::ShaderTranslatorCache translator_cache_;
  gpu::gles2::FramebufferCompletenessCache completeness_cache_;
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
    images_.Reset();
    if (display_) {
      gl::init::ShutdownGL(display_, /*due_to_fallback=*/false);
    }
  }

  WebGLReplayStatus Dispatch(const WebGLReplayRequest& request) {
    if (request.operation == WebGLReplayOperation::kResetServiceForTesting) {
      contexts_.clear();
      images_.Reset();
      return WebGLReplayStatus::kSuccess;
    }
    if (request.operation == WebGLReplayOperation::kCreateSharedImage) {
      return images_.Create(request);
    }
    if (request.operation == WebGLReplayOperation::kDestroySharedImage) {
      return images_.Destroy(request.mailbox);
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
      auto context = std::make_unique<Context>(request.argument != 0, images_);
      if (!context->Initialize(
              static_cast<gpu::ContextType>(request.context_type), display_) ||
          !context->InitializeSharedImages(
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
#if BUILDFLAG(IS_LINUX)
    // The package's replay-libraries.json loads this into replay space. Keep
    // the same library handle for the service lifetime, including snapshots.
    software_library_ = dlopen("libvk_swiftshader.so", RTLD_NOW | RTLD_LOCAL);
    if (!software_library_) {
      return false;
    }
    auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(software_library_, "vkGetInstanceProcAddr"));
    if (!get_proc) {
      return false;
    }
    auto enable_replay = get_proc(VK_NULL_HANDLE, "vkEnableReplayModeREPLAY");
    if (!enable_replay) {
      return false;
    }
    enable_replay();
    angle::EnableReplayMode(reinterpret_cast<void*>(get_proc));
#endif
#if BUILDFLAG(IS_OZONE)
    // Renderer startup does not initialize the GPU-side Ozone platform.
    // The GL factory dereferences it even for offscreen SwiftShader contexts.
    // ReplayWebGL holds the service lock and passes through events here.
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

#if BUILDFLAG(IS_LINUX)
  raw_ptr<void> software_library_ = nullptr;
#endif
  raw_ptr<gl::GLDisplay> display_ = nullptr;
  SharedImages images_;
  std::map<uint64_t, std::unique_ptr<Context>> contexts_;
};

}  // namespace

namespace recordreplay {

void ReplayWebGL(const WebGLReplayRequest& request) {
  if (!IsReplaying()) {
    return;
  }
  AutoPassThroughEvents pass_through;
  const auto status = ExecuteWebGL(request);
  CHECK(status == WebGLReplayStatus::kSuccess)
      << "Software WebGL replay failed: operation="
      << static_cast<uint32_t>(request.operation)
      << " status=" << static_cast<uint32_t>(status);
}

WebGLReplayStatus ExecuteWebGL(const WebGLReplayRequest& request) {
  // Requests may originate on existing renderer main or worker threads. Keep
  // service access synchronous and serialized, with no additional service thread.
  static base::NoDestructor<base::Lock> lock;
  base::AutoLock guard(*lock);
  static base::NoDestructor<Service> service;
  return service->Dispatch(request);
}

}  // namespace recordreplay
