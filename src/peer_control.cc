// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "peer_control.h"

#include <quicr/messages/message.h>
#include <quicr/messages/parameters.h>

#include <limits>
#include <stdexcept>
#include <utility>

namespace laps::peering {
    using quicr::messages::ControlMessageType;
    using quicr::messages::Message;
    using quicr::messages::ProtocolViolationException;
    using quicr::messages::operator<<;

    namespace {
        /// MOQT vi64 at `data[offset]`, or nullopt when its bytes have not all arrived.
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

        /// Draft-22 Message Parameters a FETCH may carry.
        namespace fetch_parameter {
            constexpr std::uint64_t kAuthorizationToken = 0x03;
            constexpr std::uint64_t kFillTimeout = 0x0A;
            constexpr std::uint64_t kSubscriberPriority = 0x20;
            constexpr std::uint64_t kLocationFilter = 0x21;
            constexpr std::uint64_t kGroupOrder = 0x22;
            constexpr std::uint64_t kSubgroupFilter = 0x25;
            constexpr std::uint64_t kObjectPropertyFilter = 0x28;
            constexpr std::uint64_t kIncludeProperties = 0x35;
        }

        namespace location_filter {
            constexpr std::uint64_t kNone = 0x00;
            constexpr std::uint64_t kRelativeStart = 0x01;
            constexpr std::uint64_t kAbsoluteStart = 0x02;
            constexpr std::uint64_t kAbsoluteStartGroupEnd = 0x03;
            constexpr std::uint64_t kAbsoluteRange = 0x04;
            constexpr std::uint64_t kNextObject = 0x05;
        }

        /// LOCATION_FILTER value: Location Filter Type, then the fields the type carries.
        void DecodeLocationFilter(quicr::BytesSpan& payload, FetchMessage& msg)
        {
            const auto type = Message::ParseField<std::uint64_t>(payload);
            switch (type) {
                case location_filter::kNone:
                    return;
                case location_filter::kAbsoluteStart:
                case location_filter::kAbsoluteStartGroupEnd:
                case location_filter::kAbsoluteRange:
                    break;
                case location_filter::kRelativeStart:
                case location_filter::kNextObject:
                    throw ProtocolViolationException(
                      "Location filters relative to the largest object are not served between relays");
                default:
                    throw ProtocolViolationException("Unknown location filter type");
            }

            msg.start.group = Message::ParseField<std::uint64_t>(payload);
            msg.start.object = Message::ParseField<std::uint64_t>(payload);
            if (type == location_filter::kAbsoluteStart) {
                return;
            }
            const auto end_group_delta = Message::ParseField<std::uint64_t>(payload);
            if (end_group_delta > std::numeric_limits<std::uint64_t>::max() - msg.start.group) {
                throw ProtocolViolationException("Location filter end group exceeds 2^64-1");
            }
            msg.end.group = msg.start.group + end_group_delta;
            msg.end.object = std::nullopt;
            if (type == location_filter::kAbsoluteRange) {
                msg.end.object = Message::ParseField<std::uint64_t>(payload);
            }
        }

