#pragma once

#include "client_manager.h"
#include "subscribe_tracks_fanout.h"

#include <quicr/containers/stream_buffer.h>
#include <quicr/handlers/forwarding_subscribe_track_handler.h>
#include <quicr/messages/object.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

namespace laps {
    /**
     * @brief  Subscribe track handler
     * @details Subscribe track handler used for the subscribe command line option.
     */
    class SubscribeTrackHandler : public quicr::ForwardingSubscribeTrackHandler
    {
      public:
        static constexpr uint64_t kRefreshRankingIntervalMs = 500;

        SubscribeTrackHandler(const quicr::FullTrackName& full_track_name,
                              std::uint8_t priority,
                              std::optional<quicr::messages::GroupOrder> group_order,
                              ClientManager& server,
                              std::uint64_t connection_id,
                              std::weak_ptr<quicr::Clock> tick_service,
                              bool is_publisher_initiated = false);

        ~SubscribeTrackHandler();

        std::uint64_t GetConnectionId() const noexcept { return connection_id_; }

        void SubgroupStarted(std::uint64_t group_id,
                             std::uint64_t subgroup_id,
                             std::optional<std::uint8_t> priority,
                             quicr::messages::StreamHeaderProperties properties) override;
        void StreamBytesForwarded(std::uint64_t group_id, std::uint64_t subgroup_id, quicr::Bytes&& data) override;
        void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset) override;

        /// MoQT bytes forwarded by a peer, which still include the subgroup header.
        /// `stream_id` is assigned by moq-fabric and is unique across every peering session on this node.
        void PeerStreamDataReceived(uint64_t stream_id, std::shared_ptr<const std::vector<uint8_t>> data, bool is_new_stream);
        void PeerStreamClosedReceived(uint64_t stream_id, bool reset);

        void DgramDataRecv(std::shared_ptr<const std::vector<uint8_t>> data) override;
        void ObjectReceived(const quicr::ObjectHeaders& object_headers,
                            quicr::BytesSpan data,
                            std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt) override;

        /// Encode one relay-local object and send it to a peering subscriber.
        /// A client publisher's bytes are forwarded as they arrive. A local publish, such as metrics or an
        /// admin reply, has no stream bytes, and the object fan-out skips the peering subscriber.
        void ForwardLocalObject(const quicr::ObjectHeaders& object_headers, quicr::BytesSpan data);
        void MetricsSampled(const quicr::SubscribeTrackMetrics& metrics) override;

        void StatusChanged(Status status) override;

        void SetFromPeer();

        /**
         * @brief Record that forwarding is paused without sending a subscribe update
         *
         * @details A publisher-initiated subscribe is not bound to its connection until the relay accepts the
         *      publish, so Pause() has no session to send the update on. The relay instead answers the publish
         *      with forwarding off, and uses this so that a later Resume() sends the update.
         */
        void MarkPaused() { SetStatus(Status::kPaused); }

        std::optional<uint64_t> GetPendingNewRquestId() { return pending_new_group_request_id_; };

        struct PublisherLastUpdateInfo
        {
            std::optional<std::chrono::time_point<std::chrono::steady_clock>> time;
        } pub_last_update_info_;

        /**
         * @brief Add subscriber to publish receive subscribe
         *
         * @param conn_handle           Subscriber connection handle
         * @param request_id            Subscribe request ID which is reused for publish
         * @param priority              Subscriber priority
         * @param delivery_timeout      Subscriber delivery timeout
         * @param start_location        Subscriber requested start location
         * @param end_group             Last group to deliver, or nullopt for an open-ended subscription
         */
        void AddSubscriber(std::uint64_t conn_handle,
                           std::uint64_t request_id,
                           uint8_t priority,
                           std::chrono::milliseconds delivery_timeout,
                           quicr::messages::Location start_location,
                           std::optional<std::uint64_t> end_group);

