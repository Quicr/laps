// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include <doctest/doctest.h>

#include "peer_control.h"
#include "peer_fetch.h"

#include <deque>
#include <map>
#include <thread>

using namespace laps::peering;
using moq::fabric::DataType;
using moq::fabric::NodeChannelResult;
using moq::fabric::NodeChannelStatus;

namespace {
    quicr::FullTrackName TestTrack()
    {
        return { quicr::TrackNamespace(std::vector<std::string>{ "example", "chat" }), { 'm', 's', 'g' } };
    }

    quicr::Bytes Payload(std::string_view text)
    {
        return { text.begin(), text.end() };
    }

    std::shared_ptr<const std::vector<std::uint8_t>> Share(quicr::Bytes bytes)
    {
        return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
    }

    /**
     * Two nodes joined by node channels. Events queue until Pump, the way the fabric posts them to its
     * connection thread, so a transport never sees a callback from inside one of its own calls.
     */
    class TestFabric
    {
      public:
        class Node : public NodeChannels
        {
          public:
            Node(TestFabric& fabric, std::uint64_t node_id)
              : fabric_(fabric)
              , node_id_(node_id)
            {
            }

            NodeChannelResult CreateNodeChannel(std::uint64_t node_id, DataType type, std::uint8_t) override
            {
                return fabric_.Create(node_id_, node_id, type);
            }

            NodeChannelStatus SendToNodeChannel(std::uint64_t channel_id,
                                                std::shared_ptr<const std::vector<std::uint8_t>> data) override
            {
                return fabric_.Send(node_id_, channel_id, std::move(data));
            }

            NodeChannelStatus CloseNodeChannel(std::uint64_t channel_id, bool reset) override
            {
                return fabric_.Close(node_id_, channel_id, reset);
            }

            /// Null for a node a test drives by hand. What is sent to it is kept in the channel's bytes.
            PeerFetchTransport* transport{ nullptr };

          private:
            TestFabric& fabric_;
            std::uint64_t node_id_;
        };

        struct Channel
        {
            std::uint64_t source{ 0 };
            std::uint64_t destination{ 0 };
            DataType type{ DataType::kControlSignaling };
            bool delivered{ false };
            bool closed{ false };
            bool destination_stopped{ false };
            quicr::Bytes bytes{};
        };

        Node& AddNode(std::uint64_t node_id)
        {
            return *nodes_.emplace(node_id, std::make_unique<Node>(*this, node_id)).first->second;
        }

        /// Deliver queued events until none remain.
        void Pump()
        {
            while (!events_.empty()) {
                auto event = std::move(events_.front());
                events_.pop_front();
                event();
            }
        }

        std::size_t ChannelsCreated(DataType type) const
        {
            std::size_t count = 0;
            for (const auto& [_, channel] : channels_) {
                count += channel.type == type;
            }
            return count;
        }

        std::size_t OpenChannels(DataType type) const
        {
            std::size_t count = 0;
            for (const auto& [_, channel] : channels_) {
                count += channel.type == type && !channel.closed;
            }
            return count;
        }

        /// Close a channel as if its connection dropped. Both ends are told.
        void Drop(std::uint64_t channel_id)
        {
            auto& channel = channels_.at(channel_id);
            channel.closed = true;
            Notify(channel.source, channel_id, true);
            Notify(channel.destination, channel_id, true);
        }

        std::optional<std::uint64_t> FindChannel(std::uint64_t source, DataType type) const
        {
            for (const auto& [id, channel] : channels_) {
                if (channel.source == source && channel.type == type && !channel.closed) {
                    return id;
                }
            }
            return std::nullopt;
        }

        /// Every channel `source` created of `type`, open or not, oldest first.
        std::vector<std::uint64_t> Channels(std::uint64_t source, DataType type) const
        {
            std::vector<std::uint64_t> ids;
            for (const auto& [id, channel] : channels_) {
                if (channel.source == source && channel.type == type) {
                    ids.push_back(id);
                }
            }
            return ids;
        }

        const Channel& Get(std::uint64_t channel_id) const { return channels_.at(channel_id); }

        /// Close a channel without telling either end, as before the fabric reports the close.
        void Sever(std::uint64_t channel_id) { channels_.at(channel_id).closed = true; }

        /// Queue what `source` sends on channels of `type` until Release.
        void Hold(std::uint64_t source, DataType type) { hold_ = { source, type }; }

        void Release()
        {
            hold_.reset();
            for (auto& event : held_) {
                events_.push_back(std::move(event));
            }
            held_.clear();
        }

        bool route{ true };

      private:
        NodeChannelResult Create(std::uint64_t source, std::uint64_t destination, DataType type)
        {
            if (!route || !nodes_.contains(destination)) {
                return { NodeChannelStatus::kErrorNoRoute, 0 };
            }
            const auto id = next_channel_id_++;
            channels_[id] = Channel{ .source = source, .destination = destination, .type = type };
            return { NodeChannelStatus::kOk, id };
        }

        NodeChannelStatus Send(std::uint64_t source,
                               std::uint64_t channel_id,
                               std::shared_ptr<const std::vector<std::uint8_t>> data)
        {
            const auto it = channels_.find(channel_id);
            if (it == channels_.end() || it->second.closed || it->second.source != source) {
                return NodeChannelStatus::kErrorNotFound;
            }

            auto& channel = it->second;
            const bool is_new = !channel.delivered;
            channel.delivered = true;
            channel.bytes.insert(channel.bytes.end(), data->begin(), data->end());
            const bool held = hold_.has_value() && hold_->first == source && hold_->second == channel.type;
            (held ? held_ : events_).push_back([this, channel_id, is_new, data = std::move(data)] {
                const auto& channel = channels_.at(channel_id);
                auto* transport = nodes_.at(channel.destination)->transport;
                if ((channel.closed && channel.destination_stopped) || transport == nullptr) {
                    return;
                }
                transport->OnChannelData(channel.source, channel_id, channel.type, is_new, data);
            });
            return NodeChannelStatus::kOk;
        }

        NodeChannelStatus Close(std::uint64_t caller, std::uint64_t channel_id, bool reset)
        {
            const auto it = channels_.find(channel_id);
            if (it == channels_.end() || it->second.closed) {
                return NodeChannelStatus::kErrorNotFound;
            }

            auto& channel = it->second;
            channel.closed = true;
            if (caller == channel.destination) {
                channel.destination_stopped = true;
                Notify(channel.source, channel_id, true);
            } else {
                Notify(channel.destination, channel_id, reset);
            }
            return NodeChannelStatus::kOk;
        }

        void Notify(std::uint64_t node_id, std::uint64_t channel_id, bool reset)
        {
            events_.push_back([this, node_id, channel_id, reset] {
                if (auto* transport = nodes_.at(node_id)->transport) {
                    transport->OnChannelClosed(node_id, channel_id, reset);
                }
            });
        }

        std::map<std::uint64_t, std::unique_ptr<Node>> nodes_;
        std::map<std::uint64_t, Channel> channels_;
        std::uint64_t next_channel_id_{ 1 };
        std::deque<std::function<void()>> events_;
        std::optional<std::pair<std::uint64_t, DataType>> hold_;
        std::deque<std::function<void()>> held_;
    };

