#pragma once

#include "client_manager.h"

#include <quicr/handlers/fetch_track_handler.h>

#include <functional>

namespace laps {
    /**
     * @brief Fetch track handler
     * @details Fetch track handler used for the subscribe command line option.
     */
    class FetchTrackHandler : public quicr::FetchTrackHandler
    {
      public:
        /// Receives each fetched object.
        using ObjectSink = std::function<void(const quicr::ObjectHeaders&, quicr::BytesSpan)>;

      private:
        FetchTrackHandler(ObjectSink sink,
                          const quicr::FullTrackName& full_track_name,
                          std::uint8_t priority,
                          const quicr::messages::Location& start_location,
                          const quicr::messages::FetchEndLocation& end_location,
                          quicr::messages::GroupOrder group_order);

      public:
        static std::shared_ptr<FetchTrackHandler> Create(
          ObjectSink sink,
          const quicr::FullTrackName& full_track_name,
          std::uint8_t priority,
          const quicr::messages::Location& start_location,
          const quicr::messages::FetchEndLocation& end_location,
          quicr::messages::GroupOrder group_order = quicr::messages::GroupOrder::kAscending)
        {
            return std::shared_ptr<FetchTrackHandler>(new FetchTrackHandler(
              std::move(sink), full_track_name, priority, start_location, end_location, group_order));
        }

        static std::shared_ptr<FetchTrackHandler> Create(
          const std::shared_ptr<quicr::PublishFetchHandler>& publish_fetch_handler,
          const quicr::FullTrackName& full_track_name,
          std::uint8_t priority,
          const quicr::messages::Location& start_location,
          const quicr::messages::FetchEndLocation& end_location,
          quicr::messages::GroupOrder group_order = quicr::messages::GroupOrder::kAscending)
        {
            // The session has already parsed the fetch header, so the outbound fetch writes its own, using
            // the publish handler's request id.
            return Create(
              [publish_fetch_handler](const quicr::ObjectHeaders& headers, quicr::BytesSpan data) {
                  publish_fetch_handler->PublishObject(headers, data);
              },
              full_track_name,
              priority,
              start_location,
              end_location,
              group_order);
        }

        void StatusChanged(Status status) override;
        void ObjectReceived(const quicr::ObjectHeaders& object_headers,
                            quicr::BytesSpan data,
                            std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt) override;

      private:
        ObjectSink sink_;
    };
} // namespace laps