        FetchMessage DecodeFetchDraft22(quicr::BytesSpan payload)
        {
            FetchMessage msg;
            msg.request_id = Message::ParseField<std::uint64_t>(payload);
            msg.track_full_name.name_space = Message::ParseField<quicr::TrackNamespace>(payload);
            msg.track_full_name.name = Message::ParseField<quicr::Bytes>(payload);
            msg.end = { .group = FetchMessage::kOpenEndGroup, .object = std::nullopt };

            // Types ascend, each a delta from the one before, so a zero delta after the first repeats a type.
            const auto count = Message::ParseField<std::uint64_t>(payload);
            std::uint64_t type = 0;
            for (std::uint64_t i = 0; i < count; ++i) {
                const auto delta = Message::ParseField<std::uint64_t>(payload);
                if (delta > std::numeric_limits<std::uint64_t>::max() - type) {
                    throw ProtocolViolationException("Parameter type exceeds 2^64-1");
                }
                type += delta;
                if (i > 0 && delta == 0 && type != fetch_parameter::kAuthorizationToken) {
                    throw ProtocolViolationException("FETCH repeats a parameter");
                }

                switch (type) {
                    case fetch_parameter::kSubscriberPriority:
                        msg.priority = Message::ParseField<std::uint8_t>(payload);
                        break;
                    case fetch_parameter::kGroupOrder: {
                        const auto order = Message::ParseField<std::uint8_t>(payload);
                        if (order != static_cast<std::uint8_t>(quicr::messages::GroupOrder::kAscending) &&
                            order != static_cast<std::uint8_t>(quicr::messages::GroupOrder::kDescending)) {
                            throw ProtocolViolationException("GROUP_ORDER parameter must be Ascending or Descending");
                        }
                        msg.group_order = static_cast<quicr::messages::GroupOrder>(order);
                        break;
                    }
                    case fetch_parameter::kLocationFilter:
                        DecodeLocationFilter(payload, msg);
                        break;
                    case fetch_parameter::kAuthorizationToken:
                        // Peers are trusted.
                        static_cast<void>(Message::ParseField<quicr::Bytes>(payload));
                        break;
                    case fetch_parameter::kFillTimeout:
                        static_cast<void>(Message::ParseField<std::uint64_t>(payload));
                        break;
                    case fetch_parameter::kIncludeProperties:
                        if (Message::ParseField<std::uint8_t>(payload) > 1) {
                            throw ProtocolViolationException("INCLUDE_PROPERTIES parameter must be 0 or 1");
                        }
                        break;
                    default:
                        if (type >= fetch_parameter::kSubgroupFilter &&
                            type <= fetch_parameter::kObjectPropertyFilter) {
                            throw ProtocolViolationException("Range filters are not served between relays");
                        }
                        throw ProtocolViolationException("FETCH carries a parameter draft-22 does not allow in it");
                }
            }
            ExpectConsumed(payload, "FETCH has trailing bytes");
            return msg;
        }
    }

    namespace {
        /// QUIC varint (RFC 9000 section 16), used by the preamble and QMUX. MOQT messages use vi64.
        void AppendQuicVarint(quicr::Bytes& out, std::uint64_t value)
        {
            if (value < (1ULL << 6)) {
                out.push_back(static_cast<std::uint8_t>(value));
            } else if (value < (1ULL << 14)) {
                out.push_back(static_cast<std::uint8_t>(0x40 | (value >> 8)));
                out.push_back(static_cast<std::uint8_t>(value));
            } else if (value < (1ULL << 30)) {
                out.push_back(static_cast<std::uint8_t>(0x80 | (value >> 24)));
                for (int shift = 16; shift >= 0; shift -= 8) {
                    out.push_back(static_cast<std::uint8_t>(value >> shift));
                }
            } else if (value < (1ULL << 62)) {
                out.push_back(static_cast<std::uint8_t>(0xC0 | (value >> 56)));
                for (int shift = 48; shift >= 0; shift -= 8) {
                    out.push_back(static_cast<std::uint8_t>(value >> shift));
                }
            } else {
                throw std::invalid_argument("Value too large for a QUIC varint");
            }
        }

        std::size_t QuicVarintSize(std::uint64_t value)
        {
            return value < (1ULL << 6) ? 1 : value < (1ULL << 14) ? 2 : value < (1ULL << 30) ? 4 : 8;
        }

        /// QUIC varint at `data[offset]`, or nullopt when its bytes have not all arrived.
        std::optional<std::uint64_t> PeekQuicVarint(std::span<const std::uint8_t> data, std::size_t& offset)
        {
            if (offset >= data.size()) {
                return std::nullopt;
            }
            const std::size_t size = std::size_t{ 1 } << (data[offset] >> 6);
            if (data.size() - offset < size) {
                return std::nullopt;
            }
            std::uint64_t value = data[offset] & 0x3F;
            for (std::size_t i = 1; i < size; ++i) {
                value = (value << 8) | data[offset + i];
            }
            offset += size;
            return value;
        }