    struct FetchResult
    {
        std::optional<FetchResponse> response;
        std::vector<std::pair<quicr::ObjectHeaders, quicr::Bytes>> objects;
        std::optional<bool> done_reset;
        int responses{ 0 };
        int dones{ 0 };
        int objects_before_response{ 0 };
    };

    FetchCallbacks Collect(FetchResult& result)
    {
        return {
            .on_response =
              [&result](const FetchResponse& response) {
                  result.response = response;
                  ++result.responses;
              },
            .on_object =
              [&result](const quicr::ObjectHeaders& headers, quicr::BytesSpan payload) {
                  result.objects_before_response += result.responses == 0;
                  result.objects.emplace_back(headers, quicr::Bytes(payload.begin(), payload.end()));
                  return true;
              },
            .on_done =
              [&result](bool reset) {
                  result.done_reset = reset;
                  ++result.dones;
              },
        };
    }

    FetchRequest TestRequest()
    {
        return { .track_full_name = TestTrack(),
                 .priority = 10,
                 .group_order = quicr::messages::GroupOrder::kAscending,
                 .start = { 1, 0 },
                 .end = { 2, std::nullopt } };
    }

    quicr::ObjectHeaders Object(std::uint64_t group, std::uint64_t object, std::size_t size)
    {
        quicr::ObjectHeaders headers{};
        headers.group_id = group;
        headers.object_id = object;
        headers.subgroup_id = 0;
        headers.payload_length = size;
        headers.status = quicr::ObjectStatus::kAvailable;
        headers.priority = 10;
        return headers;
    }

    struct Pair
    {
        static constexpr std::uint64_t kRequester = 0x1111;
        static constexpr std::uint64_t kOrigin = 0x2222;

        static PeerFetchTransport::Timeouts Immediate()
        {
            PeerFetchTransport::Timeouts timeouts;
            timeouts.session_idle = std::chrono::milliseconds(0);
            return timeouts;
        }

        explicit Pair(PeerFetchTransport::Timeouts timeouts = Immediate())
          : requester_node(fabric.AddNode(kRequester))
          , origin_node(fabric.AddNode(kOrigin))
          , requester(requester_node, spdlog::default_logger(), timeouts)
          , origin(origin_node, spdlog::default_logger(), timeouts)
        {
            requester_node.transport = &requester;
            origin_node.transport = &origin;
        }

        void CheckIdle()
        {
            CHECK(requester.ControlChannelCount() == 0);
            CHECK(origin.ControlChannelCount() == 0);
            CHECK(requester.FetchCount() == 0);
            CHECK(origin.FetchCount() == 0);
            CHECK(fabric.OpenChannels(DataType::kControlSignaling) == 0);
            CHECK(fabric.OpenChannels(DataType::kFetchNewStream) == 0);
        }

        TestFabric fabric;
        TestFabric::Node& requester_node;
        TestFabric::Node& origin_node;
        PeerFetchTransport requester;
        PeerFetchTransport origin;
    };
}

namespace {
    quicr::Bytes Hex(std::initializer_list<int> bytes)
    {
        quicr::Bytes out;
        for (const auto byte : bytes) {
            out.push_back(static_cast<std::uint8_t>(byte));
        }
        return out;
    }

    std::vector<qmux::Frame> ReadFrames(const quicr::Bytes& bytes, std::size_t chunk = 1)
    {
        qmux::RecordReader reader;
        std::vector<qmux::Frame> frames;
        for (std::size_t i = 0; i < bytes.size(); i += chunk) {
            reader.Push(std::span(bytes).subspan(i, std::min(chunk, bytes.size() - i)));
            while (auto frame = reader.Next()) {
                frames.push_back(std::move(*frame));
            }
        }
        return frames;
    }

    /// The frames of every record after a channel's preamble.
    std::vector<qmux::Frame> ControlFrames(const quicr::Bytes& channel_bytes)
    {
        const auto decoded = DecodeChannelPreamble(channel_bytes);
        REQUIRE(decoded.status == DecodedPreamble::Status::kOk);
        return ReadFrames(quicr::Bytes(channel_bytes.begin() + static_cast<std::ptrdiff_t>(decoded.length),
                                       channel_bytes.end()),
                          channel_bytes.size());
    }
}

TEST_CASE("channel preamble matches moqx's encoding")
{
    // moqx: version 1, flags (1 from client, 2 control), QUIC varint scope and MOQT version, then the
    // stream id on a non-control channel.
    const ChannelPreamble control{ .from_client = true, .control = true, .scope = 0, .moqt_version = 0xff000012 };
    CHECK(control.Encode() == Hex({ 0x01, 0x03, 0x00, 0xC0, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x12 }));

    const ChannelPreamble stream{ .scope = 300, .moqt_version = 0xff000012, .stream_id = 7 };
    CHECK(stream.Encode() ==
          Hex({ 0x01, 0x00, 0x41, 0x2C, 0xC0, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x12, 0x07 }));

    for (const auto& preamble : { control, stream }) {
        auto bytes = preamble.Encode();
        const auto size = bytes.size();
        bytes.push_back(0xAA);
        const auto decoded = DecodeChannelPreamble(bytes);
        REQUIRE(decoded.status == DecodedPreamble::Status::kOk);
        CHECK(decoded.length == size);
        CHECK(decoded.preamble.from_client == preamble.from_client);
        CHECK(decoded.preamble.control == preamble.control);
        CHECK(decoded.preamble.scope == preamble.scope);
        CHECK(decoded.preamble.moqt_version == preamble.moqt_version);
        CHECK(decoded.preamble.stream_id == preamble.stream_id);
    }
}

TEST_CASE("channel preamble waits for all of its bytes and rejects unknown versions and flags")
{
    const auto bytes = ChannelPreamble{ .moqt_version = 0xff000012, .stream_id = 3 }.Encode();
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        CHECK(DecodeChannelPreamble(std::span(bytes).first(size)).status == DecodedPreamble::Status::kNeedMore);
    }
    CHECK(DecodeChannelPreamble(Hex({ 0x02 })).status == DecodedPreamble::Status::kInvalid);
    CHECK(DecodeChannelPreamble(Hex({ 0x01, 0x04, 0x00, 0x00 })).status == DecodedPreamble::Status::kInvalid);
}

TEST_CASE("transport parameters match proxygen's QMUX encoding")
{
    qmux::RecordWriter writer;
    writer.Add(qmux::TransportParameters{ .max_stream_data_bidi_local = 4 * 1024 * 1024,
                                          .max_stream_data_bidi_remote = 4 * 1024 * 1024,
                                          .max_stream_data_uni = 4 * 1024 * 1024 });
    // Record size, the 8-byte frame type, payload length, then id, value length, value per parameter.
    CHECK(writer.Take() == Hex({ 0x1B, 0xFF, 0x51, 0x53, 0x30, 0x0D, 0x0A, 0x0D, 0x0A, 0x12, 0x05, 0x04, 0x80, 0x40,
                                 0x00, 0x00, 0x06, 0x04, 0x80, 0x40, 0x00, 0x00, 0x07, 0x04, 0x80, 0x40, 0x00, 0x00 }));
}

