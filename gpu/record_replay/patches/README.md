# Software GL dependency changes

`build.cjs` applies these patches to the exact ANGLE and SwiftShader revisions
in DEPS before GN generation and reverses them on exit (including cancellation).
The patch script rejects a different revision and never resets unrelated edits.
For direct GN/Ninja builds, run `python3 gpu/record_replay/patches/apply.py` first,
and use `--revert` when finished.

The renderer's software service enables replay mode before initializing GL.
Recording's separate GPU process never enables it.

* ANGLE takes SwiftShader's Vulkan dispatch directly, bypassing the system
  loader and its environment/directory changes. Its job pool runs synchronously;
  asynchronous cleanup and command-buffer reset are disabled.
* SwiftShader uses default configuration without reading a host INI file, a Marl
  scheduler with zero workers, and synchronous queue submissions. Submissions
  drain rendering before returning, including submissions without a fence.
* SwiftShader remains a separate target binary because its Vulkan function names
  conflict with Volk's function-pointer globals in Chrome. The package lists it
  in `replay-libraries.json`, which the linker adds before the executable using
  its existing binary loading, binding, allocation, and snapshot mechanisms.

The small replay setup entry point is obtained from SwiftShader's existing
`vkGetInstanceProcAddr`; it is not a backend binding or a native-module ABI.
