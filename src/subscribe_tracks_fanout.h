#pragma once

#include "quicr/handlers/publish_track_handler.h"
#include "quicr/track_name.h"

#include <map>

namespace laps {
    /**
     * @brief Downstream track publications and ranking for one SUBSCRIBE_TRACKS interest.
     */
    class SubscribeTracksFanout
    {
      public:
        /**
         * @brief Tracked property value struct
         * @details Structure of variables for tracked property values
         */
        struct TrackPropertyValue
        {
            uint64_t latest_value;   // Latest value sampled
            uint64_t latest_tick_ms; // Latest tick value when last sampled
        };

        SubscribeTracksFanout(const quicr::TrackNamespace& prefix,
                              std::weak_ptr<quicr::Clock> tick_service,
                              std::uint64_t connection_id,
                              std::weak_ptr<quicr::Session> session);

        virtual ~SubscribeTracksFanout() = default;

        const quicr::TrackNamespace& GetPrefix() const { return prefix_; }
        std::uint64_t GetConnectionId() const { return connection_id_; }

        std::uint64_t PublishTracksCount() const { return published_tracks_.size(); }

        void EndSubgroup(uint64_t group_id, uint64_t subgroup_id, bool completed);

        quicr::PublishTrackHandler::PublishObjectStatus PublishObject(
          std::uint64_t track_full_name_hash,
          const quicr::ObjectHeaders& object_headers,
          quicr::BytesSpan data,
          std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt,
          bool end_of_group = false);

        quicr::PublishTrackHandler::PublishObjectStatus ForwardPublishedData(
          std::uint64_t track_full_name_hash,
          bool is_new_stream,
          uint64_t group_id,
          uint64_t subgroup_id,
          std::shared_ptr<const std::vector<uint8_t>> data);

        /// Publish a track under this namespace. The session sends PUBLISH;
        virtual void PublishTrack(std::shared_ptr<quicr::PublishTrackHandler> handler);
        void UnpublishTrack(std::uint64_t track_alias);
        void UnpublishTracks();

        /**
         * @brief Updates the track ranking
         * @details TrackRanking instance calls this method for each namespace to update the top-n/ranked tracks
         *
         * @param ordered_tracks            Span of track property values with sequence number, latest tick, and
         * connection IDs
         */
        virtual void UpdateTrackRanking(
          std::span<const std::tuple<std::uint64_t, uint64_t, uint64_t, uint64_t>> ordered_tracks);

        /*
         * Getter/Setters
         */
        constexpr void SetMaxSelected(const uint64_t max) { max_tracks_selected_ = max; }
        constexpr uint64_t GetMaxSelected() { return max_tracks_selected_; }

        constexpr void SetInactiveAge(const uint64_t age_ms) { inactive_age_ms_ = age_ms; }
        constexpr uint64_t GetInactiveAge() { return inactive_age_ms_; }

        constexpr void SetPropertyType(const uint64_t prop) { property_type_ = prop; }
        constexpr uint64_t GetPropertyType() { return property_type_.value_or(0); }

        /**
         * @brief True when a matching publish should be forwarded on this subscription
         *
         * @details The relay's own admin subscribe-tracks interest consumes objects locally and has
         *      no session to publish on.
         */
        virtual bool ForwardsPublishedTracks() const { return true; }

      private:
        const quicr::TrackNamespace prefix_;
        const std::uint64_t connection_id_;
        const std::weak_ptr<quicr::Session> session_;

        uint64_t max_tracks_selected_{ 1 };       // Max tracks to select as candidate top-n
        uint64_t inactive_age_ms_{ 10000 };       // Age in ms of a track that is considered stale/inactive
        std::optional<uint64_t> property_type_;   // Property type to rank by
        uint64_t delay_publish_done_ms_{ 20000 }; // Delay sending publish done to allow publish to come back

        std::weak_ptr<quicr::Clock> tick_service_;

        struct ActiveTrack
        {
            uint64_t last_updated_tick;
            std::weak_ptr<quicr::PublishTrackHandler> handler;
        };

        std::map<std::uint64_t, ActiveTrack> published_tracks_; // Key is track alias

        /// Track publishers keyed by the full-track-name hash. libquicr no longer stores these on the namespace handler.
        std::map<std::uint64_t, std::shared_ptr<quicr::PublishTrackHandler>> handlers_;
    };
} // namespace laps