TEST_CASE("QMUX frames round trip across chunks")
{
    qmux::RecordWriter writer;
    writer.Add(qmux::TransportParameters{ .max_stream_data_bidi_local = 1, .max_stream_data_uni = 70000 });
    writer.Add(qmux::Stream{ 4, Payload("fetch"), false });
    writer.Add(qmux::Stream{ 4, {}, true });
    writer.Add(qmux::ResetStream{ 8, 1, 42 });
    writer.Add(qmux::StopSending{ 8, 1 });
    writer.Add(qmux::MaxStreamData{ 7, 1u << 30 });
    writer.Add(qmux::ConnectionClose{ 3, "bye" });
    const auto bytes = writer.Take();

    for (const std::size_t chunk : { std::size_t{ 1 }, std::size_t{ 5 }, bytes.size() }) {
        const auto frames = ReadFrames(bytes, chunk);
        REQUIRE(frames.size() == 7);

        const auto& params = std::get<qmux::TransportParameters>(frames[0]);
        CHECK(params.max_stream_data_bidi_local == 1);
        CHECK(params.max_stream_data_bidi_remote == 0);
        CHECK(params.max_stream_data_uni == 70000);

        CHECK(std::get<qmux::Stream>(frames[1]).stream_id == 4);
        CHECK(std::get<qmux::Stream>(frames[1]).data == Payload("fetch"));
        CHECK_FALSE(std::get<qmux::Stream>(frames[1]).fin);
        CHECK(std::get<qmux::Stream>(frames[2]).data.empty());
        CHECK(std::get<qmux::Stream>(frames[2]).fin);

        CHECK(std::get<qmux::ResetStream>(frames[3]).stream_id == 8);
        CHECK(std::get<qmux::ResetStream>(frames[3]).error_code == 1);
        CHECK(std::get<qmux::ResetStream>(frames[3]).final_size == 42);
        CHECK(std::get<qmux::StopSending>(frames[4]).stream_id == 8);
        CHECK(std::get<qmux::MaxStreamData>(frames[5]).stream_id == 7);
        CHECK(std::get<qmux::MaxStreamData>(frames[5]).maximum == 1u << 30);
        CHECK(std::get<qmux::ConnectionClose>(frames[6]).error_code == 3);
        CHECK(std::get<qmux::ConnectionClose>(frames[6]).reason == "bye");
    }
}

TEST_CASE("QMUX reader skips frames relays do not use and reads every STREAM form")
{
    // PADDING, PING, MAX_DATA, MAX_STREAMS, DATA_BLOCKED, STREAM_DATA_BLOCKED, QX_PING, then
    // STREAM with offset and length, then STREAM without length, which runs to the end of the record.
    const auto record = Hex({ 0x00, 0x01, 0x10, 0x05, 0x12, 0x07, 0x14, 0x09, 0x15, 0x02, 0x03, 0x95, 0x22, 0x8C,
                              0x06, 0x01, 0x0E, 0x02, 0x05, 0x02, 'h', 'i', 0x09, 0x06, 'e', 'n', 'd' });
    quicr::Bytes bytes = Hex({ static_cast<int>(record.size()) });
    bytes.insert(bytes.end(), record.begin(), record.end());

    const auto frames = ReadFrames(bytes);
    REQUIRE(frames.size() == 2);
    CHECK(std::get<qmux::Stream>(frames[0]).stream_id == 2);
    CHECK(std::get<qmux::Stream>(frames[0]).data == Payload("hi"));
    CHECK(std::get<qmux::Stream>(frames[1]).stream_id == 6);
    CHECK(std::get<qmux::Stream>(frames[1]).data == Payload("end"));
    CHECK(std::get<qmux::Stream>(frames[1]).fin);
}

TEST_CASE("QMUX reader rejects unknown frames and oversized records")
{
    CHECK_THROWS_AS(ReadFrames(Hex({ 0x01, 0x20 })), quicr::messages::ProtocolViolationException);
    CHECK_THROWS_AS(ReadFrames(Hex({ 0x80, 0x00, 0x40, 0x00 })), quicr::messages::ProtocolViolationException);
}

TEST_CASE("record writer keeps every record within the QMUX limit")
{
    qmux::RecordWriter writer;
    const quicr::Bytes chunk(qmux::kMaxStreamChunk, 0x5A);
    for (int i = 0; i < 3; ++i) {
        writer.Add(qmux::Stream{ 0, chunk, false });
        writer.Add(qmux::MaxStreamData{ 3, 100 });
    }
    const auto bytes = writer.Take();

    std::size_t pos = 0;
    int records = 0;
    while (pos < bytes.size()) {
        const auto size = (static_cast<std::size_t>(bytes[pos] & 0x3F) << 8) | bytes[pos + 1];
        CHECK(size <= qmux::kMaxRecordSize);
        pos += 2 + size;
        ++records;
    }
    CHECK(pos == bytes.size());
    CHECK(records == 3);
    CHECK(ReadFrames(bytes, bytes.size()).size() == 6);
}

TEST_CASE("draft-18 control messages round trip")
{
    SUBCASE("FETCH")
    {
        const FetchMessage fetch{ .request_id = 42,
                                  .track_full_name = TestTrack(),
                                  .start = { 3, 4 },
                                  .end = { 5, 6 },
                                  .priority = 9,
                                  .group_order = quicr::messages::GroupOrder::kDescending };
        const auto bytes = EncodeFetch(fetch);
        const auto message = SplitControlMessage(bytes);
        REQUIRE(message.type == quicr::messages::ControlMessageType::kFetch);

        const auto decoded = DecodeFetch(message.payload);
        CHECK(decoded.request_id == 42);
        CHECK(decoded.track_full_name.name_space == fetch.track_full_name.name_space);
        CHECK(decoded.track_full_name.name == fetch.track_full_name.name);
        CHECK(decoded.start == fetch.start);
        CHECK(decoded.end.group == 5);
        CHECK(decoded.end.object == 6);
        CHECK(decoded.priority == 9);
        CHECK(decoded.group_order == quicr::messages::GroupOrder::kDescending);
    }

    SUBCASE("FETCH for whole end group")
    {
        const FetchMessage fetch{ .request_id = 1, .track_full_name = TestTrack(), .start = { 0, 0 }, .end = { 2, std::nullopt } };
        const auto bytes = EncodeFetch(fetch);
        const auto decoded = DecodeFetch(SplitControlMessage(bytes).payload);
        CHECK(decoded.end.group == 2);
        CHECK_FALSE(decoded.end.object.has_value());
    }

    SUBCASE("FETCH_OK")
    {
        const auto bytes = EncodeFetchOk(
          { .end_of_track = true, .end_location = { 8, 9 }, .publisher_group_order = quicr::messages::GroupOrder::kDescending });
        const auto message = SplitControlMessage(bytes);
        REQUIRE(message.type == quicr::messages::ControlMessageType::kFetchOk);

        const auto decoded = DecodeFetchOk(message.payload);
        CHECK(decoded.end_of_track);
        CHECK(decoded.end_location == quicr::messages::Location{ 8, 9 });
        CHECK(decoded.publisher_group_order == quicr::messages::GroupOrder::kDescending);
    }

    SUBCASE("SETUP read off a stream in pieces")
    {
        const auto setup = EncodeSetup();
        const auto fetch = EncodeFetch({ .request_id = 0,
                                         .track_full_name = TestTrack(),
                                         .start = { 0, 0 },
                                         .end = { 1, std::nullopt },
                                         .priority = 128,
                                         .group_order = std::nullopt });
        quicr::Bytes bytes = setup;
        bytes.insert(bytes.end(), fetch.begin(), fetch.end());

        ControlMessageReader reader;
        std::vector<OwnedControlMessage> messages;
        for (const auto byte : bytes) {
            reader.Push(std::span(&byte, 1));
            while (auto message = reader.Next()) {
                messages.push_back(std::move(*message));
            }
        }
        REQUIRE(messages.size() == 2);
        CHECK(messages[0].type == quicr::messages::ControlMessageType::kSetup);
        CHECK_NOTHROW(DecodeSetup(messages[0].payload));
        CHECK(messages[1].type == quicr::messages::ControlMessageType::kFetch);
        CHECK(DecodeFetch(messages[1].payload).track_full_name.name == TestTrack().name);
    }

    SUBCASE("REQUEST_ERROR")
    {
        const auto bytes = EncodeRequestError({ quicr::ErrorCode::kDoesNotExist, 0, "no such track" });
        const auto message = SplitControlMessage(bytes);
        REQUIRE(message.type == quicr::messages::ControlMessageType::kRequestError);

        const auto decoded = DecodeRequestError(message.payload);
        CHECK(decoded.error_code == quicr::ErrorCode::kDoesNotExist);
        CHECK(decoded.reason == "no such track");
    }
}

