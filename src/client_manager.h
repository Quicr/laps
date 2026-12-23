#pragma once

#include "admin_service.h"
#include "metrics_publisher.h"
#include "peer_fetch.h"
#include "state.h"

#include "track_ranking.h"
#include <moq/fabric/peer_manager.h>
#include <quicr/containers/cache.h>
#include <quicr/messages/object.h>
#include <quicr/session.h>
#include <quicr/session_manager.h>
#include <quicr/utilities/bytes.h>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>

namespace laps {
    /**
     * @brief Defines an object received from an announcer that lives in the cache.
     */
    struct CacheObject
    {
        quicr::ObjectHeaders headers;
        quicr::Bytes data;

        // libc++ now compares set keys with std::less<void>, which requires operator<.
        bool operator<(const CacheObject& other) const noexcept { return headers.object_id < other.headers.object_id; }
    };
}

/**
 * @brief Specialization of std::less for sorting CacheObjects by object ID.
 */
template<>
struct std::less<quicr::TrackHash>
{
    constexpr bool operator()(const quicr::TrackHash& lhs, const quicr::TrackHash& rhs) const noexcept
    {
        return lhs.track_fullname_hash < rhs.track_fullname_hash;
    }
};

template<>
struct std::less<laps::CacheObject>
{
    constexpr bool operator()(const laps::CacheObject& lhs, const laps::CacheObject& rhs) const noexcept
    {
        return lhs.headers.object_id < rhs.headers.object_id;
    }
};

namespace laps {
    /// Bucket width used when a track cache is created. Groups expire on this interval.
    inline constexpr std::size_t kCacheBucketIntervalMs = 1000;

    /// Relay object cache that can report the groups it currently holds.
    class ObjectCache : public quicr::Cache<std::uint64_t, std::set<CacheObject>>
    {
      public:
        using quicr::Cache<std::uint64_t, std::set<CacheObject>>::Cache;

        template<typename Fn>
        void ForEachGroup(Fn&& fn)
        {
            Advance();
            for (const auto& [group_id, objects] : cache_) {
                if (!objects) {
                    continue;
                }
                fn(group_id, static_cast<const std::set<CacheObject>&>(*objects));
            }
        }
    };
} // namespace laps

