// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <quicr/containers/stream_buffer.h>
#include <quicr/errors.h>
#include <quicr/messages/ctrl_message_types.h>
#include <quicr/messages/message_serialisation.h>
#include <quicr/track_name.h>

#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

/**
 * @file
 * @brief Wire format of the MOQT sessions relays run over moq-fabric node channels
 *
 * @details The format is moqx's: every channel opens with a ChannelPreamble. Each end of a session has one
 *      control channel that carries QMUX records: transport parameters, flow control, and the STREAM frames
 *      of every bidirectional stream and of its MOQT control stream. Every other unidirectional stream has a
 *      channel of its own. LAPS opens sessions in MOQT draft-18, and answers sessions in draft-18 or
 *      draft-22. See docs/peering-fetch.md.
 */
namespace laps::peering {

    /// MOQT version of the sessions LAPS opens.
    inline constexpr std::uint64_t kMoqtVersionDraft18 = 0xff000012;
    /// MOQT version LAPS also answers, as moqx opens its sessions in it.
    inline constexpr std::uint64_t kMoqtVersionDraft22 = 0xff000016;

    constexpr bool IsAnsweredMoqtVersion(std::uint64_t version) noexcept
    {
        return version == kMoqtVersionDraft18 || version == kMoqtVersionDraft22;
    }

    /// WebTransport stream numbering: bit 0 is set for a server-initiated stream, bit 1 for a unidirectional one.
    constexpr bool IsServerStream(std::uint64_t stream_id) noexcept
    {
        return (stream_id & 1) != 0;
    }
    constexpr bool IsUniStream(std::uint64_t stream_id) noexcept
    {
        return (stream_id & 2) != 0;
    }

    /// The first bytes of every node channel a session opens.
    struct ChannelPreamble
    {
        static constexpr std::uint8_t kVersion = 1;
        static constexpr std::uint8_t kFlagFromClient = 0x01;
        static constexpr std::uint8_t kFlagControl = 0x02;
        /// Version, flags, and three 8-byte varints.
        static constexpr std::size_t kMaxSize = 26;

        /// The sender is the session's MOQT client.
        bool from_client{ false };
        /// The session's control channel in this direction.
        bool control{ false };
        std::uint64_t scope{ 0 };
        /// The session's MOQT version. A server answers in the version its client sent.
        std::uint64_t moqt_version{ 0 };
        /// The stream a non-control channel carries. Not encoded on a control channel.
        std::uint64_t stream_id{ 0 };

        quicr::Bytes Encode() const;
    };

    struct DecodedPreamble
    {
        enum class Status
        {
            kNeedMore,
            kInvalid,
            kOk,
        };
        Status status{ Status::kNeedMore };
        ChannelPreamble preamble;
        /// Bytes the preamble took. Stream data follows.
        std::size_t length{ 0 };
    };

    DecodedPreamble DecodeChannelPreamble(std::span<const std::uint8_t> data);

    /// QMUX frames, as QUIC frames with QUIC varints, packed in records: Size (i), Frames (..).
    namespace qmux {
        /// Largest record a peer accepts without a max_record_size transport parameter.
        inline constexpr std::size_t kMaxRecordSize = 16382;
        /// Most stream bytes one STREAM frame carries, leaving room for its type, stream id and length.
        inline constexpr std::size_t kMaxStreamChunk = kMaxRecordSize - 17;

        /// Initial stream flow control windows. Connection flow control and stream limits are not used.
        struct TransportParameters
        {
            std::uint64_t max_stream_data_bidi_local{ 0 };
            std::uint64_t max_stream_data_bidi_remote{ 0 };
            std::uint64_t max_stream_data_uni{ 0 };
        };

        struct Stream
        {
            std::uint64_t stream_id{ 0 };
            quicr::Bytes data;
            bool fin{ false };
        };

        struct ResetStream
        {
            std::uint64_t stream_id{ 0 };
            std::uint64_t error_code{ 0 };
            std::uint64_t final_size{ 0 };
        };

        struct StopSending
        {
            std::uint64_t stream_id{ 0 };
            std::uint64_t error_code{ 0 };
        };

        struct MaxStreamData
        {
            std::uint64_t stream_id{ 0 };
            std::uint64_t maximum{ 0 };
        };

        struct ConnectionClose
        {
            std::uint64_t error_code{ 0 };
            std::string reason;
        };

        using Frame = std::variant<TransportParameters, Stream, ResetStream, StopSending, MaxStreamData, ConnectionClose>;

        quicr::Bytes EncodeFrame(const Frame& frame);

        /// Packs frames into records of at most kMaxRecordSize bytes.
        class RecordWriter
        {
          public:
            /// @throws std::invalid_argument for a frame larger than a record.
            void Add(const Frame& frame);
            bool Empty() const noexcept { return out_.empty() && record_.empty(); }
            /// The records added so far, which the writer then forgets.
            quicr::Bytes Take();

          private:
            void CloseRecord();

            quicr::Bytes out_;
            quicr::Bytes record_;
        };

        /**
         * @brief Splits control channel bytes into frames
         *
         * @details Bytes arrive in arbitrary chunks. Frames are returned once their whole record has arrived.
         *      PADDING, PING, PONG, connection flow control, stream limit, BLOCKED and DATAGRAM frames are
         *      read and dropped.
         */
        class RecordReader
        {
          public:
            void Push(std::span<const std::uint8_t> data);

