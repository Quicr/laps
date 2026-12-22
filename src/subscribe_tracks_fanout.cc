// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "subscribe_tracks_fanout.h"

#include "publish_handler.h"

#include <quicr/session.h>

#include <stdexcept>
#include <unordered_set>

namespace laps {
    SubscribeTracksFanout::SubscribeTracksFanout(const quicr::TrackNamespace& prefix,
                                                 std::weak_ptr<quicr::Clock> tick_service,
                                                 std::uint64_t connection_id,
                                                 std::weak_ptr<quicr::Session> session)
      : prefix_(prefix)
      , connection_id_(connection_id)
      , session_(std::move(session))
      , tick_service_(std::move(tick_service))
    {
    }
}

void
laps::SubscribeTracksFanout::UnpublishTrack(std::uint64_t track_alias)
{
    published_tracks_.erase(track_alias);

    std::shared_ptr<quicr::PublishTrackHandler> handler;
    if (const auto it = handlers_.find(track_alias); it != handlers_.end()) {
        handler = it->second;
    } else {
        for (const auto& [_, candidate] : handlers_) {
            const auto alias = candidate ? candidate->GetTrackAlias() : std::nullopt;
            if (alias.has_value() && *alias == track_alias) {
                handler = candidate;
                break;
            }
        }
    }

    if (!handler) {
        return;
    }

    // Drop the MOQT publish. Leaving the handler in place makes the next PUBLISH a
    // duplicate alias, and object forwarding keeps using the finished one.
    const auto track_hash = quicr::TrackHash(handler->GetFullTrackName()).track_fullname_hash;
    if (const auto session = session_.lock()) {
        session->UnpublishTrack(handler);
    }
    handlers_.erase(track_hash);
}

void
laps::SubscribeTracksFanout::UnpublishTracks()
{
    published_tracks_.clear();
    if (const auto session = session_.lock()) {
        for (const auto& [_, handler] : handlers_) {
            session->UnpublishTrack(handler);
        }
    }
    handlers_.clear();
}

void
laps::SubscribeTracksFanout::PublishTrack(std::shared_ptr<quicr::PublishTrackHandler> handler)
{
    if (!handler->GetFullTrackName().name_space.HasSamePrefix(GetPrefix())) {
        throw std::invalid_argument("New Publish track MUST have the same prefix as owning Namespace Handler");
    }

    const auto session = session_.lock();
    if (!session) {
        return;
    }

    const auto track_hash = quicr::TrackHash(handler->GetFullTrackName()).track_fullname_hash;
    if (!handlers_.emplace(track_hash, handler).second) {
        return;
    }

    session->PublishTrack(handler);

    uint64_t cur_ticks{ 0 };
    if (auto tick_svc = tick_service_.lock()) {
        cur_ticks = tick_svc->Get().count() / 1000;
    }
    published_tracks_.emplace(handler->GetTrackAlias().value(), ActiveTrack{ cur_ticks, handler });
}

quicr::PublishTrackHandler::PublishObjectStatus
laps::SubscribeTracksFanout::PublishObject(std::uint64_t track_full_name_hash,
                                           const quicr::ObjectHeaders& object_headers,
                                           quicr::BytesSpan data,
                                           std::optional<quicr::messages::StreamHeaderProperties> stream_mode,
                                           bool end_of_group)
{
    // TODO: Implement subscribe namespace level per track filters
    //      Process incoming watched extensions to form Top-N

    if (const auto pub_it = handlers_.find(track_full_name_hash); pub_it != handlers_.end()) {

        auto handler = dynamic_pointer_cast<PublishTrackHandler>(pub_it->second);

        // Use pipeline forwarding now that first object has been sent
        if (handler->SentFirstObject(object_headers.group_id, object_headers.subgroup_id)) {
            return quicr::PublishTrackHandler::PublishObjectStatus::kOk;
        }

        if (object_headers.track_mode.has_value()) {
            pub_it->second->SetDefaultTrackMode(object_headers.track_mode.value());
        }

        // Not using pipeline forwarding, publish complete object
        return handler->PublishRelayedObject(object_headers, data, stream_mode, end_of_group);
    }

    return quicr::PublishTrackHandler::PublishObjectStatus::kOk;
}

