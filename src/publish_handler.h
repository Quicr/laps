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
    };

} // namespace laps
