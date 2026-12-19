// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "peer_control.h"

#include <quicr/messages/message.h>
#include <quicr/messages/parameters.h>

namespace laps::peering {
    using quicr::messages::ControlMessageType;
    using quicr::messages::Message;
    using quicr::messages::ProtocolViolationException;
    using quicr::messages::operator<<;

    namespace {
        /// Varint at `data[offset]`, or nullopt when its bytes have not all arrived.
        std::optional<std::uint64_t> PeekUintVar(std::span<const std::uint8_t> data, std::size_t& offset)
        {
            if (offset >= data.size()) {
                return std::nullopt;
            }
            const auto size = quicr::UintVar::Size(data[offset]);
            if (data.size() - offset < size) {
                return std::nullopt;
            }
            const quicr::UintVar value(data.subspan(offset, size));
            offset += size;
            return static_cast<std::uint64_t>(value);
        }

        void ExpectConsumed(quicr::BytesSpan payload, const char* message)
        {
            if (!payload.empty()) {
                throw ProtocolViolationException(message);
            }
        }
    }

    quicr::Bytes EncodeTransactionFrame(const TransactionFrame& frame)
    {
        quicr::Bytes bytes;
        bytes.reserve(frame.message.size() + 12);
        bytes << quicr::UintVar(frame.transaction_id);
        bytes.push_back(frame.flags);
        bytes << quicr::UintVar(frame.message.size());
        bytes.insert(bytes.end(), frame.message.begin(), frame.message.end());
        return bytes;
    }

    void TransactionFrameReader::Push(std::span<const std::uint8_t> data)
    {
        if (offset_ > 0 && offset_ == buffer_.size()) {
            buffer_.clear();
            offset_ = 0;
        }
        buffer_.insert(buffer_.end(), data.begin(), data.end());
    }

    std::optional<TransactionFrame> TransactionFrameReader::Next()
    {
        const std::span<const std::uint8_t> data(buffer_);
        std::size_t pos = offset_;

        const auto transaction_id = PeekUintVar(data, pos);
        if (!transaction_id || pos >= data.size()) {
            return std::nullopt;
        }

        const auto flags = data[pos++];
        if (flags & ~kTransactionKnownFlags) {
            throw ProtocolViolationException("Unknown transaction frame flags");
        }

        const auto length = PeekUintVar(data, pos);
        if (!length) {
            return std::nullopt;
        }
        if (*length > kMaxControlMessageSize) {
            throw ProtocolViolationException("Transaction frame message too large");
        }
        if (data.size() - pos < *length) {
            return std::nullopt;
        }

        TransactionFrame frame;
        frame.transaction_id = *transaction_id;
        frame.flags = flags;
        frame.message.assign(data.begin() + pos, data.begin() + pos + *length);
        offset_ = pos + *length;

        // Keep the buffer from growing without bound on a long-lived channel.
        if (offset_ == buffer_.size()) {
            buffer_.clear();
            offset_ = 0;
        } else if (offset_ > 4096 && offset_ * 2 > buffer_.size()) {
            buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(offset_));
            offset_ = 0;
        }