        /// QUIC varint inside a complete record. Running out of bytes is malformed.
        std::uint64_t ReadQuicVarint(std::span<const std::uint8_t> data, std::size_t& offset)
        {
            const auto value = PeekQuicVarint(data, offset);
            if (!value.has_value()) {
                throw ProtocolViolationException("Truncated QMUX frame");
            }
            return *value;
        }

        /// Drops consumed bytes so a long-lived reader does not grow without bound.
        void Compact(std::vector<std::uint8_t>& buffer, std::size_t& offset)
        {
            if (offset == buffer.size()) {
                buffer.clear();
                offset = 0;
            } else if (offset > 4096 && offset * 2 > buffer.size()) {
                buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(offset));
                offset = 0;
            }
        }

        namespace frame_type {
            constexpr std::uint64_t kPadding = 0x00;
            constexpr std::uint64_t kPing = 0x01;
            constexpr std::uint64_t kResetStream = 0x04;
            constexpr std::uint64_t kStopSending = 0x05;
            constexpr std::uint64_t kStreamBase = 0x08;
            constexpr std::uint64_t kMaxData = 0x10;
            constexpr std::uint64_t kMaxStreamData = 0x11;
            constexpr std::uint64_t kMaxStreamsBidi = 0x12;
            constexpr std::uint64_t kMaxStreamsUni = 0x13;
            constexpr std::uint64_t kDataBlocked = 0x14;
            constexpr std::uint64_t kStreamDataBlocked = 0x15;
            constexpr std::uint64_t kStreamsBlockedBidi = 0x16;
            constexpr std::uint64_t kStreamsBlockedUni = 0x17;
            constexpr std::uint64_t kConnectionClose = 0x1c;
            constexpr std::uint64_t kConnectionCloseApp = 0x1d;
            constexpr std::uint64_t kDatagramNoLength = 0x30;
            constexpr std::uint64_t kDatagram = 0x31;
            constexpr std::uint64_t kTransportParameters = 0x3f5153300d0a0d0a;
            constexpr std::uint64_t kQxPing = 0x15228c06;
            constexpr std::uint64_t kQxPong = 0x15228c07;
        }

        constexpr std::uint8_t kStreamFlagFin = 0x01;
        constexpr std::uint8_t kStreamFlagLength = 0x02;
        constexpr std::uint8_t kStreamFlagOffset = 0x04;

        namespace transport_parameter {
            constexpr std::uint64_t kInitialMaxStreamDataBidiLocal = 0x05;
            constexpr std::uint64_t kInitialMaxStreamDataBidiRemote = 0x06;
            constexpr std::uint64_t kInitialMaxStreamDataUni = 0x07;
        }

        /// Transport parameters QMUX does not allow.
        bool ProhibitedTransportParameter(std::uint64_t id)
        {
            return id == 0x00 || (id >= 0x02 && id <= 0x03) || (id >= 0x0a && id <= 0x10);
        }

        struct FrameEncoder
        {
            quicr::Bytes& out;

            void operator()(const qmux::TransportParameters& params) const
            {
                quicr::Bytes payload;
                const auto add = [&payload](std::uint64_t id, std::uint64_t value) {
                    if (value == 0) {
                        return;
                    }
                    AppendQuicVarint(payload, id);
                    AppendQuicVarint(payload, QuicVarintSize(value));
                    AppendQuicVarint(payload, value);
                };
                add(transport_parameter::kInitialMaxStreamDataBidiLocal, params.max_stream_data_bidi_local);
                add(transport_parameter::kInitialMaxStreamDataBidiRemote, params.max_stream_data_bidi_remote);
                add(transport_parameter::kInitialMaxStreamDataUni, params.max_stream_data_uni);

                AppendQuicVarint(out, frame_type::kTransportParameters);
                AppendQuicVarint(out, payload.size());
                out.insert(out.end(), payload.begin(), payload.end());
            }