        /**
         * @brief Remove subscriber from publish fanout
         * @param conn_handle           Subscriber connection handle
         */
        void RemoveSubscriber(std::uint64_t conn_handle);

        /**
         * @brief Run `done` once every subgroup stream counted by the publisher's PUBLISH_DONE has ended
         *
         * @details PUBLISH_DONE can arrive before the last objects and FINs of the streams it counts. Runs
         *      right away when no stream count is pending, and after `max_wait` if the streams never end.
         */
        void WhenStreamsEnded(std::chrono::milliseconds max_wait, std::function<void()> done);

        /**
         * @brief Run `done` once no peered stream of this track is open and none has had data for `quiet`
         *
         * @details A peer withdraws an ended track on its control stream, which can overtake the last data
         *      streams. There is no stream count to wait for, so the streams have to go quiet instead. Runs
         *      after `max_wait` if they never do.
         */
        void WhenPeerStreamsQuiet(std::chrono::milliseconds quiet,
                                  std::chrono::milliseconds max_wait,
                                  std::function<void()> done);

        /**
         * @brief End the publication to each subscriber with PUBLISH_DONE
         */
        void EndSubscribers();

        /**
         * @brief Tell the publisher to stop forwarding
         *
         * @details Sends one REQUEST_UPDATE with forward off. A later call while the handler
         *      is already paused does not send again. A relay-local publish has no session, so the
         *      pause is recorded locally.
         */
        void PausePublisher();

        /**
         * @brief Turn publisher forwarding back on
         *
         * @details Sends REQUEST_UPDATE when this handler is bound to a session. A relay-local publish
         *      only clears the paused status.
         */
        void ResumePublisher();

        /**
         * @brief Ask the publisher for a new group when this handler is bound to a session
         */
        void RequestPublisherNewGroup();

        void AddSubscribeTracksFanout(std::shared_ptr<SubscribeTracksFanout> handler);
        void RemoveSubscribeTracksFanout(std::shared_ptr<SubscribeTracksFanout> handler);

        void RemoveFromTrackRanking();

        void SetTrackRanking(std::weak_ptr<TrackRanking> track_ranking) { track_ranking_ = std::move(track_ranking); }

        bool HasSubscribers() const { return !subscribers_.empty() || !sub_namespaces_.empty(); }

        /// True once this relay announced the track to peers for this subscription.
        bool AnnouncedToPeers() const { return announced_to_peers_; }

        /// A peering stand-in (connection 0) is not a local subscriber.
        bool HasLocalSubscribers() const;

        /**
         * @brief Number of subscribers receiving fanout of this track via SUBSCRIBE
         *
         * @note Subscribers matched through a subscribe namespace are not included.
         */
        std::size_t SubscriberCount() const { return subscribers_.size(); }

      private:
        /// Bytes of one subgroup after its header, parsed so the cache still sees each object.
        struct SubgroupForwardState
        {
            std::optional<quicr::messages::StreamHeaderProperties> properties;
            std::optional<std::uint8_t> priority;
            quicr::StreamBuffer<std::uint8_t> buffer;
            std::optional<std::uint64_t> next_object_id;
            bool saw_first_object{ false };
        };

        /// Peer-injected stream, which is still framed as a whole MoQT subgroup stream.
        struct PeerStream
        {
            quicr::StreamBuffer<std::uint8_t> buffer;
            std::uint64_t current_group_id{ 0 };
            std::uint64_t current_subgroup_id{ 0 };
            std::optional<std::uint64_t> next_object_id;
            bool header_parsed{ false };
            /// True once peering has been given this stream under current_group_id/current_subgroup_id.
            bool peering_started{ false };
            /// True after a protocol error. Later bytes on this stream are discarded.
            bool dropped{ false };
            /// Header and object bytes held until the subgroup id is known, then forwarded as one new stream.
            std::vector<std::uint8_t> pending_peer_bytes;
        };

