/*
    Copyright (C) 2010 Rob Buis <rwlbuis@gmail.com>
    Copyright (C) 2011 Cosmin Truta <ctruta@gmail.com>
    Copyright (C) 2012 University of Szeged
    Copyright (C) 2012 Renata Hodovan <reni@webkit.org>

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Library General Public
    License as published by the Free Software Foundation; either
    version 2 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Library General Public License for more details.

    You should have received a copy of the GNU Library General Public License
    along with this library; see the file COPYING.LIB.  If not, write to
    the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
    Boston, MA 02110-1301, USA.
*/
#include "third_party/blink/renderer/core/svg/svg_document_resource_tracker.h"

#include <algorithm>

#include "third_party/blink/renderer/core/loader/resource/svg_document_resource.h"
#include "third_party/blink/renderer/core/svg/svg_resource_document_content.h"
#include "third_party/blink/renderer/platform/bindings/record_replay_gc_release.h"
#include "third_party/blink/renderer/platform/loader/fetch/memory_cache.h"

namespace blink {

SVGDocumentResourceTracker::SVGDocumentResourceTracker(
    scoped_refptr<base::SingleThreadTaskRunner> task_runner,
    const String& cache_identifier)
    : dispose_task_runner_(std::move(task_runner)),
      cache_identifier_(cache_identifier) {}

void SVGDocumentResourceTracker::Dispose() {
  is_disposed_ = true;

  HeapLinkedHashSet<Member<SVGDocumentResource>> to_dispose;
  to_dispose.Swap(tracked_resources_);
  for (const auto& resource : to_dispose) {
    resource->GetContent()->Dispose();
  }
  MemoryCache::Get()->EvictResourcesForCacheIdentifier(cache_identifier_);
}

void SVGDocumentResourceTracker::DisposeUnobserved() {
  dispose_task_pending_ = false;

  HeapVector<Member<SVGDocumentResource>> to_remove;
  for (const auto& resource : tracked_resources_) {
    if (!resource->GetContent()->HasObservers()) {
      to_remove.push_back(resource);
      MemoryCache::Get()->Remove(resource);
    }
  }
  for (const auto& resource : to_remove) {
    tracked_resources_.erase(resource);
  }
  if (!tracked_resources_.empty()) {
    RecordReplayTrackDispose();
  }

  // Perform disposal from `to_remove` since Dispose() may cause additional
  // resources to be added (i.e mutate `tracked_resources_`).
  for (const auto& resource : to_remove) {
    resource->GetContent()->Dispose();
  }
}

void SVGDocumentResourceTracker::ProcessCustomWeakness(
    const LivenessBroker& info) {
  // Don't need to do anything if there's a pending dispose task or no
  // resources to process.
  if (dispose_task_pending_ || tracked_resources_.empty()) {
    return;
  }

  // Avoid scheduling spurious dispose tasks.
  const bool all_resources_are_observed = std::ranges::all_of(
      tracked_resources_, [](SVGDocumentResource* resource) {
        return resource->GetContent()->HasObservers();
      });
  if (all_resources_are_observed) {
    return;
  }
  // A task posted from inside a GC doesn't replay, and disposing of a document
  // detaches its frame's task queues, which the scheduler checks after every
  // task.
  if (RecordReplayGCRelease::OnCollected(record_replay_release_id_)) {
    dispose_task_pending_ = recordreplay::IsRecording();
    return;
  }
  PostDisposeTask();
}

void SVGDocumentResourceTracker::PostDisposeTask() {
  dispose_task_pending_ = dispose_task_runner_->PostTask(
      FROM_HERE, BindOnce(&SVGDocumentResourceTracker::DisposeUnobserved,
                          WrapWeakPersistent(this)));
}

void SVGDocumentResourceTracker::RecordReplayTrackDispose() {
  if (record_replay_release_id_ || !recordreplay::IsRecordingOrReplaying()) {
    return;
  }
  // The tracker outlives the release, as its registry keeps it alive while it
  // has resources.
  record_replay_release_id_ = RecordReplayGCRelease::TrackWithoutKeepAlive(
      v8::Isolate::TryGetCurrent(),
      BindOnce(
          [](SVGDocumentResourceTracker* tracker) {
            if (!tracker) {
              return;
            }
            tracker->record_replay_release_id_ = 0;
            if (!tracker->is_disposed_) {
              tracker->PostDisposeTask();
            }
          },
          WrapWeakPersistent(this)));
}

void SVGDocumentResourceTracker::Trace(Visitor* visitor) const {
  visitor->template RegisterWeakCallbackMethod<
      SVGDocumentResourceTracker,
      &SVGDocumentResourceTracker::ProcessCustomWeakness>(this);
  visitor->Trace(tracked_resources_);
}

void SVGDocumentResourceTracker::AddResource(SVGDocumentResource* resource) {
  CHECK(!is_disposed_);
  tracked_resources_.insert(resource);
  // The pending task tracks the next one.
  if (!dispose_task_pending_) {
    RecordReplayTrackDispose();
  }
}

bool SVGDocumentResourceTracker::HasContentForTesting(
    SVGResourceDocumentContent* content) const {
  return std::ranges::any_of(tracked_resources_,
                             [content](const SVGDocumentResource* resource) {
                               return resource->GetContent() == content;
                             });
}

}  // namespace blink
