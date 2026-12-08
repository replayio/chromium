// Copyright 2021 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Routines for setting up the recorder handle when recording/replaying.
// This is directly included from files which need it to avoid linker issues.

// This file makes heavy use of libc calls (snprintf/memcpy/strcmp/vfprintf
// etc.) for low-level recorder bootstrapping, so opt out of the
// -Wunsafe-buffer-usage checks for this region.
#ifdef UNSAFE_BUFFERS_BUILD
// TODO(crbug.com/ABC): Remove this and convert code to safer constructs.
#pragma allow_unsafe_buffers
#endif

#include "../../base/record_replay_driver.cc"
#include "base/record_replay.h"
#include "base/record_replay_gpu_raster.h"

#if BUILDFLAG(IS_WIN)

#include <fcntl.h>
#include <io.h>

#else // !BUILDFLAG(IS_WIN)

#include <dlfcn.h>

#if BUILDFLAG(IS_LINUX)
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if BUILDFLAG(IS_MAC)
#include <spawn.h>
#endif

#endif // !BUILDFLAG(IS_WIN)

static void ReportFailure(const char* format, ...) {
  {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
  }
#if BUILDFLAG(IS_WIN)
  // Additionally write the message to a new file. Capturing the output written to
  // stderr by browser subprocesses on windows is surprisingly difficult.
  FILE* f = fopen("record_replay_load_recorder_error.txt", "w");
  if (f) {
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    fprintf(f, "\n");
    va_end(args);
    fclose(f);
  }
#endif
}

static void (*gRecordReplayAttach)(const char* buildId);
static void (*gRecordReplayProfileExecution)(const char* path);
static void (*gRecordReplayRecordCommandLineArguments)(int*, char***);
static void (*gRecordReplaySaveRecording)(const char* dir);

template <typename Src, typename Dst>
static inline void CastPointer(const Src src, Dst* dst) {
  static_assert(sizeof(Src) == sizeof(uintptr_t), "bad size");
  static_assert(sizeof(Dst) == sizeof(uintptr_t), "bad size");
  memcpy((void*)dst, (const void*)&src, sizeof(uintptr_t));
}

template <typename T>
static void RecordReplayLoadSymbol(void* handle, const char* name, T& function) {
#if !BUILDFLAG(IS_WIN)
  void* sym = dlsym(handle, name);
#else
  void* sym = (void*)GetProcAddress((HMODULE)handle, name);
#endif
  if (!sym) {
    ReportFailure("Could not find %s in Record Replay driver.", name);
    return;
  }

  CastPointer(sym, &function);
}

static const char* GetTempDirectory() {
#if !BUILDFLAG(IS_WIN)
  const char* tmpdir = getenv("TMPDIR");
  return tmpdir ? tmpdir : "/tmp";
#else
  return getenv("TEMP");
#endif
}

typedef void* DriverHandle;

static DriverHandle DoLoadDriverHandle(const char* aPath, bool aPrintError = true) {
#if !BUILDFLAG(IS_WIN)
  void* handle = dlopen(aPath, RTLD_LAZY);
  if (!handle && aPrintError) {
    char* error = dlerror();
    ReportFailure("DoLoadDriverHandle: dlopen failed %s: %s", aPath, error ? error : "<no error>");
  }
  return handle;
#else
  HMODULE handle = LoadLibraryA(aPath);
  if (!handle && aPrintError) {
    ReportFailure("DoLoadDriverHandle: LoadLibraryA failed %s: %lu", aPath, GetLastError());
  }
  return handle;
#endif
}

#if BUILDFLAG(IS_WIN)

// On windows the driver DLL *must* have this name, as it will be used to
// lookup symbols in the driver and call them directly in various places
// that can be compiled in executables that don't contain the V8 wrappers.
static const char* WindowsDriverDLL = "windows-recordreplay.dll";

#endif // BUILDFLAG(IS_WIN)