        return frame;
    }

    ControlMessage SplitControlMessage(quicr::BytesSpan message)
    {
        std::size_t pos = 0;
        const auto type = PeekUintVar(message, pos);
        if (!type || message.size() - pos < 2) {
            throw ProtocolViolationException("Truncated control message header");
        }

        const std::size_t length = (static_cast<std::size_t>(message[pos]) << 8) | message[pos + 1];
        pos += 2;
        if (message.size() - pos != length) {
            throw ProtocolViolationException("Control message length does not match its payload");
        }

        return { static_cast<ControlMessageType>(*type), message.subspan(pos) };
    }

    quicr::Bytes EncodeFetch(const FetchMessage& msg)
    {
        // An absent end object is the whole group, written as object zero. Otherwise the wire
        // value is one past the last object.
        const quicr::messages::Location wire_end{
            .group = msg.end.group,
            .object = msg.end.object.has_value() ? *msg.end.object + 1 : 0,
        };

        auto params = quicr::messages::Parameters{}
                        .Add(quicr::messages::ParameterType::kSubscriberPriority, msg.priority)
                        .AddOptional(quicr::messages::ParameterType::kGroupOrder, msg.group_order);

        auto built = Message{}.PrependType(ControlMessageType::kFetch).ReserveLength();
        built.Append(quicr::UintVar(msg.request_id))
          .Append(quicr::messages::FetchType::kStandalone)
          .Append(msg.track_full_name.name_space)
          .Append(msg.track_full_name.name)
          .Append(msg.start)
          .Append(wire_end)
          .Append(params);
        return *built.ToBytes();
    }

    quicr::Bytes EncodeFetchOk(const FetchOkMessage& msg)
    {
        const auto extensions =
          quicr::messages::TrackExtensions{}
            .Add(quicr::messages::ExtensionType::kDeliveryTimeout, 0)
            .Add(quicr::messages::ExtensionType::kMaxCacheDuration, 0)
            .Add(quicr::messages::ExtensionType::kDefaultPublisherGroupOrder, msg.publisher_group_order)
            .Add(quicr::messages::ExtensionType::kDefaultPublisherPriority, 1)
            .Add(quicr::messages::ExtensionType::kDynamicGroups, true);

        auto built = Message{}.PrependType(ControlMessageType::kFetchOk).ReserveLength();
        built.Append(static_cast<std::uint8_t>(msg.end_of_track ? 1 : 0))
          .Append(msg.end_location)
          .Append(quicr::messages::Parameters{})
          .Append(extensions);
        return *built.ToBytes();
    }

    quicr::Bytes EncodeRequestError(const RequestErrorMessage& msg)
    {
        auto built = Message{}.PrependType(ControlMessageType::kRequestError).ReserveLength();
        built.Append(msg.error_code)
          .Append(quicr::UintVar(msg.retry_interval_ms))
          .Append(quicr::Bytes(msg.reason.begin(), msg.reason.end()));
        return *built.ToBytes();
    }

    FetchMessage DecodeFetch(quicr::BytesSpan payload)
    {
        FetchMessage msg;
        msg.request_id = Message::ParseField<std::uint64_t>(payload);

        const auto fetch_type = Message::ParseField<quicr::messages::FetchType>(payload);
        if (fetch_type != quicr::messages::FetchType::kStandalone) {
            throw ProtocolViolationException("Only standalone FETCH is accepted between relays");
        }

        msg.track_full_name.name_space = Message::ParseField<quicr::TrackNamespace>(payload);
        msg.track_full_name.name = Message::ParseField<quicr::Bytes>(payload);
        msg.start = Message::ParseField<quicr::messages::Location>(payload);
        const auto wire_end = Message::ParseField<quicr::messages::Location>(payload);
        const auto params = Message::ParseField<quicr::messages::Parameters>(payload);
        ExpectConsumed(payload, "FETCH has trailing bytes");

        msg.end.group = wire_end.group;
        if (wire_end.object == 0) {
            msg.end.object = std::nullopt;
        } else {
            msg.end.object = wire_end.object - 1;
        }

        msg.priority = params.Get<std::uint8_t>(quicr::messages::ParameterType::kSubscriberPriority).value_or(128);
        msg.group_order = quicr::messages::ResolveGroupOrder(params);
        return msg;
    }

    FetchOkMessage DecodeFetchOk(quicr::BytesSpan payload)
    {
        FetchOkMessage msg;
        msg.end_of_track = Message::ParseField<std::uint8_t>(payload) != 0;
        msg.end_location = Message::ParseField<quicr::messages::Location>(payload);
        [[maybe_unused]] const auto params = Message::ParseField<quicr::messages::Parameters>(payload);
        const auto extensions = Message::ParseField<quicr::messages::TrackExtensions>(payload);
        ExpectConsumed(payload, "FETCH_OK has trailing bytes");

        msg.publisher_group_order =
          extensions.Get<quicr::messages::GroupOrder>(quicr::messages::ExtensionType::kDefaultPublisherGroupOrder)
            .value_or(quicr::messages::GroupOrder::kAscending);
        return msg;
    }

    RequestErrorMessage DecodeRequestError(quicr::BytesSpan payload)
    {
        RequestErrorMessage msg;
        msg.error_code = Message::ParseField<quicr::ErrorCode>(payload);
        msg.retry_interval_ms = Message::ParseField<std::uint64_t>(payload);
        const auto reason = Message::ParseField<quicr::Bytes>(payload);
        msg.reason.assign(reason.begin(), reason.end());
        // A REDIRECT carries more fields. Relays do not redirect each other, so they are not read.
        return msg;
    }

    FetchStreamWriter::FetchStreamWriter(std::uint64_t request_id, quicr::messages::GroupOrder group_order)
      : request_id_(request_id)
      , state_(group_order)
    {
    }

    quicr::Bytes FetchStreamWriter::Header() const
    {
        quicr::messages::FetchHeader header;
        header.request_id = request_id_;
        quicr::Bytes bytes;
        bytes << header;
        return bytes;
    }

    quicr::Bytes FetchStreamWriter::Object(const quicr::ObjectHeaders& headers,
                                           std::uint8_t priority,
                                           quicr::BytesSpan payload)
    {
        auto next_state = state_;
        const auto object = next_state.Encode(headers, priority, payload);
        quicr::Bytes bytes;
        bytes << object;
        state_ = std::move(next_state);
        return bytes;
    }

    void FetchStreamReader::Push(std::span<const std::uint8_t> data)
    {
        buffer_.Push(data);
    }

    std::optional<std::uint64_t> FetchStreamReader::RequestId()
    {
        if (!request_id_.has_value() && buffer_ >> header_) {
            if (header_.type != quicr::messages::FetchHeaderType::kFetchHeader) {
                throw ProtocolViolationException("Fetch channel does not start with FETCH_HEADER");
            }
            request_id_ = header_.request_id;
        }
        return request_id_;
    }

    void FetchStreamReader::SetGroupOrder(quicr::messages::GroupOrder group_order)
    {
        if (!state_.has_value()) {
            state_.emplace(group_order);
        }
    }

    std::optional<quicr::messages::ResolvedFetchObject> FetchStreamReader::Next()
    {
        if (!RequestId().has_value() || !state_.has_value()) {
            return std::nullopt;
        }

        while (!buffer_.Empty()) {
            if (!object_.has_value()) {
                object_.emplace();
            }
            if (!(buffer_ >> *object_)) {
                return std::nullopt;
            }

            auto resolved = state_->Decode(std::move(*object_));
            object_.reset();
            if (resolved.has_value()) {
                return resolved;
            }
        }

        return std::nullopt;
    }

} // namespace laps::peering
