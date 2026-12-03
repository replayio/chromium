// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/platform/bindings/dom_data_store.h"

namespace blink {

DOMDataStore::DOMDataStore(v8::Isolate* isolate, bool can_use_inline_storage)
    : can_use_inline_storage_(can_use_inline_storage) {}

void DOMDataStore::Dispose() {
  for (auto& it : wrapper_map_) {
    // Explicitly reset references so that a following V8 GC will not find them
    // and treat them as roots. There's optimizations (see
    // EmbedderHeapTracer::IsRootForNonTracingGC) that would not treat them as
    // roots and then Blink would not be able to find and remove them from a DOM
    // world. Explicitly resetting on disposal avoids that problem
    it.value.Reset();
  }
}

// static
ScriptState* DOMDataStore::GetWrapperRealm(ScriptState* script_state,
                                           const ScriptWrappable* object) {
  DOMDataStore& store = script_state->World().DomDataStore();
  const WrapperRefType* ref = nullptr;
  if (store.can_use_inline_storage_) {
    ref = &GetUncheckedInlineStorage(object);
  } else if (auto it = store.wrapper_map_.find(object);
             it != store.wrapper_map_.end()) {
    ref = &it->value;
  }
  if (!ref || ref->IsEmpty()) {
    return nullptr;
  }
  v8::Isolate* isolate = script_state->GetIsolate();
  v8::Local<v8::Context> context =
      ref->IsDropped() ? ref->GetDroppedObjectCreationContext(isolate)
                       : ref->Get(isolate)->GetCreationContextChecked(isolate);
  // A worker's or a shadow realm's context outlives its ScriptState while
  // they are torn down, when no script runs in it anymore.
  return ScriptState::MaybeFrom(isolate, context);
}

void DOMDataStore::Trace(Visitor* visitor) const {
  visitor->Trace(wrapper_map_);
}

}  // namespace blink
