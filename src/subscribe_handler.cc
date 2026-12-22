// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "subscribe_handler.h"
#include "config.h"
#include "peering_bridge.h"
#include "publish_handler.h"
#include "subscribe_tracks_fanout.h"

#include <quicr/handlers/forwarding_subscribe_track_handler.h>
#include <quicr/messages/message_serialisation.h>
#include <quicr/session.h>
#include <quicr/utilities/defer.h>

namespace laps {
    SubscribeTrackHandler::SubscribeTrackHandler(const quicr::FullTrackName& full_track_name,
                                                 std::uint8_t priority,
                                                 std::optional<quicr::messages::GroupOrder> group_order,
                                                 ClientManager& server,
                                                 std::uint64_t connection_id,
                                                 std::weak_ptr<quicr::Clock> tick_service,
                                                 bool is_publisher_initiated)
      : quicr::ForwardingSubscribeTrackHandler(full_track_name,
                                               priority,
                                               group_order,
                                               std::monostate{},
                                               std::nullopt,
                                               is_publisher_initiated)
      , server_(server)
      , connection_id_(connection_id)
      , tick_service_(std::move(tick_service))
    {
        tracked_properties_value_.emplace(12, 0);
    }

    SubscribeTrackHandler::~SubscribeTrackHandler()
    {
        server_.metrics_publisher_.RemoveSubscribeTrack(GetConnectionId(), GetFullTrackName());
        for (auto& [conn_handle, handler] : subscribers_) {
            server_.UnbindPublisherTrack(conn_handle, GetConnectionId(), handler);
        }
    }

    void SubscribeTrackHandler::AddSubscribeTracksFanout(std::shared_ptr<SubscribeTracksFanout> handler)
    {
        auto th = quicr::TrackHash({ handler->GetPrefix(), {} });
        const auto it = sub_namespaces_[th.track_fullname_hash].find(handler->GetConnectionId());
        if (it != sub_namespaces_[th.track_fullname_hash].end()) {
            // Duplicate
            return;
        }

        sub_namespaces_[th.track_fullname_hash].emplace(handler->GetConnectionId(), handler);

        auto prop = handler->GetPropertyType();
        if (!tracked_properties_value_.contains(prop)) {
            SPDLOG_INFO("Subscribe handler tracking property_type={} from namespace handler", prop);
            tracked_properties_value_.emplace(prop, SubscribeTracksFanout::TrackPropertyValue{});
        }

        ResumePublisher();
    }

    void SubscribeTrackHandler::RemoveSubscribeTracksFanout(std::shared_ptr<SubscribeTracksFanout> handler)
    {
        auto th = quicr::TrackHash({ handler->GetPrefix(), {} });

        auto it = sub_namespaces_.find(th.track_fullname_hash);
        if (it != sub_namespaces_.end()) {
            it->second.erase(handler->GetConnectionId());

            if (it->second.empty()) {
                sub_namespaces_.erase(it);
            }
        }
    }

    void SubscribeTrackHandler::RemoveFromTrackRanking()
    {
        if (auto ranking = track_ranking_.lock()) {
            ranking->RemoveTrack(GetTrackAlias().value());
        }
    }

    void SubscribeTrackHandler::AddSubscriber(std::uint64_t conn_handle,
                                              std::uint64_t request_id,
                                              uint8_t priority,
                                              std::chrono::milliseconds delivery_timeout,
                                              quicr::messages::Location start_location,
                                              std::optional<std::uint64_t> end_group)
    {
        // TODO: Consider allowing add Subscriber to trigger NGR for peering when conn_handle == 0
        if (subscribers_.contains(conn_handle)) {
            // The peer subscriber is already attached, but the publisher was paused while the
            // session was down. Resume, then ask for a new group with forwarding on.
            if (conn_handle == 0 && GetStatus() == Status::kPaused) {
                ResumePublisher();
                RequestPublisherNewGroup();
            }
            return;
        }

        if (conn_handle) {
            auto pub_track_h = std::make_shared<PublishTrackHandler>(
              GetFullTrackName(),
              is_datagram_ ? quicr::TrackMode::kDatagram : quicr::TrackMode::kStream,
              GetSubscriberPriority(),
              priority == 0 ? GetSubscriberPriority() : priority,
              delivery_timeout.count() == 0
                ? GetDeliveryTimeout().value_or(std::chrono::milliseconds(server_.config_.object_ttl_)).count()
                : delivery_timeout.count(),
              start_location,
              server_,
              conn_handle);
            pub_track_h->end_group_ = end_group;

            // Create a subscribe track that will be used by the relay to send to subscriber for matching objects
            if (!server_.BindPublisherTrack(conn_handle, request_id, pub_track_h, false)) {
                return;
            }

            subscribers_.emplace(conn_handle, pub_track_h);
        } else {
            subscribers_.emplace(conn_handle, nullptr);
        }

        // A publish accepted with no subscribers is marked paused and answered with forward off.
        // Resume moves status back to ok so a later pause sends forward off again.
        ResumePublisher();

        RequestPublisherNewGroup(); // Use NGR to keep it clean for peering. NGR sets forward=1
    }