namespace {
    /// A draft-22 FETCH for TestTrack with request id 2, then the parameter bytes, count first.
    quicr::Bytes Draft22Fetch(std::initializer_list<int> parameters)
    {
        auto payload =
          Hex({ 0x02, 0x02, 0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0x04, 'c', 'h', 'a', 't', 0x03, 'm', 's', 'g' });
        const auto tail = Hex(parameters);
        payload.insert(payload.end(), tail.begin(), tail.end());
        auto message = Hex({ 0x16, 0x00, static_cast<int>(payload.size()) });
        message.insert(message.end(), payload.begin(), payload.end());
        return message;
    }

    FetchMessage DecodeDraft22Fetch(const quicr::Bytes& message)
    {
        const auto split = SplitControlMessage(message);
        REQUIRE(split.type == quicr::messages::ControlMessageType::kFetch);
        return DecodeFetch(split.payload, kMoqtVersionDraft22);
    }

    /// Encoded by aiomoqt in draft-22: request id 42, priority 9, descending, objects {3, 4} to {5, 6}.
    const quicr::Bytes kDraft22RangeFetch =
      Hex({ 0x16, 0x00, 0x1E, 0x2A, 0x02, 0x07, 0x65, 0x78, 0x61, 0x6D, 0x70, 0x6C, 0x65, 0x04, 0x63, 0x68, 0x61,
            0x74, 0x03, 0x6D, 0x73, 0x67, 0x03, 0x20, 0x09, 0x01, 0x04, 0x03, 0x04, 0x02, 0x06, 0x01, 0x02 });
}

TEST_CASE("draft-22 FETCH location filters")
{
    SUBCASE("absolute range, with priority and group order")
    {
        const auto fetch = DecodeDraft22Fetch(kDraft22RangeFetch);
        CHECK(fetch.request_id == 42);
        CHECK(fetch.track_full_name.name_space == TestTrack().name_space);
        CHECK(fetch.track_full_name.name == TestTrack().name);
        CHECK(fetch.start == quicr::messages::Location{ 3, 4 });
        CHECK(fetch.end.group == 5);
        CHECK(fetch.end.object == 6);
        CHECK(fetch.priority == 9);
        CHECK(fetch.group_order == quicr::messages::GroupOrder::kDescending);
    }

    SUBCASE("absolute start to the end of a group")
    {
        // Encoded by aiomoqt: request id 0, priority 128, ascending, group 1 object 0 through group 2.
        const auto fetch = DecodeDraft22Fetch(
          Hex({ 0x16, 0x00, 0x1D, 0x00, 0x02, 0x07, 0x65, 0x78, 0x61, 0x6D, 0x70, 0x6C, 0x65, 0x04, 0x63, 0x68,
                0x61, 0x74, 0x03, 0x6D, 0x73, 0x67, 0x03, 0x20, 0x80, 0x01, 0x03, 0x01, 0x00, 0x01, 0x01, 0x01 }));
        CHECK(fetch.request_id == 0);
        CHECK(fetch.start == quicr::messages::Location{ 1, 0 });
        CHECK(fetch.end.group == 2);
        CHECK_FALSE(fetch.end.object.has_value());
        CHECK(fetch.priority == 128);
        CHECK(fetch.group_order == quicr::messages::GroupOrder::kAscending);
    }

    SUBCASE("absolute start without an end")
    {
        // Encoded by aiomoqt: request id 2, from group 7 object 1, no other parameters.
        const auto fetch =
          DecodeDraft22Fetch(Hex({ 0x16, 0x00, 0x18, 0x02, 0x02, 0x07, 0x65, 0x78, 0x61, 0x6D, 0x70, 0x6C, 0x65, 0x04,
                                   0x63, 0x68, 0x61, 0x74, 0x03, 0x6D, 0x73, 0x67, 0x01, 0x21, 0x02, 0x07, 0x01 }));
        CHECK(fetch.start == quicr::messages::Location{ 7, 1 });
        CHECK(fetch.end.group == FetchMessage::kOpenEndGroup);
        CHECK_FALSE(fetch.end.object.has_value());
        CHECK(fetch.priority == 128);
        CHECK_FALSE(fetch.group_order.has_value());
    }

    SUBCASE("no filter")
    {
        for (const auto& message : { Draft22Fetch({ 0x00 }), Draft22Fetch({ 0x01, 0x21, 0x00 }) }) {
            const auto fetch = DecodeDraft22Fetch(message);
            CHECK(fetch.start == quicr::messages::Location{ 0, 0 });
            CHECK(fetch.end.group == FetchMessage::kOpenEndGroup);
            CHECK_FALSE(fetch.end.object.has_value());
        }
    }

    SUBCASE("authorization token, fill timeout and include properties are read and left unused")
    {
        const auto fetch = DecodeDraft22Fetch(
          Draft22Fetch({ 0x04, 0x03, 0x02, 0xAA, 0xBB, 0x07, 0x05, 0x17, 0x04, 0x01, 0x00, 0x00, 0x03, 0x14, 0x01 }));
        CHECK(fetch.start == quicr::messages::Location{ 1, 0 });
        CHECK(fetch.end.group == 1);
        CHECK(fetch.end.object == 3);
    }
}

TEST_CASE("draft-22 FETCH that relays do not serve, or that is malformed, is refused")
{
    using quicr::messages::ProtocolViolationException;
    // Relative start, Next Object, an unknown filter type, SUBGROUP_FILTER, and FORWARD, which FETCH does not take.
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x21, 0x01, 0x02 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x21, 0x05 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x21, 0x06 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x25, 0x01, 0x00 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x10, 0x01 })), ProtocolViolationException);
    // A repeated priority, a group order out of range, and trailing bytes.
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x02, 0x20, 0x01, 0x00, 0x02 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x22, 0x03 })), ProtocolViolationException);
    CHECK_THROWS_AS(DecodeDraft22Fetch(Draft22Fetch({ 0x00, 0x00 })), ProtocolViolationException);
    // A filter cut short.
    CHECK_THROWS(DecodeDraft22Fetch(Draft22Fetch({ 0x01, 0x21, 0x04, 0x01 })));
}

