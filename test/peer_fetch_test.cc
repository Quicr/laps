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
            events_.push_back([this, channel_id, is_new, data = std::move(data)] {
                const auto& channel = channels_.at(channel_id);
                if (channel.closed && channel.destination_stopped) {
                    return;
                }
                nodes_.at(channel.destination)
                  ->transport->OnChannelData(channel.source, channel_id, channel.type, is_new, data);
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
                nodes_.at(node_id)->transport->OnChannelClosed(node_id, channel_id, reset);
            });
        }

        std::map<std::uint64_t, std::unique_ptr<Node>> nodes_;
        std::map<std::uint64_t, Channel> channels_;
        std::uint64_t next_channel_id_{ 1 };
        std::deque<std::function<void()>> events_;
    };

    struct FetchResult
    {
        std::optional<FetchResponse> response;
        std::vector<std::pair<quicr::ObjectHeaders, quicr::Bytes>> objects;
        std::optional<bool> done_reset;
        int responses{ 0 };
        int dones{ 0 };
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

        explicit Pair(PeerFetchTransport::Timeouts timeouts = {})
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
            CHECK(requester.TransactionCount() == 0);
            CHECK(origin.TransactionCount() == 0);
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

TEST_CASE("transaction frames split across chunks")
{
    const auto first = EncodeTransactionFrame({ 7, kTransactionEnd, Payload("hello") });
    const auto second = EncodeTransactionFrame({ 300, kTransactionReset | kTransactionResponder, {} });

    quicr::Bytes bytes = first;
    bytes.insert(bytes.end(), second.begin(), second.end());

    TransactionFrameReader reader;
    std::vector<TransactionFrame> frames;
    for (const auto byte : bytes) {
        reader.Push(std::span(&byte, 1));
        while (auto frame = reader.Next()) {
            frames.push_back(std::move(*frame));
        }
    }

    REQUIRE(frames.size() == 2);
    CHECK(frames[0].transaction_id == 7);
    CHECK(frames[0].End());
    CHECK_FALSE(frames[0].FromResponder());
    CHECK(frames[0].message == Payload("hello"));
    CHECK(frames[1].transaction_id == 300);
    CHECK(frames[1].Reset());
    CHECK(frames[1].FromResponder());
    CHECK(frames[1].message.empty());
}

TEST_CASE("transaction frame with unknown flags is rejected")
{
    TransactionFrameReader reader;
    reader.Push(EncodeTransactionFrame({ 1, 0x80, {} }));
    CHECK_THROWS_AS(reader.Next(), quicr::messages::ProtocolViolationException);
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

TEST_CASE("concurrent fetches share one control channel per direction")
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

    // A later fetch opens new control channels.
    FetchResult third;
    REQUIRE(pair.requester.Fetch(Pair::kOrigin, TestRequest(), Collect(third)).has_value());
    pair.fabric.Pump();
    CHECK(pair.fabric.ChannelsCreated(DataType::kControlSignaling) == 3);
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
    Pair pair({ .response = std::chrono::milliseconds(200), .data = std::chrono::milliseconds(200) });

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
    CHECK(pair.requester.TransactionCount() == 0);
}

TEST_CASE("data channel for an unknown fetch is stopped")
{
    Pair pair;

    const auto created = pair.origin_node.CreateNodeChannel(Pair::kRequester, DataType::kFetchNewStream, 1);
    REQUIRE(created.status == NodeChannelStatus::kOk);
    FetchStreamWriter writer(999, quicr::messages::GroupOrder::kAscending);
    auto header = std::make_shared<const std::vector<std::uint8_t>>(writer.Header());
    REQUIRE(pair.origin_node.SendToNodeChannel(created.channel_id, header) == NodeChannelStatus::kOk);
    pair.fabric.Pump();

    CHECK(pair.fabric.OpenChannels(DataType::kFetchNewStream) == 0);
}
