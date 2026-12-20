// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "publish_handler.h"
#include "peering_bridge.h"

#include <quicr/handlers/publish_track_handler.h>
#include <quicr/messages/message_serialisation.h>

namespace laps {
    /**
     * @brief Publish track handler
     * @details Publish track handler used for the publish command line option
     */
    PublishTrackHandler::PublishTrackHandler(const quicr::FullTrackName& full_track_name,
                                             quicr::TrackMode track_mode,
                                             uint8_t publisher_priority,
                                             uint8_t publish_object_priority,
                                             uint32_t default_ttl,
                                             quicr::messages::Location start_location,
                                             ClientManager& server,
                                             std::uint64_t connection_id,
                                             std::optional<quicr::messages::StreamHeaderProperties> stream_mode)
      : quicr::PublishTrackHandler(full_track_name,
                                   track_mode,
                                   publisher_priority,
                                   publish_object_priority,
                                   default_ttl,
                                   stream_mode,
                                   start_location)
      , server_(server)
      , connection_id_(connection_id)
      , start_location_(start_location)
    {
    }

    PublishTrackHandler::~PublishTrackHandler()
    {
        server_.metrics_publisher_.RemovePublishTrack(GetConnectionId(), GetFullTrackName());
    }

    void PublishTrackHandler::StatusChanged(Status status)
    {
        if (status == Status::kOk) {
            SPDLOG_TRACE("Publish track alias {0} has subscribers", GetTrackAlias().value());
        } else {
            std::string reason = "";
            switch (status) {
                case Status::kNotConnected:
                    reason = "not connected";
                    break;
                case Status::kNotAnnounced:
                    reason = "not announced";
                    break;
                case Status::kAnnounceNotAuthorized:
                    reason = "not authorized";
                    break;
                case Status::kPendingAnnounceResponse:
                    reason = "pending announce response";
                    break;
                case Status::kNoSubscribers:
                    reason = "no subscribers";
                    break;
                case Status::kSendingUnannounce:
                    reason = "sending unannounce";
                    break;
                case Status::kPaused:
                    reason = "paused";
                    // TODO: Pause should likely clear out all subgroups in flight and start over fresh
                    break;
                case Status::kSubscriptionUpdated:
                    reason = "subscription updated";
                    break;
                case Status::kNewGroupRequested:
                    reason = "new group requested";
                    break;
                default:
                    break;
            }
            SPDLOG_INFO("Publish track alias: {0} state change, reason: {1}", GetTrackAlias().value(), reason);
        }
    }

    void PublishTrackHandler::MetricsSampled(const quicr::PublishTrackMetrics& metrics)
    {
        const auto tfn = GetFullTrackName();
        server_.metrics_publisher_.QueuePublishMetrics(GetConnectionId(), tfn, metrics);
    }

    bool PublishTrackHandler::SentFirstObject(uint32_t group_id, uint32_t subgroup_id)
    {
        const auto group_it = stream_info_by_group_.find(group_id);
        if (group_it != stream_info_by_group_.end()) {
            const auto subgroup_it = group_it->second.find(subgroup_id);
            if (subgroup_it != group_it->second.end()) {
                return subgroup_it->second.last_object_id.has_value();
            }
        }

        return false;
    }

    void PublishTrackHandler::AbruptCloseAllSubgroups()
    {
        std::vector<std::pair<uint64_t, uint64_t>> rm_subgroups;

        for (auto group : stream_info_by_group_) {
            for (auto& [subgroup, si] : group.second) {
                rm_subgroups.emplace_back(group.first, subgroup);
            }
        }

        for (auto& [group, subgroup] : rm_subgroups) {
            EndSubgroup(group, subgroup, false);
        }
    }

    void PublishTrackHandler::EndSubgroup(uint64_t group_id, uint64_t subgroup_id, bool completed)
    {
        // Call base class end subgroup to clean up handler state
        quicr::PublishTrackHandler::EndSubgroup(group_id, subgroup_id, completed);

        // Notify peering manager
        if (GetTrackAlias().has_value()) {
            server_.peer_manager_.EndSubgroup(
              kFabricScope, FabricTrackHash(GetFullTrackName()), group_id, subgroup_id, !completed);
        }
    }

