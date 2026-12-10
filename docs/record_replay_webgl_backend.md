# Native WebGL replay integration

This document describes the Chromium code in PR #1901 and the backend work
needed to run it. **The PR is not yet an end-to-end WebGL implementation.**
The WebGL creation restriction remains enabled. Native-module loading alone
will not make the remaining shared-image and shader-interface work disappear.

## Chromium code provided

Recording retains the normal hardware GPU process. Replay retains the renderer's
`CommandBufferProxyImpl`, GLES client, Mojo messages, and recorded callbacks.
Compact GPU observations are captured at their client consumption sites. Pixel
and buffer payloads are intended to come from software execution during replay,
not from recorded GPU output.

`base/record_replay_webgl.h` defines a versioned, fixed-layout dispatch request.
`CommandBufferProxyImpl` mirrors these operations:

| Operation | Hook | Native behavior |
| --- | --- | --- |
| Create context | After successful original `CreateCommandBuffer` reply | Create matching WebGL version and decoder kind; use the original command-buffer ID |
| Register buffer | After constructing the renderer buffer | Borrow the original mapping under its original transfer-buffer ID |
| Select ring | `SetGetBuffer` | Select that ID in the private `CommandBufferService` |
| Execute | `OrderingBarrierHelper`, before original submission | Decode through the submitted put offset and finish software writes |
| Destroy buffer | After original deferred destroy enqueue | Remove the ID from the native service |
| Destroy context | Proxy destruction | Destroy the native decoder/resources |

The hooks require both `RECORD_REPLAY_WEBGL` and `RECORD_REPLAY_GPU_RASTER` in the
recorded environment. Neither variable removes the existing Blink WebGL guard.
`ReplayWebGL` does nothing while recording; it calls the backend binding only
while replaying. No native service address is stored in the recorded proxy.

`gpu/record_replay:webgl_service` is a separate loadable module. It reuses
`CommandBufferService`, `GLES2Decoder`, `ContextGroup`, and Chromium GL setup;
it does not create another GLES client or allocate substitute client IDs.
It explicitly selects ANGLE/SwiftShader and rejects an existing hardware GL
implementation. Native progress is private: the service never receives the
recorded command-buffer shared-state mapping. Decoder callbacks and tracing
output do not call into the recorded renderer.

The initial implementation finishes each submission synchronously. This is
deliberately conservative: a recorded token or get offset must not allow the
renderer to recycle memory while software still uses it. A future asynchronous
implementation needs completion barriers at **every** reuse/consumption point,
including query slot retirement and successful nonblocking progress polls.

## Backend binding

Add a binding for the unmangled symbol `RecordReplayWebGLDispatch` in
`src/cpp/linker/BindingInternal.cpp`. Its ordinary Chromium implementation
returns `kUnavailable`, causing a diagnostic failure if replay attempts to use
an unsupported runtime. Do not silently return success.

The binding must:

1. Validate the request address, ABI version, and request size. Version 1 is
   40 bytes: version at byte 0, size at 4, operation at 8, context type at 12,
   context ID at 16, argument at 24, mapping size at 28, mapping address at 32.
   Enum values and operation semantics are defined in the Chromium header.
2. Load the native module matching this Chromium build and resolve its exported
   `ReplayWebGLServiceDispatch` entry point. Call it with the same request ABI.
3. Marshal the call to one native service thread. All contexts use this thread;
   callers may be renderer main threads or worker threads. Serialize native
   calls without inserting recorded synchronization events.
4. Wait for dispatch completion and propagate the status. Do not wait for a
   recorded task, renderer callback, or simulated GPU reply while inside this
   binding. The proxy holds its shared-state lock at several dispatch sites.
5. Leave original IPC untouched. The native service must not send its own Mojo
   messages, query acknowledgments, context-loss callbacks, or console messages
   into recorded execution.

This must be a **native** loader/execution path. Current
`src/cpp/linker/BindingSystem.cpp` resolves `dlopen`/`dlsym` through replay binary
mappings; calling those functions from pass-through recorded code does not
provide a native ANGLE module. Likewise, the behavior in
`src/cpp/recording/FunctionPthreads.cpp` cannot be used for SwiftShader workers.
An events-disallowed scope is not a substitute for this integration.

Keep native module dependencies, allocation, TLS, thread creation, synchronization,
clocks, and file loading outside the recorded linker and event stream. Use
native failure diagnostics without changing recorded client observations.
The module has its own base/GL state and therefore requires a non-component
build. Do not resolve its dependencies against the recorded renderer's globals.

## Mapping lifetime and outputs

For registration, validate the complete address range and keep a mapping lease
for the native service. `BorrowedBuffer` does not own or unmap renderer memory.
Do not hold a `scoped_refptr<gpu::Buffer>` from the recorded heap in the native
module: its refcount and destructor belong to recorded execution.

The service retains mapped addresses between calls. A mapping must remain
accessible until unregister or context destruction completes. Unlike the normal
GPU service, unregister also detaches a selected command ring: its submitted
commands have completed, and retaining that borrowed reference could alias a
new mapping after renderer unmap/address reuse. A submission after destroying
the ring must select a new registered ring. Audit that invariant against the
client command helper and cover it in integration tests.