quicr::PublishTrackHandler::PublishObjectStatus
laps::SubscribeTracksFanout::ForwardPublishedData(std::uint64_t track_full_name_hash,
                                                  bool is_new_stream,
                                                  uint64_t group_id,
                                                  uint64_t subgroup_id,
                                                  std::shared_ptr<const std::vector<uint8_t>> data)
{
    // TODO: Implement subscribe namespace level per track filters
    //      Process incoming watched extensions to form Top-N

    if (const auto pub_it = handlers_.find(track_full_name_hash); pub_it != handlers_.end()) {

        // Use pipeline forwarding now that first object has been sent
        auto handler = dynamic_pointer_cast<PublishTrackHandler>(pub_it->second);

        if (!handler->SentFirstObject(group_id, subgroup_id)) {
            return quicr::PublishTrackHandler::PublishObjectStatus::kOk;
        }

        // Using pipeline forwarding
        return pub_it->second->ForwardPublishedData(is_new_stream, group_id, subgroup_id, data);
    }

    return quicr::PublishTrackHandler::PublishObjectStatus::kOk;
}

void
laps::SubscribeTracksFanout::UpdateTrackRanking(
  std::span<const std::tuple<std::uint64_t, uint64_t, uint64_t, uint64_t>> ordered_tracks)
{
    if (!property_type_.has_value()) {
        return;
    }

    // Update latest tick for each publish track
    for (auto& [ta, insert_seq_num, latest_tick, conn_id] : ordered_tracks) {
        SPDLOG_TRACE("DEBUG: conn_id: {} ta: {} insert_seq_num: {} latest_tick: {}",
                     GetConnectionId(),
                     ta,
                     insert_seq_num,
                     latest_tick);

        auto pub_it = published_tracks_.find(ta);
        if (pub_it != published_tracks_.end()) {
            pub_it->second.last_updated_tick = latest_tick;
        }
    }

    std::unordered_map<uint64_t, uint64_t> active_tracks;
    for (const auto& [ta, insert_seq_num, latest_tick, publisher_conn_id] : ordered_tracks) {
        if (active_tracks.size() >= max_tracks_selected_) {
            break;
        }

        // Filter out self-tracks
        if (publisher_conn_id == GetConnectionId()) {
            SPDLOG_TRACE("Skipping self-track {} (connection_id: {})", ta, publisher_conn_id);
            continue;
        }

        SPDLOG_DEBUG("Update track tracking: Top track {} track alias: {} from conn {}",
                     active_tracks.size(),
                     ta,
                     publisher_conn_id);

        auto pub_track_it = published_tracks_.find(ta);
        if (pub_track_it == published_tracks_.end()) {
            // Publish tracks should/must exists before this is call. They are managed by PublishTrack()
            SPDLOG_WARN("Track {} missing from publish_tracks; track alias: {} from conn {}",
                        active_tracks.size(),
                        ta,
                        publisher_conn_id);
            continue;
        }

        if (auto h = pub_track_it->second.handler.lock(); h->GetStatus() == PublishTrackHandler::Status::kPaused) {
            h->SetStatus(PublishTrackHandler::Status::kOk);

            auto track_it = handlers_.find(ta);
            if (track_it == handlers_.end()) {
                SPDLOG_DEBUG("Track {} is newly selected and will undergo PUBLISH flow track alias: {} conn_id: {}",
                             active_tracks.size(),
                             ta,
                             publisher_conn_id);
                PublishTrack(h);
            } else {
                pub_track_it->second.last_updated_tick = latest_tick;
            }
        }

        active_tracks.emplace(ta, latest_tick);
    }

    if (published_tracks_.size() > active_tracks.size()) {

        // Unpublish tracks that are too old
        for (auto& [ta, track] : published_tracks_) {
            if (active_tracks.contains(ta)) {
                // Skip, track is active
                continue;
            }

            uint64_t cur_tick{ 0 };
            if (auto tick_svc = tick_service_.lock()) {
                cur_tick = tick_svc->Get().count() / 1000;
            }

            if (auto h = track.handler.lock()) {
                if (h->GetStatus() == PublishTrackHandler::Status::kOk) {
                    SPDLOG_INFO("Setting track to Paused, no longer in top-n alias: {} conn_id: {} ticks: {} < {}",
                                ta,
                                GetConnectionId(),
                                track.last_updated_tick,
                                cur_tick);

                    if (auto hh = std::dynamic_pointer_cast<PublishTrackHandler>(h)) {
                        hh->AbruptCloseAllSubgroups();
                    }
                    h->SetStatus(PublishTrackHandler::Status::kPaused);
                }

                if (cur_tick - track.last_updated_tick > delay_publish_done_ms_) {
                    SPDLOG_TRACE("Unpublish track, not in top-n track alias: {} conn_id: {} ticks: {} < {}",
                                 ta,
                                 GetConnectionId(),
                                 track.last_updated_tick,
                                 cur_tick);
                }
            }
        }
    }
}

void
laps::SubscribeTracksFanout::EndSubgroup(uint64_t group_id, uint64_t subgroup_id, bool completed)
{
    for (auto& [ta, track] : published_tracks_) {
        if (auto handler = track.handler.lock()) {
            handler->EndSubgroup(group_id, subgroup_id, completed);
        }
    }
}