TEST_CASE("fetch data stream round trip")
{
    FetchStreamWriter writer(17, quicr::messages::GroupOrder::kAscending);
    quicr::Bytes bytes = writer.Header();
    const auto a = Payload("first");
    const auto b = Payload("second object");
    const auto c = Payload("third");
    for (const auto& [headers, payload] : { std::pair{ Object(1, 0, a.size()), a },
                                            std::pair{ Object(1, 1, b.size()), b },
                                            std::pair{ Object(2, 0, c.size()), c } }) {
        const auto encoded = writer.Object(headers, 10, payload);
        bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    }

    FetchStreamReader reader;
    std::vector<quicr::messages::ResolvedFetchObject> objects;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        reader.Push(std::span(bytes).subspan(i, std::min<std::size_t>(3, bytes.size() - i)));
        if (!reader.RequestId().has_value()) {
            continue;
        }
        reader.SetGroupOrder(quicr::messages::GroupOrder::kAscending);
        while (auto object = reader.Next()) {
            objects.push_back(std::move(*object));
        }
    }

    CHECK(reader.RequestId() == 17);
    REQUIRE(objects.size() == 3);
    CHECK(objects[0].headers.group_id == 1);
    CHECK(objects[0].headers.object_id == 0);
    CHECK(objects[0].payload == a);
    CHECK(objects[1].headers.object_id == 1);
    CHECK(objects[1].payload == b);
    CHECK(objects[2].headers.group_id == 2);
    CHECK(objects[2].payload == c);
}

TEST_CASE("peer fetch accepted with objects")
{
    Pair pair;

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    const auto txn = pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result));
    REQUIRE(txn.has_value());
    pair.fabric.Pump();

    REQUIRE(responder);
    CHECK(responder->RequesterNodeId() == Pair::kRequester);
    CHECK(responder->Request().track_full_name.name == TestTrack().name);
    CHECK(responder->Request().start == quicr::messages::Location{ 1, 0 });
    CHECK(responder->Request().priority == 10);

    REQUIRE(responder->Accept({ .largest_location = { 2, 1 } }));
    const auto first = Payload("one");
    const auto second = Payload("two");
    CHECK(responder->PublishObject(Object(1, 0, first.size()), first));
    CHECK(responder->PublishObject(Object(2, 1, second.size()), second));

    CHECK(pair.fabric.OpenChannels(DataType::kControlSignaling) == 2);
    CHECK(pair.fabric.OpenChannels(DataType::kFetchNewStream) == 1);

    pair.fabric.Pump();
    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<FetchAccepted>(*result.response));
    CHECK(std::get<FetchAccepted>(*result.response).largest_location == quicr::messages::Location{ 2, 1 });
    REQUIRE(result.objects.size() == 2);
    CHECK(result.objects[0].first.group_id == 1);
    CHECK(result.objects[0].second == first);
    CHECK(result.objects[1].first.group_id == 2);
    CHECK(result.objects[1].first.object_id == 1);
    CHECK(result.objects[1].second == second);
    CHECK(result.dones == 0);

    CHECK(responder->Finish());
    CHECK_FALSE(responder->IsActive());
    pair.fabric.Pump();

    CHECK(result.responses == 1);
    CHECK(result.dones == 1);
    CHECK(result.done_reset == false);
    CHECK(result.objects_before_response == 0);
    pair.CheckIdle();
}

TEST_CASE("peer fetch rejected")
{
    Pair pair;
    pair.origin.SetFetchHandler(
      [](std::shared_ptr<FetchResponder> r) { r->Reject(quicr::ErrorCode::kDoesNotExist, "unknown track"); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();

    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<FetchRejected>(*result.response));
    CHECK(std::get<FetchRejected>(*result.response).error_code == quicr::ErrorCode::kDoesNotExist);
    CHECK(std::get<FetchRejected>(*result.response).reason == "unknown track");
    CHECK(result.dones == 1);
    CHECK(result.objects.empty());
    CHECK(pair.fabric.ChannelsCreated(DataType::kFetchNewStream) == 0);
    pair.CheckIdle();
}

TEST_CASE("peer fetch without a handler is not supported")
{
    Pair pair;

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();

    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<FetchRejected>(*result.response));
    CHECK(std::get<FetchRejected>(*result.response).error_code == quicr::ErrorCode::kNotSupported);
    pair.CheckIdle();
}

TEST_CASE("dropping an unanswered responder rejects the fetch")
{
    Pair pair;
    pair.origin.SetFetchHandler([](std::shared_ptr<FetchResponder>) {});

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();

    REQUIRE(result.response.has_value());
    CHECK(std::holds_alternative<FetchRejected>(*result.response));
    CHECK(result.dones == 1);
    pair.CheckIdle();
}

TEST_CASE("concurrent fetches share one session")
{
    Pair pair;

    std::vector<std::shared_ptr<FetchResponder>> responders;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responders.push_back(std::move(r)); });

    FetchResult first;
    FetchResult second;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(first)).has_value());
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(second)).has_value());
    pair.fabric.Pump();
    REQUIRE(responders.size() == 2);

    for (const auto& responder : responders) {
        REQUIRE(responder->Accept({ .largest_location = { 1, 0 } }));
    }
    pair.fabric.Pump();

    CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 2);
    CHECK(pair.fabric.ChannelsCreated(DataType::kFetchNewStream) == 2);
    CHECK(pair.requester.ControlChannelCount() == 1);
    CHECK(pair.origin.ControlChannelCount() == 1);

    // The control channels stay open while the second fetch is still running.
    responders[0]->Finish();
    pair.fabric.Pump();
    CHECK(first.dones == 1);
    CHECK(second.dones == 0);
    CHECK(pair.requester.ControlChannelCount() == 1);
    CHECK(pair.origin.ControlChannelCount() == 1);

    responders[1]->Finish();
    pair.fabric.Pump();
    CHECK(second.dones == 1);
    pair.CheckIdle();

    // A later fetch opens a new session.
    FetchResult third;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(third)).has_value());
    pair.fabric.Pump();
    CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 4);
}

TEST_CASE("requester cancel reaches the origin")
{
    Pair pair;

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    const auto txn = pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result));
    REQUIRE(txn.has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    bool cancelled = false;
    responder->OnCancel([&] { cancelled = true; });
    REQUIRE(responder->Accept({ .largest_location = { 1, 0 } }));
    pair.fabric.Pump();

    pair.requester.CancelFetch(Pair::kOrigin, *txn);
    CHECK(result.dones == 1);
    CHECK(result.done_reset == true);
    pair.fabric.Pump();

    CHECK(cancelled);
    CHECK_FALSE(responder->IsActive());
    const auto payload = Payload("late");
    CHECK_FALSE(responder->PublishObject(Object(1, 0, payload.size()), payload));
    pair.CheckIdle();
}

TEST_CASE("on_object returning false cancels the fetch")
{
    Pair pair;

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    auto callbacks = Collect(result);
    callbacks.on_object = [](const quicr::ObjectHeaders&, quicr::BytesSpan) { return false; };
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), std::move(callbacks)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    bool cancelled = false;
    responder->OnCancel([&] { cancelled = true; });
    responder->Accept({ .largest_location = { 1, 0 } });
    const auto payload = Payload("x");
    responder->PublishObject(Object(1, 0, payload.size()), payload);
    pair.fabric.Pump();

    CHECK(result.dones == 1);
    CHECK(result.done_reset == true);
    CHECK(cancelled);
    pair.CheckIdle();
}

