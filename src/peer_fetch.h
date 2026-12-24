// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include "peer_control.h"

#include <moq/fabric/peer_manager.h>
#include <moq/fabric/types.h>
#include <quicr/errors.h>
#include <quicr/track_name.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace laps::peering {

    /**
     * @brief Node channel calls used by PeerFetchTransport
     *
     * @details moq::fabric::PeerManager provides them in the relay. Tests connect two transports directly.
     */
    class NodeChannels
    {
      public:
        virtual ~NodeChannels() = default;

        virtual moq::fabric::NodeChannelResult CreateNodeChannel(std::uint64_t node_id,
                                                                 moq::fabric::DataType type,
                                                                 std::uint8_t priority) = 0;
        virtual moq::fabric::NodeChannelStatus SendToNodeChannel(std::uint64_t channel_id,
                                                                 std::shared_ptr<const std::vector<std::uint8_t>> data) = 0;
        virtual moq::fabric::NodeChannelStatus CloseNodeChannel(std::uint64_t channel_id, bool reset) = 0;
    };

    /// NodeChannels over moq::fabric::PeerManager. Channels have no transmit TTL.
    class FabricNodeChannels : public NodeChannels
    {
      public:
        explicit FabricNodeChannels(moq::fabric::PeerManager& peer_manager)
          : peer_manager_(peer_manager)
        {
        }

        moq::fabric::NodeChannelResult CreateNodeChannel(std::uint64_t node_id,
                                                         moq::fabric::DataType type,
                                                         std::uint8_t priority) override
        {
            return peer_manager_.CreateNodeChannel(node_id, type, priority, 0);
        }

        moq::fabric::NodeChannelStatus SendToNodeChannel(std::uint64_t channel_id,
                                                         std::shared_ptr<const std::vector<std::uint8_t>> data) override
        {
            return peer_manager_.SendToNodeChannel(channel_id, std::move(data));
        }

        moq::fabric::NodeChannelStatus CloseNodeChannel(std::uint64_t channel_id, bool reset) override
        {
            return peer_manager_.CloseNodeChannel(channel_id, reset);
        }

      private:
        moq::fabric::PeerManager& peer_manager_;
    };

    /// Range a relay asks the origin relay for. Joining fetches are resolved to a range first.
    struct FetchRequest
    {
        quicr::FullTrackName track_full_name;
        std::uint8_t priority{ 128 };
        quicr::messages::GroupOrder group_order{ quicr::messages::GroupOrder::kAscending };
        quicr::messages::Location start;
        quicr::messages::FetchEndLocation end;
    };

    /// FETCH_OK from the origin relay.
    struct FetchAccepted
    {
        quicr::messages::Location largest_location;
        quicr::messages::GroupOrder publisher_group_order{ quicr::messages::GroupOrder::kAscending };
        bool end_of_track{ false };
    };

    /// REQUEST_ERROR from the origin relay, or a local failure reported the same way.
    struct FetchRejected
    {
        quicr::ErrorCode error_code{ quicr::ErrorCode::kInternalError };
        std::string reason;
    };

    using FetchResponse = std::variant<FetchAccepted, FetchRejected>;

    /**
     * @brief Requester callbacks for one fetch
     *
     * @details They run on fabric or timer threads, never with the transport lock held.
     *      on_response runs exactly once. on_done runs exactly once, after on_response, when the fetch is over:
     *      its data channel finished, it was rejected, it timed out, or it was cancelled. Objects arrive in
     *      on_object between the two. Returning false from on_object cancels the fetch.
     *      Callbacks are dropped without running when the transport stops.
     */
    struct FetchCallbacks
    {
        std::function<void(const FetchResponse&)> on_response;
        std::function<bool(const quicr::ObjectHeaders&, quicr::BytesSpan)> on_object;
        std::function<void(bool reset)> on_done;
    };

    class PeerFetchTransport;

    /**
     * @brief Origin side of one fetch a remote relay sent to this relay
     *
     * @details Answer with Accept or Reject. After Accept, publish objects, then Finish. Every method may be
     *      called from any thread and returns false once the fetch is gone: cancelled by the requester,
     *      its channel lost, or already finished. Dropping the last reference before answering rejects
     *      the fetch. Dropping it after Accept without Finish resets it.
     */
    class FetchResponder
    {
      public:
        ~FetchResponder();

        FetchResponder(const FetchResponder&) = delete;
        FetchResponder& operator=(const FetchResponder&) = delete;

        const FetchRequest& Request() const noexcept { return request_; }
        std::uint64_t RequesterNodeId() const noexcept { return node_id_; }

        /// Open the fetch data channel and send FETCH_OK.
        bool Accept(const FetchAccepted& accepted);

        /// Send REQUEST_ERROR and end the request stream.
        bool Reject(quicr::ErrorCode error_code, const std::string& reason);

        /// Send one object on the fetch data channel. Objects must follow the requested group order.
        bool PublishObject(const quicr::ObjectHeaders& headers, quicr::BytesSpan payload);

        /// Finish the data channel and end the request stream.
        bool Finish();

        /// True until the fetch is finished, rejected, or cancelled.
        bool IsActive() const;

        /**
         * @brief Run `on_cancel` once if the requester cancels or the fetch is lost
         *
         * @details Runs immediately, on the calling thread, when the fetch is already gone.
         */
        void OnCancel(std::function<void()> on_cancel);

      private:
        friend class PeerFetchTransport;

        FetchResponder(std::weak_ptr<void> transport, std::uint64_t node_id, std::uint64_t serial, FetchRequest request);

        std::weak_ptr<void> transport_;
        std::uint64_t node_id_;
        std::uint64_t serial_;
        FetchRequest request_;
    };

    /**
     * @brief MOQT FETCH between relays over moq-fabric node channels
     *
     * @details Runs one MOQT session per remote node and role, in moqx's channel format (see
     *      peer_control.h). This relay is the client of the session it opens to send fetches, in draft-18, and
     *      the server of the session a remote relay opens to it, in draft-18 or draft-22. Each end of a session
     *      has one control channel (DataType::kControlSignaling) with SETUP, every FETCH and its reply, and flow
     *      control. The objects of each accepted fetch travel on a channel of their own
     *      (DataType::kFetchNewStream) from the origin. A client session closes once it has had no fetch for
     *      Timeouts::session_idle. Sessions in another MOQT version or scope are refused by stopping their
     *      control channel.
     */
    class PeerFetchTransport
    {
      public:
        struct Timeouts
        {
            /// Time to wait for FETCH_OK or REQUEST_ERROR.
            std::chrono::milliseconds response{ 6000 };
            /// Time to wait for the data channel once the origin has ended its request stream.
            std::chrono::milliseconds data{ 5000 };
            /// Time a client session stays open without a fetch. Zero closes it when its last fetch ends.
            std::chrono::milliseconds session_idle{ 30000 };
        };

        /// QUIC priority of control channels. Lower values are sent first.
        static constexpr std::uint8_t kControlPriority = 0;

        PeerFetchTransport(NodeChannels& channels, std::shared_ptr<spdlog::logger> logger, Timeouts timeouts);
        PeerFetchTransport(NodeChannels& channels, std::shared_ptr<spdlog::logger> logger);
        ~PeerFetchTransport();

        PeerFetchTransport(const PeerFetchTransport&) = delete;
        PeerFetchTransport& operator=(const PeerFetchTransport&) = delete;

        /**
         * @brief Origin-side handler for fetches remote relays send to this relay
         *
         * @details Runs on a fabric thread. Answer from another thread when the answer can wait on anything.
         *      Without a handler, fetches are rejected with NOT_SUPPORTED.
         */
        void SetFetchHandler(std::function<void(std::shared_ptr<FetchResponder>)> handler);

        /**
         * @brief Send FETCH to `node_id`
         *
         * @return Fetch id, or nullopt when no control channel reaches the node. No callback runs then.
         *      Callbacks never run inside this call.
         */
        std::optional<std::uint64_t> Fetch(std::uint64_t node_id, const FetchRequest& request, FetchCallbacks callbacks);

        /// Abandon a fetch this relay sent. Its callbacks finish with a reset.
        void CancelFetch(std::uint64_t node_id, std::uint64_t fetch_id);

        /// Delegate::OnPeerChannelData. Channels of other types are stopped.
        void OnChannelData(std::uint64_t source_node_id,
                           std::uint64_t channel_id,
                           moq::fabric::DataType type,
                           bool is_new_channel,
                           std::shared_ptr<const std::vector<std::uint8_t>> data);

        /// Delegate::OnPeerChannelClosed
        void OnChannelClosed(std::uint64_t node_id, std::uint64_t channel_id, bool reset);

        /// Reset every channel and drop every callback. Later calls do nothing.
        void Stop();

        /// Outbound control channels currently open, one per session.
        std::size_t ControlChannelCount() const;

        /// Fetches this relay sent that are not over, and fetches it is answering.
        std::size_t FetchCount() const;

      private:
        struct State;
        friend class FetchResponder;

        std::shared_ptr<State> state_;
    };

} // namespace laps::peering