        /// Stream id moq-fabric gave the ingress stream.
        using PeerStreamKey = std::uint64_t;

        /// Cache the object and publish it to subscribers. `end_of_group` is the datagram end of group bit.
        void FanoutObject(const quicr::ObjectHeaders& object_headers,
                          quicr::BytesSpan data,
                          std::optional<quicr::messages::StreamHeaderProperties> stream_mode,
                          bool end_of_group);

        void ConsumeForwardedObjects(std::uint64_t group_id, std::uint64_t subgroup_id, SubgroupForwardState& subgroup);
        void ProcessStartOfStreamData(uint64_t stream_id, PeerStream& stream, bool is_from_peer = false);
        void DropPeerStream(std::uint64_t stream_id, PeerStream& stream, const char* reason);
        void CapturePeerStart(uint64_t stream_id, PeerStream& stream, quicr::messages::StreamHeaderSubGroup& header);
        void StartPeeringForward(PeerStream& stream);

        void ForwardReceivedData(bool is_new_stream,
                                 uint64_t group_id,
                                 uint64_t subgroup_id,
                                 std::shared_ptr<const std::vector<uint8_t>> data,
                                 bool forward_to_peers = true);

        /**
         * @brief Forward the rest of a subgroup to subscribers whose stream the last object opened
         *
         * @details Raw subgroup bytes go only to subscribers that already sent a first object. A subscriber
         *      whose filter starts after the subgroup's first object opens its stream later, and needs the
         *      bytes that follow that object in the same chunk.
         */
        void ForwardToOpenedSubscribers(std::uint64_t group_id, std::uint64_t subgroup_id, quicr::BytesSpan remaining);

        void UpdateTrackedProperties(std::optional<quicr::Extensions> extensions,
                                     std::optional<quicr::Extensions> immutable_extensions);

        void RunStreamsEndedIfDone();
        void RunStreamsEnded();
        void NotePeerStreamActivity();

        std::uint64_t subgroups_started_{ 0 };
        std::atomic_size_t open_peer_streams_{ 0 };
        std::atomic<std::chrono::steady_clock::rep> last_peer_stream_activity_{ 0 };
        bool cache_continuity_checked_{ false };
        std::atomic_bool announced_to_peers_{ false };
        std::mutex streams_ended_mutex_;
        std::function<void()> streams_ended_;

        ClientManager& server_;
        const std::uint64_t connection_id_;
        std::weak_ptr<quicr::Clock> tick_service_;

        bool is_datagram_{ false };
        bool is_from_peer_{ false }; // Indicates that the subscribe handler was created by peer manager for recv data

        // Original receive buffers retained until the subgroup header is complete so they can be forwarded without
        // copying when the track alias is unchanged.
        std::map<PeerStreamKey, std::vector<std::shared_ptr<const std::vector<uint8_t>>>> pending_source_buffers_;

        std::map<std::pair<std::uint64_t, std::uint64_t>, SubgroupForwardState> open_subgroups_;
        std::map<PeerStreamKey, PeerStream> peer_streams_;

        /**
         * @brief Map of subscribers that have subscribed to this content
         *
         * @details Fanout list of subscribe publish handlers.  On subscribe, this list is updated.
         *
         * @
         */
        std::map<std::uint64_t, std::shared_ptr<PublishTrackHandler>> subscribers_;

        /// Subscribers whose stream the object in ObjectReceived opened
        std::vector<std::uint64_t> opened_subscribers_;

        /**
         * @brief Track fan-outs by subscribed prefix hash and downstream connection handle.
         */
        std::map<std::uint64_t, std::map<std::uint64_t, std::shared_ptr<SubscribeTracksFanout>>> sub_namespaces_;

        /**
         * @brief property values
         * @details
         */
        std::map<uint64_t, SubscribeTracksFanout::TrackPropertyValue> tracked_properties_value_;

        std::weak_ptr<TrackRanking> track_ranking_;
    };
} // namespace laps
