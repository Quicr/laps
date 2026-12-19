// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "peer_fetch.h"

#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace laps::peering {
    using moq::fabric::DataType;
    using moq::fabric::NodeChannelStatus;
    using quicr::messages::ControlMessageType;
    using Clock = std::chrono::steady_clock;

    namespace {
        /// Remote node and transaction id
        using TransactionKey = std::pair<std::uint64_t, std::uint64_t>;

        /// One side's half of a transaction, as tracked on that side's outbound control channel
        struct HalfKey
        {
            std::uint64_t node_id{ 0 };
            std::uint64_t transaction_id{ 0 };
            bool local_initiator{ false };

            auto operator<=>(const HalfKey&) const = default;
        };

        /// Work that runs after the transport lock is released: callbacks into the relay.
        using Deferred = std::vector<std::function<void()>>;

        void RunDeferred(Deferred& deferred)
        {
            for (auto& fn : deferred) {
                fn();
            }
            deferred.clear();
        }

        std::shared_ptr<const std::vector<std::uint8_t>> Share(quicr::Bytes&& bytes)
        {
            return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
        }
    }

    struct PeerFetchTransport::State : std::enable_shared_from_this<PeerFetchTransport::State>
    {
        State(NodeChannels& node_channels, std::shared_ptr<spdlog::logger> log, Timeouts limits)
          : channels(node_channels)
          , logger(std::move(log))
          , timeouts(limits)
        {
        }

        NodeChannels& channels;
        std::shared_ptr<spdlog::logger> logger;
        const Timeouts timeouts;

        mutable std::mutex mutex;
        std::condition_variable cv;
        bool stopped{ false };
        std::thread timer;

        std::uint64_t next_transaction_id{ 1 };
        std::uint64_t next_serial{ 1 };
        std::function<void(std::shared_ptr<FetchResponder>)> fetch_handler;

        /// Control channel this node opened to a remote node, and the transaction halves still open on it.
        struct OutControl
        {
            std::uint64_t channel_id{ 0 };
            std::set<HalfKey> open;
        };
        std::map<std::uint64_t, OutControl> out_control;      ///< By remote node
        std::map<std::uint64_t, std::uint64_t> out_control_node; ///< Channel id to remote node

        struct InControl
        {
            std::uint64_t node_id{ 0 };
            TransactionFrameReader reader;
        };
        std::map<std::uint64_t, InControl> in_control; ///< By inbound channel id

        /// A fetch this node sent
        struct Request
        {
            FetchRequest request;
            FetchCallbacks callbacks;
            bool local_open{ false };
            bool response_delivered{ false };
            bool remote_ended{ false };
            bool data_finished{ false };
            bool data_reset{ false };
            std::optional<std::uint64_t> data_channel;
            std::optional<std::uint64_t> remote_control_channel;
            std::optional<Clock::time_point> deadline;
        };
        std::map<TransactionKey, Request> requests;

        /// Inbound fetch data channel
        struct InData
        {
            std::uint64_t node_id{ 0 };
            FetchStreamReader reader;
            std::optional<std::uint64_t> transaction_id;
        };
        std::map<std::uint64_t, InData> in_data;

        /// A fetch a remote node sent to this node
        struct Response
        {
            std::uint64_t serial{ 0 };
            FetchRequest request;
            bool local_open{ false };
            bool responded{ false };
            bool remote_ended{ false };
            std::optional<std::uint64_t> remote_control_channel;
            std::optional<std::uint64_t> data_channel;
            std::optional<FetchStreamWriter> writer;
            std::function<void()> on_cancel;
        };
        std::map<TransactionKey, Response> responses;
        std::map<std::uint64_t, TransactionKey> out_data; ///< Outbound data channel to its response

        // -- Control channel ----------------------------------------------------------------------------

        /**
         * @brief Write one frame on the control channel to `node_id`, opening the channel if needed
         *
         * @details A frame that only closes a half that was never written is not sent. The channel is
         *      finished once no half remains open on it.
         *
         * @return False when the frame could not be written. Transactions on a channel the fabric already
         *      dropped are failed here.
         */
        bool SendFrameLocked(const HalfKey& key, std::uint8_t flags, quicr::Bytes message, Deferred& deferred)
        {
            const bool closes = flags & (kTransactionEnd | kTransactionReset);
            auto it = out_control.find(key.node_id);
            if (closes && message.empty() && (it == out_control.end() || !it->second.open.contains(key))) {
                return true;
            }

            const auto bytes = Share(EncodeTransactionFrame({ key.transaction_id, flags, std::move(message) }));

            for (int attempt = 0; attempt < 2; ++attempt) {
                if (it == out_control.end()) {
                    const auto created =
                      channels.CreateNodeChannel(key.node_id, DataType::kControlSignaling, kControlPriority);
                    if (created.status != NodeChannelStatus::kOk) {
                        SPDLOG_LOGGER_WARN(logger,
                                           "Cannot open control channel to node {}: status {}",
                                           moq::fabric::FormatNodeId(key.node_id),
                                           static_cast<int>(created.status));
                        return false;
                    }
                    it = out_control.emplace(key.node_id, OutControl{ created.channel_id, {} }).first;
                    out_control_node[created.channel_id] = key.node_id;
                    SPDLOG_LOGGER_DEBUG(logger,
                                        "Opened control channel {} to node {}",
                                        created.channel_id,
                                        moq::fabric::FormatNodeId(key.node_id));
                }

                if (channels.SendToNodeChannel(it->second.channel_id, bytes) == NodeChannelStatus::kOk) {
                    break;
                }

                // The fabric dropped the channel before this node saw it close.
                const bool had_key = it->second.open.contains(key);
                ControlChannelLostLocked(key.node_id, it->second.channel_id, deferred);
                it = out_control.end();
                if (had_key || attempt == 1) {
                    return false;
                }
            }

            auto& channel = it->second;
            if (closes) {
                channel.open.erase(key);
            } else {
                channel.open.insert(key);
            }

            if (channel.open.empty()) {
                SPDLOG_LOGGER_DEBUG(logger,
                                    "Closing idle control channel {} to node {}",
                                    channel.channel_id,
                                    moq::fabric::FormatNodeId(key.node_id));
                channels.CloseNodeChannel(channel.channel_id, false);
                out_control_node.erase(channel.channel_id);
                out_control.erase(it);
            }
            return true;
        }

        /// The outbound control channel to `node_id` is gone. Every half open on it is lost.
        void ControlChannelLostLocked(std::uint64_t node_id, std::uint64_t channel_id, Deferred& deferred)
        {
            const auto it = out_control.find(node_id);
            if (it == out_control.end() || it->second.channel_id != channel_id) {
                return;
            }

            const auto open = std::move(it->second.open);
            out_control_node.erase(channel_id);
            out_control.erase(it);

            SPDLOG_LOGGER_INFO(logger,
                               "Control channel {} to node {} closed with {} open transactions",
                               channel_id,
                               moq::fabric::FormatNodeId(node_id),
                               open.size());

            for (const auto& key : open) {
                if (key.local_initiator) {
                    FailRequestLocked({ key.node_id, key.transaction_id },
                                      quicr::ErrorCode::kInternalError,
                                      "Control channel to origin relay closed",
                                      deferred);
                } else {
                    CancelResponseLocked({ key.node_id, key.transaction_id }, deferred);
                }
            }
        }

        /// A control channel from a remote node is gone. Halves the remote had not ended are lost.
        void InboundControlLostLocked(std::uint64_t channel_id, Deferred& deferred)
        {
            in_control.erase(channel_id);

            std::vector<TransactionKey> failed;
            for (const auto& [key, request] : requests) {
                if (request.remote_control_channel == channel_id && !request.remote_ended) {
                    failed.push_back(key);
                }
            }
            for (const auto& key : failed) {
                FailRequestLocked(key, quicr::ErrorCode::kInternalError, "Control channel from origin relay closed", deferred);
            }

            std::vector<TransactionKey> cancelled;
            for (const auto& [key, response] : responses) {
                if (response.remote_control_channel == channel_id && !response.remote_ended) {
                    cancelled.push_back(key);
                }
            }
            for (const auto& key : cancelled) {
                CancelResponseLocked(key, deferred);
            }
        }

        void HandleControlDataLocked(std::uint64_t node_id,
                                     std::uint64_t channel_id,
                                     bool is_new_channel,
                                     const std::shared_ptr<const std::vector<std::uint8_t>>& data,
                                     Deferred& deferred)
        {
            auto it = in_control.find(channel_id);
            if (it == in_control.end()) {
                if (!is_new_channel) {
                    return;
                }
                it = in_control.emplace(channel_id, InControl{ node_id, {} }).first;
            }

            if (data && !data->empty()) {
                it->second.reader.Push(*data);
            }

            while (true) {
                std::optional<TransactionFrame> frame;
                try {
                    const auto reader_it = in_control.find(channel_id);
                    if (reader_it == in_control.end()) {
                        return;
                    }
                    frame = reader_it->second.reader.Next();
                } catch (const std::exception& e) {
                    SPDLOG_LOGGER_WARN(logger,
                                       "Stopping control channel {} from node {}: {}",
                                       channel_id,
                                       moq::fabric::FormatNodeId(node_id),
                                       e.what());
                    channels.CloseNodeChannel(channel_id, false);
                    InboundControlLostLocked(channel_id, deferred);
                    return;
                }

                if (!frame.has_value()) {
                    return;
                }

                if (frame->FromResponder()) {
                    HandleResponseFrameLocked(node_id, channel_id, *frame, deferred);
                } else {
                    HandleRequestFrameLocked(node_id, channel_id, *frame, deferred);
                }
            }
        }

        // -- Requester ----------------------------------------------------------------------------------

        void DeliverResponseLocked(Request& request, FetchResponse response, Deferred& deferred)
        {
            if (request.response_delivered) {
                return;
            }
            request.response_delivered = true;
            if (request.callbacks.on_response) {
                deferred.push_back(
                  [on_response = request.callbacks.on_response, response = std::move(response)] { on_response(response); });
            }
        }

        /// End a fetch this node sent: close its data channel, close this node's half, and run on_done.
        void FinishRequestLocked(const TransactionKey& key, bool reset, Deferred& deferred)
        {
            const auto it = requests.find(key);
            if (it == requests.end()) {
                return;
            }

            auto& request = it->second;
            DeliverResponseLocked(
              request, FetchRejected{ quicr::ErrorCode::kInternalError, "Fetch ended without a response" }, deferred);

            if (request.data_channel.has_value() && !request.data_finished) {
                channels.CloseNodeChannel(*request.data_channel, false);
                in_data.erase(*request.data_channel);
            }

            auto on_done = std::move(request.callbacks.on_done);
            const bool local_open = request.local_open;
            requests.erase(it);

            if (local_open) {
                SendFrameLocked({ key.first, key.second, true }, reset ? kTransactionReset : kTransactionEnd, {}, deferred);
            }

            if (on_done) {
                deferred.push_back([on_done = std::move(on_done), reset] { on_done(reset); });
            }
        }

        void FailRequestLocked(const TransactionKey& key,
                               quicr::ErrorCode error_code,
                               const std::string& reason,
                               Deferred& deferred)
        {
            const auto it = requests.find(key);
            if (it == requests.end()) {
                return;
            }

            if (!it->second.response_delivered) {
                SPDLOG_LOGGER_INFO(logger,
                                   "Fetch {} to node {} failed: {}",
                                   key.second,
                                   moq::fabric::FormatNodeId(key.first),
                                   reason);
            }
            DeliverResponseLocked(it->second, FetchRejected{ error_code, reason }, deferred);
            FinishRequestLocked(key, true, deferred);
        }

        /// A frame for a fetch this node sent, from the origin relay.
        void HandleResponseFrameLocked(std::uint64_t node_id,
                                       std::uint64_t channel_id,
                                       const TransactionFrame& frame,
                                       Deferred& deferred)
        {
            const TransactionKey key{ node_id, frame.transaction_id };
            auto it = requests.find(key);
            if (it == requests.end()) {
                return;
            }
            it->second.remote_control_channel = channel_id;

            if (!frame.message.empty()) {
                try {
                    const auto message = SplitControlMessage(frame.message);
                    switch (message.type) {
                        case ControlMessageType::kFetchOk: {
                            const auto ok = DecodeFetchOk(message.payload);
                            it->second.deadline.reset();
                            DeliverResponseLocked(it->second,
                                                  FetchAccepted{ .largest_location = ok.end_location,
                                                                 .publisher_group_order = ok.publisher_group_order,
                                                                 .end_of_track = ok.end_of_track },
                                                  deferred);
                            if (it->second.data_finished) {
                                FinishRequestLocked(key, it->second.data_reset, deferred);
                                return;
                            }
                            break;
                        }
                        case ControlMessageType::kRequestError: {
                            const auto error = DecodeRequestError(message.payload);
                            DeliverResponseLocked(
                              it->second, FetchRejected{ error.error_code, error.reason }, deferred);
                            FinishRequestLocked(key, false, deferred);
                            return;
                        }
                        default:
                            throw quicr::messages::ProtocolViolationException("Unexpected response control message");
                    }
                } catch (const std::exception& e) {
                    FailRequestLocked(key, quicr::ErrorCode::kInternalError, e.what(), deferred);
                    return;
                }
            }

            if (frame.Reset()) {
                FailRequestLocked(key, quicr::ErrorCode::kInternalError, "Origin relay reset the fetch", deferred);
                return;
            }

            if (frame.End()) {
                auto& request = it->second;
                request.remote_ended = true;
                if (!request.response_delivered) {
                    FailRequestLocked(
                      key, quicr::ErrorCode::kInternalError, "Origin relay ended the fetch without a response", deferred);
                    return;
                }
                if (!request.data_channel.has_value() && !request.data_finished) {
                    request.deadline = Clock::now() + timeouts.data;
                }
            }
        }

        /**
         * @brief Bytes on a fetch data channel
         *
         * @param[out] objects    Objects decoded from these bytes, for on_object once the lock is released
         * @param[out] request_key Fetch the objects belong to
         */
        void HandleDataLocked(std::uint64_t node_id,
                              std::uint64_t channel_id,
                              bool is_new_channel,
                              const std::shared_ptr<const std::vector<std::uint8_t>>& data,
                              std::vector<quicr::messages::ResolvedFetchObject>& objects,
                              std::optional<TransactionKey>& request_key,
                              Deferred& deferred)
        {
            auto it = in_data.find(channel_id);
            if (it == in_data.end()) {
                if (!is_new_channel) {
                    return;
                }
                it = in_data.emplace(channel_id, InData{ node_id, {}, std::nullopt }).first;
            }

            auto& in = it->second;
            if (data && !data->empty()) {
                in.reader.Push(*data);
            }

            try {
                if (!in.transaction_id.has_value()) {
                    const auto request_id = in.reader.RequestId();
                    if (!request_id.has_value()) {
                        return;
                    }

                    const auto request_it = requests.find({ node_id, *request_id });
                    if (request_it == requests.end() || request_it->second.data_channel.has_value() ||
                        request_it->second.data_finished) {
                        SPDLOG_LOGGER_DEBUG(logger,
                                            "Stopping fetch channel {} from node {} for unknown fetch {}",
                                            channel_id,
                                            moq::fabric::FormatNodeId(node_id),
                                            *request_id);
                        channels.CloseNodeChannel(channel_id, false);
                        in_data.erase(it);
                        return;
                    }

                    in.transaction_id = *request_id;
                    request_it->second.data_channel = channel_id;
                    request_it->second.deadline.reset();
                    in.reader.SetGroupOrder(request_it->second.request.group_order);
                }

                while (auto object = in.reader.Next()) {
                    objects.push_back(std::move(*object));
                }
                request_key = TransactionKey{ node_id, *in.transaction_id };
            } catch (const std::exception& e) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Stopping fetch channel {} from node {}: {}",
                                   channel_id,
                                   moq::fabric::FormatNodeId(node_id),
                                   e.what());
                objects.clear();
                channels.CloseNodeChannel(channel_id, false);
                const auto transaction_id = in.transaction_id;
                in_data.erase(it);
                if (transaction_id.has_value()) {
                    const TransactionKey key{ node_id, *transaction_id };
                    if (const auto request_it = requests.find(key); request_it != requests.end()) {
                        request_it->second.data_channel.reset();
                        FailRequestLocked(key, quicr::ErrorCode::kInternalError, "Malformed fetch data", deferred);
                    }
                }
            }
        }

        void DataChannelClosedLocked(std::uint64_t channel_id, bool reset, Deferred& deferred)
        {
            const auto it = in_data.find(channel_id);
            if (it == in_data.end()) {
                return;
            }

            const auto node_id = it->second.node_id;
            const auto transaction_id = it->second.transaction_id;
            in_data.erase(it);
            if (!transaction_id.has_value()) {
                return;
            }

            const TransactionKey key{ node_id, *transaction_id };
            const auto request_it = requests.find(key);
            if (request_it == requests.end()) {
                return;
            }

            auto& request = request_it->second;
            request.data_finished = true;
            request.data_reset = reset;
            request.data_channel.reset();

            // FETCH_OK travels on the control channel, which can arrive after the data channel ends.
            if (request.response_delivered) {
                FinishRequestLocked(key, reset, deferred);
            }
        }

        // -- Origin -------------------------------------------------------------------------------------

        std::map<TransactionKey, Response>::iterator FindResponseLocked(const TransactionKey& key, std::uint64_t serial)
        {
            const auto it = responses.find(key);
            if (it == responses.end() || it->second.serial != serial) {
                return responses.end();
            }
            return it;
        }

        /// A frame for a fetch a remote relay sent to this node.
        void HandleRequestFrameLocked(std::uint64_t node_id,
                                      std::uint64_t channel_id,
                                      const TransactionFrame& frame,
                                      Deferred& deferred)
        {
            const TransactionKey key{ node_id, frame.transaction_id };
            const HalfKey half{ node_id, frame.transaction_id, false };

            if (!frame.message.empty()) {
                FetchMessage fetch;
                try {
                    const auto message = SplitControlMessage(frame.message);
                    if (message.type != ControlMessageType::kFetch) {
                        throw quicr::messages::ProtocolViolationException("Unexpected request control message");
                    }
                    fetch = DecodeFetch(message.payload);
                } catch (const std::exception& e) {
                    SPDLOG_LOGGER_WARN(logger,
                                       "Rejecting transaction {} from node {}: {}",
                                       frame.transaction_id,
                                       moq::fabric::FormatNodeId(node_id),
                                       e.what());
                    CancelResponseLocked(key, deferred);
                    SendFrameLocked(half,
                                    kTransactionEnd | kTransactionResponder,
                                    EncodeRequestError({ quicr::ErrorCode::kNotSupported, 0, e.what() }),
                                    deferred);
                    return;
                }

                // A transaction id the requester has reused belongs to a fetch it no longer tracks.
                CancelResponseLocked(key, deferred);

                Response response;
                response.serial = next_serial++;
                response.request = FetchRequest{ .track_full_name = fetch.track_full_name,
                                                 .priority = fetch.priority,
                                                 .group_order =
                                                   fetch.group_order.value_or(quicr::messages::GroupOrder::kAscending),
                                                 .start = fetch.start,
                                                 .end = fetch.end };
                response.remote_control_channel = channel_id;
                response.remote_ended = frame.End();

                const auto serial = response.serial;
                const auto request = response.request;
                responses.emplace(key, std::move(response));

                SPDLOG_LOGGER_DEBUG(logger,
                                    "Fetch {} from node {} for {} start {}:{} end group {}",
                                    frame.transaction_id,
                                    moq::fabric::FormatNodeId(node_id),
                                    request.track_full_name.NamespaceStr(),
                                    request.start.group,
                                    request.start.object,
                                    request.end.group);

                if (!fetch_handler) {
                    RejectLocked(key, serial, quicr::ErrorCode::kNotSupported, "Relay does not answer fetches", deferred);
                    return;
                }

                auto responder = std::shared_ptr<FetchResponder>(
                  new FetchResponder(weak_from_this(), node_id, frame.transaction_id, serial, request));
                deferred.push_back([handler = fetch_handler, responder = std::move(responder)]() mutable {
                    handler(std::move(responder));
                });
                return;
            }

            const auto it = responses.find(key);
            if (it == responses.end()) {
                return;
            }
            it->second.remote_control_channel = channel_id;

            if (frame.Reset()) {
                SPDLOG_LOGGER_DEBUG(logger,
                                    "Fetch {} from node {} cancelled by requester",
                                    frame.transaction_id,
                                    moq::fabric::FormatNodeId(node_id));
                CancelResponseLocked(key, deferred);
                return;
            }

            if (frame.End()) {
                it->second.remote_ended = true;
            }
        }

        /// Drop a response: reset its data channel, reset this node's half, and run its cancel callback.
        void CancelResponseLocked(const TransactionKey& key, Deferred& deferred)
        {
            const auto it = responses.find(key);
            if (it == responses.end()) {
                return;
            }

            auto response = std::move(it->second);
            responses.erase(it);

            if (response.data_channel.has_value()) {
                out_data.erase(*response.data_channel);
                channels.CloseNodeChannel(*response.data_channel, true);
            }

            if (response.local_open) {
                SendFrameLocked(
                  { key.first, key.second, false }, kTransactionReset | kTransactionResponder, {}, deferred);
            }

            if (response.on_cancel) {
                deferred.push_back(std::move(response.on_cancel));
            }
        }

        bool AcceptLocked(const TransactionKey& key,
                          std::uint64_t serial,
                          const FetchAccepted& accepted,
                          Deferred& deferred)
        {
            auto it = FindResponseLocked(key, serial);
            if (it == responses.end() || it->second.responded) {
                return false;
            }

            const auto created = channels.CreateNodeChannel(key.first, DataType::kFetchNewStream, it->second.request.priority);
            if (created.status != NodeChannelStatus::kOk) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Cannot open fetch channel to node {}: status {}",
                                   moq::fabric::FormatNodeId(key.first),
                                   static_cast<int>(created.status));
                RejectLocked(key, serial, quicr::ErrorCode::kInternalError, "No route to requesting relay", deferred);
                return false;
            }

            auto& response = it->second;
            response.responded = true;
            response.writer.emplace(key.second, response.request.group_order);
            response.data_channel = created.channel_id;
            out_data[created.channel_id] = key;

            if (channels.SendToNodeChannel(created.channel_id, Share(response.writer->Header())) !=
                NodeChannelStatus::kOk) {
                response.data_channel.reset();
                out_data.erase(created.channel_id);
                CancelResponseLocked(key, deferred);
                return false;
            }

            const FetchOkMessage ok{ .end_of_track = accepted.end_of_track,
                                     .end_location = accepted.largest_location,
                                     .publisher_group_order = accepted.publisher_group_order };
            if (!SendFrameLocked({ key.first, key.second, false }, kTransactionResponder, EncodeFetchOk(ok), deferred)) {
                CancelResponseLocked(key, deferred);
                return false;
            }

            it = FindResponseLocked(key, serial);
            if (it == responses.end()) {
                return false;
            }
            it->second.local_open = true;
            return true;
        }

        bool RejectLocked(const TransactionKey& key,
                          std::uint64_t serial,
                          quicr::ErrorCode error_code,
                          const std::string& reason,
                          Deferred& deferred)
        {
            const auto it = FindResponseLocked(key, serial);
            if (it == responses.end() || it->second.responded) {
                return false;
            }
            responses.erase(it);

            return SendFrameLocked({ key.first, key.second, false },
                                   kTransactionEnd | kTransactionResponder,
                                   EncodeRequestError({ error_code, 0, reason }),
                                   deferred);
        }

        bool PublishLocked(const TransactionKey& key,
                           std::uint64_t serial,
                           const quicr::ObjectHeaders& headers,
                           quicr::BytesSpan payload,
                           Deferred& deferred)
        {
            const auto it = FindResponseLocked(key, serial);
            if (it == responses.end() || !it->second.writer.has_value() || !it->second.data_channel.has_value()) {
                return false;
            }

            auto& response = it->second;
            quicr::Bytes bytes;
            try {
                bytes = response.writer->Object(headers, headers.priority.value_or(response.request.priority), payload);
            } catch (const std::exception& e) {
                SPDLOG_LOGGER_WARN(logger, "Cannot encode fetch object for node {}: {}", key.first, e.what());
                CancelResponseLocked(key, deferred);
                return false;
            }

            if (channels.SendToNodeChannel(*response.data_channel, Share(std::move(bytes))) != NodeChannelStatus::kOk) {
                out_data.erase(*response.data_channel);
                response.data_channel.reset();
                CancelResponseLocked(key, deferred);
                return false;
            }
            return true;
        }

        bool FinishLocked(const TransactionKey& key, std::uint64_t serial, Deferred& deferred)
        {
            const auto it = FindResponseLocked(key, serial);
            if (it == responses.end()) {
                return false;
            }
            if (!it->second.responded) {
                return RejectLocked(key, serial, quicr::ErrorCode::kDoesNotExist, "No objects", deferred);
            }

            auto response = std::move(it->second);
            responses.erase(it);

            if (response.data_channel.has_value()) {
                out_data.erase(*response.data_channel);
                channels.CloseNodeChannel(*response.data_channel, false);
            }
            if (response.local_open) {
                SendFrameLocked(
                  { key.first, key.second, false }, kTransactionEnd | kTransactionResponder, {}, deferred);
            }
            return true;
        }

        // -- Timer --------------------------------------------------------------------------------------

        void TimerLoop()
        {
            std::unique_lock lock(mutex);
            while (!stopped) {
                cv.wait_for(lock, std::chrono::milliseconds(100), [this] { return stopped; });
                if (stopped) {
                    break;
                }

                const auto now = Clock::now();
                std::vector<TransactionKey> expired;
                for (const auto& [key, request] : requests) {
                    if (request.deadline.has_value() && *request.deadline <= now) {
                        expired.push_back(key);
                    }
                }

                Deferred deferred;
                for (const auto& key : expired) {
                    const auto it = requests.find(key);
                    if (it == requests.end()) {
                        continue;
                    }
                    if (!it->second.response_delivered) {
                        FailRequestLocked(
                          key, quicr::ErrorCode::kTimeout, "Origin relay did not answer the fetch", deferred);
                    } else {
                        SPDLOG_LOGGER_INFO(logger,
                                           "Fetch {} to node {} ended without its data channel",
                                           key.second,
                                           moq::fabric::FormatNodeId(key.first));
                        FinishRequestLocked(key, true, deferred);
                    }
                }

                if (!deferred.empty()) {
                    lock.unlock();
                    RunDeferred(deferred);
                    lock.lock();
                }
            }
        }
    };

    // -- FetchResponder -------------------------------------------------------------------------------------

    FetchResponder::FetchResponder(std::weak_ptr<void> transport,
                                   std::uint64_t node_id,
                                   std::uint64_t transaction_id,
                                   std::uint64_t serial,
                                   FetchRequest request)
      : transport_(std::move(transport))
      , node_id_(node_id)
      , transaction_id_(transaction_id)
      , serial_(serial)
      , request_(std::move(request))
    {
    }

    namespace {
        template<typename State, typename Fn>
        auto WithState(const std::weak_ptr<void>& transport, Fn&& fn) -> decltype(fn(std::declval<State&>(),
                                                                                  std::declval<Deferred&>()))
        {
            using Result = decltype(fn(std::declval<State&>(), std::declval<Deferred&>()));
            const auto state = std::static_pointer_cast<State>(transport.lock());
            if (!state) {
                return Result{};
            }

            Deferred deferred;
            Result result{};
            {
                std::lock_guard lock(state->mutex);
                if (!state->stopped) {
                    result = fn(*state, deferred);
                }
            }
            RunDeferred(deferred);
            return result;
        }
    }

    FetchResponder::~FetchResponder()
    {
        WithState<PeerFetchTransport::State>(transport_, [this](auto& state, Deferred& deferred) {
            const TransactionKey key{ node_id_, transaction_id_ };
            const auto it = state.FindResponseLocked(key, serial_);
            if (it == state.responses.end()) {
                return false;
            }
            if (!it->second.responded) {
                return state.RejectLocked(
                  key, serial_, quicr::ErrorCode::kInternalError, "Relay dropped the fetch", deferred);
            }
            it->second.on_cancel = nullptr;
            state.CancelResponseLocked(key, deferred);
            return true;
        });
    }

    bool FetchResponder::Accept(const FetchAccepted& accepted)
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.AcceptLocked({ node_id_, transaction_id_ }, serial_, accepted, deferred);
        });
    }

    bool FetchResponder::Reject(quicr::ErrorCode error_code, const std::string& reason)
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.RejectLocked({ node_id_, transaction_id_ }, serial_, error_code, reason, deferred);
        });
    }

    bool FetchResponder::PublishObject(const quicr::ObjectHeaders& headers, quicr::BytesSpan payload)
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.PublishLocked({ node_id_, transaction_id_ }, serial_, headers, payload, deferred);
        });
    }

    bool FetchResponder::Finish()
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.FinishLocked({ node_id_, transaction_id_ }, serial_, deferred);
        });
    }

    bool FetchResponder::IsActive() const
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred&) {
            return state.FindResponseLocked({ node_id_, transaction_id_ }, serial_) != state.responses.end();
        });
    }

    void FetchResponder::OnCancel(std::function<void()> on_cancel)
    {
        const bool stored = WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred&) {
            const auto it = state.FindResponseLocked({ node_id_, transaction_id_ }, serial_);
            if (it == state.responses.end()) {
                return false;
            }
            it->second.on_cancel = std::move(on_cancel);
            return true;
        });

        if (!stored && on_cancel) {
            on_cancel();
        }
    }

    // -- PeerFetchTransport ---------------------------------------------------------------------------------

    PeerFetchTransport::PeerFetchTransport(NodeChannels& channels,
                                           std::shared_ptr<spdlog::logger> logger,
                                           Timeouts timeouts)
      : state_(std::make_shared<State>(channels, std::move(logger), timeouts))
    {
        state_->timer = std::thread([state = state_.get()] { state->TimerLoop(); });
    }

    PeerFetchTransport::PeerFetchTransport(NodeChannels& channels, std::shared_ptr<spdlog::logger> logger)
      : PeerFetchTransport(channels, std::move(logger), Timeouts{})
    {
    }

    PeerFetchTransport::~PeerFetchTransport()
    {
        Stop();
    }

    void PeerFetchTransport::SetFetchHandler(std::function<void(std::shared_ptr<FetchResponder>)> handler)
    {
        std::lock_guard lock(state_->mutex);
        state_->fetch_handler = std::move(handler);
    }

    std::optional<std::uint64_t> PeerFetchTransport::Fetch(std::uint64_t node_id,
                                                           const FetchRequest& request,
                                                           FetchCallbacks callbacks)
    {
        Deferred deferred;
        std::optional<std::uint64_t> result;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return std::nullopt;
            }

            const auto transaction_id = state_->next_transaction_id++;
            const TransactionKey key{ node_id, transaction_id };

            const FetchMessage fetch{ .request_id = transaction_id,
                                      .track_full_name = request.track_full_name,
                                      .start = request.start,
                                      .end = request.end,
                                      .priority = request.priority,
                                      .group_order = request.group_order };

            if (state_->SendFrameLocked({ node_id, transaction_id, true }, 0, EncodeFetch(fetch), deferred)) {
                auto& entry = state_->requests[key];
                entry.request = request;
                entry.callbacks = std::move(callbacks);
                entry.local_open = true;
                entry.deadline = Clock::now() + state_->timeouts.response;
                result = transaction_id;

                SPDLOG_LOGGER_DEBUG(state_->logger,
                                    "Sent fetch {} to node {} for {} start {}:{} end group {}",
                                    transaction_id,
                                    moq::fabric::FormatNodeId(node_id),
                                    request.track_full_name.NamespaceStr(),
                                    request.start.group,
                                    request.start.object,
                                    request.end.group);
            }
        }
        RunDeferred(deferred);
        return result;
    }

    void PeerFetchTransport::CancelFetch(std::uint64_t node_id, std::uint64_t transaction_id)
    {
        Deferred deferred;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }
            state_->FailRequestLocked(
              { node_id, transaction_id }, quicr::ErrorCode::kInternalError, "Fetch cancelled", deferred);
        }
        RunDeferred(deferred);
    }

    void PeerFetchTransport::OnChannelData(std::uint64_t source_node_id,
                                           std::uint64_t channel_id,
                                           moq::fabric::DataType type,
                                           bool is_new_channel,
                                           std::shared_ptr<const std::vector<std::uint8_t>> data)
    {
        Deferred deferred;
        std::vector<quicr::messages::ResolvedFetchObject> objects;
        std::optional<TransactionKey> request_key;
        std::function<bool(const quicr::ObjectHeaders&, quicr::BytesSpan)> on_object;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }

            switch (type) {
                case DataType::kControlSignaling:
                    state_->HandleControlDataLocked(source_node_id, channel_id, is_new_channel, data, deferred);
                    break;

                case DataType::kFetchNewStream:
                    state_->HandleDataLocked(
                      source_node_id, channel_id, is_new_channel, data, objects, request_key, deferred);
                    if (!objects.empty() && request_key.has_value()) {
                        if (const auto it = state_->requests.find(*request_key); it != state_->requests.end()) {
                            on_object = it->second.callbacks.on_object;
                        }
                    }
                    break;

                default:
                    if (is_new_channel) {
                        SPDLOG_LOGGER_DEBUG(state_->logger,
                                            "Stopping channel {} from node {} with unhandled type {}",
                                            channel_id,
                                            moq::fabric::FormatNodeId(source_node_id),
                                            static_cast<int>(type));
                        state_->channels.CloseNodeChannel(channel_id, false);
                    }
                    break;
            }
        }

        RunDeferred(deferred);

        if (!on_object) {
            return;
        }
        for (const auto& object : objects) {
            if (!on_object(object.headers, object.payload)) {
                CancelFetch(request_key->first, request_key->second);
                break;
            }
        }
    }

    void PeerFetchTransport::OnChannelClosed(std::uint64_t node_id, std::uint64_t channel_id, bool reset)
    {
        Deferred deferred;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }

            if (const auto it = state_->out_control_node.find(channel_id); it != state_->out_control_node.end()) {
                state_->ControlChannelLostLocked(it->second, channel_id, deferred);
            } else if (state_->in_control.contains(channel_id)) {
                state_->InboundControlLostLocked(channel_id, deferred);
            } else if (state_->in_data.contains(channel_id)) {
                state_->DataChannelClosedLocked(channel_id, reset, deferred);
            } else if (const auto data_it = state_->out_data.find(channel_id); data_it != state_->out_data.end()) {
                const auto key = data_it->second;
                state_->out_data.erase(data_it);
                if (const auto response_it = state_->responses.find(key); response_it != state_->responses.end()) {
                    SPDLOG_LOGGER_DEBUG(state_->logger,
                                        "Fetch channel {} to node {} stopped",
                                        channel_id,
                                        moq::fabric::FormatNodeId(node_id));
                    response_it->second.data_channel.reset();
                    state_->CancelResponseLocked(key, deferred);
                }
            }
        }
        RunDeferred(deferred);
    }

    void PeerFetchTransport::Stop()
    {
        decltype(State::requests) requests;
        decltype(State::responses) responses;
        std::function<void(std::shared_ptr<FetchResponder>)> handler;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }
            state_->stopped = true;

            for (const auto& [_, channel] : state_->out_control) {
                state_->channels.CloseNodeChannel(channel.channel_id, true);
            }
            for (const auto& [channel_id, _] : state_->out_data) {
                state_->channels.CloseNodeChannel(channel_id, true);
            }
            for (const auto& [channel_id, _] : state_->in_control) {
                state_->channels.CloseNodeChannel(channel_id, false);
            }
            for (const auto& [channel_id, _] : state_->in_data) {
                state_->channels.CloseNodeChannel(channel_id, false);
            }

            state_->out_control.clear();
            state_->out_control_node.clear();
            state_->in_control.clear();
            state_->in_data.clear();
            state_->out_data.clear();
            requests = std::move(state_->requests);
            responses = std::move(state_->responses);
            handler = std::move(state_->fetch_handler);
        }

        state_->cv.notify_all();
        if (state_->timer.joinable() && state_->timer.get_id() != std::this_thread::get_id()) {
            state_->timer.join();
        }
    }

    std::size_t PeerFetchTransport::ControlChannelCount() const
    {
        std::lock_guard lock(state_->mutex);
        return state_->out_control.size();
    }

    std::size_t PeerFetchTransport::TransactionCount() const
    {
        std::lock_guard lock(state_->mutex);
        return state_->requests.size() + state_->responses.size();
    }

} // namespace laps::peering
