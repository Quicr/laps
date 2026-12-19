# Fetch between relays

When a client FETCH cannot be answered from the relay's cache or from a publisher connected to the
relay, the relay sends the FETCH to the relay that originates the track. The two relays exchange
MOQT draft-18 control and data messages over moq-fabric node channels.

The origin relay is found with `PeerManager::OriginNodes()`: the nodes announcing the track, or else
the nodes announcing the longest namespace that covers it. The requesting relay tries them in order
until one is reachable.

## Channels

A node channel is one unidirectional stream to one node, routed across the fabric.

| Channel | Direction | Data type | Lifetime |
|---|---|---|---|
| Control | Requester to origin | `kControlSignaling` | While any transaction it carries is open |
| Control | Origin to requester | `kControlSignaling` | While any transaction it carries is open |
| Fetch data | Origin to requester | `kFetchNewStream` | One per accepted fetch |

Each relay keeps at most one outbound control channel to each remote node. It is shared by every
transaction the relay writes to that node, whether the relay started the transaction or is answering
it. A relay finishes its control channel once no transaction it has written to it is still open, and
opens a new one when the next transaction starts.

## Transactions

Draft-18 sends each request on its own bidirectional stream. On a shared control channel, a
transaction stands in for that stream. Every control message is wrapped in a transaction frame:

```
Transaction Frame {
  Transaction ID (i),
  Flags (8),
  Message Length (i),
  MOQT Control Message (..),
}
```

The MOQT control message is a complete draft-18 control message, Type (i), Length (16), Payload,
exactly as it would be written on the request stream. Message Length is zero when a frame only ends
or resets the transaction.

| Flag | Value | Meaning |
|---|---|---|
| END | `0x01` | The sender's half of the transaction is finished, like a stream FIN |
| RESET | `0x02` | The sender's half of the transaction is aborted, like a stream reset |
| RESPONDER | `0x04` | The sender did not start the transaction |

Unknown flags are a protocol violation, and the receiver stops the control channel.

The requester picks the transaction ID, unique among its open transactions to that node. The
RESPONDER flag keeps the two directions apart, so a transaction is identified by the requester's
node, its ID, and the flag. A transaction is open on a channel from the sender's first frame until its
END or RESET frame.

## Fetch

1. The requester sends a standalone FETCH on its control channel to the origin. The FETCH Request ID
   equals the transaction ID. Joining fetches are resolved to a range on the requesting relay first.
2. The origin answers on its own control channel to the requester, with the RESPONDER flag:
   - REQUEST_ERROR with END, or
   - FETCH_OK. Its half stays open until the fetch data is sent, then it sends END.
3. After FETCH_OK, the origin opens a fetch data channel to the requester. It carries a draft-18
   FETCH stream: FETCH_HEADER with the Request ID, then the fetch objects. Finishing the channel ends
   the fetch.
4. The requester sends END for its half once the fetch is over.

The data channel and the control channel are separate streams, so the requester matches a data
channel to its fetch by the FETCH_HEADER Request ID and accepts objects that arrive before FETCH_OK.

Either side cancels with RESET. Draft-18 has no FETCH_CANCEL; resetting the transaction stands in for
resetting the request stream. The origin then resets the data channel. The requester can also stop
the data channel.

If a control channel closes while transactions on it are still open, those fetches fail on both
relays.

## Timeouts

The requester fails a fetch with a timeout when no FETCH_OK or REQUEST_ERROR arrives within 6 seconds.
That leaves the origin time to wait on its own publisher. After the origin ends its half, the
requester waits 5 seconds for the data channel before resetting the fetch.

## Code

- `src/peer_control.h`: transaction frames and the draft-18 FETCH, FETCH_OK, REQUEST_ERROR, and fetch
  stream encodings
- `src/peer_fetch.h`: `PeerFetchTransport`, which runs the transactions and channels
- `ClientManager::FetchFromPeer`: requesting relay
- `ClientManager::AnswerPeerFetch`: origin relay