TEST_CASE("fetch times out without a response")
{
    Pair pair({ .response = std::chrono::milliseconds(200),
                .data = std::chrono::milliseconds(200),
                .session_idle = std::chrono::milliseconds(0) });

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    for (int i = 0; i < 50 && result.dones == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    pair.fabric.Pump();

    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<FetchRejected>(*result.response));
    CHECK(std::get<FetchRejected>(*result.response).error_code == quicr::ErrorCode::kTimeout);
    CHECK(result.dones == 1);

    // The requester reset its half, so the origin's fetch is gone too.
    CHECK_FALSE(responder->IsActive());
    responder.reset();
    pair.fabric.Pump();
    pair.CheckIdle();
}

TEST_CASE("lost control channel fails open fetches on both sides")
{
    Pair pair;

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    bool cancelled = false;
    responder->OnCancel([&] { cancelled = true; });

    const auto channel = pair.fabric.FindChannel(Pair::kRequester, DataType::kControlSignaling);
    REQUIRE(channel.has_value());
    pair.fabric.Drop(*channel);
    pair.fabric.Pump();

    REQUIRE(result.response.has_value());
    CHECK(std::holds_alternative<FetchRejected>(*result.response));
    CHECK(result.dones == 1);
    CHECK(cancelled);
    CHECK_FALSE(responder->IsActive());
}

TEST_CASE("fetch to an unreachable node fails immediately")
{
    Pair pair;
    pair.fabric.route = false;

    FetchResult result;
    CHECK_FALSE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    CHECK(result.responses == 0);
    CHECK(result.dones == 0);
    CHECK(pair.requester.FetchCount() == 0);
}

TEST_CASE("data channel for an unknown fetch is stopped")
{
    Pair pair;

    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });
    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    const auto created = pair.origin_node.CreateNodeChannel(Pair::kRequester, DataType::kFetchNewStream, 1);
    REQUIRE(created.status == NodeChannelStatus::kOk);
    auto bytes = ChannelPreamble{ .moqt_version = kMoqtVersionDraft18, .stream_id = 103 }.Encode();
    const auto header = FetchStreamWriter(999, quicr::messages::GroupOrder::kAscending).Header();
    bytes.insert(bytes.end(), header.begin(), header.end());
    REQUIRE(pair.origin_node.SendToNodeChannel(created.channel_id,
                                               std::make_shared<const std::vector<std::uint8_t>>(bytes)) ==
            NodeChannelStatus::kOk);
    pair.fabric.Pump();

    CHECK(pair.fabric.Get(created.channel_id).closed);
    CHECK(result.dones == 0);
    CHECK(responder->Accept({ .largest_location = { 1, 0 } }));
    CHECK(responder->Finish());
    pair.fabric.Pump();
    CHECK(result.dones == 1);
    CHECK(result.done_reset == false);
    pair.CheckIdle();
}

TEST_CASE("channels without a valid preamble are stopped")
{
    Pair pair;

    const auto created = pair.origin_node.CreateNodeChannel(Pair::kRequester, DataType::kFetchNewStream, 1);
    REQUIRE(created.status == NodeChannelStatus::kOk);
    const auto header = FetchStreamWriter(1, quicr::messages::GroupOrder::kAscending).Header();
    REQUIRE(pair.origin_node.SendToNodeChannel(created.channel_id,
                                               std::make_shared<const std::vector<std::uint8_t>>(header)) ==
            NodeChannelStatus::kOk);

    // A stream channel for a session that does not exist.
    const auto orphan = pair.origin_node.CreateNodeChannel(Pair::kRequester, DataType::kFetchNewStream, 1);
    REQUIRE(orphan.status == NodeChannelStatus::kOk);
    REQUIRE(pair.origin_node.SendToNodeChannel(
              orphan.channel_id,
              Share(ChannelPreamble{ .moqt_version = kMoqtVersionDraft18, .stream_id = 7 }.Encode())) ==
            NodeChannelStatus::kOk);
    pair.fabric.Pump();

    CHECK(pair.fabric.Get(created.channel_id).closed);
    CHECK(pair.fabric.Get(orphan.channel_id).closed);
}

TEST_CASE("sessions in another MOQT version or scope are refused")
{
    for (const auto& [version, scope] : { std::pair<std::uint64_t, std::uint64_t>{ 0xff000014, 0 },
                                          std::pair<std::uint64_t, std::uint64_t>{ kMoqtVersionDraft18, 1 } }) {
        Pair pair;
        const auto created = pair.requester_node.CreateNodeChannel(Pair::kOrigin, DataType::kControlSignaling, 0);
        REQUIRE(created.status == NodeChannelStatus::kOk);
        auto bytes =
          ChannelPreamble{ .from_client = true, .control = true, .scope = scope, .moqt_version = version }.Encode();
        qmux::RecordWriter records;
        records.Add(qmux::TransportParameters{ .max_stream_data_uni = 1000 });
        const auto params = records.Take();
        bytes.insert(bytes.end(), params.begin(), params.end());
        REQUIRE(pair.requester_node.SendToNodeChannel(created.channel_id, Share(std::move(bytes))) ==
                NodeChannelStatus::kOk);
        pair.fabric.Pump();

        CHECK(pair.fabric.Get(created.channel_id).closed);
        CHECK(pair.origin.ControlChannelCount() == 0);
        CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 1);
    }
}

