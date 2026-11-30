// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "config.h"

#include <quicr/session.h>
#include <quicr/session_manager.h>

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace laps::test {
    using namespace std::chrono_literals;

    template<typename Predicate>
    bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout = 5s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!predicate()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }

    /// The relay's client port. ctest gives each test its own port, and the next one for peering.
    inline std::uint16_t TestPort()
    {
        const char* port = std::getenv("LAPS_TEST_PORT");
        return port == nullptr ? 42000 : static_cast<std::uint16_t>(std::stoul(port));
    }

    /**
     * @brief Relay configuration for a test, listening on loopback with the test certificate
     */
    inline Config TestConfig()
    {
        Config config;
        config.relay_id_ = "relay";
        config.tls_cert_filename_ = "server-cert.pem";
        config.tls_key_filename_ = "server-key.pem";
        config.port = TestPort();
        config.peering.listening_port = TestPort() + 1;
        return config;
    }

    /**
     * @brief A client session connected to the test relay, with a transport of its own
     */
    class Client
    {
      public:
        explicit Client(const std::string& endpoint_id,
                        std::shared_ptr<quicr::Session::ClientCallbacks> callbacks = nullptr)
          : session_(Connect(manager_, endpoint_id, std::move(callbacks)))
        {
            REQUIRE(session_ != nullptr);
            REQUIRE(WaitFor([&] { return session_->GetStatus() == quicr::Session::Status::kReady; }));
        }

        quicr::Session* operator->() const { return session_.get(); }

      private:
        static std::shared_ptr<quicr::Session> Connect(quicr::SessionManager& manager,
                                                       const std::string& endpoint_id,
                                                       std::shared_ptr<quicr::Session::ClientCallbacks> callbacks)
        {
            quicr::ClientConfig config;
            config.endpoint_id = endpoint_id;
            config.connect_uri = "moq://127.0.0.1:" + std::to_string(TestPort()) + "/relay";
            return manager.AddTransport(config, std::move(callbacks)).lock();
        }

        quicr::SessionManager manager_;
        const std::shared_ptr<quicr::Session> session_;
    };
}
