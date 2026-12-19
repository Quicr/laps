// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <quicr/containers/stream_buffer.h>
#include <quicr/errors.h>
#include <quicr/messages/ctrl_message_types.h>
#include <quicr/messages/message_serialisation.h>
#include <quicr/track_name.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

/**
 * @file
 * @brief Wire format of MOQT control messages carried between relays on moq-fabric node channels
 *
 * @details MOQT draft-18 sends each request on its own bidirectional stream. A node channel is one
 *      unidirectional stream to one node, so relays share one control channel per direction and wrap
 *      every control message in a transaction frame. The transaction id stands in for the request
 *      stream. END and RESET stand in for that stream's FIN and reset. See docs/peering-fetch.md.
 */
namespace laps::peering {

    /// Flag bits of a transaction frame.
    inline constexpr std::uint8_t kTransactionEnd = 0x01;       ///< Sender's half of the transaction is finished
    inline constexpr std::uint8_t kTransactionReset = 0x02;     ///< Sender's half of the transaction is aborted
    inline constexpr std::uint8_t kTransactionResponder = 0x04; ///< Sender did not start the transaction
    inline constexpr std::uint8_t kTransactionKnownFlags =
      kTransactionEnd | kTransactionReset | kTransactionResponder;

    /// Largest control message a frame may carry: an 8-byte type, the 16-bit length, and its payload.
    inline constexpr std::size_t kMaxControlMessageSize = 8 + 2 + 0xFFFF;

    /**
     * @brief One transaction frame on a control channel
     *
     * @details Wire format:
     *      Transaction ID (i), Flags (8), Message Length (i), MOQT Control Message (..)
     *      The message is one complete draft-18 control message: Type (i), Length (16), Payload.
     *      Message Length is zero when the frame only ends or resets the transaction.
     */
    struct TransactionFrame
    {
        std::uint64_t transaction_id{ 0 };
        std::uint8_t flags{ 0 };
        quicr::Bytes message;

        bool End() const noexcept { return flags & kTransactionEnd; }
        bool Reset() const noexcept { return flags & kTransactionReset; }
        bool FromResponder() const noexcept { return flags & kTransactionResponder; }
    };

    quicr::Bytes EncodeTransactionFrame(const TransactionFrame& frame);

    /**
     * @brief Splits control channel bytes into transaction frames
     *
     * @details Bytes arrive in arbitrary chunks. Next returns a frame once all of its bytes are buffered.
     */
    class TransactionFrameReader
    {
      public:
        void Push(std::span<const std::uint8_t> data);

        /**
         * @brief Next complete frame
         *
         * @throws quicr::messages::ProtocolViolationException for unknown flags or an oversized message.
         *      Later bytes on the channel cannot be framed after that.
         */
        std::optional<TransactionFrame> Next();

      private:
        std::vector<std::uint8_t> buffer_;
        std::size_t offset_{ 0 };
    };

    /// A control message split into its type and payload.
    struct ControlMessage
    {
        quicr::messages::ControlMessageType type;
        quicr::BytesSpan payload;
    };

    /**
     * @brief Split a draft-18 control message into type and payload
     *
     * @throws quicr::messages::ProtocolViolationException when the length does not match the bytes.
     */
    ControlMessage SplitControlMessage(quicr::BytesSpan message);

    /// Standalone FETCH. LAPS resolves joining fetches to a range before sending upstream.
    struct FetchMessage
    {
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
        quicr::messages::Location end_location;
        quicr::messages::GroupOrder publisher_group_order{ quicr::messages::GroupOrder::kAscending };
    };

    struct RequestErrorMessage
    {
        quicr::ErrorCode error_code{ quicr::ErrorCode::kInternalError };
        std::uint64_t retry_interval_ms{ 0 };
        std::string reason;
    };

    /// Encodings match libquicr's session, so the bytes are what a MOQT peer sends on a request stream.
    quicr::Bytes EncodeFetch(const FetchMessage& msg);
    quicr::Bytes EncodeFetchOk(const FetchOkMessage& msg);
    quicr::Bytes EncodeRequestError(const RequestErrorMessage& msg);

    /**
     * @brief Decode a FETCH payload
     *
     * @throws quicr::messages::ProtocolViolationException for a joining fetch, which needs subscribe state
     *      on the sending relay, and for malformed bytes.
     */
    FetchMessage DecodeFetch(quicr::BytesSpan payload);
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
