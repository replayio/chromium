# WebGL replay: existing runtime support and Chromium integration

The earlier document incorrectly required a new backend loader, dispatch ABI,
service thread, mapping-lease API, and checkpoint reconstruction journal. Those
requirements followed from choosing a separately loaded native module; they
were not established backend deficiencies. That architecture has been removed.
No backend change is proposed or established as necessary by this investigation.

Research below uses backend commit
`24a35f5f9c9edc7e40c6197d1da7e66a16720549`, Chromium's current checkout, and the
exact dependency revisions in DEPS: ANGLE
`25078a7740fdebf86b5396ec971aaebf418ce01d` and SwiftShader
`0f87bb2d3742c2992fd1a7dcb2f051eebf79299c`.

## Existing mechanisms

**Calling software code without consuming recording events.**
`RecordedCall.cpp::DoIntercept` tests `thread->mPassThroughEvents` before running
recorded-call operators. In that branch it invokes the existing function binding
and returns. `RecordedValue.cpp::CheckEventsAllowed` also refuses to consume a
recorded value/byte stream while events are passed through. This is the existing
mechanism for the software call scope; a new backend dispatch symbol is not
needed. It does not make arbitrary OS behavior valid: each function still uses
its existing replay binding.
[Call interception](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/recording/RecordedCall.cpp),
[value-stream guard](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/recording/RecordedValue.cpp).

**ANGLE is already statically linked by default in this checkout.**
`ui/gl/features.gni` sets `use_static_angle = true`.
`ui/gl/init/BUILD.gn` then links `//third_party/angle:libGLESv2_thin_static`.
`ui/gl/init/gl_initializer_angle.cc::InitializeStaticANGLEEGL` passes
`EGL_GetProcAddress` directly to `SetGLGetProcAddressProc`. The platform GL
initializers use this path unless dynamic ANGLE is explicitly requested.
A new native loader for ANGLE was the wrong starting point.

**The replay symbol table includes target binary definitions.**
`Binary.cpp::AddBinary` adds each binary's symbols through
`AddBindingFromBinary`, which preserves existing runtime overrides. Therefore
`GetBindingValue` is not restricted to built-in runtime functions. The earlier
argument that `new_dlsym -> GetBindingValue` necessarily prevents calling software
GL was incorrect. A binary must still be part of the replay build; a dummy
`dlopen` handle cannot manufacture code that was never included.
[Binary symbols](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/binary/Binary.cpp),
[binding registration](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/linker/Binding.cpp).

