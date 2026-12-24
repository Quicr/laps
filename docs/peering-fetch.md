# Fetch between relays

When a client FETCH cannot be answered from the relay's cache or from a publisher connected to the
relay, the relay sends the FETCH to the relay that originates the track. The two relays run a MOQT
session over moq-fabric node channels, in the channel format moqx uses, so LAPS and moqx relays can
fetch from each other.

The origin relay is found with `PeerManager::OriginNodes()`: the nodes announcing the track, or else
the nodes announcing the longest namespace that covers it. The requesting relay tries them in order
until one is reachable.

## Sessions

A relay opens one MOQT session to each node it fetches from, and is its MOQT client. A node that
receives the session is its server. Two relays that fetch from each other run two sessions, one in
each direction. Every fetch to a node uses the same session while it is open. A client session closes
after 30 seconds without a fetch, and the next fetch opens a new one.

The session runs over node channels. A node channel is one unidirectional stream to one node, routed
across the fabric.

| Channel | Sender | Data type | Carries |
|---|---|---|---|
| Control | Each end, one per session | `kControlSignaling` | QMUX records: every bidirectional stream, the MOQT control stream, flow control |
| Stream | Server | `kFetchNewStream` | One unidirectional stream: a FETCH response |

Streams are numbered as in WebTransport: bit 0 is set for a stream the server opened, bit 1 for a
unidirectional stream.

## Channel preamble

Every channel starts with a preamble. The receiver reads it to bind the channel to its session.

```
Channel Preamble {
  Version (8) = 1,
  Flags (8),
  Scope (i),
  MOQT Version (i),
  [Stream ID (i)],
}
```

| Flag | Value | Meaning |
|---|---|---|
| FROM_CLIENT | `0x01` | The sender is the session's MOQT client |
| CONTROL | `0x02` | The session's control channel in this direction |

Stream ID is present only on a stream channel. The integers are QUIC variable-length integers. An
unknown version or flag stops the channel.

A client's control channel opens the session. The server opens its own control channel back. LAPS
opens sessions in draft-18, and answers sessions in draft-18 or draft-22, the version moqx opens them
in. A server answers in its client's version, and every channel of the session carries it. Sessions
run in scope 0. A session in another MOQT version or scope is refused: the server stops the client's
control channel, and the client's request fails.

## Control channel

After the preamble, a control channel carries QMUX records (draft-ietf-quic-qmux): a record size,
then QUIC frames. Each end first sends transport parameters with its initial stream flow control
windows, 4 MiB per stream. Connection flow control and stream limits are not used. Records are at most
16382 bytes.

The frames are:

- STREAM for every bidirectional stream and for the end's MOQT control stream
- MAX_STREAM_DATA as the receiver reads each stream, also for streams on their own channels
- RESET_STREAM and STOP_SENDING for a cancelled request stream
- CONNECTION_CLOSE, which ends the session

Other QUIC frames are read and dropped. DATAGRAM is not used.

## Fetch

1. Each end opens its unidirectional MOQT control stream with SETUP, as soon as it has the peer's
   transport parameters. The client sends requests once the server's SETUP has arrived.
2. The client opens a bidirectional request stream and sends a standalone FETCH. Joining fetches are
   resolved to a range on the requesting relay first.
3. The server answers on the request stream with FETCH_OK, or with REQUEST_ERROR and FIN.
4. After FETCH_OK, the server opens a unidirectional stream on a channel of its own. It carries a
   FETCH stream: FETCH_HEADER with the Request ID, then the fetch objects. Finishing the
   channel finishes the stream and ends the fetch. The server then finishes its half of the request
   stream, and so does the client.

The request stream and the data channel are separate, so the client matches the data channel to its
fetch by the FETCH_HEADER Request ID. Objects that arrive before FETCH_OK are held until it.

A draft-22 FETCH carries its range in a LOCATION_FILTER parameter, with an inclusive end. LAPS serves
the absolute forms: a start alone, which runs to the largest object, a start and an end group, and a
start and an end object. No filter fetches the whole track. A filter relative to the largest object
(Relative Start, Next Object) and the range filters (SUBGROUP_FILTER through OBJECT_PROPERTY_FILTER)
are refused with REQUEST_ERROR NOT_SUPPORTED. AUTHORIZATION_TOKEN, FILL_TIMEOUT and INCLUDE_PROPERTIES
are read and not used. FETCH_OK, REQUEST_ERROR, SETUP and the FETCH stream are encoded as in draft-18.
FETCH_OK ends at the requested end object when the largest object is past it, and otherwise at the
largest object.

Either side cancels by resetting its half of the request stream and sending STOP_SENDING for the other
half. The server then resets the data channel. The client can also stop the data channel.

If a control channel closes, the session ends, and its fetches fail on both relays.

## Timeouts

The requester fails a fetch with a timeout when no FETCH_OK or REQUEST_ERROR arrives within 6 seconds.
That leaves the origin time to wait on its own publisher. After the origin ends its half of the request
stream, the requester waits 5 seconds for the data channel before resetting the fetch.

## Code

- `src/peer_control.h`: channel preamble, QMUX frames and records, and the SETUP, FETCH, FETCH_OK,
  REQUEST_ERROR, and fetch stream encodings
- `src/peer_fetch.h`: `PeerFetchTransport`, which runs the sessions, streams and channels
- `ClientManager::FetchFromPeer`: requesting relay
- `ClientManager::AnswerPeerFetch`: origin relay