            void operator()(const qmux::Stream& frame) const
            {
                AppendQuicVarint(out, frame_type::kStreamBase | kStreamFlagLength | (frame.fin ? kStreamFlagFin : 0));
                AppendQuicVarint(out, frame.stream_id);
                AppendQuicVarint(out, frame.data.size());
                out.insert(out.end(), frame.data.begin(), frame.data.end());
            }

            void operator()(const qmux::ResetStream& frame) const
            {
                AppendQuicVarint(out, frame_type::kResetStream);
                AppendQuicVarint(out, frame.stream_id);
                AppendQuicVarint(out, frame.error_code);
                AppendQuicVarint(out, frame.final_size);
            }

            void operator()(const qmux::StopSending& frame) const
            {
                AppendQuicVarint(out, frame_type::kStopSending);
                AppendQuicVarint(out, frame.stream_id);
                AppendQuicVarint(out, frame.error_code);
            }

            void operator()(const qmux::MaxStreamData& frame) const
            {
                AppendQuicVarint(out, frame_type::kMaxStreamData);
                AppendQuicVarint(out, frame.stream_id);
                AppendQuicVarint(out, frame.maximum);
            }

            void operator()(const qmux::ConnectionClose& frame) const
            {
                AppendQuicVarint(out, frame_type::kConnectionCloseApp);
                AppendQuicVarint(out, frame.error_code);
                AppendQuicVarint(out, frame.reason.size());
                out.insert(out.end(), frame.reason.begin(), frame.reason.end());
            }
        };
    }

    // -- Channel preamble ---------------------------------------------------------------------------------

    quicr::Bytes ChannelPreamble::Encode() const
    {
        quicr::Bytes out;
        out.reserve(kMaxSize);
        out.push_back(kVersion);
        out.push_back(static_cast<std::uint8_t>((from_client ? kFlagFromClient : 0) | (control ? kFlagControl : 0)));
        AppendQuicVarint(out, scope);
        AppendQuicVarint(out, moqt_version);
        if (!control) {
            AppendQuicVarint(out, stream_id);
        }
        return out;
    }

    DecodedPreamble DecodeChannelPreamble(std::span<const std::uint8_t> data)
    {
        using Status = DecodedPreamble::Status;
        DecodedPreamble out;
        if (data.empty()) {
            return out;
        }
        if (data[0] != ChannelPreamble::kVersion) {
            out.status = Status::kInvalid;
            return out;
        }
        if (data.size() < 2) {
            return out;
        }
        if ((data[1] & ~(ChannelPreamble::kFlagFromClient | ChannelPreamble::kFlagControl)) != 0) {
            out.status = Status::kInvalid;
            return out;
        }
        out.preamble.from_client = data[1] & ChannelPreamble::kFlagFromClient;
        out.preamble.control = data[1] & ChannelPreamble::kFlagControl;

        std::size_t pos = 2;
        const auto scope = PeekQuicVarint(data, pos);
        const auto version = scope ? PeekQuicVarint(data, pos) : std::nullopt;
        if (!version) {
            return out;
        }
        out.preamble.scope = *scope;
        out.preamble.moqt_version = *version;
        if (!out.preamble.control) {
            const auto stream_id = PeekQuicVarint(data, pos);
            if (!stream_id) {
                return out;
            }
            out.preamble.stream_id = *stream_id;
        }
        out.length = pos;
        out.status = Status::kOk;
        return out;
    }

    // -- QMUX ---------------------------------------------------------------------------------------------

    namespace qmux {
        quicr::Bytes EncodeFrame(const Frame& frame)
        {
            quicr::Bytes out;
            std::visit(FrameEncoder{ out }, frame);
            return out;
        }

        void RecordWriter::Add(const Frame& frame)
        {
            const auto bytes = EncodeFrame(frame);
            if (bytes.size() > kMaxRecordSize) {
                throw std::invalid_argument("QMUX frame larger than a record");
            }
            if (record_.size() + bytes.size() > kMaxRecordSize) {
                CloseRecord();
            }
            record_.insert(record_.end(), bytes.begin(), bytes.end());
        }

        quicr::Bytes RecordWriter::Take()
        {
            CloseRecord();
            return std::exchange(out_, {});
        }

        void RecordWriter::CloseRecord()
        {
            if (record_.empty()) {
                return;
            }
            AppendQuicVarint(out_, record_.size());
            out_.insert(out_.end(), record_.begin(), record_.end());
            record_.clear();
        }

        void RecordReader::Push(std::span<const std::uint8_t> data)
        {
            buffer_.insert(buffer_.end(), data.begin(), data.end());
        }

        std::optional<Frame> RecordReader::Next()
        {
            while (frames_.empty()) {
                const std::span<const std::uint8_t> data(buffer_);
                std::size_t pos = offset_;
                const auto size = PeekQuicVarint(data, pos);
                if (!size) {
                    return std::nullopt;
                }
                if (*size > kMaxRecordSize) {
                    throw ProtocolViolationException("QMUX record too large");
                }
                if (data.size() - pos < *size) {
                    return std::nullopt;
                }
                offset_ = pos + *size;
                ParseRecord(data.subspan(pos, *size));
                Compact(buffer_, offset_);
            }

            auto frame = std::move(frames_.front());
            frames_.pop_front();
            return frame;
        }

        void RecordReader::ParseRecord(std::span<const std::uint8_t> record)
        {
            std::size_t pos = 0;
            const auto take = [&record, &pos](std::uint64_t length) {
                if (record.size() - pos < length) {
                    throw ProtocolViolationException("Truncated QMUX frame");
                }
                const auto bytes = record.subspan(pos, length);
                pos += length;
                return bytes;
            };

            while (pos < record.size()) {
                const auto type = ReadQuicVarint(record, pos);

                if (type >= frame_type::kStreamBase && type <= frame_type::kStreamBase + 0x07) {
                    Stream frame;
                    frame.stream_id = ReadQuicVarint(record, pos);
                    if (type & kStreamFlagOffset) {
                        // Frames on one channel arrive in order. The offset adds nothing.
                        ReadQuicVarint(record, pos);
                    }
                    const auto length = (type & kStreamFlagLength) ? ReadQuicVarint(record, pos) : record.size() - pos;
                    const auto bytes = take(length);
                    frame.data.assign(bytes.begin(), bytes.end());
                    frame.fin = type & kStreamFlagFin;
                    frames_.push_back(std::move(frame));
                    continue;
                }

                switch (type) {
                    case frame_type::kPadding:
                        break;
                    case frame_type::kPing:
                        break;
                    case frame_type::kResetStream: {
                        ResetStream frame;
                        frame.stream_id = ReadQuicVarint(record, pos);
                        frame.error_code = ReadQuicVarint(record, pos);
                        frame.final_size = ReadQuicVarint(record, pos);
                        frames_.push_back(frame);
                        break;
                    }
                    case frame_type::kStopSending: {
                        StopSending frame;
                        frame.stream_id = ReadQuicVarint(record, pos);
                        frame.error_code = ReadQuicVarint(record, pos);
                        frames_.push_back(frame);
                        break;
                    }
                    case frame_type::kMaxStreamData: {
                        MaxStreamData frame;
                        frame.stream_id = ReadQuicVarint(record, pos);
                        frame.maximum = ReadQuicVarint(record, pos);
                        frames_.push_back(frame);
                        break;
                    }
                    case frame_type::kMaxData:
                    case frame_type::kMaxStreamsBidi:
                    case frame_type::kMaxStreamsUni:
                    case frame_type::kDataBlocked:
                    case frame_type::kStreamsBlockedBidi:
                    case frame_type::kStreamsBlockedUni:
                    case frame_type::kQxPing:
                    case frame_type::kQxPong:
                        ReadQuicVarint(record, pos);
                        break;
                    case frame_type::kStreamDataBlocked:
                        ReadQuicVarint(record, pos);
                        ReadQuicVarint(record, pos);
                        break;
                    case frame_type::kConnectionClose:
                    case frame_type::kConnectionCloseApp: {
                        ConnectionClose frame;
                        frame.error_code = ReadQuicVarint(record, pos);
                        if (type == frame_type::kConnectionClose) {
                            ReadQuicVarint(record, pos);
                        }
                        const auto reason = take(ReadQuicVarint(record, pos));
                        frame.reason.assign(reason.begin(), reason.end());
                        frames_.push_back(std::move(frame));
                        break;
                    }
                    case frame_type::kDatagramNoLength:
                        pos = record.size();
                        break;
                    case frame_type::kDatagram:
                        take(ReadQuicVarint(record, pos));
                        break;
                    case frame_type::kTransportParameters: {
                        const auto payload = take(ReadQuicVarint(record, pos));
                        TransportParameters params;
                        std::size_t at = 0;
                        while (at < payload.size()) {
                            const auto id = ReadQuicVarint(payload, at);
                            const auto length = ReadQuicVarint(payload, at);
                            if (payload.size() - at < length) {
                                throw ProtocolViolationException("Truncated transport parameter");
                            }
                            if (ProhibitedTransportParameter(id)) {
                                throw ProtocolViolationException("Transport parameter not allowed in QMUX");
                            }
                            const auto value_bytes = payload.subspan(at, length);
                            at += length;

                            std::uint64_t* field = nullptr;
                            switch (id) {
                                case transport_parameter::kInitialMaxStreamDataBidiLocal:
                                    field = &params.max_stream_data_bidi_local;
                                    break;
                                case transport_parameter::kInitialMaxStreamDataBidiRemote:
                                    field = &params.max_stream_data_bidi_remote;
                                    break;
                                case transport_parameter::kInitialMaxStreamDataUni:
                                    field = &params.max_stream_data_uni;
                                    break;
                                default:
                                    break;
                            }
                            if (field != nullptr) {
                                std::size_t value_pos = 0;
                                const auto value = PeekQuicVarint(value_bytes, value_pos);
                                if (!value || value_pos != value_bytes.size()) {
                                    throw ProtocolViolationException("Malformed transport parameter");
                                }
                                *field = *value;
                            }
                        }
                        frames_.push_back(params);
                        break;
                    }
                    default:
                        throw ProtocolViolationException("Unknown QMUX frame type");
                }
            }
        }
    }

    // -- MOQT control messages ----------------------------------------------------------------------------

    void ControlMessageReader::Push(std::span<const std::uint8_t> data)
    {
        buffer_.insert(buffer_.end(), data.begin(), data.end());
    }

    std::optional<OwnedControlMessage> ControlMessageReader::Next()
    {
        const std::span<const std::uint8_t> data(buffer_);
        std::size_t pos = offset_;
        const auto type = PeekUintVar(data, pos);
        if (!type || data.size() - pos < 2) {
            return std::nullopt;
        }
        const std::size_t length = (static_cast<std::size_t>(data[pos]) << 8) | data[pos + 1];
        pos += 2;
        if (data.size() - pos < length) {
            return std::nullopt;
        }

        OwnedControlMessage message{ static_cast<ControlMessageType>(*type),
                                     quicr::Bytes(data.begin() + pos, data.begin() + pos + length) };
        offset_ = pos + length;
        Compact(buffer_, offset_);
        return message;
    }

    quicr::Bytes EncodeSetup()
    {
        const std::string implementation = "LAPS";
        auto options = quicr::messages::KeyValuePairs{}.Add(quicr::messages::SetupOptionType::kMoqtImplementation,
                                                             implementation);
        auto built = Message{}.PrependType(ControlMessageType::kSetup).ReserveLength();
        built.Append(options);
        return *built.ToBytes();
    }

    void DecodeSetup(quicr::BytesSpan payload)
    {
        [[maybe_unused]] const auto options = Message::ParseField<quicr::messages::KeyValuePairs>(payload);
        ExpectConsumed(payload, "SETUP has trailing bytes");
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

    FetchMessage DecodeFetch(quicr::BytesSpan payload, std::uint64_t moqt_version)
    {
        if (moqt_version == kMoqtVersionDraft22) {
            return DecodeFetchDraft22(payload);
        }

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
