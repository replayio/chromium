// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/platform/bindings/script_wrappable.h"

#include "third_party/blink/renderer/platform/bindings/dom_data_store.h"
#include "third_party/blink/renderer/platform/bindings/script_state.h"
#include "third_party/blink/renderer/platform/bindings/v8_dom_wrapper.h"
#include "third_party/blink/renderer/platform/heap/visitor.h"
#include "third_party/blink/renderer/platform/wtf/size_assertions.h"
#include "third_party/blink/renderer/platform/wtf/wtf.h"

namespace blink {

struct SameSizeAsScriptWrappable {
  virtual ~SameSizeAsScriptWrappable() = default;
  v8::Persistent<v8::Object> main_world_wrapper_;
  int record_replay_id_;
};

ASSERT_SIZE(ScriptWrappable, SameSizeAsScriptWrappable);

v8::Local<v8::Value> ScriptWrappable::ToV8(ScriptState* script_state) {
  v8::Local<v8::Object> wrapper;
  if (DOMDataStore::GetWrapper(script_state, this).ToLocal(&wrapper))
      [[likely]] {
    return wrapper;
  }
  return Wrap(script_state);
}

v8::Local<v8::Value> ScriptWrappable::ToV8(
    v8::Isolate* isolate,
    v8::Local<v8::Object> creation_context_object) {
  v8::Local<v8::Object> wrapper;
  if (DOMDataStore::GetWrapper(isolate, this).ToLocal(&wrapper)) [[likely]] {
    return wrapper;
  }
  CHECK(!creation_context_object.IsEmpty());
  ScriptState* script_state =
      ScriptState::ForRelevantRealm(isolate, creation_context_object);
  return Wrap(script_state);
}

static ScriptWrappable::RecordReplayPageRealmFunction
    g_record_replay_page_realm_function = nullptr;

// static
void ScriptWrappable::SetRecordReplayPageRealmFunction(
    RecordReplayPageRealmFunction function) {
  g_record_replay_page_realm_function = function;
}

static bool RecordReplayWrapperRealmsEnabled() {
  return g_record_replay_page_realm_function && IsMainThread() &&
         recordreplay::IsRecordingOrReplaying("wrapper-realms");
}

v8::Local<v8::Value> ScriptWrappable::Wrap(ScriptState* script_state) {
  // A missing wrapper is created in the realm of whatever hands the object
  // out, which after a minor GC dropped the old wrapper could be another realm
  // than the one it had. Only wrappers in the page's realm can be dropped, so
  // they are created there again.
  if (record_replay_page_realm_wrapper_ &&
      script_state->World().IsMainWorld() &&
      RecordReplayWrapperRealmsEnabled()) {
    if (ScriptState* page_script_state =
            g_record_replay_page_realm_function(script_state)) {
      script_state = page_script_state;
    }
  }

  const WrapperTypeInfo* wrapper_type_info = ToWrapperTypeInfo(this);

  DCHECK(!DOMDataStore::ContainsWrapper(script_state->GetIsolate(), this));

  v8::Local<v8::Object> wrapper =
      V8DOMWrapper::CreateWrapper(script_state, wrapper_type_info);
  return AssociateWithWrapper(script_state->GetIsolate(), wrapper_type_info,
                              wrapper);
}

v8::Local<v8::Object> ScriptWrappable::AssociateWithWrapper(
    v8::Isolate* isolate,
    const WrapperTypeInfo* wrapper_type_info,
    v8::Local<v8::Object> wrapper) {
  // Nodes find their realm themselves (see Node::AssociateWithWrapper). Any
  // other wrapper a minor GC drops would be created again in the page's realm,
  // so a wrapper in another realm or world is kept instead. Wrappers that
  // replay-only code creates are left as they would be without recording.
  if (wrapper_type_info->wrapper_class_id != WrapperTypeInfo::kNodeClassId &&
      RecordReplayWrapperRealmsEnabled() &&
      !recordreplay::AreEventsDisallowed()) {
    v8::Local<v8::Context> context;
    ScriptState* script_state =
        wrapper->GetCreationContext(isolate).ToLocal(&context)
            ? ScriptState::MaybeFrom(isolate, context)
            : nullptr;
    if (script_state && script_state->World().IsMainWorld() &&
        g_record_replay_page_realm_function(script_state) == script_state) {
      record_replay_page_realm_wrapper_ = true;
    } else {
      record_replay_keep_wrapper_ = true;
    }
  }
  return V8DOMWrapper::AssociateObjectWithWrapper(isolate, this,
                                                  wrapper_type_info, wrapper);
}

void ScriptWrappable::Trace(Visitor* visitor) const {
  v8::Object::Wrappable::Trace(visitor);
  visitor->Trace(wrapper_);
}

const char* ScriptWrappable::GetHumanReadableName() const {
  return ToWrapperTypeInfo(this)->interface_name;
}

}  // namespace blink
