#pragma once

#include "client_manager.h"

namespace laps {
    /**
     * @brief Publish track handler
     * @details Publish track handler used for the publish command line option
     */
    class PublishTrackHandler : public quicr::PublishTrackHandler
    {
      public:
        PublishTrackHandler(const quicr::FullTrackName& full_track_name,
                            quicr::TrackMode track_mode,
                            uint8_t publisher_priority,
                            uint8_t publish_object_priority,
                            uint32_t default_ttl,
                            quicr::messages::Location start_location,
                            ClientManager& server,
                            std::uint64_t connection_id,
                            std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt);

        ~PublishTrackHandler();

        std::uint64_t GetConnectionId() const noexcept { return connection_id_; }

        void StatusChanged(Status status) override;
        void MetricsSampled(const quicr::PublishTrackMetrics& metrics) override;

        // note: pipelining starts after the first object
        bool SentFirstObject(uint32_t group_id, uint32_t subgroup_id);

        void SetBaseTrackAlias(uint64_t track_alias) { track_alias_ = track_alias; }

        void AbruptCloseAllSubgroups();

        void EndSubgroup(uint64_t group_id, uint64_t subgroup_id, bool completed) override;

        /**
         * @brief Publish an object received from a publisher, keeping the priority and framing it arrived with
         *
         * @param object_headers        Object headers, with the priority already resolved against the
         *                              publisher's default
         * @param data                  Object payload
         * @param stream_mode           Subgroup header properties of a stream object
         * @param end_of_group          Whether a datagram carried the end of group bit
         */
        PublishObjectStatus PublishRelayedObject(const quicr::ObjectHeaders& object_headers,
                                                 quicr::BytesSpan data,
                                                 std::optional<quicr::messages::StreamHeaderProperties> stream_mode,
                                                 bool end_of_group = false);

        static std::shared_ptr<PublishTrackHandler> Create(const quicr::FullTrackName& full_track_name,
                                                           quicr::TrackMode track_mode,
                                                           uint8_t publisher_priority,
                                                           uint8_t publish_object_priority,
                                                           uint32_t default_ttl,
                                                           quicr::messages::Location start_location,
                                                           ClientManager& server,
                                                           std::uint64_t connection_id)
        {
            return std::make_shared<PublishTrackHandler>(full_track_name,
                                                         track_mode,
                                                         publisher_priority,
                                                         publish_object_priority,
                                                         default_ttl,
                                                         start_location,
                                                         server,
                                                         connection_id);
        }

      protected:
        void RequestOkReceived(const quicr::messages::Parameters& params) override;

      private:
        ClientManager& server_;
        const std::uint64_t connection_id_;

      public:
        /*
         * Filter related variables
         */
        quicr::messages::Location start_location_{ 0, 0 };
        std::optional<std::uint64_t> end_group_; ///< Last group of an absolute-range subscription

        /**
         * @brief Check if an object location passes the subscriber's filter
         *
         * @param location              Object group and object id
         *
         * @return True when the location is within the start location and end group
         */
        bool InFilter(const quicr::messages::Location& location) const noexcept
        {
            return location >= start_location_ && (!end_group_.has_value() || location.group <= *end_group_);
        }
    };

} // namespace laps