Each successful flush finishes pending software reads/writes before returning.
Original result/transfer memory receives software output directly. Do not copy
the entire output buffer into the recording. Query results, errors, bucket
metadata, and other compact observations continue to use their explicit
record/replay calls. Never point the native service at the proxy's progress
shared state or restore recorded progress into the native service.

Byte-identical hardware/software pixels are not required. This does not permit
different buffer extents, invalid addresses, mismatched shader locations, or
uninitialized payloads. JavaScript that branches on different readback values
needs end-to-end replay testing even when visual equivalence is sufficient.

## Checkpoints, rewind, and fork

Integrate the native service with the checkpoint/fork paths in
`src/cpp/linker/Snapshot.cpp`, `Thread.cpp`, and the relevant manifest lifecycle.
Treat the service as external state, not snapshot-restorable C++ memory.

Before checkpoint/fork, stop new dispatches and drain all outstanding calls.
The synchronous API provides a boundary with no renderer-memory access in
flight, but ANGLE/SwiftShader may still own sleeping workers, mutexes, TLS, and
driver allocations. Do not resume a fork child with those inherited objects or
untracked native workers. The runtime must tear down/reinitialize native state
using a safe platform-specific lifecycle, or prevent such forks until it can.
`kShutdownService` destroys contexts and shuts down the GL implementation; it
is one-way and rejects later requests. Reload a fresh module before subsequent
use. Verify that platform GL shutdown has joined all workers and released native
registrations before unloading or forking; do not infer this from absence of
in-flight dispatches alone.

On rewind, rebuild the exact resource state associated with the restored
renderer checkpoint before accepting more submissions. Reusing the latest
software context after restoring old renderer memory is incorrect. The module
provides `kResetService` to destroy contexts; it does **not** implement resource
serialization or reconstruct old state on its own.

One implementation is a replay-only journal of context creation, registrations,
command submissions, and the input bytes each submission used. Retain input
versions before execution or reuse, replay them into fresh contexts on restore,
and then rebind current renderer mappings. Do not replay historical writes into
current mappings while reconstructing; use isolated scratch mappings first.
This journal is native replay state, not recording data. It needs checkpoint
indexing and reclamation; a framebuffer clear cannot discard history needed by
live textures, programs, buffers, queries, or another context. An alternative is
explicit resource snapshots plus a bounded journal after each snapshot.

Handle context destruction, failed creation, recorded context loss, divergent
execution, and replay shutdown in this lifecycle. A native context loss is a
replay failure; it must not invent a different recorded context-loss callback.

## Chromium work still required before activation

These are Chromium responsibilities, not work to hide in the backend binding:

* Mirror shared-image creation, destruction, updates, and access dependencies
  from `SharedImageInterfaceProxy`/`GpuChannelHost` into native software backings.
  The current per-context `SharedImageManager` has no such backings. WebGL's
  drawing buffer and texture imports therefore cannot yet execute correctly.
  Use a service-wide manager and versioned mailbox content for Canvas2D,
  compositing, video/image uploads, and cross-context consumers.
* Preserve GPU-channel dependency ordering. The initial proxy hooks submit
  eagerly and do not carry `pending_sync_token_fences_` or shared-image deferred
  requests. Independent contexts can use the current synchronous path; shared
  resources need a scheduler or a submission/consumption protocol that cannot
  deadlock waiting on a producer still in recorded execution.
* Translate recorded program interfaces to native ones by program/link
  generation: attribute locations, uniform locations and array elements,
  uniform-block indices, and transform-feedback interfaces. Matching the
  decoder kind does not ensure matching hardware/software assignments.
* Separate captured metadata reads from native output buckets. Hardware and
  software bucket lengths can differ; replaying hardware-sized `GetBucketData`
  against a smaller software bucket can itself cause a decoder error before
  captured metadata is restored. Merely capturing final getter values does
  not fix that command-stream mismatch.
* Audit all result consumers, extension/capability negotiation, failed shader
  compilation/linking, and output sizing. Unsupported hardware-only behavior
  must produce an explicit compatibility failure, not silently wrong rendering.
* Connect WebGL mailbox versions to the existing software paint reconstruction
  and exercise onscreen and OffscreenCanvas paths before removing Blink's guard.

## Build and verification

With a complete Chromium checkout and a non-component configuration that builds
ANGLE with SwiftShader:

```
autoninja -C out/Replay gpu/record_replay:webgl_service \
    gpu/record_replay:webgl_service_unittests
out/Replay/webgl_service_unittests
```

Package the module and its matching ANGLE EGL/GLES libraries, SwiftShader Vulkan
library, and ICD metadata. The native tests exercise real SwiftShader result
and pixel writes and invalid registration handling; they do not skip when
software GL is unavailable. They are not hardware-recording/replay tests.

End-to-end tests must additionally cover WebGL1/2, shader relinking, readPixels,
buffer readback, ring wrap/reuse, asynchronous queries, context loss, OffscreenCanvas,
mailbox imports/exports, checkpoint restore, fork, and shutdown. Verify both no
GPU process/device access on replay and no payload-sized recording growth.

At the time of this patch, the local ABI layout check and focused query harness
pass. Native service tests and a Chromium build have **not run**: the checkout
has no generated build headers or configured output, and its ANGLE/SwiftShader
source directories and build toolchain are absent. This is not a claim that
the native module compiles or that browser replay works.
