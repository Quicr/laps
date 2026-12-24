// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "peer_fetch.h"

#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

namespace laps::peering {
    using moq::fabric::DataType;
    using moq::fabric::NodeChannelStatus;
    using quicr::messages::ControlMessageType;
    using quicr::messages::ProtocolViolationException;
    using Clock = std::chrono::steady_clock;

    namespace {
        /// LAPS peers in scope 0 only.
        constexpr std::uint64_t kScope = 0;
        /// Bytes a peer can send on one stream ahead of what this end has read.
        constexpr std::uint64_t kStreamWindow = 4 * 1024 * 1024;
        /// Most bytes one write to a stream's own channel carries.
        constexpr std::size_t kMaxChannelWrite = 64 * 1024;

        /// MOQT stream reset codes.
        constexpr std::uint64_t kStreamInternalError = 0x0;
        constexpr std::uint64_t kStreamCancelled = 0x1;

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

        struct SessionKey
        {
            std::uint64_t node_id{ 0 };
            std::uint64_t scope{ 0 };
            /// This relay is the session's MOQT client.
            bool client{ false };

            auto operator<=>(const SessionKey&) const = default;
        };

        /// Objects decoded under the lock, for on_object once it is released.
        struct Delivery
        {
            std::uint64_t node_id{ 0 };
            std::uint64_t fetch_id{ 0 };
            std::function<bool(const quicr::ObjectHeaders&, quicr::BytesSpan)> on_object;
            std::vector<quicr::messages::ResolvedFetchObject> objects;
        };
        using Deliveries = std::vector<Delivery>;

        /**
         * @brief Peer-initiated stream ids of one type that this end has retired
         *
         * @details Frames for a retired stream are dropped instead of opening it again.
         */
        class RetiredStreams
        {
          public:
            explicit RetiredStreams(std::uint64_t first)
              : floor_(first)
            {
            }

            bool Contains(std::uint64_t stream_id) const { return stream_id < floor_ || retired_.contains(stream_id); }

            void Retire(std::uint64_t stream_id)
            {
                if (stream_id < floor_) {
                    return;
                }
                retired_.insert(stream_id);
                while (retired_.erase(floor_) > 0) {
                    floor_ += 4;
                }
            }

          private:
            std::uint64_t floor_;
            std::set<std::uint64_t> retired_;
        };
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
        /// Callbacks the timer thread runs, for calls that must not run them inline.
        Deferred posted;

        std::uint64_t next_fetch_id{ 1 };
        std::uint64_t next_serial{ 1 };
        std::function<void(std::shared_ptr<FetchResponder>)> fetch_handler;

        /// One direction or both of a stream in a session.
        struct Stream
        {
            // Send side
            quicr::Bytes pending; ///< Bytes waiting for flow control credit
            std::uint64_t sent{ 0 };
            std::uint64_t send_limit{ 0 };
            bool fin_queued{ false };
            bool send_done{ false };                  ///< FIN or RESET_STREAM sent, or this end does not send
            std::optional<std::uint64_t> out_channel; ///< Own channel of a unidirectional stream this end sends

            // Receive side
            std::uint64_t received{ 0 };
            std::uint64_t receive_limit{ kStreamWindow };
            bool receive_done{ false };              ///< FIN or reset received, stopped, or the peer does not send
            std::optional<std::uint64_t> in_channel; ///< Own channel of a unidirectional stream the peer sends
            ControlMessageReader messages;
            std::optional<FetchStreamReader> objects;

            std::optional<std::uint64_t> fetch_id; ///< Requester: the fetch the stream carries
            std::optional<std::uint64_t> response; ///< Origin: the serial of the response the stream carries
        };

        struct Session
        {
            Session(std::uint64_t id, SessionKey session_key)
              : serial(id)
              , key(session_key)
              , next_bidi(key.client ? 0 : 1)
              , next_uni(key.client ? 2 : 3)
              , next_request_id(key.client ? 0 : 1)
              , peer_bidi(key.client ? 1 : 0)
              , peer_uni(key.client ? 3 : 2)
            {
            }

            std::uint64_t serial;
            SessionKey key;
            /// A client session runs in draft-18, a server session in its client's version.
            std::uint64_t moqt_version{ kMoqtVersionDraft18 };
            std::optional<std::uint64_t> control_out;
            std::optional<std::uint64_t> control_in;
            qmux::RecordReader reader;
            std::optional<qmux::TransportParameters> peer_params;
            bool peer_setup{ false };
            std::optional<std::uint64_t> peer_control_stream;
            std::uint64_t next_bidi;
            std::uint64_t next_uni;
            std::uint64_t next_request_id;
            RetiredStreams peer_bidi;
            RetiredStreams peer_uni;
            std::map<std::uint64_t, Stream> streams;
            /// Frames that take no stream credit, sent ahead of stream data.
            std::vector<qmux::Frame> control_frames;
            /// Requester: request id to fetch id
            std::map<std::uint64_t, std::uint64_t> request_fetch;
            std::optional<Clock::time_point> idle_deadline;

            bool PeerInitiated(std::uint64_t stream_id) const { return IsServerStream(stream_id) == key.client; }

            RetiredStreams& Retired(std::uint64_t stream_id) { return IsUniStream(stream_id) ? peer_uni : peer_bidi; }

            std::uint64_t OpenStream(bool uni)
            {
                auto& next = uni ? next_uni : next_bidi;
                const auto id = next;
                next += 4;
                return id;
            }

            /// Initial send window the peer granted for a stream, from its transport parameters.
            std::uint64_t InitialSendLimit(std::uint64_t stream_id) const
            {
                if (!peer_params.has_value()) {
                    return 0;
                }
                if (IsUniStream(stream_id)) {
                    return peer_params->max_stream_data_uni;
                }
                // The peer's limits are relative to the peer, so a stream this end opened is remote to it.
                return PeerInitiated(stream_id) ? peer_params->max_stream_data_bidi_local
                                                : peer_params->max_stream_data_bidi_remote;
            }

            Stream& AddStream(std::uint64_t stream_id)
            {
                auto& stream = streams[stream_id];
                stream.send_limit = InitialSendLimit(stream_id);
                if (IsUniStream(stream_id)) {
                    (PeerInitiated(stream_id) ? stream.send_done : stream.receive_done) = true;
                }
                return stream;
            }
        };
        std::map<SessionKey, Session> sessions;

        enum class RouteKind
        {
            kControlOut,
            kControlIn,
            kStreamOut,
            kStreamIn,
        };

        struct Route
        {
            SessionKey key;
            std::uint64_t session{ 0 };
            RouteKind kind{ RouteKind::kControlOut };
            std::uint64_t stream_id{ 0 };
        };
        std::map<std::uint64_t, Route> routes; ///< By channel id

        /// Inbound channel whose preamble has not all arrived
        struct PendingChannel
        {
            std::uint64_t node_id{ 0 };
            quicr::Bytes bytes;
        };
        std::map<std::uint64_t, PendingChannel> pending_channels;

        /// A fetch this node sent
        struct Request
        {
            SessionKey key;
            std::uint64_t session{ 0 };
            std::uint64_t request_id{ 0 };
            std::uint64_t stream_id{ 0 };
            FetchRequest request;
            FetchCallbacks callbacks;
            bool response_delivered{ false };
            bool remote_ended{ false };
            bool data_finished{ false };
            bool data_reset{ false };
            std::optional<std::uint64_t> data_stream;
            /// Objects that arrived ahead of FETCH_OK
            std::vector<quicr::messages::ResolvedFetchObject> early_objects;
            std::optional<Clock::time_point> deadline;
        };
        std::map<std::uint64_t, Request> requests; ///< By fetch id

        /// A fetch a remote node sent to this node
        struct Response
        {
            SessionKey key;
            std::uint64_t session{ 0 };
            std::uint64_t request_id{ 0 };
            std::uint64_t stream_id{ 0 };
            FetchRequest request;
            bool responded{ false };
            std::optional<std::uint64_t> data_stream;
            std::optional<FetchStreamWriter> writer;
            std::function<void()> on_cancel;
        };
        std::map<std::uint64_t, Response> responses; ///< By serial

