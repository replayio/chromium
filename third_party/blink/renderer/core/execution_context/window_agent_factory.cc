// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/execution_context/window_agent_factory.h"

#include "third_party/blink/public/common/scheme_registry.h"
#include "third_party/blink/renderer/core/execution_context/window_agent.h"
#include "third_party/blink/renderer/platform/heap/persistent.h"
#include "third_party/blink/renderer/platform/weborigin/scheme_registry.h"
#include "third_party/blink/renderer/platform/weborigin/security_origin.h"
#include "third_party/blink/renderer/platform/wtf/hash_functions.h"
#include "third_party/blink/renderer/platform/wtf/std_lib_extras.h"
#include "third_party/blink/renderer/platform/wtf/text/string_hash.h"

namespace blink {

namespace {

// The agents of all chrome extensions.
class ExtensionAgents final : public GarbageCollected<ExtensionAgents> {
 public:
  void Trace(Visitor* visitor) const {
    visitor->Trace(agents);
    visitor->Trace(record_replay_agents);
  }

  HeapHashMap<AgentClusterKey, WeakMember<WindowAgent>> agents;
  RecordReplayWeakValues<WindowAgent> record_replay_agents;
};

}  // namespace

WindowAgentFactory::WindowAgentFactory(
    AgentGroupScheduler& agent_group_scheduler)
    : agent_group_scheduler_(agent_group_scheduler) {}

WindowAgent* WindowAgentFactory::GetAgentForAgentClusterKey(
    bool has_potential_universal_access_privilege,
    const AgentClusterKey& agent_cluster_key) {
  RecordReplayDropReleased();
  if (has_potential_universal_access_privilege) {
    if (!universal_access_agent_) {
      universal_access_agent_ =
          MakeGarbageCollected<WindowAgent>(*agent_group_scheduler_);
      record_replay_agents_.Track(universal_access_agent_.Get());
    }
    return universal_access_agent_.Get();
  }

  // For `file:` scheme origins.
  if (agent_cluster_key.IsUniversalFileAgent()) {
    if (!file_url_agent_) {
      file_url_agent_ = MakeGarbageCollected<WindowAgent>(
          *agent_group_scheduler_, agent_cluster_key);
      record_replay_agents_.Track(file_url_agent_.Get());
    }
    return file_url_agent_.Get();
  }

  auto* agents = &agents_map_;
  auto* record_replay_agents = &record_replay_agents_;

  // All chrome extensions need to share the same agent because they can
  // access each other's windows directly.
  scoped_refptr<const SecurityOrigin> origin =
      agent_cluster_key.IsOriginKeyed()
          ? scoped_refptr<const SecurityOrigin>(agent_cluster_key.GetOrigin())
          : SecurityOrigin::Create(agent_cluster_key.GetURL());
  if (CommonSchemeRegistry::IsExtensionScheme(origin->Protocol().Ascii())) {
    DEFINE_STATIC_LOCAL(Persistent<ExtensionAgents>, extension_agents,
                        (MakeGarbageCollected<ExtensionAgents>()));
    agents = &extension_agents->agents;
    record_replay_agents = &extension_agents->record_replay_agents;
    record_replay_agents->RecordReplayDropReleased(*agents);
  }

  // For all other cases, we rely on the provided AgentClusterKey.
  auto inserted = agents->insert(agent_cluster_key, nullptr);
  if (inserted.is_new_entry) {
    inserted.stored_value->value = MakeGarbageCollected<WindowAgent>(
        *agent_group_scheduler_, agent_cluster_key);
    record_replay_agents->Track(inserted.stored_value->value.Get());
  }
  return inserted.stored_value->value.Get();
}

void WindowAgentFactory::Trace(Visitor* visitor) const {
  visitor->Trace(universal_access_agent_);
  visitor->Trace(file_url_agent_);
  visitor->Trace(agents_map_);
  visitor->Trace(agent_group_scheduler_);
  visitor->Trace(record_replay_agents_);
}

void WindowAgentFactory::RecordReplayDropReleased() {
  HeapHashSet<WeakMember<WindowAgent>> released =
      record_replay_agents_.RecordReplayDropReleased(agents_map_);
  if (released.empty()) {
    return;
  }
  if (universal_access_agent_ &&
      released.Contains(universal_access_agent_.Get())) {
    universal_access_agent_ = nullptr;
  }
  if (file_url_agent_ && released.Contains(file_url_agent_.Get())) {
    file_url_agent_ = nullptr;
  }
}

}  // namespace blink
