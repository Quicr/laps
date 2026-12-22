// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include <quicr/handlers/subscribe_track_handler.h>
#include <quicr/session.h>

#include <quicr/utilities/defer.h>

#include "client_manager.h"
#include "config.h"
#include "fetch_handler.h"
#include "peering_bridge.h"
#include "publish_handler.h"
#include "subscribe_handler.h"
#include "subscribe_tracks_fanout.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace laps {
    namespace {
        /**
         * @brief Start location of a subscribe
         *
         * @details Only the absolute filters name a start location. The other filters start at the live edge,
         *      which forwarding new objects already gives.
         */
        quicr::messages::Location SubscribeStartLocation(const quicr::SubscribeAttributes& attrs)
        {
            const auto* filter = std::get_if<quicr::messages::SubscriptionFilter>(&attrs.filter);
            if (filter && (filter->type == quicr::messages::SubscriptionFilterType::kAbsoluteStart ||
                           filter->type == quicr::messages::SubscriptionFilterType::kAbsoluteRange)) {
                return filter->start_location;
            }
            return attrs.start_location;
        }

        /**
         * @brief Last group of an absolute-range subscribe, or nullopt for an open-ended one
         */
        std::optional<std::uint64_t> SubscribeEndGroup(const quicr::SubscribeAttributes& attrs)
        {
            const auto* filter = std::get_if<quicr::messages::SubscriptionFilter>(&attrs.filter);
            if (!filter || filter->type != quicr::messages::SubscriptionFilterType::kAbsoluteRange) {
                return std::nullopt;
            }
            return filter->start_location.group + filter->end_group_delta;
        }
    }

    ClientManager::ClientManager(State& state,
                                 const Config& config,
                                 const quicr::ServerConfig& cfg,
                                 moq::fabric::PeerManager& peer_manager,
                                 size_t cache_duration_ms)
      : state_(state)
      , config_(config)
      , server_config_(cfg)
      , peer_manager_(peer_manager)
      , peer_channels_(peer_manager)
      , peer_fetch_(peer_channels_, config.logger_)
      , tick_service_(config.tick_service_)
      , metrics_publisher_(*this, config)
      , admin_service_(*this, config)
      , cache_duration_ms_(cache_duration_ms)
    {
    }

    ClientManager::~ClientManager()
    {
        Stop();
    }

    quicr::Session::Status ClientManager::Start()
    {
        /*
         * Set up relay-local metrics track state before the server transport is listening. The transport
         * thread dispatches all control/data callbacks; starting metrics publishing first avoids any chance
         * of racing with that thread while touching ClientManager state.
         */
        if (relay_start_time_us_ == 0) {
            const auto now = std::chrono::system_clock::now().time_since_epoch();
            relay_start_time_us_ =
              static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        }

        metrics_publisher_.Start();
        admin_service_.Start();

        peer_fetch_.SetFetchHandler([weak_self = weak_from_this()](std::shared_ptr<peering::FetchResponder> responder) {
            if (const auto self = weak_self.lock()) {
                self->PeerFetchReceived(std::move(responder));
            }
        });

        session_manager_ = std::make_unique<quicr::SessionManager>(
          std::static_pointer_cast<quicr::SessionManager::Callbacks>(shared_from_this()),
          tick_service_,
          config_.quicr_logger_);

        session_manager_->AddTransport(server_config_,
                                       std::static_pointer_cast<quicr::Session::ServerCallbacks>(shared_from_this()));

        return quicr::Session::Status::kReady;
    }

    void ClientManager::Stop()
    {
        /*
         * Drop the peer delegate before the transport goes away so new peer callbacks do not enter relay
         * state that is about to be released. The session manager is next so its thread stops dispatching.
         */
        peer_manager_.SetDelegate(nullptr);
        peer_fetch_.Stop();

        session_manager_.reset();

        admin_service_.Stop();
        metrics_publisher_.Stop();

        {
            std::lock_guard<std::mutex> _(sessions_mutex_);
            sessions_.clear();
        }

        ReleaseTrackedHandlers();
    }

    void ClientManager::ReleaseTrackedHandlers()
    {
        std::vector<std::shared_ptr<SubscribeTrackHandler>> subscribe_handlers;
        std::vector<std::shared_ptr<SubscribeTracksFanout>> namespace_handlers;

        {
            std::lock_guard _(state_.state_mutex);

            for (auto& [_, handler] : state_.pub_subscribes) {
                if (handler) {
                    subscribe_handlers.push_back(std::move(handler));
                }
            }
            state_.pub_subscribes.clear();

            for (auto& [_, handler] : state_.pub_subscribes_by_req_id) {
                if (handler) {
                    subscribe_handlers.push_back(std::move(handler));
                }
            }
            state_.pub_subscribes_by_req_id.clear();

            for (auto& [_, connections] : state_.subscribe_tracks) {
                for (auto& [_, handler] : connections) {
                    if (handler) {
                        namespace_handlers.push_back(std::move(handler));
                    }
                }
            }
            state_.subscribe_tracks.clear();
        }

        // Destructors unbind subscriber publish handlers. sessions_mutex_ is still alive, and the
        // sessions themselves are already gone, so the unbind finds nothing to send.
        subscribe_handlers.clear();
        namespace_handlers.clear();
    }

    std::shared_ptr<quicr::Session> ClientManager::GetSession(std::uint64_t connection_handle) const
    {
        std::lock_guard<std::mutex> _(sessions_mutex_);

        const auto it = sessions_.find(connection_handle);
        if (it == sessions_.end()) {
            return nullptr;
        }

        return it->second.lock();
    }

    void ClientManager::NewConnectionAccepted(const std::shared_ptr<quicr::Session>& session)
    {
        const auto connection_handle = ConnectionHandle(session);

        {
            std::lock_guard<std::mutex> _(sessions_mutex_);
            sessions_[connection_handle] = session;
        }

        // SessionManager does not expose the peer endpoint, and Transport::GetPeerAddrInfo is gone.
        // Metrics keep an empty address for this connection.
        metrics_publisher_.AddConnection(connection_handle, {});

        SPDLOG_LOGGER_INFO(LOGGER, "New connection handle {0} accepted", connection_handle);
    }

    void ClientManager::OnSessionRemoved(const std::shared_ptr<quicr::Session>& session)
    {
        /*
         * Drop the session first so that every GetSession() lookup for this handle now fails. Relay teardown
         * below walks state that still references the connection, and without this the teardown would call
         * back into a session that libquicr is closing on another thread.
         *
         * The session has already released its default connection by the time it is removed, so the handle
         * is found by matching the session rather than through ConnectionHandle().
         */
        std::uint64_t connection_handle = 0;
        bool erased = false;
        {
            std::lock_guard<std::mutex> _(sessions_mutex_);
            for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
                if (it->second.lock() == session) {
                    connection_handle = it->first;
                    sessions_.erase(it);
                    erased = true;
                    break;
                }
            }
        }
        if (!erased) {
            PurgeClosedConnections();
            return;
        }

        SPDLOG_LOGGER_DEBUG(LOGGER, "Connection closed; connection_handle: {0} ", connection_handle);

        metrics_publisher_.RemoveConnection(connection_handle);
        PurgeConnectionNamespaces(connection_handle);
        CancelPeerFetches(connection_handle);

        // Subscriptions are keyed by the connection, not by a live session. The session was
        // already dropped above, so a later lookup cannot be what removes them.
        if (connection_handle != 0) {
            PurgeSubscribeState(connection_handle);
        }

        // Cleanup publish states. Reply tracks are local publishes on connection 0, so collect
        // the admin requests on this connection before those publishes are erased.
        ReleaseAdminReplies(connection_handle);
        PurgePublishState(connection_handle);

        {
            std::lock_guard lock(state_.state_mutex);
            if (connection_handle != 0) {
                state_.conn_state_metrics.erase(connection_handle);
            }
            for (auto it = state_.requests.begin(); it != state_.requests.end();) {
                if (it->first.first == connection_handle) {
                    it = state_.requests.erase(it);
                } else {
                    ++it;
                }
            }
        }

        PurgeClosedConnections();
    }

    // -------------------------------------------------------------------------------
    // Session API by connection handle
    // -------------------------------------------------------------------------------

    void ClientManager::SubscribeTrack(std::uint64_t connection_handle,
                                       std::shared_ptr<quicr::SubscribeTrackHandler> handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->SubscribeTrack(std::move(handler));
        }
    }

    void ClientManager::UnsubscribeTrack(std::uint64_t connection_handle,
                                         const std::shared_ptr<quicr::SubscribeTrackHandler>& handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->UnsubscribeTrack(handler);
        }
    }

    void ClientManager::UpdateTrackSubscription(std::uint64_t connection_handle,
                                                std::shared_ptr<quicr::SubscribeTrackHandler> handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->UpdateTrackSubscription(std::move(handler));
        }
    }

    void ClientManager::FetchTrack(std::uint64_t connection_handle, std::shared_ptr<quicr::FetchTrackHandler> handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->FetchTrack(std::move(handler));
        }
    }

    void ClientManager::CancelFetchTrack(std::uint64_t connection_handle,
                                         std::shared_ptr<quicr::FetchTrackHandler> handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->CancelFetchTrack(std::move(handler));
        }
    }

    bool ClientManager::BindPublisherTrack(std::uint64_t connection_handle,
                                           uint64_t request_id,
                                           const std::shared_ptr<quicr::PublishTrackHandler>& handler,
                                           bool ephemeral)
    {
        const auto session = GetSession(connection_handle);
        if (!session) {
            return false;
        }

        try {
            session->BindPublisherTrack({ connection_handle, request_id }, handler, ephemeral);
        } catch (const std::logic_error& e) {
            SPDLOG_LOGGER_WARN(LOGGER,
                               "Unable to bind publisher track to subscriber connection handle: {} request_id: {}: {}",
                               connection_handle,
                               request_id,
                               e.what());
            return false;
        }
        return true;
    }

    void ClientManager::UnbindPublisherTrack(std::uint64_t connection_handle,
                                             std::uint64_t src_id,
                                             const std::shared_ptr<quicr::PublishTrackHandler>& handler,
                                             bool send_publish_done)
    {
        if (auto session = GetSession(connection_handle)) {
            session->UnbindPublisherTrack(src_id, handler, send_publish_done);
        }
    }

    void ClientManager::BindFetchTrack(std::uint64_t connection_handle,
                                       std::uint64_t request_id,
                                       std::shared_ptr<quicr::PublishFetchHandler> handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->BindFetchTrack({ connection_handle, request_id }, std::move(handler));
        }
    }

    void ClientManager::UnbindFetchTrack(std::uint64_t connection_handle,
                                         const std::shared_ptr<quicr::PublishFetchHandler>& handler)
    {
        if (auto session = GetSession(connection_handle)) {
            session->UnbindFetchTrack(handler);
        }
    }

    // -------------------------------------------------------------------------------
    // SessionManager lifecycle
    // -------------------------------------------------------------------------------

    void ClientManager::OnNewServerSession(const std::shared_ptr<quicr::Session>& session)
    {
        NewConnectionAccepted(session);
    }

    // -------------------------------------------------------------------------------
    // Session request callbacks
    // -------------------------------------------------------------------------------

    std::uint64_t ClientManager::ConnectionHandle(const std::shared_ptr<quicr::Session>& session)
    {
        if (session == nullptr) {
            return 0;
        }

        const auto connection = session->GetDefaultConnection();
        return connection != nullptr ? connection->GetID() : 0;
    }

    quicr::Reply<void, quicr::ErrorCode> ClientManager::NewGroupRequested(const quicr::FullTrackName& track_full_name,
                                                                          std::uint64_t group_id)
    {
        auto th = quicr::TrackHash(track_full_name);
        SPDLOG_INFO("New group requested received track_alais: {} group_id: {} ", th.track_fullname_hash, group_id);

        {
            std::lock_guard state_lock(state_.state_mutex);
            RememberFabricTrack(track_full_name);
        }

        // Peering is updated only when this new group is not already pending.
        quicr::SubscribeAttributes update_attrs;
        update_attrs.priority = kDefaultPriority;
        update_attrs.delivery_timeout = std::chrono::milliseconds(kDefaultObjectTtl);
        update_attrs.expires = std::chrono::milliseconds(0);
        update_attrs.forward = 1;
        update_attrs.new_group_request_id = group_id;
        NotifyPeeringSubscribe(track_full_name, update_attrs);

        // Notify all publishers that there is a new group request
        std::lock_guard state_lock(state_.state_mutex);
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            auto& track_alias = it->first.first;
            auto& pub_conn_id = it->first.second;

            if (track_alias != th.track_fullname_hash) {
                break;
            }

            if (!it->second->GetPendingNewRquestId().has_value() ||
                (group_id == 0 && *it->second->GetPendingNewRquestId()) ||
                *it->second->GetPendingNewRquestId() < group_id) {

                it->second->SetNewGroupRequestId(group_id);
                DampenOrUpdateTrackSubscription(it->second, true);
            }
        }

        return {};
    }

    void ClientManager::NotifySubscribeNamespaces(const quicr::TrackNamespace& track_namespace,
                                                  std::uint64_t exclude_connection,
                                                  bool done)
    {
        std::lock_guard state_lock(state_.state_mutex);
        for (const auto& [prefix, connections] : state_.subscribe_namespaces) {
            const auto match = prefix.IsPrefixOf(track_namespace);
            if (match == std::partial_ordering::unordered || match == std::partial_ordering::greater) {
                continue;
            }

            for (const auto connection_handle : connections) {
                if (connection_handle == exclude_connection && !config_.allow_self) {
                    continue;
                }

                const auto key = std::make_pair(track_namespace, connection_handle);
                if (done) {
                    if (notified_namespaces_.erase(key) == 0) {
                        continue;
                    }
                } else if (!notified_namespaces_.emplace(key).second) {
                    continue;
                }

                auto session = GetSession(connection_handle);
                if (session == nullptr) {
                    if (!done) {
                        notified_namespaces_.erase(key);
                    }
                    continue;
                }

                if (done) {
                    session->SendNamespaceDone(track_namespace);
                } else {
                    session->SendNamespace(track_namespace);
                }

                SPDLOG_LOGGER_DEBUG(LOGGER,
                                    "{} subscribe namespace connection handle: {} namespace hash: {}",
                                    done ? "NAMESPACE_DONE to" : "NAMESPACE to",
                                    connection_handle,
                                    quicr::TrackHash({ track_namespace, {} }).track_namespace_hash);
            }
        }
    }

    bool ClientManager::NamespaceStillPublished(const quicr::TrackNamespace& track_namespace) const
    {
        std::lock_guard state_lock(state_.state_mutex);
        for (const auto& [key, _] : state_.pub_namespace_active) {
            if (key.first == track_namespace) {
                return true;
            }
        }

        for (const auto& [_, handler] : state_.pub_subscribes) {
            if (handler != nullptr && handler->GetFullTrackName().name_space == track_namespace) {
                return true;
            }
        }

        return false;
    }

    void ClientManager::DropSubscribeNamespace(std::uint64_t connection_handle, const quicr::TrackNamespace& prefix)
    {
        std::lock_guard state_lock(state_.state_mutex);
        const auto it = state_.subscribe_namespaces.find(prefix);
        if (it == state_.subscribe_namespaces.end() || it->second.erase(connection_handle) == 0) {
            return;
        }

        if (it->second.empty()) {
            state_.subscribe_namespaces.erase(it);
        }

        for (auto notified = notified_namespaces_.begin(); notified != notified_namespaces_.end();) {
            const auto match = prefix.IsPrefixOf(notified->first);
            if (notified->second == connection_handle &&
                (match == std::partial_ordering::less || match == std::partial_ordering::equivalent)) {
                notified = notified_namespaces_.erase(notified);
            } else {
                ++notified;
            }
        }
    }

    void ClientManager::PublishNamespaceDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                                     const quicr::RequestInfo& request)
    {
        std::lock_guard state_lock(state_.state_mutex);
        const auto connection_handle = ConnectionHandle(session);

        auto it = state_.requests.find({ connection_handle, request.request_id });
        if (it == state_.requests.end()) {
            SPDLOG_LOGGER_DEBUG(
              LOGGER,
              "Received publish namespace done from connection handle: {0} request_id: {1} but request Id not in state",
              connection_handle,
              request.request_id);

            return;
        }

        SPDLOG_LOGGER_DEBUG(LOGGER,
                            "Received publish namespace done from connection handle: {0} request_id: {1}",
                            connection_handle,
                            request.request_id);

        auto& track_namespace = std::any_cast<quicr::TrackNamespace&>(it->second.related_data);
        auto th = quicr::TrackHash({ track_namespace, {} });

        peer_manager_.Withdraw(ToPeeringTrack({ track_namespace, {} }), moq::fabric::Announcement::kNamespace);

        for (auto track_alias : state_.pub_namespace_active[{ track_namespace, connection_handle }]) {
            auto ptd = state_.pub_subscribes[{ track_alias, connection_handle }];
            if (ptd != nullptr) {
                SPDLOG_LOGGER_INFO(
                  LOGGER,
                  "Received publish namespace done from connection handle: {0} for namespace hash: {1}, removing "
                  "track alias: {2}",
                  connection_handle,
                  th.track_namespace_hash,
                  track_alias);

                UnsubscribeTrack(connection_handle, ptd);
            }
            state_.pub_subscribes.erase({ track_alias, connection_handle });
        }

        state_.pub_namespace_active.erase({ track_namespace, connection_handle });

        if (!NamespaceStillPublished(track_namespace)) {
            NotifySubscribeNamespaces(track_namespace, connection_handle, true);
        }

        if (connection_handle)
            peer_manager_.Withdraw(ToPeeringTrack({ track_namespace, {} }), moq::fabric::Announcement::kTrack);
    }

    void ClientManager::PurgePublishState(std::uint64_t connection_handle)
    {
        // Snapshot of tracks to remove from top-n.
        std::vector<std::shared_ptr<SubscribeTrackHandler>> top_n_removal;
        // Announces to withdraw after the lock is released. Peering sends on the QUIC thread.
        std::vector<quicr::FullTrackName> withdraw_tracks;
        std::vector<quicr::TrackNamespace> withdraw_namespaces;

        {
            std::lock_guard _(state_.state_mutex);

            // Collect publisher subscriptions for this connection.
            std::vector<std::pair<std::uint64_t, std::uint64_t>> pub_subs;
            for (const auto& [key, _] : state_.pub_subscribes) {
                if (key.second == connection_handle) {
                    pub_subs.push_back(key);
                }
            }

            for (const auto& remove_key : pub_subs) {
                auto handler = state_.pub_subscribes.at(remove_key);
                state_.pub_subscribes.erase(remove_key);
                SPDLOG_LOGGER_DEBUG(LOGGER,
                                    "Purge publish state for track hash: {} connection handle: {}",
                                    remove_key.first,
                                    remove_key.second);

                // Remove from top-n if no other connection publishes this track.
                const auto next = state_.pub_subscribes.lower_bound({ remove_key.first, 0 });
                if (next == state_.pub_subscribes.end() || next->first.first != remove_key.first) {
                    if (handler) {
                        withdraw_tracks.push_back(handler->GetFullTrackName());
                    }
                    top_n_removal.emplace_back(std::move(handler));
                }
            }

            // Clear pub_subscribes_by_req_id for this connection.
            for (auto it = state_.pub_subscribes_by_req_id.begin(); it != state_.pub_subscribes_by_req_id.end();) {
                if (it->first.second != connection_handle) {
                    ++it;
                    continue;
                }
                it = state_.pub_subscribes_by_req_id.erase(it);
            }

            std::vector<std::pair<quicr::TrackNamespace, std::uint64_t>> anno_remove_list;
            for (const auto& [key, _] : state_.pub_namespace_active) {
                if (key.second == connection_handle) {
                    anno_remove_list.push_back(key);
                }
            }

            for (const auto& remove_key : anno_remove_list) {
                withdraw_namespaces.push_back(remove_key.first);
                state_.pub_namespace_active.erase(remove_key);
            }
        }

        // The client is gone. Drop the peering announce so the next hop releases the publish
        // and the object streams opened for it. Doing this under state_mutex deadlocks the QUIC thread.
        for (const auto& track : withdraw_tracks) {
            peer_manager_.Withdraw(ToPeeringTrack(track), moq::fabric::Announcement::kTrack);
        }
        for (const auto& track_namespace : withdraw_namespaces) {
            if (!NamespaceStillPublished(track_namespace)) {
                peer_manager_.Withdraw(ToPeeringTrack({ track_namespace, {} }), moq::fabric::Announcement::kNamespace);
            }
        }

        // Now remove these tracks from the top-n ranking outside the lock.
        for (const auto& handler : top_n_removal) {
            if (handler) {
                handler->RemoveFromTrackRanking();
            }
        }
    }

    quicr::Reply<void, quicr::PublishNamespaceErrorCode> ClientManager::PublishNamespaceReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::TrackNamespace& track_namespace,
      const quicr::PublishNamespaceAttributes& attrs)
    {
        std::lock_guard state_lock(state_.state_mutex);
        const auto connection_handle = ConnectionHandle(session);

        auto [req_it, _] = state_.requests.try_emplace({ connection_handle, attrs.request_id },
                                                       State::RequestTransaction::Type::kPublishNamespace,
                                                       State::RequestTransaction::State::kOk);
        req_it->second.related_data.emplace<quicr::TrackNamespace>(track_namespace);

        auto subscribe_to_publisher = [&] {
            auto& anno_tracks = state_.pub_namespace_active[{ track_namespace, connection_handle }];

            // Check if there are any subscribes. If so, send subscribe to announce for all tracks matching namespace
            for (const auto& [ns, sub_tracks] : state_.subscribe_active_) {
                if (!ns.first.HasSamePrefix(track_namespace)) {
                    continue;
                }

                if (sub_tracks.empty()) {
                    continue;
                }

                auto& a_si = *sub_tracks.begin();
                if (anno_tracks.find(a_si.track_alias) == anno_tracks.end()) {
                    SPDLOG_LOGGER_INFO(
                      LOGGER,
                      "Sending subscribe to announcer connection handle: {0} subscribe track_alias: {1}",
                      connection_handle,
                      a_si.track_alias);

                    anno_tracks.insert(a_si.track_alias); // Add track to state

                    const auto& sub_info_it = state_.subscribes.find({ a_si.track_alias, a_si.connection_handle });
                    if (sub_info_it == state_.subscribes.end()) {
                        continue;
                    }

                    const auto& sub_ftn = sub_info_it->second.track_full_name;

                    // TODO(tievens): Don't really like passing self to subscribe handler, see about fixing this
                    auto sub_track_handler = std::make_shared<SubscribeTrackHandler>(
                      sub_ftn, 0, std::nullopt, *this, connection_handle, config_.tick_service_);

                    // Add subscribers to publisher subscribe handler
                    for (const auto& sub_info : sub_tracks) {
                        sub_track_handler->AddSubscriber(sub_info.connection_handle,
                                                         sub_info.request_id,
                                                         sub_info.priority,
                                                         sub_info.delivery_timeout,
                                                         sub_info.start_location,
                                                         sub_info.end_group);
                    }

                    SubscribeTrack(connection_handle, sub_track_handler);
                    state_.pub_subscribes[{ a_si.track_alias, connection_handle }] = sub_track_handler;
                }
            }
        };

        auto th = quicr::TrackHash({ track_namespace, {} });

        SPDLOG_LOGGER_INFO(
          LOGGER,
          "Received publish namespace from connection handle: {} for namespace_hash: {} fullname_hash: {}",
          connection_handle,
          th.track_namespace_hash,
          th.track_fullname_hash);

        // Add to state if not exist
        auto it = state_.pub_namespace_active.find({ track_namespace, connection_handle });
        if (it != state_.pub_namespace_active.end()) {
            /*
             * @note Duplicate announce from same connection handle can happen when there are
             *      more than one publish tracks (different name) but use the same namespace.
             *      In this case, we just want to send subscribes
             */
            if (connection_handle)
                subscribe_to_publisher();
            return {};
        }

        state_.pub_namespace_active.try_emplace(std::make_pair(track_namespace, connection_handle));

        if (connection_handle) {
            subscribe_to_publisher();

            /*
             * Always send announcements to peer manager so new clients can trigger subscribe matching and data
             * forwarding path creation. This needs to be done last to all other client work.
             */
            peer_manager_.Announce(ToPeeringTrack({ track_namespace, {} }),
                                   moq::fabric::Announcement::kNamespace,
                                   moq::fabric::Encoding::kMoqt18);
        } else {
            // The namespace arrived from a peer. Subscribers that connected before it have no publisher
            // session to join, so attach them to the peered receive handler now.
            AttachExistingSubscribersToPeer(track_namespace);
        }

        NotifySubscribeNamespaces(track_namespace, connection_handle, false);

        return {};
    }

    quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> ClientManager::PublishReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::RequestInfo& request,
      const quicr::PublishAttributes& publish_attributes,
      [[maybe_unused]] std::weak_ptr<quicr::SubscribeNamespaceHandler> sub_ns_handler)
    {
        return PublishReceivedInternal(
          session, request.request_id, publish_attributes, !ConnectionHandle(session) && !request.request_id);
    }

    void ClientManager::RegisterLocalPublish(const quicr::PublishAttributes& publish_attributes)
    {
        PublishReceivedInternal(nullptr, 0, publish_attributes, false);
    }

    void ClientManager::AnnounceLocalTrack(const quicr::FullTrackName& track_full_name)
    {
        peer_manager_.Announce(
          ToPeeringTrack(track_full_name), moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);
    }

    void ClientManager::EraseSubscribeLocked(std::uint64_t connection_handle,
                                             std::uint64_t request_id,
                                             const quicr::FullTrackName& track_full_name,
                                             std::uint64_t track_alias)
    {
        state_.subscribe_alias_req_id.erase({ connection_handle, request_id });

        const auto sub_it = state_.subscribes.find({ track_alias, connection_handle });
        if (sub_it == state_.subscribes.end()) {
            return;
        }

        if (const auto metrics = state_.conn_state_metrics.find(connection_handle);
            metrics != state_.conn_state_metrics.end() && metrics->second.subscribed_tracks > 0) {
            --metrics->second.subscribed_tracks;
        }

        for (auto pub = state_.pub_subscribes.lower_bound({ track_alias, 0 });
             pub != state_.pub_subscribes.end() && pub->first.first == track_alias;
             ++pub) {
            if (pub->second) {
                pub->second->RemoveSubscriber(connection_handle);
            }
        }

        const auto name_hash = quicr::TrackHash(track_full_name).track_name_hash;
        const auto active_key = std::make_pair(track_full_name.name_space, name_hash);
        if (const auto active = state_.subscribe_active_.find(active_key); active != state_.subscribe_active_.end()) {
            active->second.erase(State::SubscribeInfo{ connection_handle, request_id, track_alias });
            if (active->second.empty()) {
                state_.subscribe_active_.erase(active);
            }
        }

        state_.subscribes.erase(sub_it);
    }

    void ClientManager::PurgeSubscribeState(std::uint64_t connection_handle)
    {
        std::lock_guard lock(state_.state_mutex);
        std::vector<std::pair<std::uint64_t, State::SubscribePublishHandlerInfo>> found;
        for (const auto& [key, info] : state_.subscribes) {
            if (key.second == connection_handle) {
                found.emplace_back(key.first, info);
            }
        }

        std::vector<std::uint64_t> track_hashes;
        track_hashes.reserve(found.size());
        for (const auto& [track_alias, info] : found) {
            EraseSubscribeLocked(connection_handle, info.request_id, info.track_full_name, track_alias);
            track_hashes.push_back(track_alias);
        }

        for (auto it = state_.subscribe_alias_req_id.begin(); it != state_.subscribe_alias_req_id.end();) {
            if (it->first.first == connection_handle) {
                it = state_.subscribe_alias_req_id.erase(it);
            } else {
                ++it;
            }
        }

        for (const auto track_hash : track_hashes) {
            RemoveOrPausePublisherSubscribe(track_hash);
        }

        if (!found.empty()) {
            SPDLOG_LOGGER_INFO(
              LOGGER, "Removed {} subscription(s) for connection handle {}", found.size(), connection_handle);
        }
    }

    void ClientManager::RemoveLocalPublish(const quicr::FullTrackName& track_full_name,
                                            bool withdraw_announce,
                                            bool keep_local_subscribers)
    {
        if (withdraw_announce) {
            peer_manager_.Withdraw(ToPeeringTrack(track_full_name), moq::fabric::Announcement::kTrack);
        }

        const auto th = quicr::TrackHash(track_full_name);
        std::shared_ptr<SubscribeTrackHandler> handler;
        bool have_publishers = false;
        bool namespace_done = false;

        {
            std::unique_lock lock(state_.state_mutex);
            const auto it = state_.pub_subscribes.find({ th.track_fullname_hash, 0 });
            if (it == state_.pub_subscribes.end()) {
                return;
            }

            handler = it->second;
            state_.pub_subscribes.erase(it);

            const auto next = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
            have_publishers = next != state_.pub_subscribes.end() && next->first.first == th.track_fullname_hash;

            auto& published_tracks = state_.conn_state_metrics[0].published_tracks;
            if (published_tracks > 0) {
                --published_tracks;
            }

            if (!have_publishers && !config_.detached_subs && !keep_local_subscribers) {
                std::vector<std::pair<std::uint64_t, State::SubscribePublishHandlerInfo>> subscribers;
                for (auto sub = state_.subscribes.lower_bound({ th.track_fullname_hash, 0 });
                     sub != state_.subscribes.end() && sub->first.first == th.track_fullname_hash;
                     ++sub) {
                    subscribers.emplace_back(sub->first.second, sub->second);
                }
                for (const auto& [subscriber, info] : subscribers) {
                    EraseSubscribeLocked(subscriber, info.request_id, info.track_full_name, th.track_fullname_hash);
                }
            }

            if (!have_publishers && !keep_local_subscribers) {
                RemoveOrPausePublisherSubscribe(th.track_fullname_hash);
            }

            const auto track_alias =
              handler ? handler->GetTrackAlias().value_or(th.track_fullname_hash) : th.track_fullname_hash;
            for (auto& [prefix, connections] : state_.subscribe_tracks) {
                const auto prefix_match = prefix.IsPrefixOf(track_full_name.name_space);
                if (prefix_match != std::partial_ordering::less && prefix_match != std::partial_ordering::equivalent) {
                    continue;
                }
                for (auto& [_, namespace_handler] : connections) {
                    if (!config_.allow_self && namespace_handler->GetConnectionId() == 0) {
                        continue;
                    }
                    namespace_handler->UnpublishTrack(track_alias);
                }
            }

            namespace_done = !NamespaceStillPublished(track_full_name.name_space);
        }

        if (!have_publishers && handler) {
            handler->RemoveFromTrackRanking();
        }
        // A dropped peer withdraws the announce and then advertises it again. NAMESPACE_DONE
        // makes the client leave the namespace, so the restored publish has nobody listening.
        if (namespace_done && !keep_local_subscribers) {
            NotifySubscribeNamespaces(track_full_name.name_space, 0, true);
        }
    }

    void ClientManager::ReleaseAdminReplies(std::uint64_t connection_handle)
    {
        std::vector<quicr::FullTrackName> requests;
        {
            std::lock_guard lock(state_.state_mutex);
            for (const auto& [key, handler] : state_.pub_subscribes) {
                if (key.second != connection_handle || !handler) {
                    continue;
                }
                const auto track_name = handler->GetFullTrackName();
                if (admin_service_.InterestedIn(track_name)) {
                    requests.push_back(track_name);
                }
            }
        }

        for (const auto& track_name : requests) {
            admin_service_.ReleaseRequest(track_name);
        }
    }

    void ClientManager::PurgeClosedConnections()
    {
        std::unordered_set<std::uint64_t> live;
        {
            std::lock_guard lock(sessions_mutex_);
            for (auto it = sessions_.begin(); it != sessions_.end();) {
                if (it->second.expired()) {
                    it = sessions_.erase(it);
                } else {
                    live.insert(it->first);
                    ++it;
                }
            }
        }

        std::unordered_set<std::uint64_t> stale;
        {
            std::lock_guard lock(state_.state_mutex);
            const auto consider = [&](std::uint64_t handle) {
                if (handle != 0 && handle != kLocalAdminSubscriberConnection && !live.contains(handle)) {
                    stale.insert(handle);
                }
            };
            for (const auto& [key, _] : state_.pub_subscribes) {
                consider(key.second);
            }
            for (const auto& [key, _] : state_.subscribes) {
                consider(key.second);
            }
            for (const auto& [handle, _] : state_.conn_state_metrics) {
                consider(handle);
            }
            for (const auto& [key, _] : state_.pub_namespace_active) {
                consider(key.second);
            }
            for (const auto& [key, _] : state_.requests) {
                consider(key.first);
            }
            for (const auto& [_, conns] : state_.subscribe_tracks) {
                for (const auto& [handle, _] : conns) {
                    consider(handle);
                }
            }
            for (const auto& [_, conns] : state_.subscribe_namespaces) {
                for (const auto handle : conns) {
                    consider(handle);
                }
            }
            for (const auto& entry : notified_namespaces_) {
                consider(entry.second);
            }
        }

        for (const auto handle : stale) {
            SPDLOG_LOGGER_INFO(LOGGER, "Purging state for closed connection handle {}", handle);
            PurgeConnectionNamespaces(handle);
            ReleaseAdminReplies(handle);
            PurgePublishState(handle);
            PurgeSubscribeState(handle);
            std::lock_guard lock(state_.state_mutex);
            state_.conn_state_metrics.erase(handle);
            for (auto it = state_.requests.begin(); it != state_.requests.end();) {
                if (it->first.first == handle) {
                    it = state_.requests.erase(it);
                } else {
                    ++it;
                }
            }
        }

        ReleaseOrphanAdminReplies();
    }

    void ClientManager::PurgeConnectionNamespaces(std::uint64_t connection_handle)
    {
        std::vector<quicr::TrackNamespace> track_prefixes;
        std::vector<quicr::TrackNamespace> namespace_prefixes;
        {
            std::lock_guard state_lock(state_.state_mutex);
            for (const auto& [ns, conns] : state_.subscribe_tracks) {
                if (conns.contains(connection_handle)) {
                    track_prefixes.push_back(ns);
                }
            }
            for (const auto& [ns, conns] : state_.subscribe_namespaces) {
                if (conns.contains(connection_handle)) {
                    namespace_prefixes.push_back(ns);
                }
            }
        }

        for (const auto& ns : track_prefixes) {
            ReleaseSubscribeTracks(connection_handle, ns);
        }
        for (const auto& ns : namespace_prefixes) {
            DropSubscribeNamespace(connection_handle, ns);
        }

        std::lock_guard state_lock(state_.state_mutex);
        for (auto it = notified_namespaces_.begin(); it != notified_namespaces_.end();) {
            it = it->second == connection_handle ? notified_namespaces_.erase(it) : std::next(it);
        }
    }

    void ClientManager::ReleaseOrphanAdminReplies()
    {
        std::set<std::vector<std::string>> live_clients;
        {
            std::lock_guard lock(state_.state_mutex);
            for (const auto& [_, handler] : state_.pub_subscribes) {
                if (!handler) {
                    continue;
                }
                const auto track_name = handler->GetFullTrackName();
                if (!admin_service_.InterestedIn(track_name)) {
                    continue;
                }
                if (const auto suffix = AdminClientSuffix(track_name.name_space, admin_service_.SubscribePrefix())) {
                    live_clients.insert(*suffix);
                }
            }
        }
        admin_service_.ReleaseRepliesExcept(live_clients);
    }

    void ClientManager::InstallLocalAdminSubscribe(const quicr::TrackNamespace& prefix,
                                                   const std::shared_ptr<SubscribeTracksFanout>& handler)
    {
        std::lock_guard lock(state_.state_mutex);
        auto [it, _] = state_.subscribe_tracks.try_emplace(prefix);
        it->second.insert_or_assign(kLocalAdminSubscriberConnection, handler);
    }

    void ClientManager::RemoveLocalAdminSubscribe(const quicr::TrackNamespace& prefix)
    {
        std::lock_guard lock(state_.state_mutex);
        const auto it = state_.subscribe_tracks.find(prefix);
        if (it == state_.subscribe_tracks.end()) {
            return;
        }

        it->second.erase(kLocalAdminSubscriberConnection);
        if (it->second.empty()) {
            state_.subscribe_tracks.erase(it);
        }
    }

    AdminStateSizes ClientManager::CollectAdminStateSizes()
    {
        PurgeClosedConnections();
        AdminStateSizes sizes;

        {
            std::lock_guard state_lock(state_.state_mutex);
            sizes.subscriptions = state_.subscribes.size();
            sizes.publishes = state_.pub_subscribes.size();
            sizes.publish_namespaces = state_.pub_namespace_active.size();
            sizes.subscribe_namespaces = state_.subscribe_namespaces.size();
            sizes.subscribe_tracks = state_.subscribe_tracks.size();
            sizes.requests = state_.requests.size();
            sizes.subscribe_active = state_.subscribe_active_.size();
            sizes.publish_subscribes_by_request = state_.pub_subscribes_by_req_id.size();
            sizes.subscribe_alias_by_request = state_.subscribe_alias_req_id.size();
            sizes.total_connections = state_.conn_state_metrics.size();
            sizes.notified_namespaces = notified_namespaces_.size();
            sizes.cache.enabled = !config_.disable_cache;
            sizes.cache.duration_ms = cache_duration_ms_;
            sizes.cache.interval_ms = kCacheBucketIntervalMs;

            std::map<std::uint64_t, std::pair<std::string, std::string>> track_names;
            for (const auto& [key, handler] : state_.pub_subscribes) {
                if (!handler || track_names.contains(key.first)) {
                    continue;
                }
                const auto track_name = handler->GetFullTrackName();
                track_names.emplace(key.first,
                                    std::pair{ track_name.NamespaceStr(), std::string(track_name.NameStr()) });
            }

            {
                std::lock_guard cache_lock(cache_mutex_);
                sizes.cache_tracks = cache_.size();
                sizes.cache.tracks = cache_.size();
                for (auto& [alias, cache] : cache_) {
                    AdminCacheTrack track;
                    track.track_alias = alias;
                    if (const auto name = track_names.find(alias); name != track_names.end()) {
                        track.track_namespace = name->second.first;
                        track.track_name = name->second.second;
                    }

                    cache.ForEachGroup([&track](std::uint64_t group_id, const std::set<CacheObject>& objects) {
                        if (!track.has_groups || group_id < track.oldest_group) {
                            track.oldest_group = group_id;
                        }
                        if (!track.has_groups || group_id > track.newest_group) {
                            track.newest_group = group_id;
                        }
                        track.has_groups = true;
                        track.groups++;
                        track.objects += objects.size();
                        for (const auto& object : objects) {
                            track.bytes += object.data.size();
                        }
                    });

                    sizes.cache.groups += track.groups;
                    sizes.cache.objects += track.objects;
                    sizes.cache.bytes += track.bytes;
                    sizes.cache.entries.push_back(std::move(track));
                }
            }
            std::sort(sizes.cache.entries.begin(),
                      sizes.cache.entries.end(),
                      [](const AdminCacheTrack& lhs, const AdminCacheTrack& rhs) {
                          if (lhs.track_namespace != rhs.track_namespace) {
                              return lhs.track_namespace < rhs.track_namespace;
                          }
                          if (lhs.track_name != rhs.track_name) {
                              return lhs.track_name < rhs.track_name;
                          }
                          return lhs.track_alias < rhs.track_alias;
                      });

            sizes.track_rankings = track_rankings_.size();

            {
                std::lock_guard sessions_lock(sessions_mutex_);
                sizes.accepted_connections = sessions_.size();
            }
            {
                std::lock_guard peering_lock(peering_interest_mutex_);
                sizes.peering_interests = peering_interest_.size();
            }
        }

        return sizes;
    }

    namespace {
        bool TrackBindingLess(const AdminTrackBinding& lhs, const AdminTrackBinding& rhs)
        {
            if (lhs.track_namespace != rhs.track_namespace) {
                return lhs.track_namespace < rhs.track_namespace;
            }
            if (lhs.track_name != rhs.track_name) {
                return lhs.track_name < rhs.track_name;
            }
            return lhs.connection_handle < rhs.connection_handle;
        }

        bool NamespaceEntryLess(const AdminNamespaceEntry& lhs, const AdminNamespaceEntry& rhs)
        {
            if (lhs.track_namespace != rhs.track_namespace) {
                return lhs.track_namespace < rhs.track_namespace;
            }
            return lhs.connection_handle < rhs.connection_handle;
        }
    }

    std::vector<AdminTrackBinding> ClientManager::CollectAdminSubscriptions()
    {
        PurgeClosedConnections();
        std::vector<AdminTrackBinding> entries;
        std::lock_guard state_lock(state_.state_mutex);
        entries.reserve(state_.subscribes.size());
        for (const auto& [key, info] : state_.subscribes) {
            AdminTrackBinding entry;
            entry.connection_handle = key.second;
            entry.track_namespace = info.track_full_name.NamespaceStr();
            entry.track_name = std::string(info.track_full_name.NameStr());
            entries.push_back(std::move(entry));
        }
        std::sort(entries.begin(), entries.end(), TrackBindingLess);
        return entries;
    }

    std::vector<AdminTrackBinding> ClientManager::CollectAdminPublishes()
    {
        PurgeClosedConnections();
        std::vector<AdminTrackBinding> entries;
        std::lock_guard state_lock(state_.state_mutex);
        entries.reserve(state_.pub_subscribes.size());
        for (const auto& [key, handler] : state_.pub_subscribes) {
            AdminTrackBinding entry;
            entry.connection_handle = key.second;
            if (handler) {
                const auto track_name = handler->GetFullTrackName();
                entry.track_namespace = track_name.NamespaceStr();
                entry.track_name = std::string(track_name.NameStr());
            }
            entries.push_back(std::move(entry));
        }
        std::sort(entries.begin(), entries.end(), TrackBindingLess);
        return entries;
    }

    std::vector<AdminNamespaceEntry> ClientManager::CollectAdminPublishNamespaces()
    {
        PurgeClosedConnections();
        std::vector<AdminNamespaceEntry> entries;
        std::lock_guard state_lock(state_.state_mutex);
        entries.reserve(state_.pub_namespace_active.size());
        for (const auto& [key, aliases] : state_.pub_namespace_active) {
            AdminNamespaceEntry entry;
            entry.connection_handle = key.second;
            entry.track_namespace = key.first.Str();
            entry.has_tracks = true;
            entry.tracks.reserve(aliases.size());
            for (const auto alias : aliases) {
                AdminNamespaceTrack track;
                track.track_alias = alias;
                const auto handler = state_.pub_subscribes.find({ alias, key.second });
                if (handler != state_.pub_subscribes.end() && handler->second) {
                    track.track_name = std::string(handler->second->GetFullTrackName().NameStr());
                }
                entry.tracks.push_back(std::move(track));
            }
            std::sort(entry.tracks.begin(),
                      entry.tracks.end(),
                      [](const AdminNamespaceTrack& lhs, const AdminNamespaceTrack& rhs) {
                          if (lhs.track_name != rhs.track_name) {
                              return lhs.track_name < rhs.track_name;
                          }
                          return lhs.track_alias < rhs.track_alias;
                      });
            entries.push_back(std::move(entry));
        }
        std::sort(entries.begin(), entries.end(), NamespaceEntryLess);
        return entries;
    }

    std::vector<AdminNamespaceEntry> ClientManager::CollectAdminSubscribeNamespaces()
    {
        PurgeClosedConnections();
        std::vector<AdminNamespaceEntry> entries;
        std::lock_guard state_lock(state_.state_mutex);
        for (const auto& [prefix, connections] : state_.subscribe_namespaces) {
            for (const auto connection_handle : connections) {
                AdminNamespaceEntry entry;
                entry.connection_handle = connection_handle;
                entry.track_namespace = prefix.Str();
                entries.push_back(std::move(entry));
            }
        }
        std::sort(entries.begin(), entries.end(), NamespaceEntryLess);
        return entries;
    }

    std::vector<AdminNamespaceEntry> ClientManager::CollectAdminSubscribeTracks()
    {
        PurgeClosedConnections();
        std::vector<AdminNamespaceEntry> entries;
        std::lock_guard state_lock(state_.state_mutex);
        for (const auto& [prefix, connections] : state_.subscribe_tracks) {
            for (const auto& connection : connections) {
                AdminNamespaceEntry entry;
                entry.connection_handle = connection.first;
                entry.local = connection.first == kLocalAdminSubscriberConnection;
                entry.track_namespace = prefix.Str();
                entries.push_back(std::move(entry));
            }
        }
        std::sort(entries.begin(), entries.end(), NamespaceEntryLess);
        return entries;
    }

    AdminRelayIdentity ClientManager::CollectAdminRelayIdentity() const
    {
        AdminRelayIdentity identity;
        identity.relay_id = config_.relay_id_;
        identity.node_id = moq::fabric::FormatNodeId(peer_manager_.LocalNodeId());
        identity.start_time_us = relay_start_time_us_;
        return identity;
    }

    std::string ClientManager::CollectAdminMetrics() const
    {
        return metrics_publisher_.Dump();
    }

    AdminPeers ClientManager::CollectAdminPeers()
    {
        AdminPeers result;
        auto peers = peer_manager_.Peers();
        std::sort(
          peers.begin(), peers.end(), [](const moq::fabric::PeerSnapshot& lhs, const moq::fabric::PeerSnapshot& rhs) {
              if (lhs.origin != rhs.origin) {
                  return lhs.origin < rhs.origin;
              }
              if (lhs.host != rhs.host) {
                  return lhs.host < rhs.host;
              }
              if (lhs.port != rhs.port) {
                  return lhs.port < rhs.port;
              }
              return lhs.session_id < rhs.session_id;
          });

        result.peers.reserve(peers.size());
        for (const auto& peer : peers) {
            AdminPeer entry;
            entry.session_id = peer.session_id;
            entry.role = peer.origin == moq::fabric::PeerOrigin::kAccepted ? "accepted" : "dialed";
            switch (peer.status) {
                case moq::fabric::PeerLinkStatus::kConnecting:
                    entry.status = "connecting";
                    break;
                case moq::fabric::PeerLinkStatus::kConnected:
                    entry.status = "connected";
                    break;
                case moq::fabric::PeerLinkStatus::kDisconnected:
                    entry.status = "disconnected";
                    break;
            }
            entry.host = peer.host;
            entry.port = peer.port;
            entry.identified = peer.identified;
            if (peer.identified) {
                entry.node_id = moq::fabric::FormatNodeId(peer.node_id);
            }
            entry.contact = peer.contact;
            switch (peer.node_type) {
                case moq::fabric::NodeType::kVia:
                    entry.node_type = "via";
                    break;
                case moq::fabric::NodeType::kEdge:
                    entry.node_type = "edge";
                    break;
                case moq::fabric::NodeType::kStub:
                    entry.node_type = "stub";
                    break;
            }
            entry.srtt_us = peer.srtt_us;
            entry.metric = peer.metric;
            entry.node_metric = peer.node_metric;
            entry.connect_time_us = peer.connect_time_us;
            entry.subscribe_tracks = peer.subscribe_tracks;
            entry.publishes = peer.publishes;
            entry.active_streams = peer.active_streams;
            result.peers.push_back(std::move(entry));
        }
        return result;
    }

    moq::fabric::PeerAdminResult ClientManager::AdminAddPeer(const std::string& host,
                                                              std::uint16_t port,
                                                              std::optional<std::uint64_t> metric)
    {
        return peer_manager_.AddPeer(host, port, metric);
    }

    moq::fabric::PeerAdminResult ClientManager::AdminRemovePeer(const std::string& host, std::uint16_t port)
    {
        return peer_manager_.RemovePeer(host, port);
    }

    moq::fabric::PeerAdminResult ClientManager::AdminRestartPeer(const std::string& host, std::uint16_t port)
    {
        return peer_manager_.RestartPeer(host, port);
    }

    moq::fabric::PeerAdminResult ClientManager::AdminSetPeerMetric(const std::string& host,
                                                                    std::uint16_t port,
                                                                    std::uint64_t metric)
    {
        return peer_manager_.SetPeerMetric(host, port, metric);
    }

    bool ClientManager::DispatchAdminObject(const quicr::FullTrackName& track, quicr::BytesSpan data)
    {
        return admin_service_.Consume(track, data);
    }

    quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> ClientManager::PublishReceivedInternal(
      const std::shared_ptr<quicr::Session>& session,
      uint64_t request_id,
      const quicr::PublishAttributes& publish_attributes,
      bool is_from_peer)
    {
        std::unique_lock lock(state_.state_mutex);
        const auto connection_handle = ConnectionHandle(session);

        /*
         * Peer-originated publishes and relay-local publishes (e.g. the metrics track) both use the
         * connection_handle=0/request_id=0 sentinel because there is no real connection to resolve the
         * publish response against. Track alias assignment and ResolvePublish()/ClientAnnounce() must be
         * bypassed for both, independent of whether the publish is actually from-peer.
         */
        const bool bypass_resolve = !connection_handle && !request_id;

        auto th = quicr::TrackHash(publish_attributes.track_full_name);
        RememberFabricTrack(publish_attributes.track_full_name);

        SPDLOG_LOGGER_INFO(
          LOGGER,
          "Received publish from connection handle: {} using track alias: {} request_id: {} tfn: {} ({})",
          connection_handle,
          th.track_fullname_hash,
          request_id,
          publish_attributes.track_full_name.NamespaceStr(),
          publish_attributes.track_full_name.NameStr());

        // Start a downstream publication for each matching SUBSCRIBE_TRACKS interest.
        for (auto& [tn, conns] : state_.subscribe_tracks) {
            const auto prefix_match = tn.IsPrefixOf(publish_attributes.track_full_name.name_space);

            if (prefix_match == std::partial_ordering::less || prefix_match == std::partial_ordering::equivalent) {

                SPDLOG_LOGGER_DEBUG(LOGGER,
                                    "Publish matches subscribe namespace track alias: {} request_id: {} tfn: {} ({})",
                                    th.track_fullname_hash,
                                    request_id,
                                    publish_attributes.track_full_name.NamespaceStr(),
                                    publish_attributes.track_full_name.NameStr());

                for (auto& [_, pub_ns_h] : conns) {
                    if (!config_.allow_self && pub_ns_h->GetConnectionId() == connection_handle) {
                        // Initially do not mirror
                        continue;
                    }

                    // The relay's own admin interest has no session. It consumes the object later.
                    if (!pub_ns_h->ForwardsPublishedTracks()) {
                        continue;
                    }

                    const auto handler = PublishTrackHandler::Create(
                      publish_attributes.track_full_name,
                      quicr::TrackMode::kStream,
                      publish_attributes.publisher_priority,
                      publish_attributes.publisher_priority,
                      publish_attributes.delivery_timeout.value_or(config_.object_ttl_),
                      publish_attributes.largest_object.value_or(quicr::messages::Location{ 0, 0 }),
                      *this,
                      pub_ns_h->GetConnectionId());
                    if (!handler->GetTrackAlias().has_value()) {
                        handler->SetTrackAlias(th.track_fullname_hash);
                    }

                    pub_ns_h->PublishTrack(handler);
                }
            }
        }

        // passively create the subscribe handler towards the publisher
        auto sub_track_handler = std::make_shared<SubscribeTrackHandler>(publish_attributes.track_full_name,
                                                                         0,
                                                                         quicr::messages::GroupOrder::kAscending,
                                                                         *this,
                                                                         connection_handle,
                                                                         config_.tick_service_,
                                                                         true);
        sub_track_handler->SetSubscriberPriority(publish_attributes.publisher_priority);

        if (bypass_resolve) {
            // Accepting the publish normally binds the handler to its connection, which is what assigns the
            // track alias. There is no connection here, so set it explicitly.
            sub_track_handler->SetTrackAlias(publish_attributes.track_alias);
        }

        if (is_from_peer) {
            sub_track_handler->SetFromPeer();
        }

        if (session) {
            sub_track_handler->SetDeliveryTimeout(std::chrono::milliseconds(config_.object_ttl_));
            session->BindSubscriberTrack({ connection_handle, request_id }, publish_attributes, sub_track_handler);
        }

        state_.pub_subscribes[{ th.track_fullname_hash, connection_handle }] = sub_track_handler;

        if (!bypass_resolve) {
            state_.pub_subscribes_by_req_id[{ request_id, connection_handle }] = sub_track_handler;

            /*
             * Always send publish as an announcement to peer manager so new clients can trigger subscribe matching and
             * data forwarding path creation. This needs to be done last to all other client work.
             */
            lock.unlock();
            peer_manager_.Announce(ToPeeringTrack(publish_attributes.track_full_name),
                                   moq::fabric::Announcement::kTrack,
                                   moq::fabric::Encoding::kMoqt18);
            lock.lock();
        }

        // Check if there are any subscribers
        bool has_peer_subs{ peer_manager_.HasSubscribers(kFabricScope,
                                                         FabricTrackHash(publish_attributes.track_full_name)) };
        bool has_subs{ has_peer_subs };

        if (has_peer_subs) {
            sub_track_handler->AddSubscriber(
              0,
              0,
              sub_track_handler->GetSubscriberPriority(),
              std::chrono::milliseconds(publish_attributes.delivery_timeout.value_or(config_.object_ttl_)),
              publish_attributes.largest_object.value_or(quicr::messages::Location{ 0, 0 }),
              std::nullopt);
        }

        for (auto it = state_.subscribes.lower_bound({ th.track_fullname_hash, 0 }); it != state_.subscribes.end();
             ++it) {
            if (it->first.first == th.track_fullname_hash) {
                has_subs = true;
                sub_track_handler->AddSubscriber(it->first.second,
                                                 it->second.request_id,
                                                 it->second.priority,
                                                 std::chrono::milliseconds(it->second.object_ttl),
                                                 it->second.start_location,
                                                 it->second.end_group);
            }
        }

        quicr::TrackNamespace sub_ns;
        for (const auto& [ns_prefix, conns] : state_.subscribe_tracks) {
            // A subscribe-tracks prefix matches only when it is a prefix of the published namespace.
            const auto prefix_match = ns_prefix.IsPrefixOf(publish_attributes.track_full_name.name_space);
            if ((prefix_match != std::partial_ordering::less && prefix_match != std::partial_ordering::equivalent) ||
                conns.empty()) {
                continue;
            }

            if (sub_ns.empty()) {
                sub_ns = ns_prefix;
            }

            bool forwards = false;
            for (const auto& [_, ns_handler] : conns) {
                if (!ns_handler->ForwardsPublishedTracks()) {
                    continue;
                }
                forwards = true;
                sub_track_handler->AddSubscribeTracksFanout(ns_handler);
            }
            if (forwards) {
                has_subs = true;
            }
        }

        // The relay itself is the subscriber for its admin prefix, so the publisher must forward.
        if (admin_service_.InterestedIn(publish_attributes.track_full_name)) {
            has_subs = true;
        }

        auto ns_th = quicr::TrackHash({ sub_ns, {} });
        auto rank_it = track_rankings_.find(ns_th.track_namespace_hash);
        if (rank_it != track_rankings_.end()) {
            sub_track_handler->SetTrackRanking(rank_it->second);
        }

        /*
         * Accept the publish, but only ask the publisher to forward data if the relay has somewhere to send it.
         * The session is already bound, so Pause() would emit REQUEST_UPDATE before this response. A client
         * such as QuicR handles that update on its packet thread, and its next stream create then fails.
         * The publish response carries forward off, which is the pause. The handler is marked paused so
         * that gaining a subscriber resumes forwarding.
         */
        std::optional<bool> forward = std::nullopt;
        if (!has_subs) {
            if (const auto warning = admin_service_.ForeignRequestWarning(publish_attributes.track_full_name)) {
                SPDLOG_LOGGER_WARN(LOGGER, "{}", *warning);
            }
            SPDLOG_LOGGER_INFO(LOGGER,
                               "No subscribers, pause publish connection handle: {0} using track alias: {1}",
                               connection_handle,
                               th.track_fullname_hash);

            // Announce can attach the peering subscriber before this check. That subscriber
            // is not a local one, and its new-group update would tell the publisher to forward.
            sub_track_handler->RemoveSubscriber(0);

            if (bypass_resolve && session) {
                sub_track_handler->Pause();
            } else {
                // A real publish answers with forward off. A relay-local publish has no session, so
                // Pause() cannot send REQUEST_UPDATE and only the local paused state is recorded.
                if (!bypass_resolve) {
                    forward = false;
                }
                sub_track_handler->MarkPaused();
            }
        }

        state_.conn_state_metrics[connection_handle].published_tracks++;

        NotifySubscribeNamespaces(publish_attributes.track_full_name.name_space, connection_handle, false);

        return quicr::PublishResponse{ { .subscriber_priority = std::nullopt,
                                         .group_order = std::nullopt,
                                         .filter = {},
                                         .forward = forward,
                                         .subgroup_delivery_timeout = std::nullopt,
                                         .object_delivery_timeout = std::nullopt,
                                         .new_group_request_id = std::nullopt } };
    }

    quicr::Reply<std::vector<quicr::TrackNamespace>, quicr::RequestErrorCode> ClientManager::SubscribeNamespaceReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::TrackNamespace& prefix_namespace,
      [[maybe_unused]] const quicr::SubscribeNamespaceAttributes& attributes)
    {
        std::lock_guard state_lock(state_.state_mutex);
        const auto connection_handle = ConnectionHandle(session);
        auto th = quicr::TrackHash({ prefix_namespace, {} });

        auto [ns_it, _] = state_.subscribe_namespaces.try_emplace(prefix_namespace);
        const auto inserted = ns_it->second.insert(connection_handle).second;

        if (inserted) {
            SPDLOG_INFO(
              "Subscribe namespace received connection handle: {} for namespace_hash: {} prefix: {}, adding to state",
              connection_handle,
              th.track_namespace_hash,
              prefix_namespace.Str());
        } else {
            SPDLOG_INFO("Duplicate subscribe namespace connection handle: {} for namespace_hash: {} prefix: {}",
                        connection_handle,
                        th.track_namespace_hash,
                        prefix_namespace.Str());
            return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(
              quicr::RequestErrorCode::kDuplicateSubscription, "Duplicate subscribe namespace");
        }

        std::vector<quicr::TrackNamespace> matched_ns;

        // TODO: Fix O(prefix namespaces) matching
        for (const auto& [key, _] : state_.pub_namespace_active) {
            if (!config_.allow_self && key.second == connection_handle) {
                continue;
            }

            // Add matching announced namespaces to vector without duplicates
            const auto prefix_match = prefix_namespace.IsPrefixOf(key.first);
            if ((prefix_match == std::partial_ordering::less || prefix_match == std::partial_ordering::equivalent) &&
                (matched_ns.empty() || matched_ns.back() != key.first)) {
                matched_ns.push_back(key.first);
                notified_namespaces_.emplace(key.first, connection_handle);
            }
        }

        // TODO: Need to change this to use what peering is using to prefix match instead of O(n) over all publish
        //  subscribes
        for (const auto& [ta_conn, handler] : state_.pub_subscribes) {
            if (!handler || (!config_.allow_self && ta_conn.second == connection_handle)) {
                continue;
            }

            const auto& track_full_name = handler->GetFullTrackName();
            const auto prefix_match = prefix_namespace.IsPrefixOf(track_full_name.name_space);
            if (prefix_match == std::partial_ordering::less || prefix_match == std::partial_ordering::equivalent) {
                std::optional<quicr::messages::Location> largest_location = GetLargestAvailable(track_full_name);

                /*
                 * PublishTrack within the namespace handler determines if the track should be published or not
                 * based on filters
                 */
                const auto pub_handler = PublishTrackHandler::Create(
                  track_full_name,
                  quicr::TrackMode::kStream,
                  handler->GetSubscriberPriority(),
                  handler->GetSubscriberPriority(),
                  handler->GetDeliveryTimeout().value_or(std::chrono::milliseconds(kDefaultObjectTtl)).count(),
                  largest_location.value_or(quicr::messages::Location{ 0, 0 }),
                  *this,
                  connection_handle);

                if (!pub_handler->GetTrackAlias().has_value()) {
                    auto pub_th = quicr::TrackHash(track_full_name);
                    pub_handler->SetTrackAlias(pub_th.track_fullname_hash);
                }

                if (notified_namespaces_.emplace(track_full_name.name_space, connection_handle).second) {
                    matched_ns.push_back(track_full_name.name_space);
                }

                SPDLOG_LOGGER_DEBUG(
                  LOGGER,
                  "Matched PUBLISH track for SUBSCRIBE_NAMESPACE: conn: {} track_alias: {} track_hash: {}",
                  connection_handle,
                  ta_conn.first,
                  quicr::TrackHash(track_full_name).track_fullname_hash);
            }
        }

        return matched_ns;
    }

    quicr::Reply<void, quicr::RequestErrorCode> ClientManager::SubscribeTracksReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::TrackNamespace& prefix_namespace,
      const quicr::SubscribeNamespaceAttributes& attributes)
    {
        std::lock_guard state_lock(state_.state_mutex);
        const auto connection_handle = ConnectionHandle(session);
        auto th = quicr::TrackHash({ prefix_namespace, {} });

        auto [it, is_new] = state_.subscribe_tracks.try_emplace(prefix_namespace);

        auto handler =
          std::make_shared<SubscribeTracksFanout>(prefix_namespace, GetTickService(), connection_handle, session);
        const auto [pub_it, inserted] = it->second.emplace(connection_handle, handler);
        if (!inserted) {
            return {};
        }

        if (is_new) {
            SPDLOG_INFO(
              "Subscribe tracks received connection handle: {} for namespace_hash: {} prefix: {}, adding to state",
              connection_handle,
              th.track_namespace_hash,
              prefix_namespace.Str());
        }

        auto [ranks_it, __] = track_rankings_.try_emplace(th.track_namespace_hash, std::make_shared<TrackRanking>());

        if (const auto* tf = std::get_if<quicr::messages::TrackFilter>(&attributes.filter)) {
            if (ranks_it->second->GetInactiveAge() < tf->timeout) {
                ranks_it->second->SetInactiveAge(tf->timeout);
            }

            SPDLOG_INFO("Subscribe tracks track filter: property_type={} max_tracks={} timeout={}ms",
                        tf->property_type,
                        tf->max_tracks_selected,
                        tf->timeout);
            handler->SetMaxSelected(tf->max_tracks_selected);
            handler->SetInactiveAge(tf->timeout);
            handler->SetPropertyType(tf->property_type);
        } else {
            SPDLOG_INFO("Subscribe tracks has no track filter, using defaults");
        }

        ranks_it->second->AddNamespaceHandler(handler);

        // TODO: Need to change this to use what peering is using to prefix match instead of O(n) over all publish
        //  subscribes
        for (const auto& [ta_conn, handler] : state_.pub_subscribes) {
            if (!handler || (!config_.allow_self && ta_conn.second == connection_handle)) {
                continue;
            }

            const auto& track_full_name = handler->GetFullTrackName();
            const auto prefix_match = prefix_namespace.IsPrefixOf(track_full_name.name_space);
            if (prefix_match == std::partial_ordering::less || prefix_match == std::partial_ordering::equivalent) {
                std::optional<quicr::messages::Location> largest_location = GetLargestAvailable(track_full_name);

                const auto pub_handler = PublishTrackHandler::Create(
                  track_full_name,
                  quicr::TrackMode::kStream,
                  handler->GetSubscriberPriority(),
                  handler->GetSubscriberPriority(),
                  handler->GetDeliveryTimeout().value_or(std::chrono::milliseconds(kDefaultObjectTtl)).count(),
                  largest_location.value_or(quicr::messages::Location{ 0, 0 }),
                  *this,
                  connection_handle);

                if (!pub_handler->GetTrackAlias().has_value()) {
                    auto pub_th = quicr::TrackHash(track_full_name);
                    pub_handler->SetTrackAlias(pub_th.track_fullname_hash);
                }

                handler->AddSubscribeTracksFanout(pub_it->second);
                handler->SetTrackRanking(ranks_it->second);
                pub_it->second->PublishTrack(pub_handler);

                SPDLOG_LOGGER_DEBUG(
                  LOGGER,
                  "Matched PUBLISH track for SUBSCRIBE_TRACKS: conn: {} track_alias: {} track_hash: {}",
                  connection_handle,
                  ta_conn.first,
                  quicr::TrackHash(track_full_name).track_fullname_hash);
            }
        }

        return {};
    }

    void ClientManager::UnsubscribeNamespaceReceived(const std::shared_ptr<quicr::Session>& session,
                                                     const quicr::TrackNamespace& prefix_namespace)
    {
        ReleaseSubscribeTracks(ConnectionHandle(session), prefix_namespace);
    }

    void ClientManager::ReleaseSubscribeTracks(std::uint64_t connection_handle,
                                               const quicr::TrackNamespace& prefix_namespace)
    {
        std::lock_guard state_lock(state_.state_mutex);
        DropSubscribeNamespace(connection_handle, prefix_namespace);

        auto it = state_.subscribe_tracks.find(prefix_namespace);
        if (it == state_.subscribe_tracks.end()) {
            return;
        }

        auto th = quicr::TrackHash({ prefix_namespace, {} });
        SPDLOG_INFO("Unsubscribe namspace received connection handle: {} for namespace_hash: {}, removing",
                    connection_handle,
                    th.track_namespace_hash);

        // Find the downstream fan-out for this connection.
        auto pub_it = it->second.find(connection_handle);
        if (pub_it == it->second.end()) {
            if (it->second.empty()) {
                state_.subscribe_tracks.erase(it);
            }
            return;
        }

        // Detach the fan-out from upstream publications.
        for (const auto& [ta_conn, handler] : state_.pub_subscribes) {
            if (!handler || (!config_.allow_self && ta_conn.second == connection_handle)) {
                continue;
            }

            const auto& track_full_name = handler->GetFullTrackName();
            const bool ns_matched = prefix_namespace.HasSamePrefix(track_full_name.name_space);
            if (ns_matched) {
                handler->RemoveSubscribeTracksFanout(pub_it->second);
                track_rankings_[th.track_namespace_hash]->RemoveNamespaceHandler(pub_it->second);

                RemoveOrPausePublisherSubscribe(ta_conn.first);
            }
        }

        pub_it->second->UnpublishTracks();
        it->second.erase(pub_it);

        if (it->second.empty()) {
            state_.subscribe_tracks.erase(it);
            track_rankings_.erase(th.track_namespace_hash);
        }
    }

    quicr::Expected<void, quicr::Error<quicr::ErrorCode>> ClientManager::SetupReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::SetupAttributes& setup_attributes)
    {
        const auto connection_handle = ConnectionHandle(session);
        metrics_publisher_.SetConnectionEndpointId(connection_handle, setup_attributes.endpoint_id);

        SPDLOG_LOGGER_INFO(LOGGER, "Setup received from endpoint_id: {0}", setup_attributes.endpoint_id);

        return {};
    }

    void ClientManager::PublishDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                            const quicr::RequestInfo& request)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto request_id = request.request_id;
        SPDLOG_LOGGER_INFO(
          LOGGER, "Publish Done connection handle: {0} request_id: {1}", connection_handle, request_id);

        std::shared_ptr<SubscribeTrackHandler> publisher_handler;
        {
            std::lock_guard lookup(state_.state_mutex);
            const auto s_it = state_.pub_subscribes_by_req_id.find({ request_id, connection_handle });
            if (s_it == state_.pub_subscribes_by_req_id.end()) {
                SPDLOG_LOGGER_WARN(LOGGER,
                                   "Unable to find subscribe by request id for connection handle: {0} request_id: {1}",
                                   connection_handle,
                                   request_id);
                return;
            }
            publisher_handler = s_it->second;
        }

        // Subscribers are ended once the streams counted in PUBLISH_DONE have been forwarded.
        publisher_handler->WhenStreamsEnded(
          std::chrono::milliseconds(kPublishDoneStreamsMaxWaitMs),
          [weak_self = weak_from_this(), connection_handle, request_id, publisher_handler] {
              if (const auto self = weak_self.lock()) {
                  self->FinishPublishDone(connection_handle, request_id, publisher_handler);
              }
          });
    }

    void ClientManager::FinishPublishDone(std::uint64_t connection_handle,
                                          std::uint64_t request_id,
                                          const std::shared_ptr<SubscribeTrackHandler>& publisher_handler)
    {
        const auto finished_track = publisher_handler->GetFullTrackName();
        if (admin_service_.InterestedIn(finished_track)) {
            admin_service_.ReleaseRequest(finished_track);
        }

        if (connection_handle)
            peer_manager_.Withdraw(ToPeeringTrack(publisher_handler->GetFullTrackName()),
                                   moq::fabric::Announcement::kTrack);

        std::unique_lock lock(state_.state_mutex);

        auto th = quicr::TrackHash(publisher_handler->GetFullTrackName());

        state_.pub_subscribes.erase({ th.track_fullname_hash, connection_handle });

        bool have_publishers{ false };
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {

            if (it->first.first != th.track_fullname_hash) {
                break;
            }

            have_publishers = true;
            break;
        }

        auto& metrics_pub_tarcks = state_.conn_state_metrics[connection_handle].published_tracks;
        if (metrics_pub_tarcks > 0) {
            metrics_pub_tarcks--;
        }

        std::vector<std::pair<std::uint64_t, std::uint64_t>> unsub_list;

        if (!have_publishers) {

            // TODO: check if subscribe requests detatch or not

            if (!config_.detached_subs) {
                // Find subscribers that match this publisher and unsubscribe
                for (auto it = state_.subscribes.lower_bound({ th.track_fullname_hash, 0 });
                     it != state_.subscribes.end();
                     ++it) {
                    if (it->first.first != th.track_fullname_hash) {
                        break;
                    }

                    SPDLOG_LOGGER_INFO(LOGGER,
                                       "No publishers left, unsubscribe conn_id: {} track_alias: {} request_id: {}",
                                       it->first.second,
                                       it->second.track_alias,
                                       it->second.request_id);

                    unsub_list.emplace_back(it->first.second, it->second.request_id);
                }

                lock.unlock();
                publisher_handler->EndSubscribers();
                for (auto& [c_handle, req_id] : unsub_list) {
                    if (auto sub_session = GetSession(c_handle)) {
                        UnsubscribeReceived(sub_session, { c_handle, req_id });
                    }
                }

                lock.lock();
            }
        }

        const auto published_namespace = publisher_handler->GetFullTrackName().name_space;
        const auto pub_ta = publisher_handler->GetTrackAlias().value_or(0);

        // End the downstream publications for this track.
        for (auto& [tn, conns] : state_.subscribe_tracks) {
            const auto prefix_match = tn.IsPrefixOf(published_namespace);

            if (prefix_match == std::partial_ordering::less || prefix_match == std::partial_ordering::equivalent) {
                for (auto& [_, pub_ns_h] : conns) {
                    if (!config_.allow_self && pub_ns_h->GetConnectionId() == connection_handle) {
                        // Initially do not mirror
                        continue;
                    }

                    pub_ns_h->UnpublishTrack(pub_ta);
                }
            }
        }

        // Peered tracks are not indexed by request id, and { 0, 0 } can belong to a relay-local publish.
        if (connection_handle != 0) {
            state_.pub_subscribes_by_req_id.erase({ request_id, connection_handle });
        }
        lock.unlock();

        if (!have_publishers) {
            publisher_handler->RemoveFromTrackRanking();
        }

        if (!NamespaceStillPublished(published_namespace)) {
            NotifySubscribeNamespaces(published_namespace, connection_handle, true);
        }
    }

    void ClientManager::UnsubscribeReceived(const std::shared_ptr<quicr::Session>& session,
                                            const quicr::RequestInfo& request)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto request_id = request.request_id;
        SPDLOG_LOGGER_INFO(LOGGER, "Unsubscribe connection handle: {0} request_id: {1}", connection_handle, request_id);

        const auto ta_it = state_.subscribe_alias_req_id.find({ connection_handle, request_id });
        if (ta_it == state_.subscribe_alias_req_id.end()) {
            SPDLOG_WARN(
              "Unable to find track alias for connection handle: {0} request_id: {1}", connection_handle, request_id);
            return;
        }

        std::lock_guard _(state_.state_mutex);

        auto track_alias = ta_it->second;

        const auto sub_it = state_.subscribes.find({ track_alias, connection_handle });
        if (sub_it == state_.subscribes.end()) {
            SPDLOG_LOGGER_DEBUG(LOGGER,
                                "Unsubscribe unable to find track handler for connection handle: {0} request_id: {1}",
                                connection_handle,
                                request_id);
            return;
        }

        auto& metric_sub_count = state_.conn_state_metrics[connection_handle].subscribed_tracks;
        if (metric_sub_count > 0) {
            --metric_sub_count;
        }

        state_.subscribe_alias_req_id.erase(ta_it);

        auto ftn = sub_it->second.track_full_name;
        auto th = quicr::TrackHash(sub_it->second.track_full_name);

        // Remove subscribe from publisher subscribe handler
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            const auto& [key, sub_to_pub_handler] = *it;
            const auto& [track_alias, pub_conn_handle] = key;

            if (track_alias != th.track_fullname_hash)
                break;

            sub_to_pub_handler->RemoveSubscriber(connection_handle);
        }

        auto& sub_active_list =
          state_.subscribe_active_[{ sub_it->second.track_full_name.name_space, th.track_name_hash }];
        sub_active_list.erase(State::SubscribeInfo{ connection_handle, request_id, th.track_fullname_hash });

        if (sub_active_list.empty()) {
            state_.subscribe_active_.erase({ sub_it->second.track_full_name.name_space, th.track_name_hash });
        }

        state_.subscribes.erase(sub_it);

        RemoveOrPausePublisherSubscribe(th.track_fullname_hash);
    }

    void ClientManager::RemoveOrPausePublisherSubscribe(std::uint64_t track_fullname_hash)
    {
        // Local maps use the libquicr hash. The fabric forwarding table uses its own hash.
        std::uint64_t fabric_hash = FabricHashForQuicr(track_fullname_hash);
        for (auto it = state_.pub_subscribes.lower_bound({ track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            if (it->first.first != track_fullname_hash) {
                break;
            }
            fabric_hash = FabricTrackHash(it->second->GetFullTrackName());
            break;
        }

        // A forwarding entry means some peer should still receive objects. That must keep the
        // publisher going. It must not keep this relay's own upstream subscribe after every local
        // client has gone, or the publisher relay still has a peer to send to.
        const bool peers_want_data = peer_manager_.HasSubscribers(kFabricScope, fabric_hash);
        if (!peers_want_data) {
            PeerUnsubscribeTrack(track_fullname_hash);
        }

        bool has_local_subs{ false };

        std::vector<std::pair<std::uint64_t, std::uint64_t>> remove_sub_pub;
        for (auto it = state_.pub_subscribes.lower_bound({ track_fullname_hash, 0 }); it != state_.pub_subscribes.end();
             ++it) {
            const auto& [key, sub_to_pub_handler] = *it;

            if (key.first != track_fullname_hash)
                break;

            if (sub_to_pub_handler->HasLocalSubscribers()) {
                has_local_subs = true;
                continue;
            }

            if (peers_want_data) {
                continue;
            }

            if (sub_to_pub_handler->IsPublisherInitiated()) {
                SPDLOG_LOGGER_INFO(LOGGER,
                                   "No subscribers left, pause publisher conn_id: {0} track_alias: {1}",
                                   key.second,
                                   track_fullname_hash);

                sub_to_pub_handler->PausePublisher();
            } else {
                SPDLOG_LOGGER_INFO(LOGGER,
                                   "No subscribers left, unsubscribe publisher conn_id: {0} track_alias: {1}",
                                   key.second,
                                   track_fullname_hash);

                UnsubscribeTrack(key.second, sub_to_pub_handler);
                if (sub_to_pub_handler->AnnouncedToPeers()) {
                    peer_manager_.Withdraw(ToPeeringTrack(sub_to_pub_handler->GetFullTrackName()),
                                           moq::fabric::Announcement::kTrack);
                }
                remove_sub_pub.push_back(key);
            }
        }

        for (const auto& key : remove_sub_pub) {
            state_.pub_subscribes.erase(key);
        }

        if (!has_local_subs) {
            ForgetPeeringSubscribe(track_fullname_hash);
            peer_manager_.Unsubscribe(kFabricScope, fabric_hash);
        }
    }

    quicr::Reply<quicr::TrackStatusResponse, quicr::RequestErrorCode> ClientManager::TrackStatusReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::FullTrackName& track_full_name)
    {
        const auto connection_handle = ConnectionHandle(session);
        auto th = quicr::TrackHash(track_full_name);

        SPDLOG_LOGGER_INFO(LOGGER,
                           "Track status request connection handle: {} track alias: {}",
                           connection_handle,
                           th.track_fullname_hash);

        const auto largest = GetLargestAvailable(track_full_name);

        std::lock_guard state_lock(state_.state_mutex);
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {

            if (it->first.first != th.track_fullname_hash) {
                break;
            }

            if (it->first.second != connection_handle) {
                quicr::TrackStatusResponse response;
                response.largest_location = largest;
                return response;
            }
        }

        return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kDoesNotExist,
                                                                        "Track does not exist");
    }

    quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode> ClientManager::SubscribeReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::RequestInfo& request,
      const quicr::FullTrackName& track_full_name,
      const quicr::SubscribeAttributes& attrs)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto request_id = request.request_id;
        auto th = quicr::TrackHash(track_full_name);
        std::lock_guard state_lock(state_.state_mutex);

        auto it = state_.subscribes.find({ th.track_fullname_hash, connection_handle });
        if (it != state_.subscribes.end()) {
            SPDLOG_LOGGER_INFO(
              LOGGER,
              "Duplicate subscribe connection handle: {0} request_id: {1} track alias: {2} priority: {3}",
              connection_handle,
              request_id,
              th.track_fullname_hash,
              attrs.priority);

            return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(
              quicr::RequestErrorCode::kDuplicateSubscription, "Duplicate subscribe");
        }

        SPDLOG_LOGGER_INFO(LOGGER,
                           "New subscribe connection handle: {} request_id: {} track alias: {} priority: {} delivery "
                           "timeout: {}ms tfn: {} ({})",
                           connection_handle,
                           request_id,
                           th.track_fullname_hash,
                           attrs.priority,
                           attrs.delivery_timeout.count(),
                           track_full_name.NamespaceStr(),
                           track_full_name.NameStr());

        auto largest = GetLargestAvailable(track_full_name);

        /*
         * libquicr sends the SUBSCRIBE_OK once this returns, so the subscriber cannot be forwarded anything
         * before it is acknowledged: the work below only arranges for forwarding, and the objects themselves
         * are not available until the publisher sends them.
         */
        ProcessSubscribe(connection_handle, request_id, th, track_full_name, attrs, largest);

        quicr::SubscribeResponse response;
        response.largest_location = largest;
        response.is_publisher_initiated = attrs.is_publisher_initiated;
        // Zero means the subscription does not expire.
        response.expires = std::chrono::milliseconds(0);
        response.track_properties.Add(quicr::messages::ExtensionType::kDefaultPublisherPriority, 1);
        response.track_properties.Add(quicr::messages::ExtensionType::kDynamicGroups, true);
        return response;
    }

    std::optional<quicr::messages::Location> ClientManager::GetLargestAvailable(const quicr::FullTrackName& track_name)
    {
        // Get the largest object from the cache.
        std::optional<uint64_t> largest_group_id = std::nullopt;
        std::optional<uint64_t> largest_object_id = std::nullopt;

        const auto& th = quicr::TrackHash(track_name);
        std::lock_guard cache_lock(cache_mutex_);
        const auto cache_entry_it = cache_.find(th.track_fullname_hash);
        if (cache_entry_it != cache_.end()) {
            auto& [_, cache] = *cache_entry_it;
            if (const auto& latest_group = cache.Last(); latest_group && !latest_group->empty()) {
                const auto& latest_object = *std::prev(latest_group->end());
                largest_group_id = latest_object.headers.group_id;
                largest_object_id = latest_object.headers.object_id;
            }
        }
        if (!largest_group_id.has_value() || !largest_object_id.has_value()) {
            return std::nullopt;
        }
        return quicr::messages::Location{ .group = largest_group_id.value(), .object = largest_object_id.value() };
    }

    std::vector<std::set<CacheObject>> ClientManager::CachedGroups(std::uint64_t track_fullname_hash,
                                                                   std::uint64_t start_group,
                                                                   std::uint64_t end_group)
    {
        // Copy the groups while the cache lock is held. Senders publish from that copy, so they do not
        // read sets that object insertion is still mutating.
        std::vector<std::set<CacheObject>> groups;
        std::lock_guard cache_lock(cache_mutex_);
        const auto cache_entry_it = cache_.find(track_fullname_hash);
        if (cache_entry_it != cache_.end()) {
            for (const auto& group : cache_entry_it->second.Get(start_group, end_group)) {
                if (group) {
                    groups.push_back(*group);
                }
            }
        }
        return groups;
    }

    bool ClientManager::ForEachFetchObject(const std::vector<std::set<CacheObject>>& groups,
                                           const quicr::messages::Location& start,
                                           const quicr::messages::FetchEndLocation& end,
                                           quicr::messages::GroupOrder group_order,
                                           const std::function<bool(const CacheObject&)>& publish)
    {
        const auto publish_group = [&](const std::set<CacheObject>& group) {
            for (const auto& object : group) {
                // Stream end markers have no FETCH encoding and are left out of the response
                const auto status = object.headers.status;
                if ((status == quicr::ObjectStatus::kEndOfGroup || status == quicr::ObjectStatus::kEndOfSubGroup ||
                     status == quicr::ObjectStatus::kEndOfTrack) &&
                    object.headers.track_mode != quicr::TrackMode::kDatagram) {
                    continue;
                }

                // Start at start object id
                if (start.group == object.headers.group_id && start.object > object.headers.object_id) {
                    continue;
                }

                // Skip past end object, unless end object is zero
                if (end.object.has_value() && object.headers.group_id == end.group &&
                    object.headers.object_id > *end.object) {
                    continue;
                }

                if (!publish(object)) {
                    return false;
                }
            }
            return true;
        };

        // Fetch objects are delta encoded against the previously sent object, so groups have to be
        // sent in the requested group order. Object IDs remain ascending within a group.
        if (group_order == quicr::messages::GroupOrder::kDescending) {
            for (auto entry_it = groups.rbegin(); entry_it != groups.rend(); ++entry_it) {
                if (!publish_group(*entry_it)) {
                    return false;
                }
            }
        } else {
            for (const auto& entry : groups) {
                if (!publish_group(entry)) {
                    return false;
                }
            }
        }
        return true;
    }

    std::uint64_t ClientManager::LocalPublisherConnection(const quicr::FullTrackName& track_full_name)
    {
        const auto track_fullname_hash = quicr::TrackHash(track_full_name).track_fullname_hash;

        // Connection 0 holds the handler that receives the track from peering.
        std::lock_guard _(state_.state_mutex);
        for (auto it = state_.pub_subscribes.lower_bound({ track_fullname_hash, 0 });
             it != state_.pub_subscribes.end() && it->first.first == track_fullname_hash;
             ++it) {
            if (it->first.second != 0) {
                return it->first.second; // TODO: Support multiple publishers
            }
        }

        // Nothing is subscribed to the track yet, so ask a publisher that announced its namespace.
        for (const auto& [key, _] : state_.pub_namespace_active) {
            if (key.second != 0 && key.first.HasSamePrefix(track_full_name.name_space)) {
                return key.second;
            }
        }
        return 0;
    }

    ClientManager::FetchReply ClientManager::FetchReceived(std::uint64_t connection_handle,
                                                           uint64_t request_id,
                                                           const quicr::FullTrackName& track_full_name,
                                                           uint8_t priority,
                                                           std::optional<quicr::messages::GroupOrder> group_order,
                                                           quicr::messages::Location start,
                                                           quicr::messages::FetchEndLocation end)
    {
        using Reply = FetchReply;
        using Failure = quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>;

        const auto th = quicr::TrackHash(track_full_name);
        const auto resolved_group_order = group_order.value_or(quicr::messages::GroupOrder::kAscending);

        const auto largest_location = GetLargestAvailable(track_full_name);
        auto cache_entries = CachedGroups(th.track_fullname_hash, start.group, end.group);

        // Why the cache cannot answer the fetch, which is the error reported if the publisher cannot either
        std::optional<quicr::FetchErrorCode> cache_miss = std::nullopt;
        if (!largest_location.has_value()) {
            // TODO: This changes to send an empty object instead of REQUEST_ERROR
            cache_miss = quicr::FetchErrorCode::kNoObjects;
        } else if (start.group > end.group || largest_location->group < start.group) {
            cache_miss = quicr::FetchErrorCode::kInvalidRange;
        } else if (cache_entries.empty()) {
            cache_miss = quicr::FetchErrorCode::kNoObjects;
        }

        SPDLOG_LOGGER_DEBUG(LOGGER,
                            "Fetch received conn_id: {} request_id: {} range start group: {} start object: {} end "
                            "group: {} end object: {} largest_location: {}",
                            connection_handle,
                            request_id,
                            start.group,
                            start.object,
                            end.group,
                            end.object.value_or(0),
                            largest_location.has_value() ? largest_location.value().group : 0);

        // TODO: Adjust the TTL to allow more time for transmission
        auto pub_fetch_h =
          quicr::PublishFetchHandler::Create(track_full_name, priority, resolved_group_order, config_.object_ttl_);
        BindFetchTrack(connection_handle, request_id, pub_fetch_h);

        stop_fetch_.try_emplace({ connection_handle, request_id }, false);

        if (cache_miss.has_value()) {
            /*
             * Nothing usable is cached, so the publisher is asked for the range instead. Whether the fetch can
             * be answered at all is only known once the publisher responds, so the reply is deferred. The
             * deferred action runs on the transport thread that delivers the publisher's response, so the
             * wait for it happens on a thread of its own.
             */
            return Reply::Defer([=, this](Reply::CompletionType&& complete_reply) {
                std::thread([=, this, complete = std::move(complete_reply)]() mutable {
                    auto track_handler = FetchTrackHandler::Create(pub_fetch_h,
                                                                   track_full_name,
                                                                   priority,
                                                                   { .group = start.group, .object = start.object },
                                                                   { .group = end.group, .object = end.object },
                                                                   resolved_group_order);

                    const auto pub_connection_handle = LocalPublisherConnection(track_full_name);

                    if (pub_connection_handle == 0) {
                        if (FetchFromPeer(connection_handle,
                                          request_id,
                                          track_full_name,
                                          priority,
                                          resolved_group_order,
                                          start,
                                          end,
                                          pub_fetch_h,
                                          complete)) {
                            return;
                        }
                        UnbindFetchTrack(connection_handle, pub_fetch_h);
                        complete(Failure(*cache_miss, "Cannot process fetch"));
                        return;
                    }

                    SPDLOG_LOGGER_DEBUG(LOGGER,
                                        "Fetch received conn_id: {} request_id: {}, sending to publisher conn_id: {}",
                                        connection_handle,
                                        request_id,
                                        pub_connection_handle);
                    FetchTrack(pub_connection_handle, track_handler);

                    for (int to = 0; to < kFetchUpstreamMaxWaitMs; to += 5) {
                        if (track_handler->GetStatus() != quicr::FetchTrackHandler::Status::kPendingResponse &&
                            track_handler->GetStatus() != quicr::FetchTrackHandler::Status::kNotSubscribed) {
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }

                    /*
                     * The publisher keeps forwarding through pub_fetch_h after this reply is answered, so its
                     * teardown waits on the upstream fetch from a thread of its own.
                     */
                    std::thread([=, this] {
                        defer(UnbindFetchTrack(connection_handle, pub_fetch_h));

                        while (track_handler->GetStatus() == quicr::FetchTrackHandler::Status::kOk) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        }

                        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
                        CancelFetchTrack(pub_connection_handle, track_handler);
                    }).detach();

                    switch (track_handler->GetStatus()) {
                        case quicr::FetchTrackHandler::Status::kDoneByFin:
                            [[fallthrough]];
                        case quicr::FetchTrackHandler::Status::kOk:
                            break;

                        case quicr::FetchTrackHandler::Status::kError:
                            complete(Failure(quicr::FetchErrorCode::kNoObjects, "Cannot process fetch"));
                            return;

                        default:
                            complete(Failure(quicr::FetchErrorCode::kInternalError, "Cannot process fetch"));
                            return;
                    }

                    const auto upstream_largest = track_handler->GetLatestLocation();
                    if (!upstream_largest.has_value()) {
                        complete(Failure(quicr::FetchErrorCode::kNoObjects, "Cannot process fetch"));
                        return;
                    }

                    complete(quicr::FetchResponse{ .largest_location = upstream_largest,
                                                   .publisher_default_group_order = resolved_group_order,
                                                   .end_of_track = track_handler->IsEndOfTrack() });
                }).detach();
            });
        }

        SPDLOG_LOGGER_DEBUG(
          LOGGER, "Fetch received conn_id: {} request_id: {}, using cache", connection_handle, request_id);

        /*
         * The cached objects are sent from their own thread so that the reply below can be answered right away,
         * which is what sends the FETCH_OK. The objects go out on a stream of their own, so they are not
         * ordered against that FETCH_OK either way.
         */
        std::thread retrieve_cache_thread([=, cache_entries = std::move(cache_entries), this] {
            defer(UnbindFetchTrack(connection_handle, pub_fetch_h));

            ForEachFetchObject(cache_entries, start, end, resolved_group_order, [&](const CacheObject& object) {
                if (stop_fetch_[{ connection_handle, request_id }]) {
                    stop_fetch_.erase({ connection_handle, request_id });
                    return false;
                }

                SPDLOG_LOGGER_TRACE(
                  LOGGER, "Fetching group: {} object: {}", object.headers.group_id, object.headers.object_id);

                try {
                    pub_fetch_h->PublishObject(object.headers, object.data);
                } catch (const std::exception& e) {
                    SPDLOG_LOGGER_ERROR(LOGGER, "Caught exception sending fetch object: {}", e.what());
                }
                return true;
            });
        });

        retrieve_cache_thread.detach();

        return quicr::FetchResponse{ largest_location, resolved_group_order };
    }

    quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> ClientManager::StandaloneFetchReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::RequestInfo& request,
      const quicr::FullTrackName& track_full_name,
      const quicr::StandaloneFetchAttributes& attributes)
    {
        const auto connection_handle = ConnectionHandle(session);
        return FetchReceived(connection_handle,
                             request.request_id,
                             track_full_name,
                             attributes.priority,
                             attributes.group_order,
                             attributes.start_location,
                             attributes.end_location);
    }

    quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> ClientManager::JoiningFetchReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::RequestInfo& request,
      const quicr::FullTrackName& track_full_name,
      const quicr::JoiningFetchAttributes& attributes)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto largest_location = GetLargestAvailable(track_full_name);

        // No largest location is an error.
        if (!largest_location.has_value()) {
            return quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>(quicr::FetchErrorCode::kInvalidRange,
                                                                          "No objects available for joining fetch");
        }

        uint64_t joining_start = 0;
        if (attributes.relative) {
            if (largest_location->group > attributes.joining_start)
                joining_start = largest_location->group - attributes.joining_start;
        } else {
            joining_start = attributes.joining_start;
        }

        return FetchReceived(connection_handle,
                             request.request_id,
                             track_full_name,
                             attributes.priority,
                             attributes.group_order,
                             { joining_start, 0 },
                             { largest_location->group, std::nullopt });
    }

    void ClientManager::FetchCancelReceived(const std::shared_ptr<quicr::Session>& session,
                                            const quicr::RequestInfo& request)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto request_id = request.request_id;
        SPDLOG_INFO("Canceling fetch for connection_handle: {} request_id: {}", connection_handle, request_id);

        if (stop_fetch_.count({ connection_handle, request_id }) == 0)
            stop_fetch_[{ connection_handle, request_id }] = true;

        std::optional<std::pair<std::uint64_t, std::uint64_t>> peer_fetch;
        {
            std::lock_guard _(peer_fetches_mutex_);
            if (const auto it = peer_fetches_.find({ connection_handle, request_id }); it != peer_fetches_.end()) {
                peer_fetch = it->second;
            }
        }
        if (peer_fetch.has_value()) {
            peer_fetch_.CancelFetch(peer_fetch->first, peer_fetch->second);
        }
    }

    bool ClientManager::FetchFromPeer(std::uint64_t connection_handle,
                                      std::uint64_t request_id,
                                      const quicr::FullTrackName& track_full_name,
                                      std::uint8_t priority,
                                      quicr::messages::GroupOrder group_order,
                                      const quicr::messages::Location& start,
                                      const quicr::messages::FetchEndLocation& end,
                                      const std::shared_ptr<quicr::PublishFetchHandler>& pub_fetch_h,
                                      FetchReply::CompletionType& complete)
    {
        using Failure = quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>;

        const auto origins = peer_manager_.OriginNodes(ToPeeringTrack(track_full_name));
        if (origins.empty()) {
            return false;
        }

        const peering::FetchRequest request{ .track_full_name = track_full_name,
                                             .priority = priority,
                                             .group_order = group_order,
                                             .start = start,
                                             .end = end };

        // Shared by the callbacks of every attempt. Only the attempt that is accepted by the transport runs them.
        auto completion = std::make_shared<FetchReply::CompletionType>(std::move(complete));
        const std::pair key{ connection_handle, request_id };

        for (const auto origin : origins) {
            std::lock_guard _(peer_fetches_mutex_);

            auto peer_fetch_id = std::make_shared<std::uint64_t>(0);
            peering::FetchCallbacks callbacks{
                .on_response =
                  [completion, group_order](const peering::FetchResponse& response) {
                      if (const auto* accepted = std::get_if<peering::FetchAccepted>(&response)) {
                          (*completion)(quicr::FetchResponse{ .largest_location = accepted->largest_location,
                                                              .publisher_default_group_order = group_order,
                                                              .end_of_track = accepted->end_of_track });
                          return;
                      }

                      const auto& rejected = std::get<peering::FetchRejected>(response);
                      auto error_code = quicr::FetchErrorCode::kInternalError;
                      switch (rejected.error_code) {
                          case quicr::ErrorCode::kInvalidRange:
                              error_code = quicr::FetchErrorCode::kInvalidRange;
                              break;
                          case quicr::ErrorCode::kDoesNotExist:
                              error_code = quicr::FetchErrorCode::kNoObjects;
                              break;
                          default:
                              break;
                      }
                      (*completion)(Failure(error_code, rejected.reason));
                  },
                .on_object =
                  [pub_fetch_h](const quicr::ObjectHeaders& headers, quicr::BytesSpan payload) {
                      const auto status = pub_fetch_h->PublishObject(headers, payload);
                      return status != quicr::PublishTrackHandler::PublishObjectStatus::kFetchClosed &&
                             status != quicr::PublishTrackHandler::PublishObjectStatus::kInternalError;
                  },
                .on_done =
                  [this, key, origin, peer_fetch_id, pub_fetch_h, connection_handle](bool) {
                      {
                          std::lock_guard _(peer_fetches_mutex_);
                          const auto it = peer_fetches_.find(key);
                          if (it != peer_fetches_.end() && it->second == std::pair{ origin, *peer_fetch_id }) {
                              peer_fetches_.erase(it);
                          }
                      }
                      UnbindFetchTrack(connection_handle, pub_fetch_h);
                  },
            };

            // peer_fetches_mutex_ is held, so on_done cannot run before the fetch id is recorded.
            const auto fetch_id = peer_fetch_.Fetch(origin, request, std::move(callbacks));
            if (!fetch_id.has_value()) {
                continue;
            }
            *peer_fetch_id = *fetch_id;
            peer_fetches_[key] = { origin, *fetch_id };

            SPDLOG_LOGGER_DEBUG(LOGGER,
                                "Fetch received conn_id: {} request_id: {}, sent to origin node {} as fetch {}",
                                connection_handle,
                                request_id,
                                moq::fabric::FormatNodeId(origin),
                                *fetch_id);
            return true;
        }

        complete = std::move(*completion);
        return false;
    }

    void ClientManager::CancelPeerFetches(std::uint64_t connection_handle)
    {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> cancelled;
        {
            std::lock_guard _(peer_fetches_mutex_);
            for (auto it = peer_fetches_.lower_bound({ connection_handle, 0 });
                 it != peer_fetches_.end() && it->first.first == connection_handle;
                 ++it) {
                cancelled.push_back(it->second);
            }
        }

        for (const auto& [node_id, fetch_id] : cancelled) {
            peer_fetch_.CancelFetch(node_id, fetch_id);
        }
    }

    bool ClientManager::NotifyPeeringSubscribe(const quicr::FullTrackName& track_full_name,
                                               const quicr::SubscribeAttributes& attrs)
    {
        const auto track_hash = quicr::TrackHash(track_full_name).track_fullname_hash;
        const bool new_group_requested = attrs.new_group_request_id.has_value();

        std::lock_guard lock(peering_interest_mutex_);
        auto& interest = peering_interest_[track_hash];

        if (!interest.notified) {
            interest.notified = true;
            interest.waiting_for_new_group = new_group_requested;
            interest.attrs = attrs;

            SPDLOG_LOGGER_DEBUG(LOGGER,
                                "Peering subscribe track_alias: {} new_group: {}",
                                track_hash,
                                new_group_requested ? std::to_string(*attrs.new_group_request_id)
                                                    : std::string("none"));

            peer_manager_.Subscribe(ToPeeringTrack(track_full_name), ToPeeringParams(interest.attrs));
            return true;
        }

        // Already notified. Another subscriber updates peering only to request a new group that is not pending.
        if (new_group_requested && !interest.waiting_for_new_group) {
            interest.waiting_for_new_group = true;
            interest.attrs.new_group_request_id = attrs.new_group_request_id;
            interest.attrs.forward = attrs.forward != 0 ? attrs.forward : 1;

            SPDLOG_LOGGER_DEBUG(LOGGER,
                                "Peering subscribe update track_alias: {} new_group: {}",
                                track_hash,
                                *attrs.new_group_request_id);

            peer_manager_.UpdateSubscribe(ToPeeringTrack(track_full_name), ToPeeringParams(interest.attrs));
            return true;
        }

        return false;
    }

    bool ClientManager::HasLocalPublisher(const quicr::FullTrackName& track_full_name)
    {
        const auto track_hash = quicr::TrackHash(track_full_name).track_fullname_hash;

        std::lock_guard _(state_.state_mutex);
        const auto it = state_.pub_subscribes.lower_bound({ track_hash, 2 });
        return it != state_.pub_subscribes.end() && it->first.first == track_hash;
    }

    void ClientManager::NotePeeringGroup(const quicr::FullTrackName& track_full_name, std::uint64_t group_id)
    {
        const auto track_hash = quicr::TrackHash(track_full_name).track_fullname_hash;

        std::lock_guard lock(peering_interest_mutex_);
        const auto it = peering_interest_.find(track_hash);
        if (it == peering_interest_.end() || !it->second.notified || !it->second.waiting_for_new_group) {
            return;
        }

        const auto requested = it->second.attrs.new_group_request_id;
        if (requested.has_value() && *requested != 0 && group_id != 0 && group_id <= *requested) {
            return;
        }

        it->second.waiting_for_new_group = false;
        it->second.attrs.new_group_request_id = std::nullopt;

        SPDLOG_LOGGER_DEBUG(LOGGER,
                            "Peering new group arrived track_alias: {} group_id: {}, new group no longer requested",
                            track_hash,
                            group_id);

        peer_manager_.UpdateSubscribe(ToPeeringTrack(track_full_name), ToPeeringParams(it->second.attrs));
    }

    void ClientManager::ForgetPeeringSubscribe(std::uint64_t track_fullname_hash)
    {
        std::lock_guard lock(peering_interest_mutex_);
        peering_interest_.erase(track_fullname_hash);
    }

    bool ClientManager::DampenOrUpdateTrackSubscription(std::shared_ptr<SubscribeTrackHandler> sub_to_pub_track_handler,
                                                        bool new_group_request)
    {
        if (sub_to_pub_track_handler->GetConnectionId() <= 1) {
            // No updates sent to peering
            return false;
        }

        auto now = std::chrono::steady_clock::now();

        uint64_t elapsed = config_.sub_dampen_ms_ + 1;

        if (sub_to_pub_track_handler->pub_last_update_info_.time.has_value()) {
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - *sub_to_pub_track_handler->pub_last_update_info_.time)
                        .count();
        }

        if (new_group_request || elapsed > config_.sub_dampen_ms_) {
            SPDLOG_LOGGER_INFO(LOGGER,
                               "Sending subscribe-update to publisher connection handler: {} subscribe "
                               "track_alias: {} new_group: {} pending_new_group_id: {}",
                               sub_to_pub_track_handler->GetConnectionId(),
                               sub_to_pub_track_handler->GetTrackAlias().value(),
                               new_group_request,
                               sub_to_pub_track_handler->GetPendingNewRquestId().has_value()
                                 ? *sub_to_pub_track_handler->GetPendingNewRquestId()
                                 : 0);

            sub_to_pub_track_handler->pub_last_update_info_.time = now;

            if (new_group_request) {
                sub_to_pub_track_handler->RequestNewGroup();
            } else {
                UpdateTrackSubscription(sub_to_pub_track_handler->GetConnectionId(), sub_to_pub_track_handler);
            }
        }

        return false;
    }

    void ClientManager::OnPeerSubscribe(const moq::fabric::TrackName& name,
                                        std::uint64_t track_hash,
                                        const moq::fabric::SubscribeParams& params)
    {
        if (name.scope_id != kFabricScope) {
            return;
        }

        const auto track_full_name = ToQuicrTrack(name);
        const auto th = quicr::TrackHash(track_full_name);

        // Same lock PublishReceived holds until the handler's session is bound and published.
        std::lock_guard _(state_.state_mutex);
        RememberFabricHashes(track_hash, th.track_fullname_hash);

        bool matches = false;
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            if (it->first.first != th.track_fullname_hash) {
                break;
            }
            matches = true;
        }

        if (!matches) {
            for (auto& [key, track_aliases] : state_.pub_namespace_active) {
                if (!key.first.HasSamePrefix(track_full_name.name_space)) {
                    continue;
                }
                matches = true;
                break;
            }
        }

        if (!matches) {
            return;
        }

        ProcessSubscribe(0, 0, th, track_full_name, ToQuicrParams(params), std::nullopt);
    }

    void ClientManager::OnPeerUnsubscribe(moq::fabric::ScopeId scope_id,
                                          std::uint64_t track_hash,
                                          bool subscribers_remain)
    {
        if (scope_id != kFabricScope) {
            return;
        }

        std::lock_guard _(state_.state_mutex);
        const auto quicr_hash = QuicrHashForFabric(track_hash);

        if (!subscribers_remain) {
            PeerUnsubscribeTrack(quicr_hash);
        }
        RemoveOrPausePublisherSubscribe(quicr_hash);
    }

    void ClientManager::OnPeerNamespace(moq::fabric::ScopeId scope_id,
                                        const std::vector<std::vector<uint8_t>>& name_space,
                                        moq::fabric::Encoding /*encoding*/,
                                        bool withdrawn)
    {
        if (scope_id != kFabricScope) {
            return;
        }

        std::lock_guard _(state_.state_mutex);

        const auto track_namespace = ToQuicrNamespace(name_space);
        const auto th = quicr::TrackHash({ track_namespace, {} });
        if (!withdrawn) {
            PublishNamespaceReceived(nullptr, track_namespace, { .request_id = th.track_namespace_hash });
        } else {
            PublishNamespaceDoneReceived(nullptr, { 0, th.track_namespace_hash });
        }
    }

    void ClientManager::OnPeerTrack(const moq::fabric::TrackName& name,
                                    moq::fabric::Encoding /*encoding*/,
                                    bool withdrawn)
    {
        if (name.scope_id != kFabricScope) {
            return;
        }

        const auto track_full_name = ToQuicrTrack(name);
        const auto track_hash = quicr::TrackHash(track_full_name).track_fullname_hash;
        {
            std::lock_guard _(state_.state_mutex);
            RememberFabricTrack(track_full_name);
        }
        if (!withdrawn) {
            bool already_published = false;
            {
                std::lock_guard _(state_.state_mutex);
                already_published = state_.pub_subscribes.contains({ track_hash, 0 });
            }

            // The handler and the client's publish binding survive a peer restart. Publishing
            // the track again opens a second PUBLISH for an alias the client already has.
            if (!already_published) {
                quicr::PublishAttributes attrs{ .track_full_name = track_full_name,
                                                .track_alias = track_hash,
                                                .auth_tokens = {},
                                                .expires = std::nullopt,
                                                .largest_object = std::nullopt,
                                                .forward = true,
                                                .default_publisher_group_order = quicr::messages::GroupOrder::kAscending,
                                                .dynamic_groups = true,
                                                .publisher_priority = 64,
                                                .max_cache_duration = std::nullopt,
                                                .delivery_timeout = kDefaultObjectTtl,
                                                .track_properties = {} };
                PublishReceived(nullptr, { 0, 0 }, attrs, {});
            }

            // A peered admin publish is addressed to this relay. Subscribe the way a metrics reader does,
            // so the ingress relay forwards the objects here.
            if (admin_service_.InterestedIn(track_full_name)) {
                quicr::SubscribeAttributes subscribe;
                subscribe.priority = 3;
                subscribe.forward = 1;
                subscribe.delivery_timeout = std::chrono::milliseconds(config_.object_ttl_);
                subscribe.expires = subscribe.delivery_timeout;
                NotifyPeeringSubscribe(track_full_name, subscribe);
            }
        } else {
            if (admin_service_.InterestedIn(track_full_name)) {
                ForgetPeeringSubscribe(track_hash);
                peer_manager_.Unsubscribe(kFabricScope, FabricTrackHash(track_full_name));
                admin_service_.ReleaseRequest(track_full_name);
                RemoveLocalPublish(track_full_name, false, true);
                return;
            }
            // The fabric delivers a withdraw only while the origin is reachable, so the publisher ended this track.
            // Without detached subscribers, end it for local subscribers as a local PUBLISH_DONE would.
            if (!config_.detached_subs) {
                std::shared_ptr<SubscribeTrackHandler> handler;
                {
                    std::lock_guard _(state_.state_mutex);
                    if (const auto it = state_.pub_subscribes.find({ track_hash, 0 });
                        it != state_.pub_subscribes.end()) {
                        handler = it->second;
                    }
                }
                if (handler) {
                    handler->WhenPeerStreamsQuiet(std::chrono::milliseconds(kPeerStreamsQuietMs),
                                                  std::chrono::milliseconds(kPublishDoneStreamsMaxWaitMs),
                                                  [weak_self = weak_from_this(), handler] {
                                                      if (const auto self = weak_self.lock()) {
                                                          self->FinishPublishDone(0, 0, handler);
                                                      }
                                                  });
                    return;
                }
            }

            // Detached subscribers stay subscribed, along with the peering subscribe. The track is
            // unpublished to them, and the next announce publishes it again on that same subscription.
            RemoveLocalPublish(track_full_name, false, true);
        }
    }

    void ClientManager::OnPeerData(moq::fabric::ScopeId scope_id,
                                   std::uint64_t track_hash,
                                   bool is_new_stream,
                                   std::optional<uint64_t> stream_id,
                                   std::shared_ptr<const std::vector<uint8_t>> data)
    {
        if (scope_id != kFabricScope) {
            return;
        }

        PeerDataReceived(track_hash, is_new_stream, stream_id, std::move(data));
    }

    void ClientManager::OnPeerStreamClosed(moq::fabric::ScopeId scope_id,
                                           std::uint64_t track_hash,
                                           std::uint64_t stream_id,
                                           bool reset)
    {
        if (scope_id != kFabricScope) {
            return;
        }

        PeerStreamClosed(track_hash, stream_id, reset);
    }

    void ClientManager::OnPeerChannelData(std::uint64_t source_node_id,
                                          std::uint64_t channel_id,
                                          moq::fabric::DataType type,
                                          bool is_new_channel,
                                          std::shared_ptr<const std::vector<uint8_t>> data)
    {
        peer_fetch_.OnChannelData(source_node_id, channel_id, type, is_new_channel, std::move(data));
    }

    void ClientManager::OnPeerChannelClosed(std::uint64_t node_id, std::uint64_t channel_id, bool reset)
    {
        peer_fetch_.OnChannelClosed(node_id, channel_id, reset);
    }

    void ClientManager::PeerFetchReceived(std::shared_ptr<peering::FetchResponder> responder)
    {
        // Answering can wait on the publisher, which must not hold up the fabric thread.
        std::thread([weak_self = weak_from_this(), responder = std::move(responder)] {
            if (const auto self = weak_self.lock()) {
                self->AnswerPeerFetch(responder);
            }
        }).detach();
    }

    void ClientManager::AnswerPeerFetch(const std::shared_ptr<peering::FetchResponder>& responder)
    {
        const auto& request = responder->Request();
        const auto th = quicr::TrackHash(request.track_full_name);
        const auto largest_location = GetLargestAvailable(request.track_full_name);
        const bool valid_range = request.start.group <= request.end.group;

        SPDLOG_LOGGER_DEBUG(LOGGER,
                            "Peer fetch from node {} for {} start {}:{} end group {} largest group {}",
                            moq::fabric::FormatNodeId(responder->RequesterNodeId()),
                            request.track_full_name.NamespaceStr(),
                            request.start.group,
                            request.start.object,
                            request.end.group,
                            largest_location.has_value() ? largest_location->group : 0);

        if (largest_location.has_value() && valid_range && largest_location->group >= request.start.group) {
            const auto groups = CachedGroups(th.track_fullname_hash, request.start.group, request.end.group);
            if (!groups.empty()) {
                if (!responder->Accept(
                      { .largest_location = *largest_location, .publisher_group_order = request.group_order })) {
                    return;
                }
                ForEachFetchObject(groups, request.start, request.end, request.group_order, [&](const CacheObject& object) {
                    return responder->PublishObject(object.headers, object.data);
                });
                responder->Finish();
                return;
            }
        }

        const auto pub_connection_handle = LocalPublisherConnection(request.track_full_name);
        if (pub_connection_handle == 0) {
            if (!valid_range || (largest_location.has_value() && largest_location->group < request.start.group)) {
                responder->Reject(quicr::ErrorCode::kInvalidRange, "Invalid fetch range");
            } else {
                responder->Reject(quicr::ErrorCode::kDoesNotExist, "No objects for fetch");
            }
            return;
        }

        /*
         * Objects can arrive from the publisher before its FETCH_OK. They are held until this relay has
         * accepted the peer fetch, which opens the channel they are sent on.
         */
        struct Pending
        {
            std::mutex mutex;
            bool accepted{ false };
            std::vector<std::pair<quicr::ObjectHeaders, quicr::Bytes>> objects;
        };
        auto pending = std::make_shared<Pending>();
        auto cancelled = std::make_shared<std::atomic_bool>(false);

        const auto track_handler = FetchTrackHandler::Create(
          [weak_responder = std::weak_ptr(responder), pending](const quicr::ObjectHeaders& headers,
                                                               quicr::BytesSpan data) {
              std::lock_guard lock(pending->mutex);
              if (!pending->accepted) {
                  pending->objects.emplace_back(headers, quicr::Bytes(data.begin(), data.end()));
                  return;
              }
              if (const auto responder = weak_responder.lock()) {
                  responder->PublishObject(headers, data);
              }
          },
          request.track_full_name,
          request.priority,
          request.start,
          request.end,
          request.group_order);

        responder->OnCancel([cancelled] { *cancelled = true; });

        SPDLOG_LOGGER_DEBUG(LOGGER,
                            "Peer fetch from node {}, sending to publisher conn_id: {}",
                            moq::fabric::FormatNodeId(responder->RequesterNodeId()),
                            pub_connection_handle);
        FetchTrack(pub_connection_handle, track_handler);
        defer(CancelFetchTrack(pub_connection_handle, track_handler));

        const auto status = [&] { return track_handler->GetStatus(); };
        for (std::uint32_t to = 0; to < kFetchUpstreamMaxWaitMs && !*cancelled; to += 5) {
            if (status() != quicr::FetchTrackHandler::Status::kPendingResponse &&
                status() != quicr::FetchTrackHandler::Status::kNotSubscribed) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        if (*cancelled) {
            return;
        }

        const auto upstream_largest = track_handler->GetLatestLocation();
        if ((status() != quicr::FetchTrackHandler::Status::kOk &&
             status() != quicr::FetchTrackHandler::Status::kDoneByFin) ||
            !upstream_largest.has_value()) {
            responder->Reject(status() == quicr::FetchTrackHandler::Status::kError ? quicr::ErrorCode::kDoesNotExist
                                                                                   : quicr::ErrorCode::kInternalError,
                              "Publisher did not answer the fetch");
            return;
        }

        {
            std::lock_guard lock(pending->mutex);
            if (!responder->Accept({ .largest_location = *upstream_largest,
                                     .publisher_group_order = request.group_order,
                                     .end_of_track = track_handler->IsEndOfTrack() })) {
                return;
            }
            for (const auto& [headers, data] : pending->objects) {
                responder->PublishObject(headers, data);
            }
            pending->objects.clear();
            pending->accepted = true;
        }

        while (status() == quicr::FetchTrackHandler::Status::kOk && !*cancelled) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        // A publisher fetch that did not end with FIN is reset when the last responder reference drops.
        if (status() == quicr::FetchTrackHandler::Status::kDoneByFin) {
            responder->Finish();
        }
    }

    void ClientManager::ProcessSubscribe(std::uint64_t connection_handle,
                                         uint64_t request_id,
                                         const quicr::TrackHash& th,
                                         const quicr::FullTrackName& track_full_name,
                                         const quicr::SubscribeAttributes& attrs,
                                         std::optional<quicr::messages::Location> largest)
    {

        RememberFabricTrack(track_full_name);

        const auto start_location = SubscribeStartLocation(attrs);
        const auto end_group = SubscribeEndGroup(attrs);
        bool sub_from_peer{ false };

        if (largest.has_value()) {
            SPDLOG_LOGGER_INFO(LOGGER, "Subscribe largest group: {} object: {}", largest->group, largest->object);
        }

        if (connection_handle == 0 && request_id == 0) {
            SPDLOG_LOGGER_DEBUG(
              LOGGER,
              "Processing peer subscribe track alias: {} priority: {} new_group_request: {} tfn: {} / {}",
              th.track_fullname_hash,
              attrs.priority,
              attrs.new_group_request_id ? std::to_string(*attrs.new_group_request_id) : std::string("none"),
              track_full_name.NamespaceStr(),
              track_full_name.NameStr());

            sub_from_peer = true;
        }

        else {
            SPDLOG_LOGGER_INFO(LOGGER,
                               "Processing subscribe connection handle: {} request_id: {} track alias: {} priority: "
                               "{} ns: {} name: {} new_group_request: {} start group: {} object: {} end group: {}",
                               connection_handle,
                               request_id,
                               th.track_fullname_hash,
                               attrs.priority,
                               th.track_namespace_hash,
                               th.track_name_hash,
                               attrs.new_group_request_id ? std::to_string(*attrs.new_group_request_id)
                                                          : std::string("none"),
                               start_location.group,
                               start_location.object,
                               end_group ? std::to_string(*end_group) : std::string("none"));

            state_.conn_state_metrics[connection_handle].subscribed_tracks++;

            // record subscribe as active from this subscriber
            state_.subscribe_active_[{ track_full_name.name_space, th.track_name_hash }].emplace(
              State::SubscribeInfo{ connection_handle,
                                    request_id,
                                    th.track_fullname_hash,
                                    attrs.priority,
                                    attrs.delivery_timeout,
                                    start_location,
                                    end_group });
            state_.subscribe_alias_req_id[{ connection_handle, request_id }] = th.track_fullname_hash;

            auto [sub_it, _] = state_.subscribes.try_emplace(
              { th.track_fullname_hash, connection_handle },
              State::SubscribePublishHandlerInfo{ track_full_name,
                                                  th.track_fullname_hash,
                                                  request_id,
                                                  attrs.priority,
                                                  static_cast<uint32_t>(attrs.delivery_timeout.count()),
                                                  attrs.group_order,
                                                  start_location,
                                                  end_group });

            NotifyPeeringSubscribe(track_full_name, attrs);
        }

        // Resume publisher initiated subscribes
        for (auto it = state_.pub_subscribes.lower_bound({ th.track_fullname_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            if (it->first.first != th.track_fullname_hash) {
                break;
            }

            // RequestNewGroup keeps a paused publisher paused and sends forward=0. The restored
            // peer subscribe has to turn forwarding back on before asking for the next group.
            if (sub_from_peer && it->second->GetStatus() == quicr::SubscribeTrackHandler::Status::kPaused) {
                it->second->ResumePublisher();
            }

            it->second->AddSubscriber(
              connection_handle, request_id, attrs.priority, attrs.delivery_timeout, start_location, end_group);

            DampenOrUpdateTrackSubscription(it->second, attrs.new_group_request_id.has_value() || sub_from_peer);
        }

        // Subscribe to announcer if announcer is active. A namespace learned from a peer has no
        // local connection, so it cannot be subscribed over QUIC. Those bytes arrive through
        // peering and need a receive handler of their own.
        bool matched_peered_namespace = false;
        bool have_local_publisher = false;
        for (auto& [key, track_aliases] : state_.pub_namespace_active) {
            if (!key.first.HasSamePrefix(track_full_name.name_space)) {
                continue;
            }

            if (!key.second) {
                matched_peered_namespace = true;
                continue;
            }

            have_local_publisher = true;

            // if we have already forwarded subscription for the track alias
            // don't forward unless we have expired the refresh period
            auto pub_handler_it = state_.pub_subscribes.find({ th.track_fullname_hash, key.second });
            if (pub_handler_it == state_.pub_subscribes.end()) {
                SPDLOG_LOGGER_INFO(LOGGER,
                                   "Sending subscribe to announcer connection handler: {0} subscribe track_alias: {1}",
                                   key.second,
                                   th.track_fullname_hash);

                track_aliases.insert(th.track_fullname_hash); // Add track alias to state
                auto sub_track_h =
                  std::make_shared<SubscribeTrackHandler>(track_full_name,
                                                          0 /* use zero to indicate to use publisher priority */,
                                                          quicr::messages::GroupOrder::kAscending,
                                                          *this,
                                                          key.second,
                                                          config_.tick_service_);
                SubscribeTrack(key.second, sub_track_h);

                sub_track_h->AddSubscriber(
                  connection_handle, request_id, attrs.priority, attrs.delivery_timeout, start_location, end_group);

                state_.pub_subscribes_by_req_id[{ sub_track_h->GetRequestId().value(), key.second }] = sub_track_h;
                state_.pub_subscribes[{ th.track_fullname_hash, key.second }] = sub_track_h;

            } else {
                auto pub_handler_it = state_.pub_subscribes.find({ th.track_fullname_hash, key.second });
                if (pub_handler_it != state_.pub_subscribes.end()) {
                    DampenOrUpdateTrackSubscription(pub_handler_it->second, attrs.new_group_request_id.has_value());
                }
            }
        }

        if (matched_peered_namespace && !have_local_publisher &&
            !state_.pub_subscribes.contains({ th.track_fullname_hash, 0 })) {
            EnsurePeerReceiveHandler(
              track_full_name, th, connection_handle, request_id, attrs, start_location, end_group);
        }
    }

    void ClientManager::EnsurePeerReceiveHandler(const quicr::FullTrackName& track_full_name,
                                                 const quicr::TrackHash& th,
                                                 std::uint64_t connection_handle,
                                                 std::uint64_t request_id,
                                                 const quicr::SubscribeAttributes& attrs,
                                                 quicr::messages::Location start_location,
                                                 std::optional<std::uint64_t> end_group)
    {
        auto peer_it = state_.pub_subscribes.find({ th.track_fullname_hash, 0 });
        if (peer_it != state_.pub_subscribes.end()) {
            if (peer_it->second) {
                peer_it->second->AddSubscriber(
                  connection_handle, request_id, attrs.priority, attrs.delivery_timeout, start_location, end_group);
            }
            return;
        }

        SPDLOG_LOGGER_INFO(LOGGER,
                           "Receiving peered track alias: {} for connection handle: {} tfn: {} ({})",
                           th.track_fullname_hash,
                           connection_handle,
                           track_full_name.NamespaceStr(),
                           track_full_name.NameStr());

        auto sub_track_h = std::make_shared<SubscribeTrackHandler>(
          track_full_name, 0, attrs.group_order, *this, 0, config_.tick_service_, true);
        sub_track_h->SetTrackAlias(th.track_fullname_hash);
        sub_track_h->SetFromPeer();
        if (attrs.delivery_timeout.count() != 0) {
            sub_track_h->SetDeliveryTimeout(attrs.delivery_timeout);
        }

        sub_track_h->AddSubscriber(
          connection_handle, request_id, attrs.priority, attrs.delivery_timeout, start_location, end_group);
        state_.pub_subscribes[{ th.track_fullname_hash, 0 }] = sub_track_h;
    }

    void ClientManager::AttachExistingSubscribersToPeer(const quicr::TrackNamespace& track_namespace)
    {
        for (const auto& [ns, sub_tracks] : state_.subscribe_active_) {
            if (!ns.first.HasSamePrefix(track_namespace) || sub_tracks.empty()) {
                continue;
            }

            for (const auto& sub_info : sub_tracks) {
                const auto sub_it = state_.subscribes.find({ sub_info.track_alias, sub_info.connection_handle });
                if (sub_it == state_.subscribes.end()) {
                    continue;
                }

                quicr::SubscribeAttributes attrs;
                attrs.priority = sub_info.priority;
                attrs.delivery_timeout = sub_info.delivery_timeout;
                attrs.group_order = sub_it->second.group_order;

                EnsurePeerReceiveHandler(sub_it->second.track_full_name,
                                         quicr::TrackHash(sub_it->second.track_full_name),
                                         sub_info.connection_handle,
                                         sub_info.request_id,
                                         attrs,
                                         sub_info.start_location,
                                         sub_info.end_group);
            }
        }
    }

    void ClientManager::PeerUnsubscribeTrack(std::uint64_t track_full_name_hash)
    {
        for (auto it = state_.pub_subscribes.lower_bound({ track_full_name_hash, 0 });
             it != state_.pub_subscribes.end();
             ++it) {
            if (it->first.first != track_full_name_hash) {
                break;
            }

            it->second->RemoveSubscriber(0);
        }
    }

    bool ClientManager::PublishLocalObject(std::uint64_t track_fullname_hash,
                                           const quicr::ObjectHeaders& object_headers,
                                           quicr::BytesSpan data)
    {
        std::shared_ptr<SubscribeTrackHandler> handler;
        {
            std::lock_guard state_lock(state_.state_mutex);
            const auto it = state_.pub_subscribes.find({ track_fullname_hash, 0 });
            if (it == state_.pub_subscribes.end() || !it->second) {
                return false;
            }
            handler = it->second;
        }

        handler->ObjectReceived(object_headers, data);
        handler->ForwardLocalObject(object_headers, data);
        return true;
    }

    void ClientManager::PeerDataReceived(std::uint64_t track_full_name_hash,
                                         bool is_new_stream,
                                         std::optional<uint64_t> stream_id,
                                         std::shared_ptr<const std::vector<uint8_t>> data)
    {
        std::shared_ptr<SubscribeTrackHandler> handler;
        {
            std::lock_guard state_lock(state_.state_mutex);
            const auto quicr_hash = QuicrHashForFabric(track_full_name_hash);
            const auto it = state_.pub_subscribes.find({ quicr_hash, 0 });
            if (it == state_.pub_subscribes.end()) {
                return;
            }
            handler = it->second;
        }

        if (stream_id.has_value()) {
            handler->PeerStreamDataReceived(*stream_id, std::move(data), is_new_stream);
        } else {
            handler->DgramDataRecv(std::move(data));
        }
    }

    void ClientManager::PeerStreamClosed(std::uint64_t track_full_name_hash, uint64_t stream_id, bool reset)
    {
        std::shared_ptr<SubscribeTrackHandler> handler;
        {
            std::lock_guard state_lock(state_.state_mutex);
            const auto quicr_hash = QuicrHashForFabric(track_full_name_hash);
            const auto it = state_.pub_subscribes.find({ quicr_hash, 0 });
            if (it == state_.pub_subscribes.end()) {
                return;
            }
            handler = it->second;
        }

        handler->PeerStreamClosedReceived(stream_id, reset);
    }

    void ClientManager::RememberFabricTrack(const quicr::FullTrackName& track)
    {
        RememberFabricHashes(FabricTrackHash(track), quicr::TrackHash(track).track_fullname_hash);
    }

    void ClientManager::RememberFabricHashes(std::uint64_t fabric_hash, std::uint64_t quicr_hash)
    {
        if (fabric_hash == quicr_hash) {
            return;
        }

        fabric_to_quicr_[fabric_hash] = quicr_hash;
        quicr_to_fabric_[quicr_hash] = fabric_hash;
    }

    std::uint64_t ClientManager::QuicrHashForFabric(std::uint64_t fabric_hash) const
    {
        const auto it = fabric_to_quicr_.find(fabric_hash);
        return it == fabric_to_quicr_.end() ? fabric_hash : it->second;
    }

    std::uint64_t ClientManager::FabricHashForQuicr(std::uint64_t quicr_hash) const
    {
        const auto it = quicr_to_fabric_.find(quicr_hash);
        return it == quicr_to_fabric_.end() ? quicr_hash : it->second;
    }

    void ClientManager::MetricsSampled(const std::shared_ptr<quicr::Session>& session,
                                       const quicr::ConnectionMetrics& metrics)
    {
        const auto connection_handle = ConnectionHandle(session);
        const auto publish_track_count = state_.PublishTrackCount(connection_handle);
        const auto subscribe_track_count = state_.SubscribeTrackCount(connection_handle);
        metrics_publisher_.QueueConnectionMetrics(
          connection_handle, publish_track_count, subscribe_track_count, metrics);
    }
}
