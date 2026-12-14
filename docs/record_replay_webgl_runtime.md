# WebGL replay: existing runtime support and Chromium integration

The earlier document incorrectly required a new backend loader, dispatch ABI,
service thread, mapping-lease API, and checkpoint reconstruction journal. Those
requirements followed from choosing a separately loaded native module; they
were not established backend deficiencies. That architecture has been removed.
The backend changes are the `__xstat64` binding, loading the optional packaged
target-library list through the existing binary loader, undefined weak-symbol
resolution for those libraries, and honoring Linux dynamic TLS offsets.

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

## Failures reproduced and fixed

The package-loading path passes the previous missing `vkGetInstanceProcAddr`
failure. ANGLE's subsequent filesystem calls motivated bypassing the system
loader instead of adding filesystem bindings.

Recording `ba01d8cc-030f-4446-8249-21678f8dd515` exposed two linker defects after
the software Vulkan path began executing:

- SwiftShader's undefined weak TLS initializer for
  `rr::Variable::unmaterializedVariables` was bound to a fatal stub. Linux
  normally resolves this optional reference to null. Packaged replay-only
  libraries now use actual definitions or null for undefined weak references;
  the executable retains its recorded missing-symbol behavior.
- `BuildTLVAddressStub` ignored the offset in a Linux `tls_index` descriptor.
  SwiftShader wrote its Reactor state through a general-dynamic descriptor
  whose offset is 24, then read it through a local-dynamic access at base + 24.
  Returning only the base wrote a different slot and caused a null dereference
  in `rr::Variable::Variable`. The stub now adds the descriptor's offset.

Backend build #5745 (`118854381c68`) passed. Replaying the same recording with
that linker passed both failures and reached checkpoint 34 / progress
177259240 before a renderer command-progress mismatch.

Chromium build #7182 (`75ce74c9dc10`) also passed and produced recording
`41707e32-132f-4c79-9699-b2b1d66c7a2a` on the GPU-less debug host, using the
normal separate GPU process. It includes recording of the 12-byte `ReadPixels`
control result, not the pixel payload. Replay reaches checkpoint 60 of 88,
then fails before consuming that result. A gdb run stopped at the progress
check: the requested get offset is 6089, while both the IPC reply and cached
state report 6092. Command-allocation assertions in build #7184 identified the
cause: Oilpan pre-finalization emitted `DeleteBuffersImmediate` during
`Heap::HandleGCRequest`, with recording events disabled. Collection timing
differs in replay, so the next ordinary command found a three-entry ring
offset difference. WebGL objects now use `RecordReplayGCRelease`: collection
queues a captured GL handle for deletion at the existing deterministic poll,
explicit deletion untracks it, and the callback checks the recorded context
liveness and generation before deleting. This is not an end-to-end replay pass.

## Shared images and pixel validation

Shared-image allocations are outside the WebGL command ring. Replaying only
that ring left the drawing buffer's mailboxes absent from the software service,
so framebuffer clears, blits and readbacks operated on incomplete attachments.
The proxy now mirrors ordinary shared-image creation, CPU upload data, and final
reference destruction. The service uses one SharedImageManager and GL share
group for its contexts, with an independent resource context for allocating and
deleting textures without changing decoder GL state. Creation before the first
WebGL context queues metadata and inputs; initialization materializes those
images through Chromium's GLTextureImageBackingFactory. These calls run under
the same pass-through scope and service lock as software command execution.
They add no recorded GPU pixel payload and leave original renderer IPC intact.

Chromium build #7188 (`eb288d02438e`, backend `118854381c68`) compiled and was
published. Its WebGL 1/2 regression recording
`cc1f3c72-1dd3-4645-8a45-8f7d7229a43a` checks actual pixels after framebuffer
clears, CPU texture uploads, shader draws, drawing-buffer resize/reuse and
WebGL-to-2D-canvas copies. It replays to the endpoint without assertion
mismatches. Restoring a snapshot at checkpoint 2, with live GL resources,
also passes the remaining pixel checks. A fresh `repaintGraphics` request
shows the expected four blue canvases. The same regression on the previous
build fails at the first pixel check, so reaching the endpoint alone is not
the test's success criterion.

Fresh Chromis recording `868f20e0-d91d-46bf-a25a-5b4a6a248ee8` reaches its
endpoint, and a fresh repaint at checkpoint 90 shows the fish. Restoring a
snapshot from checkpoint 50 in a new linker process and repainting at checkpoint
90 produces the identical JPEG. The previous
missing-mailbox and incomplete-framebuffer errors are absent. This recording
also exposes a separate, nonfatal display-lock assertion mismatch in
AIPageContentAgent's content extraction after checkpoint 51. It is not a
clean assertion run, and the WebGL changes do not address that mismatch.

To exercise the pixel regression, serve `gpu/record_replay/testdata` over HTTP
and record `shared_image_pixels.html` with the published browser, using
`RECORD_ALL_CONTENT=1 RECORD_REPLAY_ENABLE_ASSERTS=1`. Its console must print
`WEBGL_PIXEL_TEST_PASS`. Upload the recording and run it with the linker debug
server, verifying the endpoint, absence of assertion mismatches, and a fresh
`repaintGraphics` result. No WebGL feature opt-in is required.

## Remaining coverage

Validation so far uses a GPU-less Linux host: recording still uses Chromium's
separate GPU process with its normal SwiftShader fallback; replay uses the
in-process software service. Hardware-driver shader-interface differences,
worker-thread WebGL, imported native GPU-memory buffers and cross-context
producer/consumer ordering need additional coverage. The shared-image mirror
currently covers ordinary allocations and CPU-data uploads, not native buffer
imports or raster/video-generated image contents. Unsupported imports must not
be mistaken for reconstructed output. The standalone service unit-test target
has not been built by the Chrome CI build; the pixel tests above exercise the
published browser and actual linker instead.