TEST_CASE("a draft-22 session is answered in draft-22")
{
    // The client is a node the test drives by hand, as moqx opens its sessions in draft-22.
    constexpr std::uint64_t kClient = 0x3333;
    Pair pair;
    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    auto& client = pair.fabric.AddNode(kClient);
    const auto control = client.CreateNodeChannel(Pair::kOrigin, DataType::kControlSignaling, 0);
    REQUIRE(control.status == NodeChannelStatus::kOk);
    auto bytes = ChannelPreamble{ .from_client = true, .control = true, .moqt_version = kMoqtVersionDraft22 }.Encode();
    auto fetch = kDraft22RangeFetch;
    fetch[3] = 0x00; // The client's first request id
    qmux::RecordWriter records;
    records.Add(qmux::TransportParameters{
      .max_stream_data_bidi_local = 1 << 20, .max_stream_data_bidi_remote = 1 << 20, .max_stream_data_uni = 1 << 20 });
    records.Add(qmux::Stream{ 2, EncodeSetup(), false });
    records.Add(qmux::Stream{ 0, fetch, false });
    const auto frames = records.Take();
    bytes.insert(bytes.end(), frames.begin(), frames.end());
    REQUIRE(client.SendToNodeChannel(control.channel_id, Share(std::move(bytes))) == NodeChannelStatus::kOk);
    pair.fabric.Pump();

    REQUIRE(responder);
    CHECK(responder->RequesterNodeId() == kClient);
    CHECK(responder->Request().start == quicr::messages::Location{ 3, 4 });
    CHECK(responder->Request().end.group == 5);
    CHECK(responder->Request().end.object == 6);
    CHECK(responder->Request().priority == 9);
    CHECK(responder->Request().group_order == quicr::messages::GroupOrder::kDescending);

    // The largest object is past the requested end, so FETCH_OK ends at the requested end.
    REQUIRE(responder->Accept({ .largest_location = { 9, 2 },
                                .publisher_group_order = quicr::messages::GroupOrder::kDescending,
                                .end_of_track = true }));
    const auto payload = Payload("object");
    for (const auto& [group, object] :
         std::vector<std::pair<std::uint64_t, std::uint64_t>>{ { 5, 0 }, { 5, 6 }, { 4, 0 }, { 3, 4 } }) {
        CHECK(responder->PublishObject(Object(group, object, payload.size()), payload));
    }
    CHECK(responder->Finish());
    pair.fabric.Pump();

    const auto origin_control = pair.fabric.Channels(Pair::kOrigin, DataType::kControlSignaling);
    REQUIRE(origin_control.size() == 1);
    const auto& control_bytes = pair.fabric.Get(origin_control[0]).bytes;
    const auto preamble = DecodeChannelPreamble(control_bytes);
    REQUIRE(preamble.status == DecodedPreamble::Status::kOk);
    CHECK(preamble.preamble.moqt_version == kMoqtVersionDraft22);
    quicr::Bytes reply;
    for (const auto& frame : ControlFrames(control_bytes)) {
        if (const auto* stream = std::get_if<qmux::Stream>(&frame); stream != nullptr && stream->stream_id == 0) {
            reply.insert(reply.end(), stream->data.begin(), stream->data.end());
        }
    }
    const auto ok = SplitControlMessage(reply);
    REQUIRE(ok.type == quicr::messages::ControlMessageType::kFetchOk);
    const auto decoded = DecodeFetchOk(ok.payload);
    CHECK(decoded.end_location == quicr::messages::Location{ 5, 6 });
    CHECK_FALSE(decoded.end_of_track);

    const auto data = pair.fabric.Channels(Pair::kOrigin, DataType::kFetchNewStream);
    REQUIRE(data.size() == 1);
    const auto& data_bytes = pair.fabric.Get(data[0]).bytes;
    const auto data_preamble = DecodeChannelPreamble(data_bytes);
    REQUIRE(data_preamble.status == DecodedPreamble::Status::kOk);
    CHECK(data_preamble.preamble.moqt_version == kMoqtVersionDraft22);
    CHECK(data_preamble.preamble.stream_id == 7);

    FetchStreamReader reader;
    reader.Push(std::span(data_bytes).subspan(data_preamble.length));
    CHECK(reader.RequestId() == 0);
    reader.SetGroupOrder(quicr::messages::GroupOrder::kDescending);
    std::vector<quicr::messages::Location> objects;
    while (auto object = reader.Next()) {
        objects.push_back({ object->headers.group_id, object->headers.object_id });
    }
    CHECK(objects == std::vector<quicr::messages::Location>{ { 5, 0 }, { 5, 6 }, { 4, 0 }, { 3, 4 } });

    // Its other channels must be in the session's version.
    const auto stream = client.CreateNodeChannel(Pair::kOrigin, DataType::kFetchNewStream, 0);
    REQUIRE(stream.status == NodeChannelStatus::kOk);
    REQUIRE(
      client.SendToNodeChannel(
        stream.channel_id,
        Share(ChannelPreamble{ .from_client = true, .moqt_version = kMoqtVersionDraft18, .stream_id = 6 }.Encode())) ==
      NodeChannelStatus::kOk);
    pair.fabric.Pump();
    CHECK(pair.fabric.Get(stream.channel_id).closed);
}

TEST_CASE("requester session bytes follow moqx's channel format")
{
    Pair pair;
    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);
    REQUIRE(responder->Accept({ .largest_location = { 2, 0 } }));
    pair.fabric.Pump();

    const auto requester_control = pair.fabric.Channels(Pair::kRequester, DataType::kControlSignaling);
    REQUIRE(requester_control.size() == 1);
    const auto& out = pair.fabric.Get(requester_control[0]).bytes;
    const auto preamble = DecodeChannelPreamble(out);
    REQUIRE(preamble.status == DecodedPreamble::Status::kOk);
    CHECK(preamble.preamble.from_client);
    CHECK(preamble.preamble.control);
    CHECK(preamble.preamble.scope == 0);
    CHECK(preamble.preamble.moqt_version == kMoqtVersionDraft18);

    // Transport parameters first, then SETUP on the client's control stream and FETCH on its first
    // request stream, with the client's first request id.
    const auto frames = ControlFrames(out);
    REQUIRE(frames.size() >= 3);
    CHECK(std::holds_alternative<qmux::TransportParameters>(frames[0]));
    const auto& setup = std::get<qmux::Stream>(frames[1]);
    CHECK(setup.stream_id == 2);
    CHECK_FALSE(setup.fin);
    CHECK(SplitControlMessage(setup.data).type == quicr::messages::ControlMessageType::kSetup);
    const auto& fetch = std::get<qmux::Stream>(frames[2]);
    CHECK(fetch.stream_id == 0);
    const auto message = SplitControlMessage(fetch.data);
    REQUIRE(message.type == quicr::messages::ControlMessageType::kFetch);
    CHECK(DecodeFetch(message.payload).request_id == 0);

    // The origin answers on a control channel of its own, and sends the objects on server
    // unidirectional stream 7, after its control stream 3.
    const auto origin_control = pair.fabric.Channels(Pair::kOrigin, DataType::kControlSignaling);
    REQUIRE(origin_control.size() == 1);
    const auto origin_frames = ControlFrames(pair.fabric.Get(origin_control[0]).bytes);
    REQUIRE(origin_frames.size() >= 3);
    CHECK(std::holds_alternative<qmux::TransportParameters>(origin_frames[0]));
    CHECK(std::get<qmux::Stream>(origin_frames[1]).stream_id == 3);
    CHECK(std::get<qmux::Stream>(origin_frames[2]).stream_id == 0);
    CHECK(SplitControlMessage(std::get<qmux::Stream>(origin_frames[2]).data).type ==
          quicr::messages::ControlMessageType::kFetchOk);

    const auto data = pair.fabric.Channels(Pair::kOrigin, DataType::kFetchNewStream);
    REQUIRE(data.size() == 1);
    const auto data_preamble = DecodeChannelPreamble(pair.fabric.Get(data[0]).bytes);
    REQUIRE(data_preamble.status == DecodedPreamble::Status::kOk);
    CHECK_FALSE(data_preamble.preamble.from_client);
    CHECK_FALSE(data_preamble.preamble.control);
    CHECK(data_preamble.preamble.stream_id == 7);

    responder->Finish();
    pair.fabric.Pump();
    CHECK(result.dones == 1);
}

TEST_CASE("objects that arrive before FETCH_OK are held until it")
{
    Pair pair;
    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    pair.fabric.Hold(Pair::kOrigin, DataType::kControlSignaling);
    REQUIRE(responder->Accept({ .largest_location = { 1, 1 } }));
    const auto payload = Payload("early");
    CHECK(responder->PublishObject(Object(1, 0, payload.size()), payload));
    CHECK(responder->PublishObject(Object(1, 1, payload.size()), payload));
    CHECK(responder->Finish());
    pair.fabric.Pump();

    CHECK(result.responses == 0);
    CHECK(result.objects.empty());
    CHECK(result.dones == 0);

    pair.fabric.Release();
    pair.fabric.Pump();
    CHECK(result.responses == 1);
    REQUIRE(result.objects.size() == 2);
    CHECK(result.objects_before_response == 0);
    CHECK(result.dones == 1);
    CHECK(result.done_reset == false);
    pair.CheckIdle();
}