    quicr::PublishTrackHandler::PublishObjectStatus PublishTrackHandler::PublishRelayedObject(
      const quicr::ObjectHeaders& object_headers,
      quicr::BytesSpan data,
      std::optional<quicr::messages::StreamHeaderProperties> stream_mode,
      bool end_of_group)
    {
        // PublishObject writes the handler's publisher priority into the subgroup header or datagram.
        if (object_headers.priority.has_value()) {
            SetPublisherPriority(*object_headers.priority);
        }

        if (object_headers.track_mode != quicr::TrackMode::kDatagram || !GetTrackAlias().has_value()) {
            return PublishObject(object_headers, data, stream_mode);
        }

        // PublishObject can neither set the end of group bit nor send a status datagram.
        quicr::Bytes encoded;
        if (object_headers.status == quicr::ObjectStatus::kAvailable) {
            quicr::messages::ObjectDatagram datagram;
            datagram.track_alias = *GetTrackAlias();
            datagram.group_id = object_headers.group_id;
            datagram.object_id = object_headers.object_id;
            datagram.priority = GetPublisherPriority();
            datagram.extensions = object_headers.extensions;
            datagram.immutable_extensions = object_headers.immutable_extensions;
            datagram.payload.assign(data.begin(), data.end());
            datagram.end_of_group = end_of_group;
            encoded << datagram;
        } else {
            quicr::messages::ObjectDatagramStatus datagram;
            datagram.track_alias = *GetTrackAlias();
            datagram.group_id = object_headers.group_id;
            datagram.object_id = object_headers.object_id;
            datagram.publisher_priority = GetPublisherPriority();
            datagram.extensions = object_headers.extensions;
            datagram.immutable_extensions = object_headers.immutable_extensions;
            datagram.status = object_headers.status;
            encoded << datagram;
        }

        return ForwardPublishedData(false,
                                    object_headers.group_id,
                                    object_headers.subgroup_id,
                                    std::make_shared<const std::vector<std::uint8_t>>(std::move(encoded)));
    }

    void PublishTrackHandler::RequestOkReceived(const quicr::messages::Parameters& params)
    {
        quicr::PublishTrackHandler::RequestOkReceived(params);

        switch (GetStatus()) {
            case Status::kNewGroupRequested:
                [[fallthrough]];
            case Status::kOk:
                [[fallthrough]];
            case Status::kPaused:
                [[fallthrough]];
            default: {
                const auto delivery_timeout =
                  params.Get<std::uint64_t>(quicr::messages::ParameterType::kDeliveryTimeout).value_or(0);
                const auto priority =
                  params.Get<std::uint8_t>(quicr::messages::ParameterType::kSubscriberPriority).value_or(0);
                const auto group_order = quicr::messages::ResolveGroupOrder(params);
                const auto publisher_default_group_order = quicr::messages::GroupOrder::kAscending;
                const auto forward = quicr::messages::ResolveForward(params, true);
                const auto new_group_request_id =
                  params.Get<std::uint64_t>(quicr::messages::ParameterType::kNewGroupRequest);

                quicr::messages::Filter filter;
                if (params.Contains(quicr::messages::ParameterType::kSubscriptionFilter)) {
                    filter = params.GetFilter(quicr::messages::FilterType::kSubscriptionFilter);
                } else if (params.Contains(quicr::messages::ParameterType::kTrackFilter)) {
                    filter = params.GetFilter(quicr::messages::FilterType::kTrackFilter);
                }

                quicr::SubscribeAttributes attrs;
                attrs.delivery_timeout = std::chrono::milliseconds{ delivery_timeout };
                attrs.expires = attrs.delivery_timeout;
                attrs.priority = priority;
                attrs.group_order = group_order;
                attrs.publisher_default_group_order = publisher_default_group_order;
                attrs.forward = forward;
                attrs.new_group_request_id = new_group_request_id;

                if (priority) {
                    publish_object_priority_ = priority;
                }

                // A peer may publish the same track name from another source, which would duplicate the objects.
                if (!server_.HasLocalPublisher(GetFullTrackName())) {
                    server_.NotifyPeeringSubscribe(GetFullTrackName(), attrs);
                }
                break;
            }
        }
    }
}