            /// @throws quicr::messages::ProtocolViolationException for a malformed record or an unknown frame.
            std::optional<Frame> Next();

          private:
            void ParseRecord(std::span<const std::uint8_t> record);

            std::vector<std::uint8_t> buffer_;
            std::size_t offset_{ 0 };
            std::deque<Frame> frames_;
        };
    }

    /// One MOQT control message read off a stream.
    struct OwnedControlMessage
    {
        quicr::messages::ControlMessageType type;
        quicr::Bytes payload;
    };

    /// Splits MOQT control messages, Type (vi64), Length (16), Payload, out of a stream's bytes.
    class ControlMessageReader
    {
      public:
        void Push(std::span<const std::uint8_t> data);
        std::optional<OwnedControlMessage> Next();

      private:
        std::vector<std::uint8_t> buffer_;
        std::size_t offset_{ 0 };
    };

    /// SETUP with a MOQT_IMPLEMENTATION option.
    quicr::Bytes EncodeSetup();

    /// @throws quicr::messages::ProtocolViolationException for malformed options.
    void DecodeSetup(quicr::BytesSpan payload);

    /// A control message split into its type and payload.
    struct ControlMessage
    {
        quicr::messages::ControlMessageType type;
        quicr::BytesSpan payload;
    };

    /**
     * @brief Split a control message into type and payload
     *
     * @throws quicr::messages::ProtocolViolationException when the length does not match the bytes.
     */
    ControlMessage SplitControlMessage(quicr::BytesSpan message);

    /// Standalone FETCH. LAPS resolves joining fetches to a range before sending upstream.
    struct FetchMessage
    {
        /// End group of a draft-22 FETCH without an end, which runs to the largest object.
        static constexpr std::uint64_t kOpenEndGroup = std::numeric_limits<std::uint64_t>::max();

        std::uint64_t request_id{ 0 };
        quicr::FullTrackName track_full_name;
        quicr::messages::Location start;
        quicr::messages::FetchEndLocation end;
        std::uint8_t priority{ 128 };
        std::optional<quicr::messages::GroupOrder> group_order;
    };

    struct FetchOkMessage
    {
        bool end_of_track{ false };
        /// The last object the response covers, written as is in draft-18 and draft-22.
        quicr::messages::Location end_location;
        quicr::messages::GroupOrder publisher_group_order{ quicr::messages::GroupOrder::kAscending };
    };

    struct RequestErrorMessage
    {
        quicr::ErrorCode error_code{ quicr::ErrorCode::kInternalError };
        std::uint64_t retry_interval_ms{ 0 };
        std::string reason;
    };

    /**
     * @brief Draft-18 encodings, matching libquicr's session
     *
     * @details FETCH_OK and REQUEST_ERROR are the same in draft-22.
     */
    quicr::Bytes EncodeFetch(const FetchMessage& msg);
    quicr::Bytes EncodeFetchOk(const FetchOkMessage& msg);
    quicr::Bytes EncodeRequestError(const RequestErrorMessage& msg);

    /**
     * @brief Decode a FETCH payload
     *
     * @details A draft-22 FETCH carries its range in a LOCATION_FILTER parameter, with an inclusive end.
     * @throws quicr::messages::ProtocolViolationException for malformed bytes, and for what relays do not
     *      serve each other: a draft-18 joining fetch, which needs subscribe state on the sending relay, and
     *      draft-22 range filters and location filters relative to the largest object.
     */
    FetchMessage DecodeFetch(quicr::BytesSpan payload, std::uint64_t moqt_version = kMoqtVersionDraft18);
    FetchOkMessage DecodeFetchOk(quicr::BytesSpan payload);
    RequestErrorMessage DecodeRequestError(quicr::BytesSpan payload);

    /**
     * @brief Encodes the draft-18 FETCH data stream: FETCH_HEADER, then delta-encoded objects
     */
    class FetchStreamWriter
    {
      public:
        FetchStreamWriter(std::uint64_t request_id, quicr::messages::GroupOrder group_order);

        quicr::Bytes Header() const;

        /// @throws std::invalid_argument when the object is out of the stream's group order.
        quicr::Bytes Object(const quicr::ObjectHeaders& headers, std::uint8_t priority, quicr::BytesSpan payload);

      private:
        std::uint64_t request_id_;
        quicr::messages::FetchObjectSerializationState state_;
    };

    /**
     * @brief Decodes a FETCH data stream
     *
     * @details The request id is read first. The group order needed to resolve object deltas is known
     *      only once the request id has been matched, so SetGroupOrder is called before Next.
     */
    class FetchStreamReader
    {
      public:
        void Push(std::span<const std::uint8_t> data);

        /// Request id from FETCH_HEADER, once it has arrived.
        std::optional<std::uint64_t> RequestId();

        /// Only the first call takes effect. Object deltas depend on state kept since the first object.
        void SetGroupOrder(quicr::messages::GroupOrder group_order);

        /**
         * @brief Next complete object
         *
         * @details End-of-range markers are consumed and skipped.
         * @throws quicr::messages::ProtocolViolationException for malformed objects.
         */
        std::optional<quicr::messages::ResolvedFetchObject> Next();

      private:
        quicr::StreamBuffer<std::uint8_t> buffer_;
        quicr::messages::FetchHeader header_{};
        std::optional<std::uint64_t> request_id_;
        std::optional<quicr::messages::FetchObjectSerializationState> state_;
        std::optional<quicr::messages::FetchObject> object_;
    };

} // namespace laps::peering
