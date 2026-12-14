// Copyright 2024 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_CORE_LOADER_RESOURCE_SVG_DOCUMENT_RESOURCE_H_
#define THIRD_PARTY_BLINK_RENDERER_CORE_LOADER_RESOURCE_SVG_DOCUMENT_RESOURCE_H_

#include "third_party/blink/renderer/core/loader/resource/text_resource.h"
#include "third_party/blink/renderer/platform/heap/member.h"

namespace blink {

class AgentGroupScheduler;
class FetchParameters;
class ResourceFetcher;
class SVGResourceDocumentContent;

class SVGDocumentResource final : public TextResource {
 public:
  static SVGDocumentResource* Fetch(FetchParameters&,
                                    ResourceFetcher*,
                                    AgentGroupScheduler&);

  SVGDocumentResource(const ResourceRequest&,
                      const ResourceLoaderOptions&,
                      const TextResourceDecoderOptions&,
                      SVGResourceDocumentContent*);

  bool CanUseCacheValidator() const override;

  void NotifyStartLoad() override;
  void Finish(base::TimeTicks finish_time,
              base::SingleThreadTaskRunner*) override;
  void FinishAsError(const ResourceError&,
                     base::SingleThreadTaskRunner*) override;

  SVGResourceDocumentContent* GetContent() const { return content_.Get(); }

  // Hashes the resource in SVGDocumentResourceTracker's set while recording or
  // replaying (see BaseMemberHashTraits), as that set's order is the order in
  // which documents are disposed of.
  int RecordReplayId() const { return record_replay_id_; }

  void Trace(Visitor*) const override;

 private:
  void DestroyDecodedDataForFailedRevalidation() override;

  bool UpdateContent();

  Member<SVGResourceDocumentContent> content_;
  const int record_replay_id_;
};

template <>
struct DowncastTraits<SVGDocumentResource> {
  static bool AllowFrom(const Resource& resource) {
    return resource.GetType() == ResourceType::kSVGDocument;
  }
};

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_CORE_LOADER_RESOURCE_SVG_DOCUMENT_RESOURCE_H_
