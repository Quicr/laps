// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "harness.h"
#include "relay.h"

#include <quicr/handlers/publish_track_handler.h>
#include <quicr/handlers/subscribe_namespace_handler.h>
#include <quicr/handlers/subscribe_track_handler.h>
#include <quicr/session_callbacks.h>

#include <doctest/doctest.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace {
    using namespace laps::test;

    class TrackSubscriber final : public quicr::SubscribeTrackHandler
    {
      public:
        explicit TrackSubscriber(const quicr::FullTrackName& name)
          : SubscribeTrackHandler(name,
                                  0,
                                  quicr::messages::GroupOrder::kAscending,
                                  std::monostate{},
                                  std::nullopt,
                                  true)
        {
        }

        std::vector<std::string> Payloads() const
        {
            std::lock_guard lock(mutex_);
            return payloads_;
        }

      private:
        void ObjectReceived(const quicr::ObjectHeaders&,
                            quicr::BytesSpan data,
                            std::optional<quicr::messages::StreamHeaderProperties>) override
        {
            std::lock_guard lock(mutex_);
            payloads_.emplace_back(data.begin(), data.end());
        }

        mutable std::mutex mutex_;
        std::vector<std::string> payloads_;
    };

    class ClientCallbacks final : public quicr::Session::ClientCallbacks
    {
      public:
        std::vector<std::shared_ptr<TrackSubscriber>> Tracks() const
        {
            std::lock_guard lock(mutex_);
            return tracks_;
        }

        quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceived(
          const std::shared_ptr<quicr::Session>&,
          std::uint64_t,
          const quicr::PublishAttributes& attributes,
          std::weak_ptr<quicr::SubscribeNamespaceHandler>) override
        {
            // Accept all publishes.
            const auto track = std::make_shared<TrackSubscriber>(attributes.track_full_name);
            std::lock_guard lock(mutex_);
            tracks_.push_back(track);
            return quicr::PublishResponse{ {}, track };
        }

      private:
        mutable std::mutex mutex_;
        std::vector<std::shared_ptr<TrackSubscriber>> tracks_;
    };

    quicr::FullTrackName TrackName(const std::string& participant)
    {
        constexpr std::string name = "audio";
        return { quicr::TrackNamespace{ std::vector<std::string>{ "conference", participant } },
                 quicr::Bytes(name.begin(), name.end()) };
    }

    std::shared_ptr<quicr::PublishTrackHandler> PublishTrack(const Client& client, const quicr::FullTrackName& name)
    {
        auto handler = quicr::PublishTrackHandler::Create(name, quicr::TrackMode::kStream, 0, 0, 1000, { 0, 0 });
        client->PublishTrack(handler);
        return handler;
    }

    /**
     * @brief Publishes the payload in a new group per attempt until the subscriber receives an object
     *
     * @details The relay drops objects for a track until the subscriber's PUBLISH_OK reaches it, which neither
     *      client can observe. A new group per attempt keeps each attempt on a stream of its own.
     */
    void PublishUntilReceived(quicr::PublishTrackHandler& publisher,
                              const TrackSubscriber& subscriber,
                              const std::string& payload)
    {
        const quicr::Bytes bytes(payload.begin(), payload.end());
        std::uint64_t group_id = 0;
        REQUIRE(WaitFor([&] {
            if (publisher.CanPublish()) {
                const quicr::ObjectHeaders headers{ .group_id = group_id++,
                                                    .object_id = 0,
                                                    .subgroup_id = 0,
                                                    .payload_length = bytes.size(),
                                                    .status = quicr::ObjectStatus::kAvailable,
                                                    .priority = std::nullopt,
                                                    .ttl = std::nullopt,
                                                    .track_mode = quicr::TrackMode::kStream,
                                                    .extensions = std::nullopt,
                                                    .immutable_extensions = std::nullopt };
                publisher.PublishObject(headers, bytes);
            }
            return !subscriber.Payloads().empty();
        }));
    }
}

TEST_CASE("SUBSCRIBE_TRACKS base flow")
{
    const quicr::TrackNamespace prefix{ std::vector<std::string>{ "conference" } };
    const auto before = TrackName("1");
    const auto after = TrackName("2");

    const laps::Relay relay(TestConfig());
    Client publisher("publisher");
    const auto acceptor = std::make_shared<ClientCallbacks>();
    Client subscriber("subscriber", acceptor);

    // Track published prior to SUBSCRIBE_TRACKS.
    const auto published_before = PublishTrack(publisher, before);
    REQUIRE(WaitFor([&] { return published_before->GetStatus() == quicr::PublishTrackHandler::Status::kPaused; }));

    // SUBSCRIBE_TRACKS should receive PUBLISH and objects.
    const auto handler =
      quicr::SubscribeNamespaceHandler::Create(prefix, quicr::SubscribeNamespaceHandler::Mode::kTracks);
    subscriber->SubscribeNamespace(handler);
    REQUIRE(WaitFor([&] { return handler->GetStatus() == quicr::SubscribeNamespaceHandler::Status::kOk; }));
    REQUIRE(WaitFor([&] { return acceptor->Tracks().size() == 1; }));
    const auto track_before = acceptor->Tracks().front();
    CHECK(track_before->GetFullTrackName().name_space == before.name_space);
    CHECK(track_before->GetFullTrackName().name == before.name);
    PublishUntilReceived(*published_before, *track_before, "before");

    // Later PUBLISH should also forward.
    const auto published_after = PublishTrack(publisher, after);
    REQUIRE(WaitFor([&] { return acceptor->Tracks().size() == 2; }));
    const auto track_after = acceptor->Tracks().back();
    CHECK(track_after->GetFullTrackName().name_space == after.name_space);
    CHECK(track_after->GetFullTrackName().name == after.name);
    PublishUntilReceived(*published_after, *track_after, "after");

    CHECK(track_before->Payloads().front() == "before");
    CHECK(track_after->Payloads().front() == "after");
}