static DriverHandle OpenDriverHandle() {
  // When replaying we will already be able to look up the driver DLL.
  // Use this for an early return on windows so that we don't go through the
  // logic below to create a temporary driver (which isn't supported when
  // replaying before calling RecordReplayAttach).
#if BUILDFLAG(IS_WIN)
  HMODULE module = GetModuleHandleA(WindowsDriverDLL);
  if (module) {
    return module;
  }
#endif

  const char* tmpdir = GetTempDirectory();
  if (!tmpdir) {
    ReportFailure("Can't figure out temporary directory, can't create driver.");
    return nullptr;
  }

  const char* driver = getenv("RECORD_REPLAY_DRIVER");
  if (driver) {
#if BUILDFLAG(IS_WIN)
    // On windows we still need to copy the driver in case it has the wrong name.
    // Don't bother checking to see if it already has the right name, this
    // setting is normally only used during internal testing.
    char driverDir[1024];
    snprintf(driverDir, sizeof(driverDir), "%s\\recordreplay-XXXXXX", tmpdir);
    _mktemp(driverDir);
    if (!CreateDirectoryA(driverDir, nullptr)) {
      ReportFailure("Creating directory for existing driver failed, can't create driver.");
      return nullptr;
    }

    char newDriver[1024];
    snprintf(newDriver, sizeof(newDriver), "%s\\%s", driverDir, WindowsDriverDLL);

    if (!CopyFileA(driver, newDriver, /* bFailIfExists */ true)) {
      ReportFailure("Copying existing driver failed, can't create driver.");
      return nullptr;
    }
    return DoLoadDriverHandle(newDriver);
#else
    return DoLoadDriverHandle(driver);
#endif
  }

  char filename[1024];
#if BUILDFLAG(IS_WIN)
  char driverDir[1024];
  snprintf(driverDir, sizeof(driverDir), "%s\\%s",
           tmpdir, recordreplay::gBuildId);
  if (!CreateDirectoryA(driverDir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
    ReportFailure("Creating directory for driver failed, can't create driver.");
    return nullptr;
  }
  snprintf(filename, sizeof(filename), "%s\\%s",
           driverDir, WindowsDriverDLL);
#else
  snprintf(filename, sizeof(filename), "%s/%s.so",
           tmpdir, recordreplay::gBuildId);
#endif

  DriverHandle handle = DoLoadDriverHandle(filename, /* aPrintError */ false);
  if (handle) {
    return handle;
  }

  char tmpFilename[1024];
#if !BUILDFLAG(IS_WIN)
  snprintf(tmpFilename, sizeof(tmpFilename), "%s/recordreplay.so-XXXXXX", tmpdir);
  int fd = mkstemp(tmpFilename);
#else
  int fd;
  for (int i = 0; i < 10; i++) {
    snprintf(tmpFilename, sizeof(tmpFilename), "%s\\recordreplay.dll-XXXXXX", tmpdir);
    _mktemp(tmpFilename);
    fd = _open(tmpFilename, O_CREAT | O_TRUNC | O_WRONLY | O_BINARY);
    if (fd >= 0) {
      break;
    }
  }
  #define write _write
  #define close _close
#endif
  if (fd < 0) {
    ReportFailure("mkstemp failed, can't create driver.");
    return nullptr;
  }

  int nbytes = write(fd, recordreplay::gRecordReplayDriver, recordreplay::gRecordReplayDriverSize);
  if (nbytes != recordreplay::gRecordReplayDriverSize) {
    ReportFailure("write to driver temporary file failed, can't create driver.");
    return nullptr;
  }

#if BUILDFLAG(IS_LINUX)
  // Not close(): this binary has its own (base/files/scoped_file_linux.cc),
  // which looks libc's up on its first call. That lookup belongs after the
  // attach, where the driver records it and answers with its own close, as in
  // a process that finds the driver file written.
  syscall(SYS_close, fd);
#else
  close(fd);
#endif

  int rv;

#if BUILDFLAG(IS_MAC)
  // Strip any quarantine flag on the written file, if necessary, so that
  // the file can be run or loaded into a process. macOS quarantines any
  // files created by the browser even if they are related to the update
  // process.
  char* args[] = {
    strdup("/usr/bin/xattr"),
    strdup("-d"),
    strdup("com.apple.quarantine"),
    tmpFilename,
    nullptr,
  };
  char* empty_environ = nullptr;
  pid_t pid;
  rv = posix_spawn(&pid, "/usr/bin/xattr", nullptr, nullptr, args, &empty_environ);
  if (rv < 0) {
    ReportFailure("Recorder initialization warning: posix_spawn failed %d");
  }

  rv = waitpid(pid, nullptr, 0);
  if (rv < 0) {
    ReportFailure("Recorder initialization warning: waitpid failed %d", errno);
  }
#endif // BUILDFLAG(IS_MAC)

  rv = rename(tmpFilename, filename);
  if (rv < 0) {
    ReportFailure("renaming temporary driver failed");
  }

  return DoLoadDriverHandle(filename);
}

static void MaybeStartProfiling() {
  const char* directory = getenv("RECORD_REPLAY_PROFILE_DIRECTORY");
  if (!directory) {
    return;
  }

  char path[1000];
  snprintf(path, sizeof(path), "%s/profile-%d.log", directory, rand());

  gRecordReplayProfileExecution(path);
}

static __attribute__((noinline)) void BusyWait() {
  fprintf(stderr, "Busy-waiting...\n");
  volatile int x = 1;
  while (x) {}
}

static bool RecordReplayRecordingDisabled(bool cmdline_for_recording) {
  if (recordreplay::RecordingDisabled()) {
    if (getenv("RECORD_REPLAY_WAIT_AT_DONT_RECORD")) {
      BusyWait();
    }
    return true;
  }
  return !recordreplay::RecordsAllContent() && !cmdline_for_recording;
}

// Return whether the current process should be recorded. May update the arguments.
static bool RecordReplayShouldRecord(int* pargc, const char*** pargv) {
#if BUILDFLAG(IS_WIN)

  // On windows the command line is managed through the CommandLine interface.
  base::CommandLine::Init(0, nullptr);

  base::CommandLine* command_line = base::CommandLine::ForCurrentProcess();
  std::string type = command_line->GetSwitchValueASCII("type");

  if (type.length()) {
    // Only renderer processes are recorded/replayed.
    if (type == "renderer") {
      bool for_recording_flag = command_line->HasSwitch("record-replay-for-recording");
      return !RecordReplayRecordingDisabled(for_recording_flag);
    }
    return false;
  }

  // Append required switches, see below.
  command_line->AppendSwitch("no-sandbox");
  command_line->AppendSwitch("disable-gpu");

#else // !BUILDFLAG(IS_WIN)

  // Also check flags for `record-replay-for-recording` argument.
  bool for_recording_flag = false;

  // Figure out what type of process this is.
  const char* type = nullptr;
  for (int i = 0; i < *pargc; i++) {
    if (!type && !strncmp((*pargv)[i], "--type=", 7)) {
      type = (*pargv)[i] + 7;
    }
    if (!strcmp((*pargv)[i], "--record-replay-for-recording")) {
      for_recording_flag = true;
    }
    if (!strcmp((*pargv)[i], "--pdf-renderer")) {
      return false;
    }
    // The browser's own UI, such as the omnibox popup it preloads at startup,
    // is not content and is never recorded.
    if (!strcmp((*pargv)[i], "--top-chrome-webui")) {
      return false;
    }
    // The PDF viewer extension is the browser's UI around a PDF, whose content
    // the pdf renderer above draws.
    if (!strcmp((*pargv)[i], "--record-replay-pdf-viewer")) {
      return false;
    }
  }

  if (type) {
    // Only renderer processes are recorded/replayed.
    if (!strcmp(type, "renderer")) {
      return !RecordReplayRecordingDisabled(for_recording_flag);
    }
    return false;
  }

  // If there is no type, this is the main process. Add a couple command line
  // arguments which are required to record/replay.
  const char** nargv = new const char*[*pargc + 6];
  memcpy(nargv, *pargv, *pargc * sizeof(char*));
  *pargv = nargv;

  // Recording processes currently need the sandbox disabled in order to
  // write out recording IDs to the specified path name.
  (*pargv)[*pargc] = strdup("--no-sandbox");

  // A run that asks for GPU raster keeps the GPU: its renderers record what
  // they read of the GPU process's state instead. The variable alone switches
  // a run over, so GPU raster is turned on whatever the GPU, on SwiftShader
  // unless the run picks another ANGLE backend. Without one, a host with no GPU
  // falls back to software compositing.
  if (recordreplay::GpuRasterRequested()) {
    bool picks_angle = false;
    for (int i = 0; i < *pargc; i++) {
      if (!strncmp((*pargv)[i], "--use-angle=", 12) ||
          !strncmp((*pargv)[i], "--use-gl=", 9)) {
        picks_angle = true;
      }
    }
    int added = 1;
    (*pargv)[*pargc + added++] = strdup("--enable-gpu-rasterization");
    (*pargv)[*pargc + added++] = strdup("--ignore-gpu-blocklist");
    (*pargv)[*pargc + added++] = strdup("--enable-unsafe-swiftshader");
    if (!picks_angle) {
      (*pargv)[*pargc + added++] = strdup("--use-angle=swiftshader");
    }
    (*pargv)[*pargc + added] = nullptr;
    *pargc += added;
    return false;
  }

  // Recording/replaying currently requires software rendering.
  (*pargv)[*pargc + 1] = strdup("--disable-gpu");

  // That flag alone leaves the renderer compositing through the GPU process's
  // command buffers, whose state it reads from memory the GPU process writes:
  // nothing a replay has. Chromium 108, where the line above was written,
  // composited in software once the GPU was off.
  (*pargv)[*pargc + 2] = strdup("--disable-gpu-compositing");

  (*pargv)[*pargc + 3] = nullptr;
  *pargc += 3;

#endif // !BUILDFLAG(IS_WIN)

  return false;
}

static void* RecordReplayAttach(int* pargc, const char*** pargv) {
  if (!RecordReplayShouldRecord(pargc, pargv)) {
    return nullptr;
  }

  if (getenv("RECORDING_WAIT_AT_ATTACH"))
    BusyWait();

  void* handle = OpenDriverHandle();
  if (!handle) {
    return nullptr;
  }

  RecordReplayLoadSymbol(handle, "RecordReplayAttach", gRecordReplayAttach);
  RecordReplayLoadSymbol(handle, "RecordReplayProfileExecution", gRecordReplayProfileExecution);
  RecordReplayLoadSymbol(handle, "RecordReplaySaveRecording", gRecordReplaySaveRecording);
  RecordReplayLoadSymbol(handle, "RecordReplayRecordCommandLineArguments",
                         gRecordReplayRecordCommandLineArguments);

  gRecordReplayAttach(recordreplay::gBuildId);
  gRecordReplaySaveRecording(nullptr);

#if BUILDFLAG(IS_WIN)
  // On windows we don't need to explicitly record/replay the arguments because
  // they're fetched via a recorded call, but we do need to record the executable
  // path as the recorder uses this to determine the install directory.
  char filename[1024];
  GetModuleFileNameA(nullptr, filename, sizeof(filename));
  int fake_argc = 1;
  char* fake_argv[] = { filename };
  char** pfake_argv[] = { fake_argv };
  gRecordReplayRecordCommandLineArguments(&fake_argc, pfake_argv);
#else
  gRecordReplayRecordCommandLineArguments(pargc, (char***)pargv);
#endif

  MaybeStartProfiling();

  return handle;
}
