/*
 * Copyright (C) 2009 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE COMPUTER, INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE COMPUTER, INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "third_party/blink/renderer/modules/webgl/webgl_object.h"

#include <limits>

#include "gpu/command_buffer/client/gles2_interface.h"
#include "third_party/blink/renderer/modules/webgl/webgl_context_object_support.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"

namespace blink {

WebGLObject::WebGLObject(WebGLContextObjectSupport* context)
    : context_(context),
      context_generation_at_creation_(std::numeric_limits<uint64_t>::max()) {
  if (context_) {
    context_generation_at_creation_ = context->GetContextGeneration();
  }
}

WebGLObject::~WebGLObject() = default;

bool WebGLObject::Validate(const WebGLContextObjectSupport* context) const {
  // The contexts and context groups no longer maintain references to all
  // the objects they ever created, so there's no way to invalidate them
  // eagerly during context loss. The invalidation is discovered lazily.
  return (context == context_ && context_ != nullptr &&
          context_generation_at_creation_ == context->GetContextGeneration());
}

void WebGLObject::SetObject(GLuint object, ObjectType type) {
  // SetObject may only be called when this container is in the
  // uninitialized state: object==0 && marked_for_deletion==false.
  DCHECK(!object_);
  DCHECK(!MarkedForDeletion());
  object_ = object;
  if (object && context_ && recordreplay::IsRecordingOrReplaying()) {
    gc_release_id_ = RecordReplayGCRelease::Track(
        v8::Isolate::TryGetCurrent(), this,
        blink::BindOnce(&WebGLObject::ReleaseAtGCPoll, WrapWeakPersistent(this),
                        WrapWeakPersistent(context_.Get()), object,
                        context_generation_at_creation_, type));
  }
}

void WebGLObject::UntrackGCRelease() {
  if (gc_release_id_ && RecordReplayGCRelease::Untrack(gc_release_id_)) {
    gc_release_id_ = 0;
  }
}

void WebGLObject::ReleaseAtGCPoll(WebGLObject* object,
                                 WebGLContextObjectSupport* context,
                                 GLuint handle,
                                 uint64_t generation,
                                 ObjectType type) {
  // The recording may collect the context together with this wrapper. Replay
  // keeps the wrapper (and its context) alive until this deterministic poll.
  context = RecordReplayGCRelease::RecordedAlive(context);
  if (object) {
    object->gc_release_id_ = 0;
    object->Detach();
    object->object_ = 0;
    object->marked_for_deletion_ = true;
  }
  if (!context || context->GetContextGeneration() != generation ||
      !context->ContextGL()) {
    return;
  }
  auto* gl = context->ContextGL();
  // Match pre-finalization: delete the GL resource without traversing other
  // Oilpan objects, which can have been collected in the same GC.
  switch (type) {
    case ObjectType::kBuffer:
      gl->DeleteBuffers(1, &handle);
      break;
    case ObjectType::kTexture:
      gl->DeleteTextures(1, &handle);
      break;
    case ObjectType::kRenderbuffer:
      gl->DeleteRenderbuffers(1, &handle);
      break;
    case ObjectType::kFramebuffer:
      gl->DeleteFramebuffers(1, &handle);
      break;
    case ObjectType::kShader:
      gl->DeleteShader(handle);
      break;
    case ObjectType::kProgram:
      gl->DeleteProgram(handle);
      break;
    case ObjectType::kQuery:
      gl->DeleteQueriesEXT(1, &handle);
      break;
    case ObjectType::kSampler:
      gl->DeleteSamplers(1, &handle);
      break;
    case ObjectType::kTransformFeedback:
      gl->DeleteTransformFeedbacks(1, &handle);
      break;
    case ObjectType::kVertexArray:
      gl->DeleteVertexArraysOES(1, &handle);
      break;
  }
}

void WebGLObject::ResetUnownedObject() {
  DCHECK(object_);
  UntrackGCRelease();
  object_ = 0;
}

void WebGLObject::DeleteObject(gpu::gles2::GLES2Interface* gl) {
  marked_for_deletion_ = true;
  if (!HasObject())
    return;

  if (!context_) {
    return;
  }

  if (context_->GetContextGeneration() != context_generation_at_creation_) {
    // This object has been invalidated.
    return;
  }

  if (!attachment_count_) {
    if (!gl)
      gl = context_->ContextGL();
    if (gl) {
      UntrackGCRelease();
      DeleteObjectImpl(gl);
      object_ = 0;
    }
  }
}

void WebGLObject::Detach() {
  attachment_count_ = 0;  // Make sure OpenGL resource is eventually deleted.
}

void WebGLObject::DetachAndDeleteObject() {
  // To ensure that all platform objects are deleted after being detached,
  // this method does them together.
  Detach();
  DeleteObject(nullptr);
}

void WebGLObject::Dispose() {
  DCHECK(!destruction_in_progress_);
  // This boilerplate pre-finalizer is sufficient for all subclasses, as long
  // as they implement DeleteObjectImpl properly, and don't try to touch
  // other objects on the Oilpan heap if the destructor's been entered.
  destruction_in_progress_ = true;
  if (RecordReplayGCRelease::OnCollected(gc_release_id_)) {
    // GC timing is not replayed. Its only effect here is to schedule the
    // captured handle's deletion at the existing recorded GC-release poll.
    Detach();
    object_ = 0;
    marked_for_deletion_ = true;
    return;
  }
  DetachAndDeleteObject();
}

bool WebGLObject::DestructionInProgress() const {
  return destruction_in_progress_;
}

void WebGLObject::OnDetached(gpu::gles2::GLES2Interface* gl) {
  if (attachment_count_)
    --attachment_count_;
  if (marked_for_deletion_)
    DeleteObject(gl);
}

void WebGLObject::Trace(Visitor* visitor) const {
  visitor->Trace(context_);
  ScriptWrappable::Trace(visitor);
}

}  // namespace blink
