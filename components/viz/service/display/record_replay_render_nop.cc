// Copyright 2020 Record Replay Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Define no-op versions of the record_replay_render.h interface, for fixing linker errors
// on executables that aren't recorded.

#include "components/viz/service/display/record_replay_render.h"

#include "gpu/command_buffer/client/shared_image_interface.h"

namespace recordreplay {

void InitPaintCallback() {}

size_t OnCommitPaint() {
  return 0;
}

void OnReadyToCommit(const void* compositor,
                     int source_frame_number,
                     size_t bookmark) {}

void OnDrawSourceFrame(const void* compositor, int source_frame_number) {}

void OnCompositorDestroyed(const void* compositor) {}

void SubmitCompositorFrame(const viz::LocalSurfaceId& local_surface_id,
                           const viz::CompositorFrame& frame) {}

bool PopulateSkBitmapWithResource(SkBitmap* sk_bitmap, viz::ResourceId resource_id) {
  return false;
}

bool ResourceHasBottomLeftOrigin(viz::ResourceId resource_id) {
  return false;
}

void FinishSubmittedCompositorFrame() {}

void OnPaintFinished(const SkPixmap& pixmap) {}

void OnRepaintFinished() {}

void SetCompositorProxy(cc::ProxyMain* proxy) {}

void CompositorProxyDestroyed(cc::ProxyMain* proxy) {}

void SetRepaintSharedImageInterfaceGetter(
    RepaintSharedImageInterfaceGetter getter) {}

scoped_refptr<gpu::SharedImageInterface> GetRepaintSharedImageInterface() {
  return nullptr;
}

} // namespace recordreplay
