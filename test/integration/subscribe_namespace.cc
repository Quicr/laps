// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "harness.h"
#include "relay.h"

#include <quicr/handlers/publish_namespace_handler.h>
#include <quicr/handlers/subscribe_namespace_handler.h>

#include <doctest/doctest.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
    using namespace laps::test;

    class NamespaceSubscriber final : public quicr::SubscribeNamespaceHandler
    {
      public:
        explicit NamespaceSubscriber(const quicr::TrackNamespace& prefix)
          : SubscribeNamespaceHandler(prefix, Mode::kNamespaces)
        {
        }

        std::vector<quicr::TrackNamespace> Namespaces() const
        {
            std::lock_guard lock(mutex_);
            return namespaces_;
        }

      private:
        void NamespaceReceived(const quicr::TrackNamespace& suffix) override
        {
            std::lock_guard lock(mutex_);
            namespaces_.push_back(ExpandSuffix(suffix));
        }

        mutable std::mutex mutex_;
        std::vector<quicr::TrackNamespace> namespaces_;
    };

    std::shared_ptr<quicr::PublishNamespaceHandler> PublishNamespace(Client& client,
                                                                     const quicr::TrackNamespace& name_space)
    {
        auto handler = quicr::PublishNamespaceHandler::Create(name_space);
        client->PublishNamespace(handler);
        REQUIRE(WaitFor([&] { return handler->GetStatus() == quicr::PublishNamespaceHandler::Status::kOk; }));
        return handler;
    }
}

TEST_CASE("SUBSCRIBE_NAMESPACE subscriber recieves NAMESPACEs")
{
    const quicr::TrackNamespace prefix{ std::vector<std::string>{ "conference" } };
    const quicr::TrackNamespace before{ std::vector<std::string>{ "conference", "1" } };
    const quicr::TrackNamespace after{ std::vector<std::string>{ "conference", "2" } };

    const laps::Relay relay(TestConfig());
    Client publisher("publisher");
    Client subscriber("subscriber");

    // Namespace published prior to SUBSCRIBE_NAMESPACE.
    const auto published_before = PublishNamespace(publisher, before);

    // SUBSCRIBE_NAMESPACE should receive the above.
    const auto handler = std::make_shared<NamespaceSubscriber>(prefix);
    subscriber->SubscribeNamespace(handler);
    REQUIRE(WaitFor([&] { return handler->GetStatus() == quicr::SubscribeNamespaceHandler::Status::kOk; }));
    REQUIRE(WaitFor([&] { return !handler->Namespaces().empty(); }));
    CHECK(handler->Namespaces() == std::vector{ before });

    // A later PUBLISH_NAMESPACE should produce a NAMESPACE to the subscriber.
    const auto published_after = PublishNamespace(publisher, after);
    REQUIRE(WaitFor([&] { return handler->Namespaces().size() >= 2; }));
    CHECK(handler->Namespaces() == std::vector{ before, after });
}