    void SubscribeTrackHandler::RemoveSubscriber(std::uint64_t conn_handle)
    {
        auto it = subscribers_.find(conn_handle);
        if (it != subscribers_.end()) {
            if (it->second) {
                server_.UnbindPublisherTrack(conn_handle, GetConnectionId(), it->second);
            }

            subscribers_.erase(conn_handle);

            if (subscribers_.empty() && sub_namespaces_.empty()) {
                PausePublisher();
            }
        }
    }

    void SubscribeTrackHandler::WhenStreamsEnded(std::chrono::milliseconds max_wait, std::function<void()> done)
    {
        {
            std::lock_guard _(streams_ended_mutex_);
            streams_ended_ = std::move(done);
        }

        RunStreamsEndedIfDone();

        std::thread([weak_self = std::weak_ptr(std::static_pointer_cast<SubscribeTrackHandler>(shared_from_this())),
                     max_wait] {
            std::this_thread::sleep_for(max_wait);
            if (const auto self = weak_self.lock()) {
                self->RunStreamsEnded();
            }
        }).detach();
    }

    void SubscribeTrackHandler::WhenPeerStreamsQuiet(std::chrono::milliseconds quiet,
                                                     std::chrono::milliseconds max_wait,
                                                     std::function<void()> done)
    {
        {
            std::lock_guard _(streams_ended_mutex_);
            streams_ended_ = std::move(done);
        }

        std::thread([weak_self = std::weak_ptr(std::static_pointer_cast<SubscribeTrackHandler>(shared_from_this())),
                     quiet,
                     max_wait] {
            const auto deadline = std::chrono::steady_clock::now() + max_wait;
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    const auto self = weak_self.lock();
                    if (!self) {
                        return;
                    }

                    const std::chrono::steady_clock::time_point last_activity{ std::chrono::steady_clock::duration{
                      self->last_peer_stream_activity_.load() } };
                    if (self->open_peer_streams_.load() == 0 &&
                        std::chrono::steady_clock::now() - last_activity >= quiet) {
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            if (const auto self = weak_self.lock()) {
                self->RunStreamsEnded();
            }
        }).detach();
    }

    void SubscribeTrackHandler::NotePeerStreamActivity()
    {
        open_peer_streams_.store(peer_streams_.size());
        last_peer_stream_activity_.store(std::chrono::steady_clock::now().time_since_epoch().count());
    }

    void SubscribeTrackHandler::RunStreamsEndedIfDone()
    {
        const auto stream_count = GetPublishDoneStreamCount();
        if (stream_count.has_value() && (subgroups_started_ < *stream_count || !open_subgroups_.empty())) {
            return;
        }

        RunStreamsEnded();
    }

    void SubscribeTrackHandler::RunStreamsEnded()
    {
        std::function<void()> done;
        {
            std::lock_guard _(streams_ended_mutex_);
            done = std::exchange(streams_ended_, nullptr);
        }

        if (done) {
            done();
        }
    }

    void SubscribeTrackHandler::EndSubscribers()
    {
        for (auto it = subscribers_.begin(); it != subscribers_.end();) {
            if (it->first == 0 || !it->second) {
                ++it;
                continue;
            }

            server_.UnbindPublisherTrack(it->first, GetConnectionId(), it->second, true);
            it = subscribers_.erase(it);
        }
    }

    void SubscribeTrackHandler::PausePublisher()
    {
        // Leave runs this from removing the peer subscriber and again from the publisher
        // handler. Pause() sends one forward=0 update, then ignores calls while paused.
        // Clearing kPaused first made each of those calls send another REQUEST_UPDATE.
        // A relay-local publish, such as metrics, has no session to update.
        if (!GetSession().lock()) {
            MarkPaused();
            return;
        }
        Pause();
    }

    void SubscribeTrackHandler::ResumePublisher()
    {
        if (GetStatus() != Status::kPaused) {
            return;
        }

        if (!GetSession().lock()) {
            SetStatus(Status::kOk);
            return;
        }

        Resume();
    }

    void SubscribeTrackHandler::RequestPublisherNewGroup()
    {
        if (!GetSession().lock()) {
            return;
        }

        RequestNewGroup();
    }

    bool SubscribeTrackHandler::HasLocalSubscribers() const
    {
        if (!sub_namespaces_.empty()) {
            return true;
        }

        for (const auto& [conn_handle, _] : subscribers_) {
            if (conn_handle != 0) {
                return true;
            }
        }

        return false;
    }

    void SubscribeTrackHandler::UpdateTrackedProperties(std::optional<quicr::Extensions> extensions,
                                                        std::optional<quicr::Extensions> immutable_extensions)
    {
        auto update = [ta = GetTrackAlias().value(),
                       conn_id = GetConnectionId(),
                       ticks = tick_service_.lock(),
                       ranking = track_ranking_.lock()](
                        uint64_t prop, SubscribeTracksFanout::TrackPropertyValue& value, uint64_t recv_value) {
            uint64_t cur_tick{ 0 };
            if (ticks != nullptr) {
                cur_tick = ticks->Get().count() / 1000;
            }

            if (value.latest_value != recv_value || cur_tick - value.latest_tick_ms > kRefreshRankingIntervalMs) {
                SPDLOG_TRACE(
                  "value changed: from {} to {} ta: {} conn: {}", value.latest_value, recv_value, ta, conn_id);

                value.latest_value = recv_value;
                value.latest_tick_ms = cur_tick;

                if (ranking) {
                    ranking->UpdateValue(ta, prop, value.latest_value, value.latest_tick_ms, conn_id);
                }
            }
        };

        if (extensions) {
            for (auto& [prop, value] : tracked_properties_value_) {
                if (prop % 2 != 0) {
                    continue;
                }

                if (extensions->contains(prop)) {
                    update(prop, value, uint64_t(quicr::UintVar(extensions->at(prop).front())));
                    continue;
                }
                if (immutable_extensions.has_value() && immutable_extensions->contains(prop)) {
                    update(prop, value, uint64_t(quicr::UintVar(immutable_extensions->at(prop).front())));
                }
            }
        }
    }

    void SubscribeTrackHandler::ObjectReceived(const quicr::ObjectHeaders& object_headers,
                                               quicr::BytesSpan data,
                                               std::optional<quicr::messages::StreamHeaderProperties> stream_mode)
    {
        FanoutObject(object_headers, data, stream_mode, false);
    }

    void SubscribeTrackHandler::FanoutObject(const quicr::ObjectHeaders& object_headers,
                                             quicr::BytesSpan data,
                                             std::optional<quicr::messages::StreamHeaderProperties> stream_mode,
                                             bool end_of_group)
    {
        opened_subscribers_.clear();

        // Admin requests are consumed here, including a copy that arrived through peering.
        if (server_.DispatchAdminObject(GetFullTrackName(), data)) {
            return;
        }

        if (object_headers.track_mode.has_value()) {
            is_datagram_ = *object_headers.track_mode == quicr::TrackMode::kDatagram;
        }

        auto self_connection_handle = GetConnectionId();

        // Update tracked properties
        UpdateTrackedProperties(object_headers.extensions, object_headers.immutable_extensions);

        if (pending_new_group_request_id_.has_value() &&
            (object_headers.group_id == 0 || object_headers.group_id > *pending_new_group_request_id_)) {
            pending_new_group_request_id_.reset();
        }

        server_.NotePeeringGroup(GetFullTrackName(), object_headers.group_id);

        CacheObject object{ object_headers, { data.begin(), data.end() } };

        // Cache Object. The same lock covers a peered admin snapshot of this cache.
        if (!server_.config_.disable_cache) {
            std::lock_guard cache_lock(server_.cache_mutex_);
            if (server_.cache_.count(GetTrackAlias().value()) == 0) {
                server_.cache_.insert(std::make_pair(
                  GetTrackAlias().value(),
                  ObjectCache{ server_.cache_duration_ms_, kCacheBucketIntervalMs, server_.config_.tick_service_ }));
            }

            auto& cache_entry = server_.cache_.at(GetTrackAlias().value());

            // A publisher that restarts the track begins again below the cached groups, which are then stale.
            if (!cache_continuity_checked_) {
                cache_continuity_checked_ = true;
                if (const auto& last = cache_entry.Last();
                    last && !last->empty() && last->rbegin()->headers.group_id > object_headers.group_id) {
                    cache_entry.Clear();
                }
            }

            if (auto group = cache_entry.Get(object_headers.group_id)) {
                group->insert(std::move(object));
            } else {
                cache_entry.Insert(object_headers.group_id, { std::move(object) }, server_.cache_duration_ms_);
            }
        }

        try {
            // Fanout object to subscribe namespaces
            for (const auto [_, conn_subs] : sub_namespaces_) {
                for (const auto& [_, handler] : conn_subs) {
                    handler->PublishObject(GetTrackAlias().value(), object_headers, data, stream_mode, end_of_group);
                }
            }

            // Fanout object to subscribers
            for (auto& [conn_handle, pub_handler] : subscribers_) {
                if (conn_handle == 0 || (!is_datagram_ && pub_handler->SentFirstObject(object_headers.group_id,
                                                                                       object_headers.subgroup_id))) {
                    continue;
                }

                pub_handler->SetDefaultTrackMode(is_datagram_ ? quicr::TrackMode::kDatagram
                                                              : quicr::TrackMode::kStream);

                if (pub_handler->InFilter({ object_headers.group_id, object_headers.object_id })) {
                    pub_handler->PublishRelayedObject(object_headers, data, stream_mode, end_of_group);
                    if (!is_datagram_) {
                        opened_subscribers_.push_back(conn_handle);
                    }
                }
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("Caught exception trying to publish. (error={})", e.what());
        }
    }

    void SubscribeTrackHandler::ForwardLocalObject(const quicr::ObjectHeaders& object_headers, quicr::BytesSpan data)
    {
        if (!subscribers_.contains(0) || !GetTrackAlias().has_value()) {
            return;
        }

        const auto track_alias = *GetTrackAlias();
        const auto fabric_hash = FabricTrackHash(GetFullTrackName());
        const auto priority = GetSubscriberPriority();
        const auto ttl = static_cast<std::uint32_t>(
          GetDeliveryTimeout().value_or(std::chrono::milliseconds(server_.config_.object_ttl_)).count());

        // Same subgroup header libquicr writes for a stream publish when the caller does not set one.
        const quicr::messages::StreamHeaderProperties properties(
          true, quicr::messages::SubgroupIdType::kExplicit, false, false, true);

        quicr::Bytes bytes;
        quicr::messages::StreamHeaderSubGroup header;
        header.properties.emplace(properties);
        header.track_alias = track_alias;
        header.group_id = object_headers.group_id;
        header.subgroup_id = object_headers.subgroup_id;
        header.publisher_priority = priority;
        bytes << header;

        quicr::messages::StreamSubGroupObject object;
        object.object_delta = object_headers.object_id;
        object.object_status = object_headers.status;
        object.properties.emplace(properties);
        object.extensions = object_headers.extensions;
        object.immutable_extensions = object_headers.immutable_extensions;
        object.payload.assign(data.begin(), data.end());
        bytes << object;

        auto encoded = std::make_shared<std::vector<std::uint8_t>>(bytes.begin(), bytes.end());
        server_.peer_manager_.SendData(kFabricScope,
                                       fabric_hash,
                                       priority,
                                       ttl,
                                       moq::fabric::DataType::kNewStream,
                                       object_headers.group_id,
                                       object_headers.subgroup_id,
                                       encoded);
        server_.peer_manager_.EndSubgroup(
          kFabricScope, fabric_hash, object_headers.group_id, object_headers.subgroup_id, false);
    }

    void SubscribeTrackHandler::SubgroupStarted(std::uint64_t group_id,
                                                std::uint64_t subgroup_id,
                                                std::optional<std::uint8_t> priority,
                                                quicr::messages::StreamHeaderProperties properties)
    {
        is_datagram_ = false;

        const auto key = std::pair{ group_id, subgroup_id };
        if (open_subgroups_.contains(key)) {
            SPDLOG_ERROR("Subgroup already started for group {} subgroup {}", group_id, subgroup_id);
            return;
        }

        /*
         * A header without a priority inherits the default the publisher gave this relay. Subscribers and
         * peers were given the relay's default instead, so every forwarded header carries the priority.
         */
        const quicr::messages::StreamHeaderProperties forward_properties(
          properties.extensions, properties.subgroup_id_mode, properties.end_of_group, false, properties.first_object);

        ++subgroups_started_;
        auto& subgroup = open_subgroups_[key];
        subgroup.properties.emplace(forward_properties);
        subgroup.priority = priority.value_or(GetPublisherDefaultPriority());

        if (!GetTrackAlias().has_value()) {
            SPDLOG_DEBUG("Subgroup started without a track alias");
            return;
        }

        // The alias in the publisher's header belongs to that session. Subscribers and peers use this one.
        quicr::messages::StreamHeaderSubGroup header;
        header.properties.emplace(forward_properties);
        header.track_alias = *GetTrackAlias();
        header.group_id = group_id;
        if (forward_properties.subgroup_id_mode == quicr::messages::SubgroupIdType::kExplicit) {
            header.subgroup_id = subgroup_id;
        }
        header.publisher_priority = subgroup.priority;

        auto bytes = std::make_shared<quicr::Bytes>();
        *bytes << header;
        ForwardReceivedData(true, group_id, subgroup_id, std::move(bytes));
    }

    void SubscribeTrackHandler::StreamBytesForwarded(std::uint64_t group_id,
                                                     std::uint64_t subgroup_id,
                                                     quicr::Bytes&& data)
    {
        is_datagram_ = false;

        const auto subgroup_it = open_subgroups_.find({ group_id, subgroup_id });
        if (subgroup_it == open_subgroups_.end()) {
            SPDLOG_ERROR("Stream bytes for unknown group {} subgroup {}", group_id, subgroup_id);
            return;
        }

        if (data.empty()) {
            return;
        }

        auto shared = std::make_shared<quicr::Bytes>(std::move(data));
        // Before the first object, subscribers are still waiting on PublishObject, so this reaches peers only.
        ForwardReceivedData(false, group_id, subgroup_id, shared);
        subgroup_it->second.buffer.Push(*shared);
        ConsumeForwardedObjects(group_id, subgroup_id, subgroup_it->second);
    }

    void SubscribeTrackHandler::ConsumeForwardedObjects(std::uint64_t group_id,
                                                        std::uint64_t subgroup_id,
                                                        SubgroupForwardState& subgroup)
    {
        if (!subgroup.properties.has_value()) {
            return;
        }

        while (!subgroup.buffer.Empty()) {
            if (!subgroup.buffer.AnyHasValueB()) {
                subgroup.buffer.InitAnyB<quicr::messages::StreamSubGroupObject>();
            }

            auto& obj = subgroup.buffer.GetAnyB<quicr::messages::StreamSubGroupObject>();
            obj.properties.emplace(*subgroup.properties);
            if (!(subgroup.buffer >> obj)) {
                return;
            }

            subscribe_track_metrics_.objects_received++;

            if (subgroup.next_object_id.has_value()) {
                *subgroup.next_object_id += obj.object_delta;
            } else {
                subgroup.next_object_id = obj.object_delta;
            }

            const bool is_first_object = !subgroup.saw_first_object;
            const auto object_id = *subgroup.next_object_id;

            ObjectReceived({ group_id,
                             object_id,
                             subgroup_id,
                             obj.payload.size(),
                             obj.object_status,
                             subgroup.priority,
                             std::nullopt,
                             quicr::TrackMode::kStream,
                             obj.extensions,
                             obj.immutable_extensions },
                           obj.payload,
                           subgroup.properties);

            *subgroup.next_object_id += 1;
            subgroup.buffer.ResetAnyB<quicr::messages::StreamSubGroupObject>();
            subgroup.saw_first_object = true;

            if (is_first_object) {
                const auto remaining_data = subgroup.buffer.Data();
                if (!remaining_data.empty()) {
                    ForwardReceivedData(
                      false,
                      group_id,
                      subgroup_id,
                      std::make_shared<std::vector<uint8_t>>(remaining_data.begin(), remaining_data.end()),
                      false);
                }
            } else {
                ForwardToOpenedSubscribers(group_id, subgroup_id, subgroup.buffer.Data());
            }
        }
    }

    void SubscribeTrackHandler::SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset)
    {
        open_subgroups_.erase({ group_id, subgroup_id });

        for (auto& [conn_handle, pub_handler] : subscribers_) {
            if (conn_handle == 0) {
                if (GetTrackAlias().has_value()) {
                    server_.peer_manager_.EndSubgroup(
                      kFabricScope, FabricTrackHash(GetFullTrackName()), group_id, subgroup_id, reset);
                }
            } else {
                pub_handler->EndSubgroup(group_id, subgroup_id, !reset);
            }
        }

        for (const auto [_, conn_subs] : sub_namespaces_) {
            for (const auto& [_, handler] : conn_subs) {
                handler->EndSubgroup(group_id, subgroup_id, !reset);
            }
        }

        RunStreamsEndedIfDone();
    }

    void SubscribeTrackHandler::PeerStreamDataReceived(uint64_t stream_id,
                                                       std::shared_ptr<const std::vector<uint8_t>> data,
                                                       bool is_new_stream)
    {
        defer(NotePeerStreamActivity());

        is_datagram_ = false;
        const PeerStreamKey key{ stream_id };
        auto [stream_it, inserted] = peer_streams_.try_emplace(key);

        if (!inserted && stream_it->second.dropped) {
            return;
        }

        try {
            if (is_new_stream) {
                if (!inserted) {
                    SPDLOG_ERROR("Peer stream data got a new stream for existing stream {}", stream_id);
                    return;
                }

                stream_it->second.buffer.Push(*data);
                stream_it->second.buffer.InitAny<quicr::messages::StreamHeaderSubGroup>();
                pending_source_buffers_.emplace(key, std::vector{ std::move(data) });
                ProcessStartOfStreamData(stream_id, stream_it->second, true);
                return;
            }

            if (inserted) {
                peer_streams_.erase(stream_it);
                SPDLOG_ERROR("Peer stream data had no stream for expected stream {}", stream_id);
                return;
            }

            auto& stream = stream_it->second;
            stream.buffer.Push(*data);

            const auto pending_it = pending_source_buffers_.find(key);
            if (pending_it != pending_source_buffers_.end()) {
                // Header is still incomplete. Keep the original bytes so the start can be forwarded once it parses.
                pending_it->second.push_back(std::move(data));
            } else if (stream.header_parsed && !stream.peering_started) {
                // Subgroup id comes from the first object. Hold these bytes with the header.
                stream.pending_peer_bytes.insert(stream.pending_peer_bytes.end(), data->begin(), data->end());
            } else if (stream.peering_started && stream.next_object_id.has_value()) {
                // ForwardPeerData already copied this chunk to other peers. Local subscribers follow the raw
                // bytes once PublishObject has opened their stream.
                ForwardReceivedData(false, stream.current_group_id, stream.current_subgroup_id, data, false);
            }

            ProcessStartOfStreamData(stream_id, stream, true);
        } catch (const quicr::messages::ProtocolViolationException& ex) {
            DropPeerStream(stream_id, stream_it->second, ex.what());
        }
    }

    void SubscribeTrackHandler::DropPeerStream(std::uint64_t stream_id, PeerStream& stream, const char* reason)
    {
        const auto& track = GetFullTrackName();
        SPDLOG_ERROR(
          "Dropping peer stream {} for track {} ({}): {}", stream_id, track.NamespaceStr(), track.NameStr(), reason);

        pending_source_buffers_.erase(PeerStreamKey{ stream_id });
        stream.buffer.Clear();
        stream.pending_peer_bytes.clear();

        if (stream.peering_started) {
            const auto group_id = stream.current_group_id;
            const auto subgroup_id = stream.current_subgroup_id;
            for (const auto& [conn_handle, pub_handler] : subscribers_) {
                if (conn_handle == 0) {
                    if (GetTrackAlias().has_value()) {
                        server_.peer_manager_.EndSubgroup(
                          kFabricScope, FabricTrackHash(GetFullTrackName()), group_id, subgroup_id, true);
                    }
                } else {
                    pub_handler->EndSubgroup(group_id, subgroup_id, false);
                }
            }

            for (const auto& [_, conn_subs] : sub_namespaces_) {
                for (const auto& [_, handler] : conn_subs) {
                    handler->EndSubgroup(group_id, subgroup_id, false);
                }
            }

            stream.peering_started = false;
        }

        stream.dropped = true;
    }

    void SubscribeTrackHandler::CapturePeerStart(uint64_t stream_id,
                                                 PeerStream& stream,
                                                 quicr::messages::StreamHeaderSubGroup& header)
    {
        const auto pending_it = pending_source_buffers_.find(PeerStreamKey{ stream_id });
        if (pending_it == pending_source_buffers_.end()) {
            return;
        }

        // Adapt publisher track alias to normalized track alias used by subscribers.
        const bool rewrite =
          GetReceivedTrackAlias().value_or(0) != GetTrackAlias().value() || pending_it->second.empty();

        stream.pending_peer_bytes.clear();
        if (rewrite) {
            header.track_alias = GetTrackAlias().value();

            quicr::Bytes encoded;
            encoded << header;
            stream.pending_peer_bytes.insert(stream.pending_peer_bytes.end(), encoded.begin(), encoded.end());

            const auto remaining = stream.buffer.Data();
            stream.pending_peer_bytes.insert(stream.pending_peer_bytes.end(), remaining.begin(), remaining.end());
        } else {
            for (const auto& source : pending_it->second) {
                stream.pending_peer_bytes.insert(stream.pending_peer_bytes.end(), source->begin(), source->end());
            }
        }

        pending_source_buffers_.erase(pending_it);
    }

    void SubscribeTrackHandler::StartPeeringForward(PeerStream& stream)
    {
        if (stream.peering_started) {
            return;
        }

        stream.peering_started = true;
        if (stream.pending_peer_bytes.empty()) {
            return;
        }

        // These bytes already went out on the peer pipeline. Forwarding them again opens a second
        // stream that stops after this start. Local subscribers are still served by PublishObject.
        ForwardReceivedData(true,
                            stream.current_group_id,
                            stream.current_subgroup_id,
                            std::make_shared<quicr::Bytes>(std::move(stream.pending_peer_bytes)),
                            false);
        stream.pending_peer_bytes.clear();
    }

    void SubscribeTrackHandler::ProcessStartOfStreamData(uint64_t stream_id, PeerStream& stream, bool is_from_peer)
    {
        auto& s_hdr = stream.buffer.GetAny<quicr::messages::StreamHeaderSubGroup>();
        if (!stream.header_parsed) {
            const auto pending_it = pending_source_buffers_.find(PeerStreamKey{ stream_id });
            if (pending_it == pending_source_buffers_.end()) {
                return;
            }

            if (not(stream.buffer >> s_hdr)) {
                SPDLOG_DEBUG("Not enough data to process new stream headers yet");
                return;
            }

            // TODO: Do we want to set the subscriber priority to the publisher priority here?
            if (s_hdr.publisher_priority.has_value()) {
                SetSubscriberPriority(*s_hdr.publisher_priority);
            }

            stream.header_parsed = true;
            stream.current_group_id = s_hdr.group_id;
            CapturePeerStart(stream_id, stream, s_hdr);

            // kSetFromFirstObject leaves the id out of the header. Opening the peering stream before
            // the first object would record it under subgroup 0, and the later close would miss it.
            if (s_hdr.subgroup_id.has_value()) {
                stream.current_subgroup_id = *s_hdr.subgroup_id;
                StartPeeringForward(stream);
            }
        }

        while (not stream.buffer.Empty()) {
            if (not stream.buffer.AnyHasValueB()) {
                stream.buffer.InitAnyB<quicr::messages::StreamSubGroupObject>();
            }

            auto& obj = stream.buffer.GetAnyB<quicr::messages::StreamSubGroupObject>();
            obj.properties.emplace(*s_hdr.properties);
            if (not(stream.buffer >> obj)) {
                return;
            }

            subscribe_track_metrics_.objects_received++;
            const bool is_first_object = not stream.next_object_id.has_value();

            if (stream.next_object_id.has_value()) {
                if (stream.current_group_id != s_hdr.group_id || stream.current_subgroup_id != s_hdr.subgroup_id) {
                    stream.next_object_id = obj.object_delta;
                } else {
                    *stream.next_object_id += obj.object_delta;
                }
            } else {
                stream.next_object_id = obj.object_delta;
            }

            if (!s_hdr.subgroup_id.has_value()) {
                if (obj.properties->subgroup_id_mode != quicr::messages::SubgroupIdType::kSetFromFirstObject) {
                    throw quicr::messages::ProtocolViolationException("Subgoup ID mismatch");
                }
                // Set the subgroup ID from the first object ID.
                s_hdr.subgroup_id = stream.next_object_id;
            }

            stream.current_group_id = s_hdr.group_id;
            stream.current_subgroup_id = s_hdr.subgroup_id.value();
            StartPeeringForward(stream);

            ObjectReceived({ s_hdr.group_id,
                             stream.next_object_id.value(),
                             s_hdr.subgroup_id.value(),
                             obj.payload.size(),
                             obj.object_status,
                             s_hdr.publisher_priority,
                             std::nullopt,
                             quicr::TrackMode::kStream,
                             obj.extensions,
                             obj.immutable_extensions },
                           obj.payload,
                           s_hdr.properties);

            *stream.next_object_id += 1;
            stream.buffer.ResetAnyB<quicr::messages::StreamSubGroupObject>();

            if (is_first_object) {
                const auto remaining_data = stream.buffer.Data();
                if (!remaining_data.empty()) {
                    SPDLOG_DEBUG("Bytes remaining being forwarded: {}", stream.buffer.Size());
                    ForwardReceivedData(
                      false,
                      s_hdr.group_id,
                      s_hdr.subgroup_id.value(),
                      std::make_shared<std::vector<uint8_t>>(remaining_data.begin(), remaining_data.end()),
                      !is_from_peer);
                }
            } else {
                ForwardToOpenedSubscribers(s_hdr.group_id, s_hdr.subgroup_id.value(), stream.buffer.Data());
            }
        }
    }

    void SubscribeTrackHandler::ForwardToOpenedSubscribers(std::uint64_t group_id,
                                                           std::uint64_t subgroup_id,
                                                           quicr::BytesSpan remaining)
    {
        if (opened_subscribers_.empty() || remaining.empty()) {
            return;
        }

        const auto data = std::make_shared<std::vector<uint8_t>>(remaining.begin(), remaining.end());
        for (const auto conn_handle : opened_subscribers_) {
            if (const auto it = subscribers_.find(conn_handle); it != subscribers_.end() && it->second) {
                it->second->ForwardPublishedData(false, group_id, subgroup_id, data);
            }
        }
    }

    void SubscribeTrackHandler::DgramDataRecv(std::shared_ptr<const std::vector<uint8_t>> data)
    {
        is_datagram_ = true;
        if (is_from_peer_) {
            NotePeerStreamActivity();
        }

        if (data->empty()) {
            return;
        }

        dgram_buffer_.Clear();
        dgram_buffer_.Push(*data);

        quicr::ObjectHeaders headers{};
        headers.subgroup_id = 0; // datagrams don't have subgroups
        headers.track_mode = quicr::TrackMode::kDatagram;
        quicr::Bytes payload;
        bool end_of_group{ false };

        const bool to_peers = subscribers_.contains(0) && !is_from_peer_ && GetTrackAlias().has_value();

        // Peers never learn the publisher's default priority, so a datagram relying on it is sent with it explicit.
        auto peer_data = data;
        const auto set_peer_priority = [&](auto& msg, std::optional<std::uint8_t>& priority) {
            if (!to_peers || priority.has_value()) {
                return;
            }
            priority = GetPublisherDefaultPriority();
            quicr::Bytes encoded;
            encoded << msg;
            peer_data = std::make_shared<const std::vector<std::uint8_t>>(std::move(encoded));
        };

        if (quicr::messages::DatagramHeaderProperties(data->front()).status) {
            quicr::messages::ObjectDatagramStatus msg;
            if (!(dgram_buffer_ >> msg)) {
                return;
            }
            set_peer_priority(msg, msg.publisher_priority);
            headers.group_id = msg.group_id;
            headers.object_id = msg.object_id;
            headers.status = msg.status;
            headers.priority = msg.publisher_priority.value_or(GetPublisherDefaultPriority());
            headers.extensions = std::move(msg.extensions);
            headers.immutable_extensions = std::move(msg.immutable_extensions);
        } else {
            quicr::messages::ObjectDatagram msg;
            if (!(dgram_buffer_ >> msg)) {
                return;
            }
            set_peer_priority(msg, msg.priority);
            headers.group_id = msg.group_id;
            headers.object_id = msg.object_id;
            headers.status = quicr::ObjectStatus::kAvailable;
            headers.priority = msg.priority.value_or(GetPublisherDefaultPriority());
            headers.extensions = std::move(msg.extensions);
            headers.immutable_extensions = std::move(msg.immutable_extensions);
            payload = std::move(msg.payload);
            end_of_group = msg.end_of_group;
        }
        headers.payload_length = payload.size();

        if (to_peers) {
            server_.peer_manager_.SendData(
              kFabricScope,
              FabricTrackHash(GetFullTrackName()),
              GetSubscriberPriority(),
              GetDeliveryTimeout().value_or(std::chrono::milliseconds(kDefaultObjectTtl)).count(),
              moq::fabric::DataType::kDatagram,
              headers.group_id,
              0,
              peer_data);
        }

        subscribe_track_metrics_.objects_received++;
        subscribe_track_metrics_.bytes_received += payload.size();
        FanoutObject(headers, payload, std::nullopt, end_of_group);
    }

    void SubscribeTrackHandler::ForwardReceivedData(bool is_new_stream,
                                                    uint64_t group_id,
                                                    uint64_t subgroup_id,
                                                    std::shared_ptr<const std::vector<uint8_t>> data,
                                                    bool forward_to_peers)
    {
        auto self_connection_handle = GetConnectionId();

        auto track_alias = GetTrackAlias();
        if (!track_alias.has_value()) {
            SPDLOG_DEBUG("Data without valid track alias");
            return;
        }

        moq::fabric::DataType d_type;

        if (is_datagram_) {
            d_type = moq::fabric::DataType::kDatagram;
        } else {
            d_type = moq::fabric::DataType::kExistingStream;

            if (is_new_stream) {
                d_type = moq::fabric::DataType::kNewStream;

                if (GetDeliveryTimeout().value_or(std::chrono::milliseconds(kDefaultObjectTtl)).count() == 0) {
                    // Use default if delivery timeout is not set
                    SetDeliveryTimeout(std::chrono::milliseconds(server_.config_.object_ttl_));
                }
            }
        }

        // Fanout object to subscribe namespaces
        for (const auto [_, conn_subs] : sub_namespaces_) {
            for (const auto& [_, handler] : conn_subs) {
                handler->ForwardPublishedData(GetTrackAlias().value(), is_new_stream, group_id, subgroup_id, data);
            }
        }

        // Fanout object to subscribers
        for (auto& [conn_handle, pub_handler] : subscribers_) {
            if (conn_handle == 0) { // from peer
                if (forward_to_peers) {
                    server_.peer_manager_.SendData(
                      kFabricScope,
                      FabricTrackHash(GetFullTrackName()),
                      GetSubscriberPriority(),
                      GetDeliveryTimeout().value_or(std::chrono::milliseconds(kDefaultObjectTtl)).count(),
                      d_type,
                      group_id,
                      subgroup_id,
                      data);
                }
                continue;
            }

            if (pub_handler->SentFirstObject(group_id, subgroup_id)) {
                pub_handler->ForwardPublishedData(is_new_stream, group_id, subgroup_id, data);
            }
        }
    }

    void SubscribeTrackHandler::StatusChanged(Status status)
    {
        if (status == Status::kOk) {
            SPDLOG_INFO("Track alias: {0} is subscribed", GetTrackAlias().value());

            // Peers only hear that a subscribed track ended through its withdraw, which needs an announce first.
            // A PUBLISH is announced when it is received.
            if (!announced_to_peers_ && !is_from_peer_ && GetConnectionId() != 0 && !IsPublisherInitiated()) {
                announced_to_peers_ = true;
                server_.AnnounceLocalTrack(GetFullTrackName());
            }
        } else {
            std::string reason = "";
            switch (status) {
                case Status::kNotConnected:
                    reason = "not connected";
                    break;
                case Status::kError:
                    reason = "subscribe error";
                    if (GetTrackAlias().has_value()) {
                        std::lock_guard state_lock(server_.state_.state_mutex);
                        auto& anno_tracks =
                          server_.state_.pub_namespace_active[{ GetFullTrackName().name_space, GetConnectionId() }];
                        anno_tracks.erase(GetTrackAlias().value());
                        server_.state_.pub_subscribes.erase({ GetTrackAlias().value(), GetConnectionId() });
                    }
                    break;
                case Status::kNotAuthorized:
                    reason = "not authorized";
                    break;
                case Status::kNotSubscribed:
                    reason = "not subscribed";
                    break;
                case Status::kPendingResponse:
                    reason = "pending subscribe response";
                    break;
                case Status::kSendingUnsubscribe:
                    reason = "unsubscribing";
                    break;
                case Status::kPaused:
                    reason = "paused";
                    break;
                case Status::kNewGroupRequested:
                    reason = "new group requested";
                    break;
                case Status::kDoneByFin:
                    reason = "Done by FIN";
                    status = Status::kOk;
                    break;
                case Status::kDoneByReset:
                    reason = "Done by Reset";
                    status = Status::kOk;
                    break;
                default:
                    break;
            }
            // The alias is assigned when the handler is bound to its connection, which is after a
            // publisher-initiated subscribe is accepted, so it can still be unset here
            SPDLOG_DEBUG("Track alias: {} subscribe status change reason: {} status: {}",
                         GetTrackAlias().value_or(0),
                         reason,
                         static_cast<int>(status));
        }
    }

    void SubscribeTrackHandler::PeerStreamClosedReceived(std::uint64_t stream_id, bool use_reset)
    {
        defer(NotePeerStreamActivity());

        const PeerStreamKey key{ stream_id };
        pending_source_buffers_.erase(key);

        auto stream_it = peer_streams_.find(key);
        if (stream_it == peer_streams_.end()) {
            return;
        }

        if (stream_it->second.dropped) {
            peer_streams_.erase(stream_it);
            return;
        }

        for (auto& [conn_handle, pub_handler] : subscribers_) {
            if (conn_handle == 0) {
                // Only a stream that was opened under this group and subgroup has one to close.
                if (stream_it->second.peering_started && GetTrackAlias().has_value()) {
                    server_.peer_manager_.EndSubgroup(kFabricScope,
                                                      FabricTrackHash(GetFullTrackName()),
                                                      stream_it->second.current_group_id,
                                                      stream_it->second.current_subgroup_id,
                                                      use_reset);
                }
            } else {
                pub_handler->EndSubgroup(
                  stream_it->second.current_group_id, stream_it->second.current_subgroup_id, !use_reset);
            }
        }

        for (const auto [_, conn_subs] : sub_namespaces_) {
            for (const auto& [_, handler] : conn_subs) {
                handler->EndSubgroup(
                  stream_it->second.current_group_id, stream_it->second.current_subgroup_id, !use_reset);
            }
        }

        peer_streams_.erase(stream_it);
    }

    void SubscribeTrackHandler::SetFromPeer()
    {
        is_from_peer_ = true;
    }

    void SubscribeTrackHandler::MetricsSampled(const quicr::SubscribeTrackMetrics& metrics)
    {
        const auto tfn = GetFullTrackName();
        server_.metrics_publisher_.QueueSubscribeMetrics(GetConnectionId(), tfn, SubscriberCount(), metrics);
    }
}