        // -- Sessions -----------------------------------------------------------------------------------

        Session* FindSession(const SessionKey& key, std::uint64_t serial)
        {
            const auto it = sessions.find(key);
            if (it == sessions.end() || it->second.serial != serial) {
                return nullptr;
            }
            return &it->second;
        }

        /// Open this end's control channel: preamble, transport parameters, then SETUP once the peer allows it.
        bool StartSessionLocked(Session& session)
        {
            const auto created =
              channels.CreateNodeChannel(session.key.node_id, DataType::kControlSignaling, kControlPriority);
            if (created.status != NodeChannelStatus::kOk) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Cannot open control channel to node {}: status {}",
                                   moq::fabric::FormatNodeId(session.key.node_id),
                                   static_cast<int>(created.status));
                return false;
            }
            session.control_out = created.channel_id;
            routes[created.channel_id] = Route{ session.key, session.serial, RouteKind::kControlOut, 0 };

            auto bytes = ChannelPreamble{ .from_client = session.key.client,
                                          .control = true,
                                          .scope = session.key.scope,
                                          .moqt_version = session.moqt_version }
                           .Encode();
            qmux::RecordWriter records;
            records.Add(qmux::TransportParameters{ .max_stream_data_bidi_local = kStreamWindow,
                                                   .max_stream_data_bidi_remote = kStreamWindow,
                                                   .max_stream_data_uni = kStreamWindow });
            const auto params = records.Take();
            bytes.insert(bytes.end(), params.begin(), params.end());
            if (channels.SendToNodeChannel(created.channel_id, Share(std::move(bytes))) != NodeChannelStatus::kOk) {
                return false;
            }