**Software heap state can use the existing snapshots.**
`BindingAllocation.cpp::BindAllocationSymbols` binds malloc/calloc/realloc and
operator new to replay-space allocation. `BindingSystem.cpp::new_mmap` routes
mappings, including executable mappings, through `ReplaySpaceMmap`.
`Snapshot.cpp::CreateSnapshot` stops threads and saves the readable replay-space
regions. Consequently software state stored through these paths belongs to the
existing snapshot, including replay-only allocations. It does not inherently
need a GL-resource journal or a backend checkpoint callback. This requires
keeping execution/state inside the target runtime and not introducing unmanaged
external workers or native-driver state.
[Allocation bindings](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/linker/BindingAllocation.cpp),
[mapping bindings](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/linker/BindingSystem.cpp),
[snapshot implementation](https://github.com/replayio/backend/blob/24a35f5f9c9edc7e40c6197d1da7e66a16720549/src/cpp/linker/Snapshot.cpp).

## Concrete Chromium/dependency work

The service now uses a normal C++ call from `CommandBufferProxyImpl`, on the
calling renderer thread, under `AutoPassThroughEvents`. It is a source-set
dependency of `gpu/ipc/client`, not a loadable module. Its service lock serializes
requests from existing renderer threads. Contexts release their GL binding after
each call so they can migrate between those threads. The new backend-only symbol,
40-byte cross-runtime ABI, native shutdown protocol, and separate allocator/global
bootstrap have been removed.

This change does not make the dependency stack synchronous by itself. The exact
remaining call sites are:

| Component | Existing code | Required replay-side integration |
| --- | --- | --- |
| ANGLE shader/job workers | `src/common/WorkerThread.cpp::WorkerThreadPool::Create` has `SingleThreadedWorkerPool`, a synchronous type, and a platform task delegate | Use synchronous execution for replay jobs; do not accidentally select `AsyncWorkerPool` |
| ANGLE Vulkan cleanup | `vk_renderer.cpp` calls `mCleanUpThread.init()` unconditionally; `CommandQueue.cpp::CleanUpThread::init` creates `std::thread` | Avoid starting this thread in the replay configuration; perform its cleanup synchronously |
| SwiftShader queue | `src/Vulkan/VkQueue.cpp::Queue` starts `queueThread`; `submit` enqueues a task and `taskLoop` binds Marl and consumes it | Run submission on the caller with the necessary scheduler binding and completion behavior, without that queue thread |
| SwiftShader Marl workers | `src/System/SwiftConfig.cpp::getSchedulerConfiguration` maps configured thread count **zero** to an automatic CPU-based count | Explicitly construct Marl in its zero-worker mode for replay; `ThreadCount=0` in the ini file does not do that |
| SwiftShader linkage | `src/Vulkan/BUILD.gn` already provides `swiftshader_libvulkan_static` | Include software code in the replay target and direct replay's Vulkan dispatch to it; preserve recording's hardware dispatch |

Sources at the pinned revisions:
[ANGLE worker pool](https://chromium.googlesource.com/angle/angle/+/25078a7740fdebf86b5396ec971aaebf418ce01d/src/common/WorkerThread.cpp),
[ANGLE renderer](https://chromium.googlesource.com/angle/angle/+/25078a7740fdebf86b5396ec971aaebf418ce01d/src/libANGLE/renderer/vulkan/vk_renderer.cpp),
[ANGLE cleanup thread](https://chromium.googlesource.com/angle/angle/+/25078a7740fdebf86b5396ec971aaebf418ce01d/src/libANGLE/renderer/vulkan/CommandQueue.cpp),
[SwiftShader queue](https://swiftshader.googlesource.com/SwiftShader/+/0f87bb2d3742c2992fd1a7dcb2f051eebf79299c/src/Vulkan/VkQueue.cpp),
[SwiftShader scheduler configuration](https://swiftshader.googlesource.com/SwiftShader/+/0f87bb2d3742c2992fd1a7dcb2f051eebf79299c/src/System/SwiftConfig.cpp),
[SwiftShader static target](https://swiftshader.googlesource.com/SwiftShader/+/0f87bb2d3742c2992fd1a7dcb2f051eebf79299c/src/Vulkan/BUILD.gn).

For Vulkan loading, `vk_renderer.cpp::Renderer::initialize` already passes a
`PFN_vkGetInstanceProcAddr` to `volkInitializeCustom` after dynamically obtaining
it. Supplying the linked SwiftShader entry point specifically for replay is the
concrete dispatch boundary to adapt. Simply changing `angle_shared_libvulkan`
to false is not the whole change: ANGLE's `src/common/vulkan/BUILD.gn` still links
the Vulkan loader in that configuration. Nor should a global build change turn
recording's GPU process into a software renderer.

These are build/renderer/dependency integration issues. No new backend loader,
thread manager, memory manager, or checkpoint protocol has been justified.

## What remains unverified

The synchronous dependency changes above are not implemented by the current
service patch. Neither are shared-image/mailbox reconstruction, cross-context
resource ordering, shader-location translation, or output-bucket size
compatibility. The Blink WebGL restriction is bypassed only when
`RECORD_REPLAY_WEBGL` is set. The same flag selects the command-buffer replay
service and enables the GPU-raster prerequisites; it is read from the recorded
environment during replay. To exercise context creation while recording:

```sh
RECORD_REPLAY_WEBGL=1 ./replay-chromium/chrome --headless https://chromis.space/species/Chromis
```

This is an experimental recording/replay path, not a claim of working software
replay. The
service's thread-pool creation must be eliminated before it can safely run on
the existing replay path; wrapping the current stack in pass-through alone is
not a finished implementation.

Validation still requires an actual build and replay tests, including checkpoint
restore with live textures/programs/JIT code and worker-thread WebGL contexts.
The current checkout lacks configured output, generated build headers, and the
ANGLE/SwiftShader source trees. Research used the exact pinned source files;
it is not a substitute for those tests. No claim of a fully working WebGL replay
implementation is made here.