namespace laps {
    /**
     * @brief MoQ Server
     * @details Implementation of the MoQ Server
     */
    class ClientManager
      : public quicr::Session::ServerCallbacks
      , public quicr::SessionManager::Callbacks
      , public moq::fabric::Delegate
      , public std::enable_shared_from_this<ClientManager>
    {
      public:
        ClientManager(State& state,
                      const Config& config,
                      const quicr::ServerConfig& cfg,
                      moq::fabric::PeerManager& peer_manager,
                      size_t cache_duration_ms = 60000);
        ~ClientManager();

        quicr::Session::Status Start();
        void Stop();

        std::optional<quicr::messages::Location> GetLargestAvailable(const quicr::FullTrackName& track_name);

        // -------------------------------------------------------------------------------
        // Session API by connection handle
        //
        // libquicr owns one quicr::Session per connection. These forward to the session for the given
        // connection handle so relay code can stay connection-explicit.
        // -------------------------------------------------------------------------------

        void SubscribeTrack(std::uint64_t connection_handle, std::shared_ptr<quicr::SubscribeTrackHandler> handler);

        void UnsubscribeTrack(std::uint64_t connection_handle,
                              const std::shared_ptr<quicr::SubscribeTrackHandler>& handler);

        void UpdateTrackSubscription(std::uint64_t connection_handle,
                                     std::shared_ptr<quicr::SubscribeTrackHandler> handler);

        void FetchTrack(std::uint64_t connection_handle, std::shared_ptr<quicr::FetchTrackHandler> handler);

        void CancelFetchTrack(std::uint64_t connection_handle, std::shared_ptr<quicr::FetchTrackHandler> handler);

        bool BindPublisherTrack(std::uint64_t connection_handle,
                                uint64_t request_id,
                                const std::shared_ptr<quicr::PublishTrackHandler>& handler,
                                bool ephemeral = false);

        void UnbindPublisherTrack(std::uint64_t connection_handle,
                                  std::uint64_t src_id,
                                  const std::shared_ptr<quicr::PublishTrackHandler>& handler,
                                  bool send_publish_done = false);

        void BindFetchTrack(std::uint64_t connection_handle,
                            std::uint64_t request_id,
                            std::shared_ptr<quicr::PublishFetchHandler> handler);

        void UnbindFetchTrack(std::uint64_t connection_handle,
                              const std::shared_ptr<quicr::PublishFetchHandler>& handler);

        const std::shared_ptr<quicr::Clock>& GetTickService() const noexcept { return tick_service_; }

        /**
         * @brief Register a relay-local publish (e.g. the internally generated metrics track)
         *
         * @details Unlike PublishReceived(), this is never treated as peer-originated even though it uses
         *      a nullptr session and request_id=0 internally. Use this instead of calling
         *      PublishReceived(nullptr, 0, ...) directly for relay-local publishes.
         */
        void RegisterLocalPublish(const quicr::PublishAttributes& publish_attributes);

        /// Announce a relay-local track so a peer that already subscribed can attach, as metrics does.
        void AnnounceLocalTrack(const quicr::FullTrackName& track_full_name);

        /**
         * @brief Remove a relay-local publish
         *
         * @param track_full_name         Track registered with connection handle 0
         * @param withdraw_announce       True when this relay announced the track and peers should drop it
         * @param keep_local_subscribers  True when a peered path dropped the track. Clients are still
         *                                subscribed, and the next announcement has to deliver to them.
         */
        void RemoveLocalPublish(const quicr::FullTrackName& track_full_name,
                                bool withdraw_announce,
                                bool keep_local_subscribers = false);

        /**
         * @brief Record the relay's own subscribe-tracks interest
         *
         * @details Used for the admin control prefix. The handler does not forward publishes.
         */
        void InstallLocalAdminSubscribe(const quicr::TrackNamespace& prefix,
                                        const std::shared_ptr<SubscribeTracksFanout>& handler);

        void RemoveLocalAdminSubscribe(const quicr::TrackNamespace& prefix);

        /// Sizes of the relay maps, for the admin state RPC.
        AdminStateSizes CollectAdminStateSizes();

        /// Subscriber tracks, for the admin subscriptions RPC.
        std::vector<AdminTrackBinding> CollectAdminSubscriptions();

        /// Publisher tracks, for the admin publishes RPC.
        std::vector<AdminTrackBinding> CollectAdminPublishes();

        /// Announced publish namespaces and the track names under each one.
        std::vector<AdminNamespaceEntry> CollectAdminPublishNamespaces();

        /// SUBSCRIBE_NAMESPACE prefixes, one entry per connection that holds the prefix.
        std::vector<AdminNamespaceEntry> CollectAdminSubscribeNamespaces();

        /// SUBSCRIBE_TRACKS prefixes, one entry per connection that holds the prefix.
        std::vector<AdminNamespaceEntry> CollectAdminSubscribeTracks();

        /// Accepted and dialed peering sessions, for the admin peers RPC.
        AdminPeers CollectAdminPeers();

        /// Latest connection and track metrics samples, for the admin metrics RPC.
        std::string CollectAdminMetrics() const;

        /// Endpoint id and the peering node id, copied onto every admin reply.
        AdminRelayIdentity CollectAdminRelayIdentity() const;

        moq::fabric::PeerAdminResult AdminAddPeer(const std::string& host,
                                                   std::uint16_t port,
                                                   std::optional<std::uint64_t> metric = std::nullopt);
        moq::fabric::PeerAdminResult AdminRemovePeer(const std::string& host, std::uint16_t port);
        moq::fabric::PeerAdminResult AdminRestartPeer(const std::string& host, std::uint16_t port);
        moq::fabric::PeerAdminResult AdminSetPeerMetric(const std::string& host,
                                                         std::uint16_t port,
                                                         std::uint64_t metric);

        /**
         * @brief Deliver one object to the admin RPC when it is a request track
         *
         * @return True when the object was consumed and must not be forwarded as media
         */
        bool DispatchAdminObject(const quicr::FullTrackName& track, quicr::BytesSpan data);

        void ProcessSubscribe(std::uint64_t connection_handle,
                              uint64_t request_id,
                              const quicr::TrackHash& th,
                              const quicr::FullTrackName& track_full_name,
                              const quicr::SubscribeAttributes&,
                              std::optional<quicr::messages::Location>);

        /**
         * @brief Receive a track from a peer and publish it to one subscriber
         *
         * @details A namespace learned from peering has no QUIC publisher on this relay. The handler
         *      is stored at connection handle 0, which is where peered object bytes are delivered.
         *
         * @param start_location        Subscriber start location
         * @param end_group             Last group to deliver, or nullopt for an open-ended subscription
         */
        void EnsurePeerReceiveHandler(const quicr::FullTrackName& track_full_name,
                                      const quicr::TrackHash& th,
                                      std::uint64_t connection_handle,
                                      std::uint64_t request_id,
                                      const quicr::SubscribeAttributes& attrs,
                                      quicr::messages::Location start_location,
                                      std::optional<std::uint64_t> end_group);

        /**
         * @brief Attach subscribers already waiting for a namespace learned from a peer
         */
        void AttachExistingSubscribersToPeer(const quicr::TrackNamespace& track_namespace);

        bool PublishLocalObject(std::uint64_t track_fullname_hash,
                                const quicr::ObjectHeaders& object_headers,
                                quicr::BytesSpan data);

        void PeerDataReceived(std::uint64_t track_full_name_hash,
                              bool is_new_stream,
                              std::optional<uint64_t> stream_id,
                              std::shared_ptr<const std::vector<uint8_t>> data);

        void PeerUnsubscribeTrack(std::uint64_t track_full_name_hash);

        void PeerStreamClosed(std::uint64_t track_full_name_hash, uint64_t stream_id, bool reset);

        bool DampenOrUpdateTrackSubscription(std::shared_ptr<SubscribeTrackHandler> sub_to_pub_track_handler,
                                             bool new_group_request);

        void RemoveOrPausePublisherSubscribe(std::uint64_t track_fullname_hash);

        /**
         * @brief Tell peering about local subscribe interest
         *
         * @details Peering is notified once, when the subscribe is new. A later subscribe updates peering
         *      only when it requests a new group and peering is not already waiting for one.
         *
         * @return True when peering was subscribed or updated
         */
        bool NotifyPeeringSubscribe(const quicr::FullTrackName& track_full_name,
                                    const quicr::SubscribeAttributes& attrs);

        /**
         * @brief Check if a client connected to this relay publishes the track
         *
         * @param track_full_name       Full track name
         *
         * @return True when the track has a local publisher
         */
        bool HasLocalPublisher(const quicr::FullTrackName& track_full_name);

        /**
         * @brief A group arrived for a track peering is waiting on
         *
         * @details When the arrived group satisfies the outstanding new-group request, peering is updated
         *      so that a new group is no longer requested.
         */
        void NotePeeringGroup(const quicr::FullTrackName& track_full_name, std::uint64_t group_id);

        /// Drop local peering subscribe state after peering is unsubscribed.
        void ForgetPeeringSubscribe(std::uint64_t track_fullname_hash);

        // -- moq::fabric::Delegate -------------------------------------------------------------

        void OnPeerSubscribe(const moq::fabric::TrackName& name,
                             std::uint64_t track_hash,
                             const moq::fabric::SubscribeParams& params) override;

        void OnPeerUnsubscribe(moq::fabric::ScopeId scope_id, std::uint64_t track_hash, bool subscribers_remain) override;

        void OnPeerNamespace(moq::fabric::ScopeId scope_id,
                             const std::vector<std::vector<uint8_t>>& name_space,
                             moq::fabric::Encoding encoding,
                             bool withdrawn) override;

        void OnPeerTrack(const moq::fabric::TrackName& name, moq::fabric::Encoding encoding, bool withdrawn)
          override;

        void OnPeerData(moq::fabric::ScopeId scope_id,
                        std::uint64_t track_hash,
                        bool is_new_stream,
                        std::optional<std::uint64_t> stream_id,
                        std::shared_ptr<const std::vector<uint8_t>> data) override;

        void OnPeerStreamClosed(moq::fabric::ScopeId scope_id,
                                std::uint64_t track_hash,
                                std::uint64_t stream_id,
                                bool reset) override;

        void OnPeerChannelData(std::uint64_t source_node_id,
                               std::uint64_t channel_id,
                               moq::fabric::DataType type,
                               bool is_new_channel,
                               std::shared_ptr<const std::vector<uint8_t>> data) override;

        void OnPeerChannelClosed(std::uint64_t node_id, std::uint64_t channel_id, bool reset) override;

      private:
        /// Record both hashes for one track. Caller holds state_.state_mutex.
        void RememberFabricTrack(const quicr::FullTrackName& track);
        void RememberFabricHashes(std::uint64_t fabric_hash, std::uint64_t quicr_hash);

        /// libquicr full-name hash for a hash moq-fabric reported. Caller holds state_.state_mutex.
        std::uint64_t QuicrHashForFabric(std::uint64_t fabric_hash) const;

        /// moq-fabric full-name hash for a libquicr track alias. Caller holds state_.state_mutex.
        std::uint64_t FabricHashForQuicr(std::uint64_t quicr_hash) const;

        /**
         * @brief Connection handle of the session that received a request, or zero if it is already gone
         */
        static std::uint64_t ConnectionHandle(const std::shared_ptr<quicr::Session>& session);

        // -- quicr::Session::ServerCallbacks -------------------------------------------------------

        void MetricsSampled(const std::shared_ptr<quicr::Session>& session,
                            const quicr::ConnectionMetrics& metrics) override;

        quicr::Expected<void, quicr::Error<quicr::ErrorCode>> SetupReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::SetupAttributes& setup_attributes) override;

