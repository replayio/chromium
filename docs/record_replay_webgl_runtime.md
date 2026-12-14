# WebGL replay: existing runtime support and Chromium integration

The earlier document incorrectly required a new backend loader, dispatch ABI,
service thread, mapping-lease API, and checkpoint reconstruction journal. Those
requirements followed from choosing a separately loaded native module; they
were not established backend deficiencies. That architecture has been removed.
The tested backend changes are the existing `__xstat64` binding fix and loading
the optional packaged target-library list through the existing binary loader.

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

The pinned patches in `gpu/record_replay/patches` now supply synchronous
ANGLE jobs, disable its asynchronous Vulkan cleanup/reset, configure Marl with
zero workers, and execute SwiftShader queue submissions on the caller. Queue
submissions drain rendering before returning, including unfenced submissions.
The service enables these paths before GL initialization. Recording's GPU
process retains the dependency defaults.

SwiftShader remains a separate target binary. Static linking it into Chrome
conflicts with Volk's Vulkan function-pointer symbols. The Linux package lists
`libvk_swiftshader.so` in `replay-libraries.json`; the linker inserts it before
the executable using its existing binary loading and binding machinery. This
also keeps SwiftShader's internally bound dependency symbols separate from
Chrome's versions. Its symbols are included in the build's symbol archive.

The service gets the software Vulkan dispatch from that target library and
passes it to ANGLE. ANGLE bypasses the system Vulkan loader, layer discovery,
and working-directory/environment changes. SwiftShader uses default
configuration without reading a host INI file. No user opt-in is needed.

The package-loading path was tested with an isolated linker against recording
`f1b3c562-4edf-470e-aa97-0ed960b28a89`: it passes the previous missing
`vkGetInstanceProcAddr` failure. The subsequent filesystem calls motivated
bypassing the system loader instead of adding filesystem bindings. Validation
of the complete dependency changes requires a new browser build and replay.

## What remains unverified

Shared-image/mailbox reconstruction, cross-context resource ordering,
shader-location translation, and output-bucket size compatibility remain
unverified. Blink no longer blocks WebGL during recording. The command-buffer
proxy selects the software service for recorded/replayed WebGL contexts, and
GPU-raster prerequisites are enabled by default. No WebGL environment opt-in
is required:

```sh
./replay-chromium/chrome --headless https://chromis.space/species/Chromis
```

This is an experimental path. Full replay and checkpoint restoration remain
required before claiming working software replay.

Validation still requires an actual build and replay tests, including checkpoint
restore with live textures/programs/JIT code and worker-thread WebGL contexts.
The current checkout lacks configured output, generated build headers, and the
ANGLE/SwiftShader source trees. Research used the exact pinned source files;
it is not a substitute for those tests. No claim of a fully working WebGL replay
implementation is made here.