            session.AddStream(session.OpenStream(true)).pending = EncodeSetup();
            return true;
        }

        Session* OpenClientSessionLocked(std::uint64_t node_id, Deferred& deferred)
        {
            const SessionKey key{ node_id, kScope, true };
            auto& session = sessions.try_emplace(key, next_serial++, key).first->second;
            if (!StartSessionLocked(session)) {
                EndSessionLocked(key, session.serial, false, "Cannot open control channel", deferred);
                return nullptr;
            }
            SPDLOG_LOGGER_DEBUG(
              logger, "Opened MOQT session {} to node {}", session.serial, moq::fabric::FormatNodeId(node_id));
            return &session;
        }

        /// A peer's control channel opens a session this relay serves.
        void AcceptSessionLocked(std::uint64_t node_id,
                                 std::uint64_t channel_id,
                                 const ChannelPreamble& preamble,
                                 Deferred& deferred)
        {
            if (!IsAnsweredMoqtVersion(preamble.moqt_version) || preamble.scope != kScope) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Refusing MOQT session from node {}: version {:#x} scope {}, this relay answers "
                                   "versions {:#x} and {:#x} in scope {}",
                                   moq::fabric::FormatNodeId(node_id),
                                   preamble.moqt_version,
                                   preamble.scope,
                                   kMoqtVersionDraft18,
                                   kMoqtVersionDraft22,
                                   kScope);
                channels.CloseNodeChannel(channel_id, false);
                return;
            }

            const SessionKey key{ node_id, preamble.scope, false };
            if (const auto it = sessions.find(key); it != sessions.end()) {
                EndSessionLocked(key, it->second.serial, false, "Requesting relay opened a new session", deferred);
            }

            auto& session = sessions.try_emplace(key, next_serial++, key).first->second;
            session.moqt_version = preamble.moqt_version;
            session.control_in = channel_id;
            routes[channel_id] = Route{ key, session.serial, RouteKind::kControlIn, 0 };
            if (!StartSessionLocked(session)) {
                EndSessionLocked(key, session.serial, false, "Cannot open control channel", deferred);
                return;
            }
            SPDLOG_LOGGER_DEBUG(logger,
                                "Accepted MOQT session {} from node {} in version {:#x}",
                                session.serial,
                                moq::fabric::FormatNodeId(node_id),
                                session.moqt_version);
        }

        /**
         * @brief End a session: close its channels, fail its fetches, and cancel its responses
         *
         * @param key Taken by value: callers may pass the key of the session this erases
         * @param graceful Finish the control channel instead of resetting it
         */
        void EndSessionLocked(SessionKey key,
                              std::uint64_t serial,
                              bool graceful,
                              const std::string& reason,
                              Deferred& deferred)
        {
            const auto it = sessions.find(key);
            if (it == sessions.end() || it->second.serial != serial) {
                return;
            }
            auto session = std::move(it->second);
            sessions.erase(it);

            if (!graceful) {
                SPDLOG_LOGGER_INFO(logger,
                                   "MOQT session {} with node {} ended: {}",
                                   serial,
                                   moq::fabric::FormatNodeId(key.node_id),
                                   reason);
            }

            const auto close = [this](std::optional<std::uint64_t> channel_id, bool reset) {
                if (channel_id.has_value()) {
                    routes.erase(*channel_id);
                    channels.CloseNodeChannel(*channel_id, reset);
                }
            };
            close(session.control_out, !graceful);
            close(session.control_in, false);
            for (const auto& [_, stream] : session.streams) {
                close(stream.out_channel, true);
                close(stream.in_channel, false);
            }

            std::vector<std::uint64_t> failed;
            for (const auto& [fetch_id, request] : requests) {
                if (request.key == key && request.session == serial) {
                    failed.push_back(fetch_id);
                }
            }
            for (const auto fetch_id : failed) {
                FailRequestLocked(fetch_id, quicr::ErrorCode::kInternalError, "Session to origin relay closed", deferred);
            }

            std::vector<std::uint64_t> cancelled;
            for (const auto& [response_serial, response] : responses) {
                if (response.key == key && response.session == serial) {
                    cancelled.push_back(response_serial);
                }
            }
            for (const auto response_serial : cancelled) {
                CancelResponseLocked(response_serial, deferred);
            }
        }

        /// Close a client session that no fetch uses.
        void IdleCheckLocked(Session& session, Deferred& deferred)
        {
            if (!session.key.client || !session.request_fetch.empty()) {
                return;
            }
            if (timeouts.session_idle.count() == 0) {
                SPDLOG_LOGGER_DEBUG(logger,
                                    "Closing idle MOQT session {} to node {}",
                                    session.serial,
                                    moq::fabric::FormatNodeId(session.key.node_id));
                EndSessionLocked(session.key, session.serial, true, "idle", deferred);
                return;
            }
            if (!session.idle_deadline.has_value()) {
                session.idle_deadline = Clock::now() + timeouts.session_idle;
            }
        }

        // -- Sending ------------------------------------------------------------------------------------

        /**
         * @brief Write what the session's streams have queued, as their flow control allows
         *
         * @details Frames without stream data go first. A requester holds its request streams until the peer's
         *      SETUP has arrived. The key is taken by value, as a stopped stream can erase the response holding it.
         */
        void FlushLocked(SessionKey key, std::uint64_t serial, Deferred& deferred)
        {
            auto* session = FindSession(key, serial);
            if (session == nullptr || !session->control_out.has_value()) {
                return;
            }

            qmux::RecordWriter records;
            for (const auto& frame : session->control_frames) {
                records.Add(frame);
            }
            session->control_frames.clear();

            std::vector<std::uint64_t> stopped;
            std::vector<std::uint64_t> finished;
            if (session->peer_params.has_value()) {
                for (auto& [stream_id, stream] : session->streams) {
                    if (stream.send_done && stream.receive_done) {
                        finished.push_back(stream_id);
                        continue;
                    }
                    if (stream.send_done || (stream.pending.empty() && !stream.fin_queued)) {
                        continue;
                    }
                    if (key.client && !IsUniStream(stream_id) && !session->peer_setup) {
                        continue;
                    }

                    const bool own_channel = stream.out_channel.has_value();
                    while (!stream.send_done) {
                        const auto credit = stream.send_limit - std::min(stream.send_limit, stream.sent);
                        const auto size = std::min<std::uint64_t>(
                          { stream.pending.size(), credit, own_channel ? kMaxChannelWrite : qmux::kMaxStreamChunk });
                        if (size == 0 && !stream.pending.empty()) {
                            break;
                        }

                        quicr::Bytes chunk(stream.pending.begin(), stream.pending.begin() + static_cast<std::ptrdiff_t>(size));
                        stream.pending.erase(stream.pending.begin(), stream.pending.begin() + static_cast<std::ptrdiff_t>(size));
                        const bool fin = stream.fin_queued && stream.pending.empty();
                        stream.sent += size;

                        if (own_channel) {
                            if (!chunk.empty() &&
                                channels.SendToNodeChannel(*stream.out_channel, Share(std::move(chunk))) !=
                                  NodeChannelStatus::kOk) {
                                stopped.push_back(stream_id);
                                break;
                            }
                            if (fin) {
                                routes.erase(*stream.out_channel);
                                channels.CloseNodeChannel(*stream.out_channel, false);
                                stream.out_channel.reset();
                            }
                        } else {
                            records.Add(qmux::Stream{ stream_id, std::move(chunk), fin });
                        }

                        if (fin) {
                            stream.send_done = true;
                        }
                        if (stream.pending.empty()) {
                            break;
                        }
                    }

                    if (stream.send_done && stream.receive_done) {
                        finished.push_back(stream_id);
                    }
                }
            }

            for (const auto stream_id : finished) {
                RetireStreamLocked(*session, stream_id);
            }

            if (!records.Empty() &&
                channels.SendToNodeChannel(*session->control_out, Share(records.Take())) != NodeChannelStatus::kOk) {
                EndSessionLocked(key, serial, false, "Control channel lost", deferred);
                return;
            }

            for (const auto stream_id : stopped) {
                auto* current = FindSession(key, serial);
                if (current == nullptr) {
                    return;
                }
                const auto it = current->streams.find(stream_id);
                if (it == current->streams.end() || !it->second.out_channel.has_value()) {
                    continue;
                }
                routes.erase(*it->second.out_channel);
                it->second.out_channel.reset();
                it->second.send_done = true;
                StopSendingLocked(*current, stream_id, deferred);

                // StopSendingLocked can end the session.
                current = FindSession(key, serial);
                if (current == nullptr) {
                    return;
                }
                if (const auto done = current->streams.find(stream_id);
                    done != current->streams.end() && done->second.receive_done) {
                    RetireStreamLocked(*current, stream_id);
                }
            }
        }

        /// Forget a stream whose two directions are over.
        void RetireStreamLocked(Session& session, std::uint64_t stream_id)
        {
            const auto it = session.streams.find(stream_id);
            if (it == session.streams.end()) {
                return;
            }
            for (const auto channel : { it->second.out_channel, it->second.in_channel }) {
                if (channel.has_value()) {
                    routes.erase(*channel);
                }
            }
            if (session.PeerInitiated(stream_id)) {
                session.Retired(stream_id).Retire(stream_id);
            }
            session.streams.erase(it);
        }

        /// Abort this end's sending on a stream: RESET_STREAM on the control channel, or reset its own channel.
        void ResetSendLocked(Session& session, Stream& stream, std::uint64_t stream_id, std::uint64_t code)
        {
            if (stream.send_done) {
                return;
            }
            stream.send_done = true;
            stream.pending.clear();
            if (stream.out_channel.has_value()) {
                routes.erase(*stream.out_channel);
                channels.CloseNodeChannel(*stream.out_channel, true);
                stream.out_channel.reset();
                return;
            }
            if (stream.sent > 0) {
                session.control_frames.push_back(qmux::ResetStream{ stream_id, code, stream.sent });
            }
        }

        /// Ask the peer to stop sending on a stream: STOP_SENDING, or stop its own channel.
        void StopReceiveLocked(Session& session, Stream& stream, std::uint64_t stream_id, std::uint64_t code)
        {
            if (stream.receive_done) {
                return;
            }
            stream.receive_done = true;
            if (stream.in_channel.has_value()) {
                routes.erase(*stream.in_channel);
                channels.CloseNodeChannel(*stream.in_channel, false);
                stream.in_channel.reset();
                return;
            }
            session.control_frames.push_back(qmux::StopSending{ stream_id, code });
        }

        /// Reset both directions of a stream and forget it.
        void AbortStreamLocked(Session& session, std::uint64_t stream_id, std::uint64_t code)
        {
            const auto it = session.streams.find(stream_id);
            if (it == session.streams.end()) {
                return;
            }
            const bool opened = it->second.sent > 0 || it->second.out_channel.has_value() ||
                                it->second.received > 0 || it->second.in_channel.has_value();
            if (opened) {
                ResetSendLocked(session, it->second, stream_id, code);
                StopReceiveLocked(session, it->second, stream_id, code);
            }
            RetireStreamLocked(session, stream_id);
        }

        // -- Receiving ----------------------------------------------------------------------------------

        void HandleChannelDataLocked(std::uint64_t node_id,
                                     std::uint64_t channel_id,
                                     bool is_new_channel,
                                     std::span<const std::uint8_t> data,
                                     Deliveries& deliveries,
                                     Deferred& deferred)
        {
            auto route_it = routes.find(channel_id);
            quicr::Bytes rest;
            if (route_it == routes.end()) {
                auto pending_it = pending_channels.find(channel_id);
                if (pending_it == pending_channels.end()) {
                    if (!is_new_channel) {
                        return;
                    }
                    pending_it = pending_channels.emplace(channel_id, PendingChannel{ node_id, {} }).first;
                }

                auto& bytes = pending_it->second.bytes;
                bytes.insert(bytes.end(), data.begin(), data.end());
                const auto decoded = DecodeChannelPreamble(bytes);
                if (decoded.status == DecodedPreamble::Status::kNeedMore && bytes.size() < ChannelPreamble::kMaxSize) {
                    return;
                }
                if (decoded.status != DecodedPreamble::Status::kOk) {
                    SPDLOG_LOGGER_WARN(logger,
                                       "Stopping channel {} from node {}: no valid channel preamble",
                                       channel_id,
                                       moq::fabric::FormatNodeId(node_id));
                    pending_channels.erase(pending_it);
                    channels.CloseNodeChannel(channel_id, false);
                    return;
                }

                rest.assign(bytes.begin() + static_cast<std::ptrdiff_t>(decoded.length), bytes.end());
                pending_channels.erase(pending_it);
                if (!RouteChannelLocked(node_id, channel_id, decoded.preamble, deferred)) {
                    return;
                }
                route_it = routes.find(channel_id);
                if (route_it == routes.end()) {
                    return;
                }
                data = rest;
            }

            const auto route = route_it->second;
            auto* session = FindSession(route.key, route.session);
            if (session == nullptr) {
                return;
            }

            try {
                switch (route.kind) {
                    case RouteKind::kControlIn: {
                        session->reader.Push(data);
                        while (true) {
                            session = FindSession(route.key, route.session);
                            if (session == nullptr) {
                                return;
                            }
                            auto frame = session->reader.Next();
                            if (!frame.has_value()) {
                                break;
                            }
                            HandleFrameLocked(*session, std::move(*frame), deliveries, deferred);
                        }
                        break;
                    }
                    case RouteKind::kStreamIn:
                        HandleStreamDataLocked(*session, route.stream_id, data, false, deliveries, deferred);
                        break;
                    default:
                        return;
                }
            } catch (const std::exception& e) {
                EndSessionLocked(route.key, route.session, false, e.what(), deferred);
                return;
            }

            FlushLocked(route.key, route.session, deferred);
        }

        /// Bind a new inbound channel to its session from its preamble. False when the channel was stopped.
        bool RouteChannelLocked(std::uint64_t node_id,
                                std::uint64_t channel_id,
                                const ChannelPreamble& preamble,
                                Deferred& deferred)
        {
            if (preamble.control && preamble.from_client) {
                AcceptSessionLocked(node_id, channel_id, preamble, deferred);
                return routes.contains(channel_id);
            }

            const SessionKey key{ node_id, preamble.scope, !preamble.from_client };
            const auto it = sessions.find(key);
            const auto refuse = [&](const char* why) {
                SPDLOG_LOGGER_DEBUG(
                  logger, "Stopping channel {} from node {}: {}", channel_id, moq::fabric::FormatNodeId(node_id), why);
                channels.CloseNodeChannel(channel_id, false);
                return false;
            };
            if (it == sessions.end()) {
                return refuse("no session");
            }
            auto& session = it->second;
            if (preamble.moqt_version != session.moqt_version) {
                return refuse("MOQT version differs from its session's");
            }

            if (preamble.control) {
                if (session.control_in.has_value()) {
                    return refuse("session already has a control channel from the peer");
                }
                session.control_in = channel_id;
                routes[channel_id] = Route{ key, session.serial, RouteKind::kControlIn, 0 };
                return true;
            }

            const auto stream_id = preamble.stream_id;
            if (!IsUniStream(stream_id) || !session.PeerInitiated(stream_id) || session.streams.contains(stream_id) ||
                session.Retired(stream_id).Contains(stream_id)) {
                return refuse("not a new unidirectional stream of the peer");
            }
            session.AddStream(stream_id).in_channel = channel_id;
            routes[channel_id] = Route{ key, session.serial, RouteKind::kStreamIn, stream_id };
            return true;
        }

        void HandleFrameLocked(Session& session, qmux::Frame frame, Deliveries& deliveries, Deferred& deferred)
        {
            if (auto* params = std::get_if<qmux::TransportParameters>(&frame)) {
                if (!session.peer_params.has_value()) {
                    session.peer_params = *params;
                    for (auto& [stream_id, stream] : session.streams) {
                        stream.send_limit = std::max(stream.send_limit, session.InitialSendLimit(stream_id));
                    }
                }
                return;
            }

            if (auto* data = std::get_if<qmux::Stream>(&frame)) {
                const auto stream_id = data->stream_id;
                if (IsUniStream(stream_id)) {
                    if (!session.PeerInitiated(stream_id)) {
                        throw ProtocolViolationException("STREAM frame on a unidirectional stream this end opened");
                    }
                    if (!session.peer_control_stream.has_value()) {
                        session.peer_control_stream = stream_id;
                        session.AddStream(stream_id);
                        // Its entry lasts as long as the session. Retiring the id keeps the retired set small.
                        session.Retired(stream_id).Retire(stream_id);
                    }
                }
                if (!session.streams.contains(stream_id)) {
                    if (!session.PeerInitiated(stream_id) || session.Retired(stream_id).Contains(stream_id)) {
                        return;
                    }
                    session.AddStream(stream_id);
                }
                HandleStreamDataLocked(session, stream_id, data->data, data->fin, deliveries, deferred);
                return;
            }

            if (auto* reset = std::get_if<qmux::ResetStream>(&frame)) {
                if (session.streams.contains(reset->stream_id)) {
                    HandleStreamResetLocked(session, reset->stream_id, deferred);
                }
                return;
            }

            if (auto* stop = std::get_if<qmux::StopSending>(&frame)) {
                if (const auto it = session.streams.find(stop->stream_id); it != session.streams.end()) {
                    ResetSendLocked(session, it->second, stop->stream_id, stop->error_code);
                    StopSendingLocked(session, stop->stream_id, deferred);
                }
                return;
            }

            if (auto* max = std::get_if<qmux::MaxStreamData>(&frame)) {
                if (const auto it = session.streams.find(max->stream_id); it != session.streams.end()) {
                    it->second.send_limit = std::max(it->second.send_limit, max->maximum);
                }
                return;
            }

            if (auto* close = std::get_if<qmux::ConnectionClose>(&frame)) {
                throw std::runtime_error("Peer closed the session: " + close->reason);
            }
        }

        void HandleStreamDataLocked(Session& session,
                                    std::uint64_t stream_id,
                                    std::span<const std::uint8_t> data,
                                    bool fin,
                                    Deliveries& deliveries,
                                    Deferred& deferred)
        {
            auto& stream = session.streams.at(stream_id);
            if (stream.receive_done) {
                return;
            }

            stream.received += data.size();
            if (stream.received > stream.receive_limit) {
                throw ProtocolViolationException("Peer exceeded a stream's flow control limit");
            }
            if (!fin && stream.receive_limit - stream.received < kStreamWindow / 2) {
                stream.receive_limit = stream.received + kStreamWindow;
                session.control_frames.push_back(qmux::MaxStreamData{ stream_id, stream.receive_limit });
            }
            if (fin) {
                stream.receive_done = true;
                if (stream.in_channel.has_value()) {
                    routes.erase(*stream.in_channel);
                    stream.in_channel.reset();
                }
            }

            const SessionKey key = session.key;
            const auto serial = session.serial;
            if (stream_id == session.peer_control_stream) {
                HandlePeerControlLocked(session, stream, data, fin);
            } else if (!IsUniStream(stream_id)) {
                if (session.PeerInitiated(stream_id)) {
                    HandleRequestStreamLocked(session, stream_id, data, fin, deferred);
                } else {
                    HandleResponseStreamLocked(session, stream_id, data, fin, deferred);
                }
            } else {
                HandleFetchDataLocked(session, stream_id, data, fin, deliveries, deferred);
            }

            if (auto* current = FindSession(key, serial)) {
                if (const auto it = current->streams.find(stream_id);
                    it != current->streams.end() && it->second.send_done && it->second.receive_done) {
                    RetireStreamLocked(*current, stream_id);
                }
            }
        }

        void HandlePeerControlLocked(Session& session, Stream& stream, std::span<const std::uint8_t> data, bool fin)
        {
            stream.messages.Push(data);
            while (auto message = stream.messages.Next()) {
                if (!session.peer_setup) {
                    if (message->type != ControlMessageType::kSetup) {
                        throw ProtocolViolationException("Control stream does not start with SETUP");
                    }
                    DecodeSetup(message->payload);
                    session.peer_setup = true;
                    continue;
                }
                switch (message->type) {
                    case ControlMessageType::kSetup:
                        throw ProtocolViolationException("Duplicate SETUP");
                    case ControlMessageType::kGoaway:
                        SPDLOG_LOGGER_INFO(logger,
                                           "Node {} sent GOAWAY on MOQT session {}",
                                           moq::fabric::FormatNodeId(session.key.node_id),
                                           session.serial);
                        break;
                    default:
                        SPDLOG_LOGGER_DEBUG(logger,
                                            "Ignoring control message {:#x} on MOQT session {}",
                                            static_cast<std::uint64_t>(message->type),
                                            session.serial);
                        break;
                }
            }
            if (fin) {
                throw ProtocolViolationException("Peer closed its control stream");
            }
        }

        void StopSendingLocked(Session& session, std::uint64_t stream_id, Deferred& deferred)
        {
            const auto it = session.streams.find(stream_id);
            if (it == session.streams.end()) {
                return;
            }
            if (it->second.response.has_value()) {
                CancelResponseLocked(*it->second.response, deferred);
                return;
            }
            if (it->second.fetch_id.has_value()) {
                const auto request_it = requests.find(*it->second.fetch_id);
                if (request_it != requests.end() && !request_it->second.response_delivered) {
                    FailRequestLocked(
                      *it->second.fetch_id, quicr::ErrorCode::kInternalError, "Origin relay stopped the fetch", deferred);
                }
            }
        }

        void HandleStreamResetLocked(Session& session, std::uint64_t stream_id, Deferred& deferred)
        {
            auto& stream = session.streams.at(stream_id);
            if (stream_id == session.peer_control_stream) {
                throw ProtocolViolationException("Peer reset its control stream");
            }
            if (stream.receive_done) {
                return;
            }
            stream.receive_done = true;
            if (stream.in_channel.has_value()) {
                routes.erase(*stream.in_channel);
                stream.in_channel.reset();
            }

            if (stream.response.has_value()) {
                SPDLOG_LOGGER_DEBUG(logger,
                                    "Fetch on stream {} from node {} cancelled by requester",
                                    stream_id,
                                    moq::fabric::FormatNodeId(session.key.node_id));
                CancelResponseLocked(*stream.response, deferred);
                return;
            }
            if (!stream.fetch_id.has_value()) {
                if (stream.send_done) {
                    RetireStreamLocked(session, stream_id);
                }
                return;
            }

            const auto fetch_id = *stream.fetch_id;
            if (IsUniStream(stream_id)) {
                DataFinishedLocked(fetch_id, true, deferred);
                return;
            }

            // After FETCH_OK the data stream decides how the fetch ends.
            auto& request = requests.at(fetch_id);
            if (!request.response_delivered) {
                FailRequestLocked(fetch_id, quicr::ErrorCode::kInternalError, "Origin relay reset the fetch", deferred);
                return;
            }
            request.remote_ended = true;
            if (!request.data_stream.has_value() && !request.data_finished) {
                request.deadline = Clock::now() + timeouts.data;
            }
        }

        // -- Requester ----------------------------------------------------------------------------------

        void DeliverResponseLocked(std::uint64_t fetch_id, Request& request, FetchResponse response, Deferred& deferred)
        {
            if (request.response_delivered) {
                return;
            }
            request.response_delivered = true;
            if (request.callbacks.on_response) {
                deferred.push_back(
                  [on_response = request.callbacks.on_response, response = std::move(response)] { on_response(response); });
            }

            if (!request.early_objects.empty() && std::holds_alternative<FetchAccepted>(response) &&
                request.callbacks.on_object) {
                deferred.push_back([weak_self = weak_from_this(),
                                    fetch_id,
                                    on_object = request.callbacks.on_object,
                                    objects = std::move(request.early_objects)] {
                    for (const auto& object : objects) {
                        if (!on_object(object.headers, object.payload)) {
                            if (const auto self = weak_self.lock()) {
                                self->Cancel(fetch_id);
                            }
                            break;
                        }
                    }
                });
            }
            request.early_objects.clear();
        }

        /// End a fetch this node sent: stop its data stream, end its request stream, and run on_done.
        void FinishRequestLocked(std::uint64_t fetch_id, bool reset, Deferred& deferred)
        {
            const auto it = requests.find(fetch_id);
            if (it == requests.end()) {
                return;
            }

            auto request = std::move(it->second);
            requests.erase(it);
            DeliverResponseLocked(
              fetch_id, request, FetchRejected{ quicr::ErrorCode::kInternalError, "Fetch ended without a response" }, deferred);

            if (auto* session = FindSession(request.key, request.session)) {
                session->request_fetch.erase(request.request_id);

                if (request.data_stream.has_value()) {
                    AbortStreamLocked(*session, *request.data_stream, kStreamCancelled);
                }

                if (const auto stream_it = session->streams.find(request.stream_id); stream_it != session->streams.end()) {
                    auto& stream = stream_it->second;
                    stream.fetch_id.reset();
                    if (stream.sent == 0) {
                        // FETCH was never sent.
                        RetireStreamLocked(*session, request.stream_id);
                    } else if (reset) {
                        AbortStreamLocked(*session, request.stream_id, kStreamCancelled);
                    } else {
                        stream.fin_queued = true;
                        stream.receive_done = true;
                    }
                }

                FlushLocked(request.key, request.session, deferred);
                if (auto* current = FindSession(request.key, request.session)) {
                    IdleCheckLocked(*current, deferred);
                }
            }

            if (request.callbacks.on_done) {
                deferred.push_back([on_done = std::move(request.callbacks.on_done), reset] { on_done(reset); });
            }
        }

        void FailRequestLocked(std::uint64_t fetch_id,
                               quicr::ErrorCode error_code,
                               const std::string& reason,
                               Deferred& deferred)
        {
            const auto it = requests.find(fetch_id);
            if (it == requests.end()) {
                return;
            }

            if (!it->second.response_delivered) {
                SPDLOG_LOGGER_INFO(logger,
                                   "Fetch {} to node {} failed: {}",
                                   fetch_id,
                                   moq::fabric::FormatNodeId(it->second.key.node_id),
                                   reason);
            }
            DeliverResponseLocked(fetch_id, it->second, FetchRejected{ error_code, reason }, deferred);
            FinishRequestLocked(fetch_id, true, deferred);
        }

        /// Bytes on a request stream this node opened: FETCH_OK or REQUEST_ERROR from the origin.
        void HandleResponseStreamLocked(Session& session,
                                        std::uint64_t stream_id,
                                        std::span<const std::uint8_t> data,
                                        bool fin,
                                        Deferred& deferred)
        {
            auto& stream = session.streams.at(stream_id);
            if (!stream.fetch_id.has_value()) {
                return;
            }
            const auto fetch_id = *stream.fetch_id;
            auto request_it = requests.find(fetch_id);
            if (request_it == requests.end()) {
                return;
            }

            stream.messages.Push(data);
            try {
                while (auto message = stream.messages.Next()) {
                    auto& request = request_it->second;
                    switch (message->type) {
                        case ControlMessageType::kFetchOk: {
                            const auto ok = DecodeFetchOk(message->payload);
                            request.deadline.reset();
                            DeliverResponseLocked(fetch_id,
                                                  request,
                                                  FetchAccepted{ .largest_location = ok.end_location,
                                                                 .publisher_group_order = ok.publisher_group_order,
                                                                 .end_of_track = ok.end_of_track },
                                                  deferred);
                            if (request.data_finished) {
                                FinishRequestLocked(fetch_id, request.data_reset, deferred);
                                return;
                            }
                            break;
                        }
                        case ControlMessageType::kRequestError: {
                            const auto error = DecodeRequestError(message->payload);
                            DeliverResponseLocked(fetch_id, request, FetchRejected{ error.error_code, error.reason }, deferred);
                            FinishRequestLocked(fetch_id, false, deferred);
                            return;
                        }
                        default:
                            SPDLOG_LOGGER_DEBUG(logger,
                                                "Ignoring message {:#x} on the request stream of fetch {}",
                                                static_cast<std::uint64_t>(message->type),
                                                fetch_id);
                            break;
                    }
                }
            } catch (const std::exception& e) {
                FailRequestLocked(fetch_id, quicr::ErrorCode::kInternalError, e.what(), deferred);
                return;
            }

            if (fin) {
                auto& request = request_it->second;
                request.remote_ended = true;
                if (!request.response_delivered) {
                    FailRequestLocked(
                      fetch_id, quicr::ErrorCode::kInternalError, "Origin relay ended the fetch without a response", deferred);
                    return;
                }
                if (!request.data_stream.has_value() && !request.data_finished) {
                    request.deadline = Clock::now() + timeouts.data;
                }
            }
        }

        /// Bytes on a fetch data stream from the origin.
        void HandleFetchDataLocked(Session& session,
                                   std::uint64_t stream_id,
                                   std::span<const std::uint8_t> data,
                                   bool fin,
                                   Deliveries& deliveries,
                                   Deferred& deferred)
        {
            auto& stream = session.streams.at(stream_id);
            if (!stream.objects.has_value()) {
                stream.objects.emplace();
            }
            auto& reader = *stream.objects;
            reader.Push(data);

            std::vector<quicr::messages::ResolvedFetchObject> objects;
            try {
                if (!stream.fetch_id.has_value()) {
                    const auto request_id = reader.RequestId();
                    if (!request_id.has_value()) {
                        if (fin) {
                            RetireStreamLocked(session, stream_id);
                        }
                        return;
                    }

                    const auto fetch_it = session.request_fetch.find(*request_id);
                    const auto request_it =
                      fetch_it == session.request_fetch.end() ? requests.end() : requests.find(fetch_it->second);
                    if (request_it == requests.end() || request_it->second.data_stream.has_value() ||
                        request_it->second.data_finished) {
                        SPDLOG_LOGGER_DEBUG(logger,
                                            "Stopping fetch stream {} from node {} for unknown request {}",
                                            stream_id,
                                            moq::fabric::FormatNodeId(session.key.node_id),
                                            *request_id);
                        AbortStreamLocked(session, stream_id, kStreamCancelled);
                        return;
                    }

                    stream.fetch_id = request_it->first;
                    request_it->second.data_stream = stream_id;
                    request_it->second.deadline.reset();
                    reader.SetGroupOrder(request_it->second.request.group_order);
                }

                while (auto object = reader.Next()) {
                    objects.push_back(std::move(*object));
                }
            } catch (const std::exception& e) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Stopping fetch stream {} from node {}: {}",
                                   stream_id,
                                   moq::fabric::FormatNodeId(session.key.node_id),
                                   e.what());
                const auto fetch_id = stream.fetch_id;
                AbortStreamLocked(session, stream_id, kStreamInternalError);
                if (fetch_id.has_value()) {
                    if (const auto request_it = requests.find(*fetch_id); request_it != requests.end()) {
                        request_it->second.data_stream.reset();
                    }
                    FailRequestLocked(*fetch_id, quicr::ErrorCode::kInternalError, "Malformed fetch data", deferred);
                }
                return;
            }

            const auto fetch_id = *stream.fetch_id;
            auto& request = requests.at(fetch_id);
            if (!objects.empty()) {
                if (request.response_delivered) {
                    deliveries.push_back({ session.key.node_id, fetch_id, request.callbacks.on_object, std::move(objects) });
                } else {
                    request.early_objects.insert(request.early_objects.end(),
                                                 std::make_move_iterator(objects.begin()),
                                                 std::make_move_iterator(objects.end()));
                }
            }

            if (fin) {
                DataFinishedLocked(fetch_id, false, deferred);
            }
        }

        void DataFinishedLocked(std::uint64_t fetch_id, bool reset, Deferred& deferred)
        {
            const auto it = requests.find(fetch_id);
            if (it == requests.end()) {
                return;
            }

            auto& request = it->second;
            if (auto* session = FindSession(request.key, request.session); session && request.data_stream.has_value()) {
                if (const auto stream_it = session->streams.find(*request.data_stream);
                    stream_it != session->streams.end()) {
                    stream_it->second.fetch_id.reset();
                    RetireStreamLocked(*session, *request.data_stream);
                }
            }
            request.data_finished = true;
            request.data_reset = reset;
            request.data_stream.reset();

            // FETCH_OK travels on the control channel, which can arrive after the data stream ends.
            if (request.response_delivered) {
                FinishRequestLocked(fetch_id, reset, deferred);
            }
        }

        /**
         * @brief Open a request stream on a client session and write FETCH on it
         *
         * @return The fetch id, without callbacks yet, or nullopt if the write ended the session
         */
        std::optional<std::uint64_t> SendFetchLocked(Session& session, const FetchRequest& request, Deferred& deferred)
        {
            const auto key = session.key;
            const auto serial = session.serial;
            const auto fetch_id = next_fetch_id++;
            const auto request_id = session.next_request_id;
            session.next_request_id += 2;
            const auto stream_id = session.OpenStream(false);
            session.idle_deadline.reset();

            auto& stream = session.AddStream(stream_id);
            stream.fetch_id = fetch_id;
            stream.pending = EncodeFetch({ .request_id = request_id,
                                           .track_full_name = request.track_full_name,
                                           .start = request.start,
                                           .end = request.end,
                                           .priority = request.priority,
                                           .group_order = request.group_order });
            session.request_fetch[request_id] = fetch_id;

            auto& entry = requests[fetch_id];
            entry.key = key;
            entry.session = serial;
            entry.request_id = request_id;
            entry.stream_id = stream_id;
            entry.request = request;
            entry.deadline = Clock::now() + timeouts.response;

            SPDLOG_LOGGER_DEBUG(logger,
                                "Sending fetch {} to node {} as request {} for {} start {}:{} end group {}",
                                fetch_id,
                                moq::fabric::FormatNodeId(key.node_id),
                                request_id,
                                request.track_full_name.NamespaceStr(),
                                request.start.group,
                                request.start.object,
                                request.end.group);

            FlushLocked(key, serial, deferred);
            if (!requests.contains(fetch_id)) {
                return std::nullopt;
            }
            return fetch_id;
        }

        void Cancel(std::uint64_t fetch_id)
        {
            Deferred deferred;
            {
                std::lock_guard lock(mutex);
                if (stopped) {
                    return;
                }
                FailRequestLocked(fetch_id, quicr::ErrorCode::kInternalError, "Fetch cancelled", deferred);
            }
            RunDeferred(deferred);
        }

        // -- Origin -------------------------------------------------------------------------------------

        /// Bytes on a request stream the requester opened: its FETCH.
        void HandleRequestStreamLocked(Session& session,
                                       std::uint64_t stream_id,
                                       std::span<const std::uint8_t> data,
                                       bool fin,
                                       Deferred& deferred)
        {
            auto& stream = session.streams.at(stream_id);
            if (stream.response.has_value() || stream.send_done || stream.sent > 0 || !stream.pending.empty()) {
                // Messages after FETCH, such as REQUEST_UPDATE, are not used between relays.
                return;
            }

            stream.messages.Push(data);
            std::optional<OwnedControlMessage> message;
            FetchMessage fetch;
            try {
                message = stream.messages.Next();
                if (!message.has_value()) {
                    if (fin) {
                        throw ProtocolViolationException("Request stream ended before its request");
                    }
                    return;
                }
                if (message->type != ControlMessageType::kFetch) {
                    throw ProtocolViolationException("Request stream does not start with FETCH");
                }
                fetch = DecodeFetch(message->payload, session.moqt_version);
                if ((fetch.request_id & 1) != 0) {
                    throw ProtocolViolationException("FETCH request id has the server's parity");
                }
            } catch (const std::exception& e) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Rejecting request stream {} from node {}: {}",
                                   stream_id,
                                   moq::fabric::FormatNodeId(session.key.node_id),
                                   e.what());
                stream.pending = EncodeRequestError({ quicr::ErrorCode::kNotSupported, 0, e.what() });
                stream.fin_queued = true;
                StopReceiveLocked(session, stream, stream_id, kStreamCancelled);
                return;
            }

            Response response;
            response.key = session.key;
            response.session = session.serial;
            response.request_id = fetch.request_id;
            response.stream_id = stream_id;
            response.request =
              FetchRequest{ .track_full_name = fetch.track_full_name,
                            .priority = fetch.priority,
                            .group_order = fetch.group_order.value_or(quicr::messages::GroupOrder::kAscending),
                            .start = fetch.start,
                            .end = fetch.end };

            const auto serial = next_serial++;
            const auto request = response.request;
            responses.emplace(serial, std::move(response));
            stream.response = serial;

            SPDLOG_LOGGER_DEBUG(logger,
                                "Fetch {} from node {} for {} start {}:{} end group {}",
                                fetch.request_id,
                                moq::fabric::FormatNodeId(session.key.node_id),
                                request.track_full_name.NamespaceStr(),
                                request.start.group,
                                request.start.object,
                                request.end.group);

            if (!fetch_handler) {
                RejectLocked(serial, quicr::ErrorCode::kNotSupported, "Relay does not answer fetches", deferred);
                return;
            }

            auto responder =
              std::shared_ptr<FetchResponder>(new FetchResponder(weak_from_this(), session.key.node_id, serial, request));
            deferred.push_back([handler = fetch_handler, responder = std::move(responder)]() mutable {
                handler(std::move(responder));
            });
        }

        /// Drop a response: reset its streams and run its cancel callback.
        void CancelResponseLocked(std::uint64_t serial, Deferred& deferred)
        {
            const auto it = responses.find(serial);
            if (it == responses.end()) {
                return;
            }

            auto response = std::move(it->second);
            responses.erase(it);

            if (auto* session = FindSession(response.key, response.session)) {
                if (response.data_stream.has_value()) {
                    AbortStreamLocked(*session, *response.data_stream, kStreamCancelled);
                }
                if (const auto stream_it = session->streams.find(response.stream_id); stream_it != session->streams.end()) {
                    stream_it->second.response.reset();
                    AbortStreamLocked(*session, response.stream_id, kStreamCancelled);
                }
                FlushLocked(response.key, response.session, deferred);
            }

            if (response.on_cancel) {
                deferred.push_back(std::move(response.on_cancel));
            }
        }

        bool AcceptLocked(std::uint64_t serial, const FetchAccepted& accepted, Deferred& deferred)
        {
            auto it = responses.find(serial);
            if (it == responses.end() || it->second.responded) {
                return false;
            }
            auto& response = it->second;
            auto* session = FindSession(response.key, response.session);
            if (session == nullptr) {
                return false;
            }

            const auto created =
              channels.CreateNodeChannel(response.key.node_id, DataType::kFetchNewStream, response.request.priority);
            if (created.status != NodeChannelStatus::kOk) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Cannot open fetch channel to node {}: status {}",
                                   moq::fabric::FormatNodeId(response.key.node_id),
                                   static_cast<int>(created.status));
                RejectLocked(serial, quicr::ErrorCode::kInternalError, "No route to requesting relay", deferred);
                return false;
            }

            const auto data_stream = session->OpenStream(true);
            const auto preamble = ChannelPreamble{ .from_client = false,
                                                   .control = false,
                                                   .scope = response.key.scope,
                                                   .moqt_version = session->moqt_version,
                                                   .stream_id = data_stream }
                                    .Encode();
            if (channels.SendToNodeChannel(created.channel_id, Share(quicr::Bytes(preamble))) != NodeChannelStatus::kOk) {
                channels.CloseNodeChannel(created.channel_id, true);
                CancelResponseLocked(serial, deferred);
                return false;
            }

            response.responded = true;
            response.data_stream = data_stream;
            response.writer.emplace(response.request_id, response.request.group_order);

            auto& stream = session->AddStream(data_stream);
            stream.out_channel = created.channel_id;
            stream.response = serial;
            stream.pending = response.writer->Header();
            routes[created.channel_id] = Route{ response.key, response.session, RouteKind::kStreamOut, data_stream };

            // Draft-22: the requested end, unless the largest object comes first. The last object of a whole
            // end group is not known here, so that end stays the largest object.
            FetchOkMessage ok{ .end_of_track = accepted.end_of_track,
                               .end_location = accepted.largest_location,
                               .publisher_group_order = accepted.publisher_group_order };
            if (const auto& end = response.request.end;
                session->moqt_version == kMoqtVersionDraft22 && end.object.has_value()) {
                const quicr::messages::Location requested_end{ end.group, *end.object };
                if (requested_end < ok.end_location) {
                    ok.end_location = requested_end;
                    ok.end_of_track = false;
                }
            }
            const auto encoded = EncodeFetchOk(ok);
            if (const auto stream_it = session->streams.find(response.stream_id); stream_it != session->streams.end()) {
                auto& pending = stream_it->second.pending;
                pending.insert(pending.end(), encoded.begin(), encoded.end());
            }

            FlushLocked(response.key, response.session, deferred);
            return responses.contains(serial);
        }

        bool RejectLocked(std::uint64_t serial, quicr::ErrorCode error_code, const std::string& reason, Deferred& deferred)
        {
            const auto it = responses.find(serial);
            if (it == responses.end() || it->second.responded) {
                return false;
            }
            const auto response = std::move(it->second);
            responses.erase(it);

            auto* session = FindSession(response.key, response.session);
            if (session == nullptr) {
                return false;
            }
            if (const auto stream_it = session->streams.find(response.stream_id); stream_it != session->streams.end()) {
                auto& stream = stream_it->second;
                stream.response.reset();
                const auto encoded = EncodeRequestError({ error_code, 0, reason });
                stream.pending.insert(stream.pending.end(), encoded.begin(), encoded.end());
                stream.fin_queued = true;
                stream.receive_done = true;
            }
            FlushLocked(response.key, response.session, deferred);
            return true;
        }

        bool PublishLocked(std::uint64_t serial,
                           const quicr::ObjectHeaders& headers,
                           quicr::BytesSpan payload,
                           Deferred& deferred)
        {
            const auto it = responses.find(serial);
            if (it == responses.end() || !it->second.writer.has_value() || !it->second.data_stream.has_value()) {
                return false;
            }
            auto& response = it->second;
            auto* session = FindSession(response.key, response.session);
            if (session == nullptr) {
                return false;
            }
            const auto stream_it = session->streams.find(*response.data_stream);
            if (stream_it == session->streams.end()) {
                return false;
            }

            quicr::Bytes bytes;
            try {
                bytes = response.writer->Object(headers, headers.priority.value_or(response.request.priority), payload);
            } catch (const std::exception& e) {
                SPDLOG_LOGGER_WARN(logger,
                                   "Cannot encode fetch object for node {}: {}",
                                   moq::fabric::FormatNodeId(response.key.node_id),
                                   e.what());
                CancelResponseLocked(serial, deferred);
                return false;
            }

            auto& pending = stream_it->second.pending;
            pending.insert(pending.end(), bytes.begin(), bytes.end());
            FlushLocked(response.key, response.session, deferred);
            return responses.contains(serial);
        }

        bool FinishLocked(std::uint64_t serial, Deferred& deferred)
        {
            const auto it = responses.find(serial);
            if (it == responses.end()) {
                return false;
            }
            if (!it->second.responded) {
                return RejectLocked(serial, quicr::ErrorCode::kDoesNotExist, "No objects", deferred);
            }

            const auto response = std::move(it->second);
            responses.erase(it);

            auto* session = FindSession(response.key, response.session);
            if (session == nullptr) {
                return false;
            }
            for (const auto stream_id : { response.data_stream, std::optional<std::uint64_t>(response.stream_id) }) {
                if (!stream_id.has_value()) {
                    continue;
                }
                if (const auto stream_it = session->streams.find(*stream_id); stream_it != session->streams.end()) {
                    stream_it->second.response.reset();
                    stream_it->second.fin_queued = true;
                    stream_it->second.receive_done = true;
                }
            }
            FlushLocked(response.key, response.session, deferred);
            return true;
        }

        // -- Timer --------------------------------------------------------------------------------------

        void TimerLoop()
        {
            std::unique_lock lock(mutex);
            while (!stopped) {
                cv.wait_for(lock, std::chrono::milliseconds(100), [this] { return stopped || !posted.empty(); });
                if (stopped) {
                    break;
                }

                Deferred deferred = std::move(posted);
                posted.clear();

                const auto now = Clock::now();
                std::vector<std::uint64_t> expired;
                for (const auto& [fetch_id, request] : requests) {
                    if (request.deadline.has_value() && *request.deadline <= now) {
                        expired.push_back(fetch_id);
                    }
                }
                for (const auto fetch_id : expired) {
                    const auto it = requests.find(fetch_id);
                    if (it == requests.end()) {
                        continue;
                    }
                    if (!it->second.response_delivered) {
                        FailRequestLocked(
                          fetch_id, quicr::ErrorCode::kTimeout, "Origin relay did not answer the fetch", deferred);
                    } else {
                        SPDLOG_LOGGER_INFO(logger,
                                           "Fetch {} to node {} ended without its data stream",
                                           fetch_id,
                                           moq::fabric::FormatNodeId(it->second.key.node_id));
                        FinishRequestLocked(fetch_id, true, deferred);
                    }
                }

                std::vector<std::pair<SessionKey, std::uint64_t>> idle;
                for (const auto& [key, session] : sessions) {
                    if (session.idle_deadline.has_value() && *session.idle_deadline <= now &&
                        session.request_fetch.empty()) {
                        idle.emplace_back(key, session.serial);
                    }
                }
                for (const auto& [key, serial] : idle) {
                    SPDLOG_LOGGER_DEBUG(logger,
                                        "Closing idle MOQT session {} to node {}",
                                        serial,
                                        moq::fabric::FormatNodeId(key.node_id));
                    EndSessionLocked(key, serial, true, "idle", deferred);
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
                                   std::uint64_t serial,
                                   FetchRequest request)
      : transport_(std::move(transport))
      , node_id_(node_id)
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
            const auto it = state.responses.find(serial_);
            if (it == state.responses.end()) {
                return false;
            }
            if (!it->second.responded) {
                return state.RejectLocked(serial_, quicr::ErrorCode::kInternalError, "Relay dropped the fetch", deferred);
            }
            it->second.on_cancel = nullptr;
            state.CancelResponseLocked(serial_, deferred);
            return true;
        });
    }

    bool FetchResponder::Accept(const FetchAccepted& accepted)
    {
        return WithState<PeerFetchTransport::State>(
          transport_, [&](auto& state, Deferred& deferred) { return state.AcceptLocked(serial_, accepted, deferred); });
    }

    bool FetchResponder::Reject(quicr::ErrorCode error_code, const std::string& reason)
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.RejectLocked(serial_, error_code, reason, deferred);
        });
    }

    bool FetchResponder::PublishObject(const quicr::ObjectHeaders& headers, quicr::BytesSpan payload)
    {
        return WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred& deferred) {
            return state.PublishLocked(serial_, headers, payload, deferred);
        });
    }

    bool FetchResponder::Finish()
    {
        return WithState<PeerFetchTransport::State>(
          transport_, [&](auto& state, Deferred& deferred) { return state.FinishLocked(serial_, deferred); });
    }

    bool FetchResponder::IsActive() const
    {
        return WithState<PeerFetchTransport::State>(
          transport_, [&](auto& state, Deferred&) { return state.responses.contains(serial_); });
    }

    void FetchResponder::OnCancel(std::function<void()> on_cancel)
    {
        const bool stored = WithState<PeerFetchTransport::State>(transport_, [&](auto& state, Deferred&) {
            const auto it = state.responses.find(serial_);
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
        std::lock_guard lock(state_->mutex);
        if (state_->stopped) {
            return std::nullopt;
        }

        // Callbacks never run inside Fetch: the caller may hold a lock they take.
        Deferred deferred;
        const SessionKey key{ node_id, kScope, true };
        std::optional<std::uint64_t> fetch_id;

        // A reused session's control channel can be gone before its close is reported: retry on a new session.
        for (int attempt = 0; attempt < 2 && !fetch_id.has_value(); ++attempt) {
            const auto session_it = state_->sessions.find(key);
            const bool reused = session_it != state_->sessions.end();
            auto* session = reused ? &session_it->second : state_->OpenClientSessionLocked(node_id, deferred);
            if (session == nullptr) {
                break;
            }
            fetch_id = state_->SendFetchLocked(*session, request, deferred);
            if (!reused) {
                break;
            }
        }
        if (fetch_id.has_value()) {
            state_->requests.at(*fetch_id).callbacks = std::move(callbacks);
        }

        if (!deferred.empty()) {
            state_->posted.insert(state_->posted.end(), deferred.begin(), deferred.end());
            state_->cv.notify_all();
        }
        return fetch_id;
    }

    void PeerFetchTransport::CancelFetch(std::uint64_t node_id, std::uint64_t fetch_id)
    {
        {
            std::lock_guard lock(state_->mutex);
            const auto it = state_->requests.find(fetch_id);
            if (it == state_->requests.end() || it->second.key.node_id != node_id) {
                return;
            }
        }
        state_->Cancel(fetch_id);
    }

    void PeerFetchTransport::OnChannelData(std::uint64_t source_node_id,
                                           std::uint64_t channel_id,
                                           moq::fabric::DataType type,
                                           bool is_new_channel,
                                           std::shared_ptr<const std::vector<std::uint8_t>> data)
    {
        Deferred deferred;
        Deliveries deliveries;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }

            switch (type) {
                case DataType::kControlSignaling:
                case DataType::kFetchNewStream: {
                    const std::span<const std::uint8_t> bytes =
                      data ? std::span<const std::uint8_t>(*data) : std::span<const std::uint8_t>();
                    state_->HandleChannelDataLocked(
                      source_node_id, channel_id, is_new_channel, bytes, deliveries, deferred);
                    break;
                }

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

        for (const auto& delivery : deliveries) {
            if (!delivery.on_object) {
                continue;
            }
            for (const auto& object : delivery.objects) {
                if (!delivery.on_object(object.headers, object.payload)) {
                    CancelFetch(delivery.node_id, delivery.fetch_id);
                    break;
                }
            }
        }
    }

    void PeerFetchTransport::OnChannelClosed(std::uint64_t node_id, std::uint64_t channel_id, bool reset)
    {
        Deferred deferred;
        Deliveries deliveries;
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return;
            }
            if (state_->pending_channels.erase(channel_id) > 0) {
                return;
            }

            const auto route_it = state_->routes.find(channel_id);
            if (route_it == state_->routes.end()) {
                return;
            }
            const auto route = route_it->second;
            state_->routes.erase(route_it);

            auto* session = state_->FindSession(route.key, route.session);
            if (session == nullptr) {
                return;
            }

            using RouteKind = State::RouteKind;
            try {
                switch (route.kind) {
                    case RouteKind::kControlOut:
                        session->control_out.reset();
                        state_->EndSessionLocked(route.key, route.session, false, "Control channel stopped", deferred);
                        break;

                    case RouteKind::kControlIn:
                        session->control_in.reset();
                        state_->EndSessionLocked(
                          route.key, route.session, false, "Peer closed its control channel", deferred);
                        break;

                    case RouteKind::kStreamIn: {
                        const auto it = session->streams.find(route.stream_id);
                        if (it == session->streams.end()) {
                            break;
                        }
                        it->second.in_channel.reset();
                        if (reset) {
                            state_->HandleStreamResetLocked(*session, route.stream_id, deferred);
                        } else {
                            state_->HandleStreamDataLocked(*session, route.stream_id, {}, true, deliveries, deferred);
                        }
                        break;
                    }

                    case RouteKind::kStreamOut: {
                        const auto it = session->streams.find(route.stream_id);
                        if (it == session->streams.end()) {
                            break;
                        }
                        SPDLOG_LOGGER_DEBUG(state_->logger,
                                            "Fetch channel {} to node {} stopped",
                                            channel_id,
                                            moq::fabric::FormatNodeId(node_id));
                        it->second.out_channel.reset();
                        it->second.send_done = true;
                        it->second.pending.clear();
                        state_->StopSendingLocked(*session, route.stream_id, deferred);
                        break;
                    }
                }
            } catch (const std::exception& e) {
                state_->EndSessionLocked(route.key, route.session, false, e.what(), deferred);
            }
            state_->FlushLocked(route.key, route.session, deferred);
        }

        RunDeferred(deferred);
        for (const auto& delivery : deliveries) {
            if (!delivery.on_object) {
                continue;
            }
            for (const auto& object : delivery.objects) {
                if (!delivery.on_object(object.headers, object.payload)) {
                    CancelFetch(delivery.node_id, delivery.fetch_id);
                    break;
                }
            }
        }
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

            for (const auto& [channel_id, route] : state_->routes) {
                const bool outbound = route.kind == State::RouteKind::kControlOut || route.kind == State::RouteKind::kStreamOut;
                state_->channels.CloseNodeChannel(channel_id, outbound);
            }
            for (const auto& [channel_id, _] : state_->pending_channels) {
                state_->channels.CloseNodeChannel(channel_id, false);
            }

            state_->routes.clear();
            state_->pending_channels.clear();
            state_->sessions.clear();
            state_->posted.clear();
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
        std::size_t count = 0;
        for (const auto& [_, session] : state_->sessions) {
            count += session.control_out.has_value();
        }
        return count;
    }

    std::size_t PeerFetchTransport::FetchCount() const
    {
        std::lock_guard lock(state_->mutex);
        return state_->requests.size() + state_->responses.size();
    }

} // namespace laps::peering