        quicr::Reply<void, quicr::RequestErrorCode> SubscribeTracksReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& prefix_namespace,
          const quicr::SubscribeNamespaceAttributes& attributes) override;

        quicr::Reply<std::vector<quicr::TrackNamespace>, quicr::RequestErrorCode> SubscribeNamespaceReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& prefix_namespace,
          const quicr::SubscribeNamespaceAttributes& attributes) override;

        void UnsubscribeNamespaceReceived(const std::shared_ptr<quicr::Session>& session,
                                          const quicr::TrackNamespace& prefix_namespace) override;

        quicr::Reply<void, quicr::PublishNamespaceErrorCode> PublishNamespaceReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& track_namespace,
          const quicr::PublishNamespaceAttributes& attributes) override;

        void PublishNamespaceDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                          const quicr::RequestInfo& request) override;

        quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::PublishAttributes& publish_attributes,
          std::weak_ptr<quicr::SubscribeNamespaceHandler> sub_ns_handler) override;

        void PublishDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                 const quicr::RequestInfo& request) override;

        quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode> SubscribeReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::SubscribeAttributes& subscribe_attributes) override;

        void UnsubscribeReceived(const std::shared_ptr<quicr::Session>& session,
                                 const quicr::RequestInfo& request) override;

        quicr::Reply<void, quicr::ErrorCode> NewGroupRequested(const quicr::FullTrackName& track_full_name,
                                                               std::uint64_t group_id) override;

        quicr::Reply<quicr::TrackStatusResponse, quicr::RequestErrorCode> TrackStatusReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::FullTrackName& track_full_name) override;

        quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> StandaloneFetchReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::StandaloneFetchAttributes& attributes) override;

        quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> JoiningFetchReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::JoiningFetchAttributes& attributes) override;

        void FetchCancelReceived(const std::shared_ptr<quicr::Session>& session,
                                 const quicr::RequestInfo& request) override;

        // -- quicr::SessionManager::Callbacks ------------------------------------------------------

        void OnNewServerSession(const std::shared_ptr<quicr::Session>& new_session) override;

        void OnSessionRemoved(const std::shared_ptr<quicr::Session>& session) override;

        /**
         * @brief Session for a connection handle, or nullptr when the connection is gone
         */
        std::shared_ptr<quicr::Session> GetSession(std::uint64_t connection_handle) const;

        /**
         * @brief Set up relay state for a newly accepted connection
         */
        void NewConnectionAccepted(const std::shared_ptr<quicr::Session>& session);

        /**
         * @brief Send NAMESPACE or NAMESPACE_DONE to subscribe-namespace subscribers whose prefix matches
         *
         * @param track_namespace      Fully qualified namespace that became active or ended
         * @param exclude_connection   Publishing connection. Skipped unless self-forwarding is allowed
         * @param done                 True sends NAMESPACE_DONE, false sends NAMESPACE
         */
        void NotifySubscribeNamespaces(const quicr::TrackNamespace& track_namespace,
                                       std::uint64_t exclude_connection,
                                       bool done);

        /**
         * @brief True when some publisher still has this namespace announced or a track in it
         */
        bool NamespaceStillPublished(const quicr::TrackNamespace& track_namespace) const;

        /**
         * @brief Drop one subscribe-namespace subscription and any NAMESPACE already sent for it
         */
        void DropSubscribeNamespace(std::uint64_t connection_handle, const quicr::TrackNamespace& prefix);

        quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceivedInternal(
          const std::shared_ptr<quicr::Session>& session,
          uint64_t request_id,
          const quicr::PublishAttributes& publish_attributes,
          bool is_from_peer);

        void PurgePublishState(std::uint64_t connection_handle);

        /// Remove every subscribe recorded for this connection, including when its session is already gone.
        void PurgeSubscribeState(std::uint64_t connection_handle);

        /// Caller holds state_.state_mutex. Drops one subscriber record and detaches it from publishers.
        void EraseSubscribeLocked(std::uint64_t connection_handle,
                                  std::uint64_t request_id,
                                  const quicr::FullTrackName& track_full_name,
                                  std::uint64_t track_alias);

        /// Remove admin reply tracks whose request publish is on this connection.
        void ReleaseAdminReplies(std::uint64_t connection_handle);

        /// Drop publish and subscribe state for connections that are no longer in sessions_.
        void PurgeClosedConnections();

        /// Drop subscribe-tracks, subscribe-namespace, fan-out, and notified-namespace state for one connection.
        void PurgeConnectionNamespaces(std::uint64_t connection_handle);

        /// Drop one SUBSCRIBE_TRACKS interest. The caller does not hold state_mutex.
        void ReleaseSubscribeTracks(std::uint64_t connection_handle, const quicr::TrackNamespace& prefix);

        /// Drop connection-0 admin replies whose request publish is gone.
        void ReleaseOrphanAdminReplies();

        /**
         * @brief Drop handlers that call back into this relay
         *
         * @details State outlives ClientManager. A subscribe handler with a subscriber still holds a
         *      publish handler, and its destructor unbinds that publish, which locks sessions_mutex_.
         *      Releasing the handlers here runs that destructor while the mutex is still alive.
         */
        void ReleaseTrackedHandlers();

        /// Publisher ended the track. Remove its state and end the track for its subscribers.
        void FinishPublishDone(std::uint64_t connection_handle,
                               std::uint64_t request_id,
                               const std::shared_ptr<SubscribeTrackHandler>& publisher_handler);

        using FetchReply = quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode>;

        FetchReply FetchReceived(std::uint64_t connection_handle,
                                 uint64_t request_id,
                                 const quicr::FullTrackName& track_full_name,
                                 uint8_t priority,
                                 std::optional<quicr::messages::GroupOrder> group_order,
                                 quicr::messages::Location start,
                                 quicr::messages::FetchEndLocation end);

        /// Copies of the cached groups from start_group through end_group, in ascending group order.
        std::vector<std::set<CacheObject>> CachedGroups(std::uint64_t track_fullname_hash,
                                                        std::uint64_t start_group,
                                                        std::uint64_t end_group);

        /**
         * @brief Pass each cached object inside the fetch range to `publish`, in fetch order
         *
         * @return False when `publish` returned false and stopped the walk
         */
        static bool ForEachFetchObject(const std::vector<std::set<CacheObject>>& groups,
                                       const quicr::messages::Location& start,
                                       const quicr::messages::FetchEndLocation& end,
                                       quicr::messages::GroupOrder group_order,
                                       const std::function<bool(const CacheObject&)>& publish);

        /// Connection of a QUIC publisher for the track, or zero when only peering or nobody has it.
        std::uint64_t LocalPublisherConnection(const quicr::FullTrackName& track_full_name);

        /**
         * @brief Send the fetch to the relay that originates the track
         *
         * @details The reply completes once the origin answers. Objects go out through `pub_fetch_h`.
         * @return False, without completing, when no origin relay can be reached.
         */
        bool FetchFromPeer(std::uint64_t connection_handle,
                           std::uint64_t request_id,
                           const quicr::FullTrackName& track_full_name,
                           std::uint8_t priority,
                           quicr::messages::GroupOrder group_order,
                           const quicr::messages::Location& start,
                           const quicr::messages::FetchEndLocation& end,
                           const std::shared_ptr<quicr::PublishFetchHandler>& pub_fetch_h,
                           FetchReply::CompletionType& complete);

        /// A peer relay sent a fetch for a track this relay originates. Runs on a fabric thread.
        void PeerFetchReceived(std::shared_ptr<peering::FetchResponder> responder);

        /// Answer a peer fetch from the cache or the local publisher. Blocks until the fetch is done.
        void AnswerPeerFetch(const std::shared_ptr<peering::FetchResponder>& responder);

        /// Abandon the fetches sent to peer relays for a client connection that is gone.
        void CancelPeerFetches(std::uint64_t connection_handle);

        State& state_;
        const Config& config_;
        const quicr::ServerConfig server_config_;
        moq::fabric::PeerManager& peer_manager_;
        peering::FabricNodeChannels peer_channels_;
        peering::PeerFetchTransport peer_fetch_;

        /// Fetches sent to peer relays: client connection and request id to origin node and fetch id
        std::mutex peer_fetches_mutex_;
        std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::uint64_t, std::uint64_t>> peer_fetches_;
        std::shared_ptr<quicr::Clock> tick_service_;
        MetricsPublisher metrics_publisher_;
        AdminService admin_service_;
        /// Unix time in microseconds when Start() began. 0 until the relay starts.
        std::uint64_t relay_start_time_us_{ 0 };

        std::unique_ptr<quicr::SessionManager> session_manager_;

        /**
         * @brief Weak references to sessions by connection handle
         *
         * @details SessionManager owns the sessions. The relay only keeps weak references so it can look up a
         *      session for a connection it is not currently handling a request for.
         */
        mutable std::mutex sessions_mutex_;
        std::map<std::uint64_t, std::weak_ptr<quicr::Session>> sessions_;

        /// Namespaces already reported with NAMESPACE, keyed by namespace and subscriber connection
        std::set<std::pair<quicr::TrackNamespace, std::uint64_t>> notified_namespaces_;

        /**
         * @brief Map of atomic bools to mark if a fetch thread should be interrupted.
         */
        std::map<std::pair<std::uint64_t, std::uint64_t>, std::atomic_bool> stop_fetch_;

        size_t cache_duration_ms_ = 0;

        /// Guards cache_ and the object sets inside each track. Object insert, fetch, largest-object
        /// lookup, and the admin state snapshot take this lock. Do not acquire state_mutex while holding it.
        std::mutex cache_mutex_;
        std::map<std::uint64_t, ObjectCache> cache_;

        // Key is track namespace hash
        std::unordered_map<std::uint64_t, std::shared_ptr<TrackRanking>> track_rankings_;

        /**
         * @brief Whether peering has been told about local subscribers for a track
         *
         * @details Keyed by full track name hash. waiting_for_new_group is set when peering was given a
         *      new-group request that has not arrived yet.
         */
        struct PeeringInterest
        {
            bool notified{ false };
            bool waiting_for_new_group{ false };
            quicr::SubscribeAttributes attrs;
        };

        std::mutex peering_interest_mutex_;
        std::map<std::uint64_t, PeeringInterest> peering_interest_;

        /// libquicr and moq-fabric full-name hashes differ when a namespace has more than one tuple.
        /// Touched only while state_.state_mutex is held.
        std::unordered_map<std::uint64_t, std::uint64_t> fabric_to_quicr_;
        std::unordered_map<std::uint64_t, std::uint64_t> quicr_to_fabric_;

        friend class SubscribeTrackHandler;
        friend class PublishTrackHandler;
        friend class FetchTrackHandler;
    };
} // namespace laps
