/*
 * Copyright (C) 2011 Google Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above
 * copyright notice, this list of conditions and the following disclaimer
 * in the documentation and/or other materials provided with the
 * distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY GOOGLE INC. AND ITS CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL GOOGLE INC.
 * OR ITS CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "third_party/blink/renderer/core/inspector/network_resources_data.h"

#include <memory>

#include "base/numerics/safe_conversions.h"
#include "third_party/blink/renderer/core/dom/dom_implementation.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/loader/fetch/resource.h"
#include "third_party/blink/renderer/platform/loader/fetch/resource_response.h"
#include "third_party/blink/renderer/platform/network/encoded_form_data.h"
#include "third_party/blink/renderer/platform/wtf/hash_map.h"
#include "third_party/blink/renderer/platform/wtf/shared_buffer.h"

namespace blink {

namespace {

bool IsPossiblyTextResourceType(InspectorPageAgent::ResourceType type) {
  return type == InspectorPageAgent::kManifestResource ||
         type == InspectorPageAgent::kStylesheetResource ||
         type == InspectorPageAgent::kScriptResource ||
         type == InspectorPageAgent::kDocumentResource ||
         type == InspectorPageAgent::kFetchResource ||
         type == InspectorPageAgent::kXHRResource;
}

bool IsHTTPErrorStatusCode(int status_code) {
  return status_code >= 400;
}

}  // namespace

void XHRReplayData::AddHeader(const AtomicString& key,
                              const AtomicString& value) {
  headers_.Set(key, value);
}

XHRReplayData::XHRReplayData(ExecutionContext* execution_context,
                             const AtomicString& method,
                             const KURL& url,
                             bool async,
                             bool include_credentials)
    : execution_context_(execution_context),
      method_(method),
      url_(url),
      async_(async),
      include_credentials_(include_credentials) {}

// ResourceData
NetworkResourcesData::ResourceData::ResourceData(
    NetworkResourcesData* network_resources_data,
    const String& request_id,
    const String& loader_id,
    const KURL& requested_url)
    : network_resources_data_(network_resources_data),
      request_id_(request_id),
      loader_id_(loader_id),
      requested_url_(requested_url),
      base64_encoded_(false),
      is_content_evicted_(false),
      type_(InspectorPageAgent::kOtherResource),
      http_status_code_(0),
      raw_header_size_(0),
      pending_encoded_data_length_(0),
      cached_resource_(nullptr) {}

void NetworkResourcesData::ResourceData::Trace(Visitor* visitor) const {
  visitor->Trace(network_resources_data_);
  visitor->Trace(xhr_replay_data_);
  visitor->template RegisterWeakCallbackMethod<
      NetworkResourcesData::ResourceData,
      &NetworkResourcesData::ResourceData::ProcessCustomWeakness>(this);
  visitor->Trace(record_replay_pinned_);
}

void NetworkResourcesData::ResourceData::SetContent(const String& content,
                                                    bool base64_encoded) {
  DCHECK(!HasData());
  DCHECK(!HasContent());
  content_ = content;
  base64_encoded_ = base64_encoded;
}

size_t NetworkResourcesData::ResourceData::ContentSize() const {
  size_t size = 0;
  if (HasData()) {
    DCHECK(!HasContent());
    size = data_buffer_->size();
  }
  if (HasContent()) {
    DCHECK(!HasData());
    size = content_.CharactersSizeInBytes();
  }
  if (post_data_)
    size += post_data_->SizeInBytes();
  return size;
}

size_t NetworkResourcesData::ResourceData::RemoveResponseContent() {
  DCHECK(HasContent());
  DCHECK(!HasData());
  const size_t size = content_.CharactersSizeInBytes();
  content_ = String();
  return size;
}

size_t NetworkResourcesData::ResourceData::EvictContent() {
  size_t size = ContentSize();
  is_content_evicted_ = true;
  data_buffer_ = std::nullopt;
  content_ = String();
  post_data_ = nullptr;
  return size;
}

const Resource* NetworkResourcesData::ResourceData::CachedResource() const {
  // Runs the release of a resource the recording's GC collected, so that both
  // sides find the same one.
  if (record_replay_release_id_) {
    RecordReplayGCRelease::ForcePoll(v8::Isolate::TryGetCurrent());
  }
  return cached_resource_.Get();
}

// While recording or replaying, the GC collects the resource as upstream, but
// what that saves for the DevTools client happens at the next GC poll on both
// sides. The recording takes the content when the GC collects it, and the
// release records it for the replay.
void NetworkResourcesData::ResourceData::SetResource(
    const Resource* cached_resource) {
  RecordReplayUntrack();
  cached_resource_ = cached_resource;
  if (cached_resource &&
      recordreplay::IsRecordingOrReplaying("leak-references",
                                           "NetworkResourcesData")) {
    record_replay_release_id_ = RecordReplayGCRelease::Track(
        v8::Isolate::TryGetCurrent(), cached_resource,
        blink::BindOnce(&ResourceData::RecordReplayRelease,
                        WrapWeakPersistent(this)));
    if (!record_replay_release_id_) {
      record_replay_pinned_ = cached_resource;
    }
  }
  if (const auto* font_resource = DynamicTo<FontResource>(cached_resource))
    font_resource->AddClearDataObserver(this);
}

void NetworkResourcesData::ResourceData::RecordReplayUntrack() {
  if (!recordreplay::IsRecordingOrReplaying()) {
    return;
  }
  RecordReplayGCRelease::Untrack(record_replay_release_id_);
  record_replay_release_id_ = 0;
  record_replay_collected_.reset();
  record_replay_pinned_ = nullptr;
  // Saving content when the GC collects it would update data which is no
  // longer tracked, at a point which doesn't replay.
  cached_resource_ = nullptr;
}

// static
NetworkResourcesData::ResourceData::CollectedContent
NetworkResourcesData::ResourceData::TakeCollectedContent(
    const Resource* resource) {
  // This runs in the GC, at a point which doesn't replay, and takes locks
  // there. While recording, the release records the result for the replay.
  std::optional<recordreplay::AutoPassThroughEvents> pass_through;
  if (recordreplay::IsRecordingOrReplaying()) {
    pass_through.emplace();
  }
  CollectedContent collected;
  // Mark loaded resources or resources without the buffer as loaded.
  if (resource->IsLoaded() || !resource->ResourceBuffer()) {
    if (!IsHTTPErrorStatusCode(resource->GetResponse().HttpStatusCode())) {
      collected.has_content = InspectorPageAgent::CachedResourceContent(
          resource, &collected.content, &collected.base64_encoded, nullptr);
    }
  } else {
    // We could be evicting resource being loaded, save the loaded part, the
    // rest will be appended.
    collected.buffer = resource->ResourceBuffer();
  }
  return collected;
}

void NetworkResourcesData::ResourceData::SaveCollectedContent(
    const CollectedContent& collected) {
  if (collected.buffer) {
    network_resources_data_->MaybeAddResourceData(RequestId(),
                                                  collected.buffer);
  } else if (collected.has_content) {
    network_resources_data_->SetResourceContent(RequestId(), collected.content,
                                                collected.base64_encoded);
  }
}

void NetworkResourcesData::ResourceData::ProcessCustomWeakness(
    const LivenessBroker& info) {
  if (!cached_resource_ || info.IsHeapObjectAlive(cached_resource_))
    return;

  // Only when recording, as the replay keeps the resource alive until the
  // release runs.
  if (RecordReplayGCRelease::OnCollected(record_replay_release_id_)) {
    // Evicted content stays evicted, so saving it would do nothing.
    if (!IsContentEvicted()) {
      record_replay_collected_ = std::make_unique<CollectedContent>(
          TakeCollectedContent(cached_resource_));
    }
    cached_resource_ = nullptr;
    return;
  }

  // Don't update data about network resources non-deterministically.
  if (recordreplay::AreEventsDisallowed()) {
    cached_resource_ = nullptr;
    return;
  }

  SaveCollectedContent(TakeCollectedContent(cached_resource_));
  cached_resource_ = nullptr;
}

// static
void NetworkResourcesData::ResourceData::RecordReplayRelease(
    ResourceData* data) {
  // Data which left its NetworkResourcesData untracks the release, so null
  // data is the GC collecting it together with the resource. The recording
  // can find it still alive where the replay's GC already collected it, so
  // the content is recorded either way. Content evicted since the GC took it
  // isn't, as nothing would save it.
  std::unique_ptr<CollectedContent> collected =
      data ? std::move(data->record_replay_collected_) : nullptr;
  if (collected && data->IsContentEvicted()) {
    collected.reset();
  }
  if (recordreplay::RecordReplayValue(
          "NetworkResourcesData::RecordReplayRelease", !!collected)) {
    collected = RecordReplayCollectedContent(std::move(collected));
  }
  if (!data) {
    return;
  }
  data->record_replay_release_id_ = 0;
  data->cached_resource_ = nullptr;
  if (collected) {
    data->SaveCollectedContent(*collected);
  }
}

// static
std::unique_ptr<NetworkResourcesData::ResourceData::CollectedContent>
NetworkResourcesData::ResourceData::RecordReplayCollectedContent(
    std::unique_ptr<CollectedContent> recorded) {
  // Both sides use what the replay reads back, so that they also store it the
  // same way.
  std::string content;
  std::string buffer;
  uintptr_t flags = 0;
  if (recorded) {
    content = recorded->content.Utf8();
    if (recorded->buffer) {
      for (const auto& span : *recorded->buffer) {
        buffer.append(span.data(), span.size());
      }
    }
    flags = (recorded->has_content ? 1 : 0) |
            (recorded->base64_encoded ? 2 : 0) | (recorded->buffer ? 4 : 0);
  }
  flags = recordreplay::RecordReplayValue(
      "NetworkResourcesData::RecordReplayCollectedContent", flags);
  recordreplay::RecordReplayString(
      "NetworkResourcesData::RecordReplayCollectedContent", content);
  recordreplay::RecordReplayString(
      "NetworkResourcesData::RecordReplayCollectedContent", buffer);

  auto collected = std::make_unique<CollectedContent>();
  collected->has_content = flags & 1;
  collected->base64_encoded = flags & 2;
  if (collected->has_content) {
    collected->content = String::FromUtf8(base::as_byte_span(content));
  }
  if (flags & 4) {
    collected->buffer = SharedBuffer::Create(base::as_byte_span(buffer));
  }
  return collected;
}

void NetworkResourcesData::ResourceData::FontResourceDataWillBeCleared() {
  // While recording or replaying, data which left its NetworkResourcesData
  // drops its resource but stays the font's observer until the GC collects it.
  if (!cached_resource_) {
    return;
  }
  if (cached_resource_->ResourceBuffer()) {
    // Save the cached resource before its data becomes unavailable.
    network_resources_data_->MaybeAddResourceData(
        RequestId(), cached_resource_->ResourceBuffer());
  }
  // There is no point tracking the resource anymore.
  RecordReplayUntrack();
  cached_resource_ = nullptr;
  network_resources_data_->MaybeDecodeDataToContent(RequestId());
}

void NetworkResourcesData::ResourceData::AppendData(
    base::span<const char> data) {
  DCHECK(!HasContent());
  if (!data_buffer_) {
    data_buffer_ = SegmentedBuffer();
  }
  data_buffer_->Append(data);
}

size_t NetworkResourcesData::ResourceData::DecodeDataToContent() {
  DCHECK(!HasContent());
  DCHECK(HasData());
  size_t data_length = data_buffer_->size();
  bool success = InspectorPageAgent::SegmentedBufferContent(
      data_buffer_ ? &*data_buffer_ : nullptr, mime_type_, text_encoding_name_,
      &content_, &base64_encoded_);
  DCHECK(success);
  data_buffer_ = std::nullopt;
  return content_.CharactersSizeInBytes() - data_length;
}

// NetworkResourcesData
NetworkResourcesData::NetworkResourcesData(size_t total_buffer_size,
                                           size_t resource_buffer_size)
    : content_size_(0),
      maximum_resources_content_size_(total_buffer_size),
      maximum_single_resource_content_size_(resource_buffer_size) {}

NetworkResourcesData::~NetworkResourcesData() = default;

void NetworkResourcesData::Trace(Visitor* visitor) const {
  visitor->Trace(request_id_to_resource_data_map_);
}

void NetworkResourcesData::ResourceCreated(
    const String& request_id,
    const String& loader_id,
    const KURL& requested_url,
    scoped_refptr<EncodedFormData> post_data) {
  EnsureNoDataForRequestId(request_id);
  ResourceData* data = MakeGarbageCollected<ResourceData>(
      this, request_id, loader_id, requested_url);
  request_id_to_resource_data_map_.Set(request_id, data);
  if (post_data &&
      PrepareToAddResourceData(request_id, post_data->SizeInBytes())) {
    data->SetPostData(post_data);
  }
}

void NetworkResourcesData::ResponseReceived(const String& request_id,
                                            const String& frame_id,
                                            const ResourceResponse& response) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  resource_data->SetFrameId(frame_id);
  resource_data->SetMimeType(response.MimeType());
  if (IsPossiblyTextResourceType(resource_data->GetType())) {
    // ResourceResponse may come with some arbitrary encoding (e.g.
    // charset=utf-8). Depending on the actual resource type, it may be ignored
    // in Blink. We should not blindly transfer such resources as text to avoid
    // data corruption, and instead encode them as base64.
    resource_data->SetTextEncodingName(response.TextEncodingName());
  }
  resource_data->SetHTTPStatusCode(response.HttpStatusCode());
  resource_data->SetRawHeaderSize(response.EncodedDataLength());
}

void NetworkResourcesData::BlobReceived(const String& request_id,
                                        scoped_refptr<BlobDataHandle> blob) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  resource_data->SetDownloadedFileBlob(std::move(blob));
}

void NetworkResourcesData::SetResourceType(
    const String& request_id,
    InspectorPageAgent::ResourceType type) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  resource_data->SetType(type);
}

InspectorPageAgent::ResourceType NetworkResourcesData::GetResourceType(
    const String& request_id) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return InspectorPageAgent::kOtherResource;
  return resource_data->GetType();
}

void NetworkResourcesData::SetResourceContent(const String& request_id,
                                              const String& content,
                                              bool base64_encoded) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  size_t data_length = content.CharactersSizeInBytes();
  if (data_length > maximum_single_resource_content_size_)
    return;
  if (resource_data->IsContentEvicted())
    return;
  if (EnsureFreeSpace(data_length) && !resource_data->IsContentEvicted()) {
    // We can not be sure that we didn't try to save this request data while it
    // was loading, so remove it, if any.
    if (resource_data->HasContent())
      content_size_ -= resource_data->RemoveResponseContent();
    request_ids_deque_.push_back(request_id);
    resource_data->SetContent(content, base64_encoded);
    content_size_ += data_length;
  }
}

NetworkResourcesData::ResourceData*
NetworkResourcesData::PrepareToAddResourceData(const String& request_id,
                                               uint64_t data_length) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return nullptr;

  if (resource_data->ContentSize() + data_length >
      maximum_single_resource_content_size_) {
    content_size_ -= resource_data->EvictContent();
  }
  if (resource_data->IsContentEvicted())
    return nullptr;
  if (!EnsureFreeSpace(data_length) || resource_data->IsContentEvicted())
    return nullptr;

  request_ids_deque_.push_back(request_id);
  content_size_ += data_length;

  return resource_data;
}

void NetworkResourcesData::MaybeAddResourceData(const String& request_id,
                                                base::span<const char> data) {
  if (ResourceData* resource_data =
          PrepareToAddResourceData(request_id, data.size())) {
    resource_data->AppendData(data);
  }
}

void NetworkResourcesData::MaybeAddResourceData(
    const String& request_id,
    scoped_refptr<const SharedBuffer> data) {
  DCHECK(data);
  if (ResourceData* resource_data =
          PrepareToAddResourceData(request_id, data->size())) {
    for (const auto& span : *data)
      resource_data->AppendData(span);
  }
}

void NetworkResourcesData::MaybeDecodeDataToContent(const String& request_id) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  if (!resource_data->HasData())
    return;
  const size_t data_length_increment = resource_data->DecodeDataToContent();
  const size_t data_length = resource_data->Content().CharactersSizeInBytes();
  content_size_ += data_length_increment;
  if (data_length > maximum_single_resource_content_size_)
    content_size_ -= resource_data->EvictContent();
  else
    EnsureFreeSpace(data_length_increment);
  CHECK_GE(maximum_resources_content_size_, content_size_);
}

void NetworkResourcesData::AddResource(const String& request_id,
                                       const Resource* cached_resource) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  resource_data->SetResource(cached_resource);
}

NetworkResourcesData::ResourceData const* NetworkResourcesData::Data(
    const String& request_id) {
  return ResourceDataForRequestId(request_id);
}

XHRReplayData* NetworkResourcesData::XhrReplayData(const String& request_id) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return nullptr;
  return resource_data->XhrReplayData();
}

void NetworkResourcesData::SetCertificate(
    const String& request_id,
    scoped_refptr<net::X509Certificate> certificate) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  resource_data->SetCertificate(std::move(certificate));
}

void NetworkResourcesData::SetXHRReplayData(const String& request_id,
                                            XHRReplayData* xhr_replay_data) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data || resource_data->IsContentEvicted())
    return;

  resource_data->SetXHRReplayData(xhr_replay_data);
}

HeapVector<Member<NetworkResourcesData::ResourceData>>
NetworkResourcesData::Resources() {
  return HeapVector<Member<NetworkResourcesData::ResourceData>>(
      request_id_to_resource_data_map_.Values());
}

int64_t NetworkResourcesData::GetAndClearPendingEncodedDataLength(
    const String& request_id) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return 0;

  int64_t pending_encoded_data_length =
      resource_data->PendingEncodedDataLength();
  resource_data->ClearPendingEncodedDataLength();
  return pending_encoded_data_length;
}

void NetworkResourcesData::AddPendingEncodedDataLength(
    const String& request_id,
    size_t encoded_data_length) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;

  resource_data->AddPendingEncodedDataLength(encoded_data_length);
}

void NetworkResourcesData::Clear(const String& preserved_loader_id) {
  if (request_id_to_resource_data_map_.empty())
    return;
  request_ids_deque_.clear();
  content_size_ = 0;

  ResourceDataMap preserved_map;

  for (auto& resource : request_id_to_resource_data_map_) {
    ResourceData* resource_data = resource.value;
    if (!preserved_loader_id.IsNull() &&
        resource_data->LoaderId() == preserved_loader_id) {
      preserved_map.Set(resource.key, resource.value);
      content_size_ += resource_data->ContentSize();
      // Ensure preserved resources are also in the deque to maintain
      // synchronization between content_size_ and the eviction queue.
      // See crbug.com/501878477.
      request_ids_deque_.push_back(resource.key);
    } else {
      resource_data->RecordReplayUntrack();
    }
  }
  request_id_to_resource_data_map_.swap(preserved_map);
}

void NetworkResourcesData::SetResourcesDataSizeLimits(
    size_t resources_content_size,
    size_t single_resource_content_size) {
  maximum_resources_content_size_ = resources_content_size;
  maximum_single_resource_content_size_ = single_resource_content_size;
  for (auto& entry : request_id_to_resource_data_map_) {
    if (entry.value->ContentSize() > maximum_single_resource_content_size_)
      content_size_ -= entry.value->EvictContent();
  }
  EnsureFreeSpace(0);
}

NetworkResourcesData::ResourceData*
NetworkResourcesData::ResourceDataForRequestId(const String& request_id) const {
  if (request_id.IsNull())
    return nullptr;
  auto it = request_id_to_resource_data_map_.find(request_id);
  return it != request_id_to_resource_data_map_.end() ? it->value.Get()
                                                      : nullptr;
}

void NetworkResourcesData::EnsureNoDataForRequestId(const String& request_id) {
  ResourceData* resource_data = ResourceDataForRequestId(request_id);
  if (!resource_data)
    return;
  content_size_ -= resource_data->EvictContent();
  resource_data->RecordReplayUntrack();
  request_id_to_resource_data_map_.erase(request_id);
}

bool NetworkResourcesData::EnsureFreeSpace(uint64_t size) {
  if (size > maximum_resources_content_size_)
    return false;

  while (content_size_ + size > maximum_resources_content_size_) {
    // Safety check: if the deque is empty but content_size_ still indicates
    // we need to free space, we must stop to avoid OOB reads.
    // See crbug.com/501878477.
    if (request_ids_deque_.empty()) {
      break;
    }
    String request_id = request_ids_deque_.TakeFirst();
    ResourceData* resource_data = ResourceDataForRequestId(request_id);
    if (resource_data)
      content_size_ -= resource_data->EvictContent();
  }
  return true;
}

}  // namespace blink