TEST_CASE("origin waits for flow control credit")
{
    Pair pair;
    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(result)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);
    REQUIRE(responder->Accept({ .largest_location = { 1, 5 } }));

    constexpr std::size_t kObjectSize = 1024 * 1024;
    const quicr::Bytes payload(kObjectSize, 0x42);
    for (std::uint64_t object = 0; object < 6; ++object) {
        CHECK(responder->PublishObject(Object(1, object, payload.size()), payload));
    }
    CHECK(responder->Finish());

    // The requester grants 4 MiB per stream until it reads.
    const auto data = pair.fabric.Channels(Pair::kOrigin, DataType::kFetchNewStream);
    REQUIRE(data.size() == 1);
    const auto preamble = DecodeChannelPreamble(pair.fabric.Get(data[0]).bytes);
    REQUIRE(preamble.status == DecodedPreamble::Status::kOk);
    CHECK(pair.fabric.Get(data[0]).bytes.size() - preamble.length == 4 * 1024 * 1024);
    CHECK_FALSE(pair.fabric.Get(data[0]).closed);

    pair.fabric.Pump();
    REQUIRE(result.objects.size() == 6);
    for (const auto& [headers, bytes] : result.objects) {
        CHECK(bytes == payload);
    }
    CHECK(result.dones == 1);
    CHECK(result.done_reset == false);
    pair.CheckIdle();
}

TEST_CASE("an idle client session is reused, then closed")
{
    auto timeouts = Pair::Immediate();
    timeouts.session_idle = std::chrono::milliseconds(200);
    Pair pair(timeouts);
    pair.origin.SetFetchHandler([](std::shared_ptr<FetchResponder> r) {
        r->Accept({ .largest_location = { 1, 0 } });
        r->Finish();
    });

    FetchResult first;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(first)).has_value());
    pair.fabric.Pump();
    CHECK(first.dones == 1);
    CHECK(pair.requester.ControlChannelCount() == 1);

    FetchResult second;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(second)).has_value());
    pair.fabric.Pump();
    CHECK(second.dones == 1);
    CHECK(second.done_reset == false);
    CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 2);

    for (int i = 0; i < 50 && pair.requester.ControlChannelCount() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    pair.fabric.Pump();
    pair.CheckIdle();
}

TEST_CASE("closing an idle session at once leaves fetches to other nodes running")
{
    Pair pair;
    constexpr std::uint64_t kSecondOrigin = 0x3333;
    auto& second_node = pair.fabric.AddNode(kSecondOrigin);
    PeerFetchTransport second(second_node, spdlog::default_logger(), Pair::Immediate());
    second_node.transport = &second;

    std::shared_ptr<FetchResponder> first_responder;
    std::shared_ptr<FetchResponder> second_responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { first_responder = std::move(r); });
    second.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { second_responder = std::move(r); });

    FetchResult first;
    FetchResult other;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(first)).has_value());
    REQUIRE(pair.requester.Fetch(kSecondOrigin, TestRequest(), Collect(other)).has_value());
    pair.fabric.Pump();
    REQUIRE(first_responder);
    REQUIRE(second_responder);

    REQUIRE(first_responder->Accept({ .largest_location = { 1, 0 } }));
    REQUIRE(first_responder->Finish());
    pair.fabric.Pump();
    CHECK(first.dones == 1);
    CHECK(other.dones == 0);
    CHECK(pair.requester.ControlChannelCount() == 1);
    CHECK(pair.requester.FetchCount() == 1);

    REQUIRE(second_responder->Accept({ .largest_location = { 1, 0 } }));
    REQUIRE(second_responder->Finish());
    pair.fabric.Pump();
    CHECK(other.dones == 1);
    CHECK(other.done_reset == false);
    CHECK(second.ControlChannelCount() == 0);
    CHECK(second.FetchCount() == 0);
    pair.CheckIdle();
}

TEST_CASE("requester stopping a finished response drops the data still queued")
{
    auto timeouts = Pair::Immediate();
    timeouts.session_idle = std::chrono::seconds(30);
    Pair pair(timeouts);
    std::shared_ptr<FetchResponder> responder;
    pair.origin.SetFetchHandler([&](std::shared_ptr<FetchResponder> r) { responder = std::move(r); });

    FetchResult result;
    auto callbacks = Collect(result);
    callbacks.on_object = [](const quicr::ObjectHeaders&, quicr::BytesSpan) { return false; };
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), std::move(callbacks)).has_value());
    pair.fabric.Pump();
    REQUIRE(responder);

    // More than the requester's 4 MiB window is still queued when the response finishes.
    REQUIRE(responder->Accept({ .largest_location = { 1, 5 } }));
    const quicr::Bytes payload(1024 * 1024, 0x42);
    for (std::uint64_t object = 0; object < 6; ++object) {
        CHECK(responder->PublishObject(Object(1, object, payload.size()), payload));
    }
    CHECK(responder->Finish());
    pair.fabric.Pump();

    CHECK(result.dones == 1);
    CHECK(result.done_reset == true);
    CHECK(pair.requester.FetchCount() == 0);
    CHECK(pair.origin.FetchCount() == 0);
    const auto data = pair.fabric.Channels(Pair::kOrigin, DataType::kFetchNewStream);
    REQUIRE(data.size() == 1);
    CHECK(pair.fabric.Get(data[0]).closed);

    // The session stays in use.
    pair.origin.SetFetchHandler([](std::shared_ptr<FetchResponder> r) {
        r->Accept({ .largest_location = { 1, 0 } });
        r->Finish();
    });
    FetchResult next;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(next)).has_value());
    pair.fabric.Pump();
    CHECK(next.dones == 1);
    CHECK(next.done_reset == false);
    CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 2);
}

TEST_CASE("a fetch on a session whose control channel is gone goes out on a new session")
{
    auto timeouts = Pair::Immediate();
    timeouts.session_idle = std::chrono::seconds(30);
    Pair pair(timeouts);
    pair.origin.SetFetchHandler([](std::shared_ptr<FetchResponder> r) {
        r->Accept({ .largest_location = { 1, 0 } });
        r->Finish();
    });

    FetchResult first;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(first)).has_value());
    pair.fabric.Pump();
    CHECK(first.dones == 1);

    auto control = pair.fabric.FindChannel(Pair::kRequester, DataType::kControlSignaling);
    REQUIRE(control.has_value());
    pair.fabric.Sever(*control);

    FetchResult second;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(second)).has_value());
    pair.fabric.Pump();
    REQUIRE(second.response.has_value());
    CHECK(std::holds_alternative<FetchAccepted>(*second.response));
    CHECK(second.dones == 1);
    CHECK(second.done_reset == false);
    CHECK(pair.fabric.Channels(Pair::kRequester, DataType::kControlSignaling).size() == 2);

    // With no route for a new session, the fetch is not sent and no callback runs.
    control = pair.fabric.FindChannel(Pair::kRequester, DataType::kControlSignaling);
    REQUIRE(control.has_value());
    pair.fabric.Sever(*control);
    pair.fabric.route = false;

    FetchResult third;
    CHECK_FALSE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(third)).has_value());
    pair.fabric.Pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(third.responses == 0);
    CHECK(third.dones == 0);
    CHECK(pair.requester.FetchCount() == 0);
}
