# Wire codec specification

This document specifies the RPC frame format, varint / ZigZag encoding, the
per-message upper bounds and the validation checkpoints implemented in
`include/tinyrpc/codec/` and `include/tinyrpc/constants.hpp`. Numbers are
taken from those headers; unmatched values are rejected with the listed
`ErrorCode`. Protocol session semantics, adapter boundaries and HTTP/gRPC profiles are in
[`wire_protocol.md`](wire_protocol.md) and [`http_protocol.md`](http_protocol.md).

## 1. Frame header

Every frame starts with a fixed 24-byte header. All multi-byte integers are
serialized **little-endian**.

| Offset | Length | Field | Type / byte order | Meaning |
| --- | --- | --- | --- | --- |
| 0 | 2 | `magic` | `u16`, LE | Must be `RPC_FRAME_MAGIC = 0x5452` (ASCII `'T'`, `'R'`). |
| 2 | 1 | `version` | `u8` | Must be `RPC_FRAME_VERSION = 1`. |
| 3 | 1 | `type` | `u8` | Message type discriminator, see 1.1. |
| 4 | 1 | `flags` | `u8` | Frame flags: bit `0x01` (`END_STREAM`), bit `0x02` (`HAS_METADATA`, see 1.5), bit `0x04` (`COMPRESSED`, see 1.6). Reserved bits `0xF8` must be zero. |
| 5 | 1 | `status` | `u8` | Application status carried by response frames, see 1.2. |
| 6 | 2 | `reserved` | `u16`, LE | Must be zero. |
| 8 | 8 | `request_id` | `u64`, LE | Client-generated correlation id; echoed back on the response frame. |
| 16 | 4 | `frame_size` | `u32`, LE | Total frame size in bytes, **including** this header: 24 bytes at minimum. |
| 20 | 4 | `checksum` | `u32`, LE | CRC-32 of the whole frame, see 1.8. |

### 1.1 Message types (`type`)

| Value | Name | Description |
| --- | --- | --- |
| 1 | `UNARY_REQUEST` | One request frame. |
| 2 | `UNARY_RESPONSE` | One response frame. |
| 3 | `STREAM_START` | Opens a stream: routing, optional metadata and an optional first message. |
| 4 | `STREAM_MESSAGE` | One message of an open stream: the request id and a payload. |
| 5 | `STREAM_END` | Ends a stream: the request id and a status, no payload. |
| 6 | `STREAM_CANCEL` | Control frame: cancel request `<request_id>`. |
| 7 | `PING` | Control frame: protocol version negotiation, see 1.4. |

A call is one `UNARY_REQUEST` answered by one `UNARY_RESPONSE`. A stream is one
`STREAM_START`, any number of `STREAM_MESSAGE` in either direction, and one
`STREAM_END`, all under the same request id: the id is the stream, so a stream
costs one entry in the same id space as a call. `STREAM_CANCEL` is a whole message
rather than the first frame of a stream — an id and nothing else — and it reaches
either a call running off the reactor or a stream waiting in a handler.

### 1.2 Wire status (`status`)

| Value | Name |
| --- | --- |
| 0 | `OK` |
| 1 | `INVALID_REQUEST` |
| 2 | `SERVICE_NOT_FOUND` |
| 3 | `METHOD_NOT_FOUND` |
| 4 | `DEADLINE_EXCEEDED` |
| 5 | `OVERLOADED` |
| 6 | `INTERNAL_ERROR` |
| 7 | `NOT_SUPPORTED` |
| 8 | `CANCELLED` |
| 9 | `UNAUTHENTICATED` |
| 10 | `PERMISSION_DENIED` |
| 11 | `RESOURCE_EXHAUSTED` |

`OVERLOADED` and `RESOURCE_EXHAUSTED` are the two ways a peer is told "not now", and the
distinction is the one a caller acts on: `RESOURCE_EXHAUSTED` says a budget was spent -- a
peer's connections, a connection's requests or in-flight bytes, a method's capacity, a
worker queue, a stream's open count or backlog -- so asking the same peer again later with
less is the right move; `OVERLOADED` says the process itself is busy or going away, which a
draining server answers, so a different peer is the right move. Both are worth retrying, and
a status above `RESOURCE_EXHAUSTED` is refused as unknown rather than read as one of these.

### 1.3 Frame body

After the header, a unary frame body is:

1. **Optional metadata block**, present only when `flags` has bit `0x02`
   (`HAS_METADATA`): a varint-encoded `metadata_size`, then that many bytes of
   TLV entries (see 1.5). Absent, the body starts at step 2 and the frame is
   byte for byte the version 1 shape.
2. Varint-encoded `service_name_length`, then `service_name_length` raw
   bytes.
3. Varint-encoded `method_name_length`, then `method_name_length` raw
   bytes.
4. Remaining bytes are the opaque payload.

### 1.4 PING payload

A `PING` carries no service name and no method name — both length prefixes are
zero. Its payload is the negotiation: `{min u16, max u16}` little endian, the
protocol version range the sender speaks, followed by `features u32` little
endian, the optional capabilities it can handle. Eight bytes.

The answer has the same shape and carries the responder's own range and its own
features, so one codec serves both directions. Two rules make the features safe:

1. A compressed payload may only be sent to a peer that advertised the matching
   bit, and a peer that advertised a bit must be able to read it. The bit is the
   promise, and a frame that breaks it is refused rather than guessed at.
2. A reader still accepts the **four byte** legacy payload, `{min, max}` only, and
   interprets it as "no features". The payload grew at the tail, which is the one
   direction a peer that predates features cannot notice.

Feature bits currently defined:

| Bit | Name | Algorithm |
| --- | --- | --- |
| `0x1` | `RPC_FEATURE_ZSTD_COMPRESSION` | zstd, block with a declared decompressed size |
| `0x2` | `RPC_FEATURE_GZIP_COMPRESSION` | gzip (RFC 1952) |
| `0x4` | `RPC_FEATURE_LZ4_COMPRESSION` | lz4 block, prefixed with the original size |

One bit per algorithm, so a peer that only carries zstd still talks to one that only
carries lz4: they agree on the version, fail to agree on a bit, and both send plain
payloads. Which algorithm a process runs is its own configuration, and the bit it
advertises follows that choice — never a build-wide default.

`RPC_PROTOCOL_VERSION_MIN` and `RPC_PROTOCOL_VERSION_MAX` in `constants.hpp` are
the range a build speaks — one number today, `1..1`, because there is one
version — and the version two peers use is the top of the overlap. The framing
byte stays `1` while the header layout does not change, so a later revision can
turn an optional payload feature on by widening the range instead of changing the
header.

A `PING` is a control frame: it takes no in-flight slot, allocates no worker
task and is not counted as a request. It carries no metadata block: the flag is
refused on a `PING` at both ends, because a `PING` is answered before anything is
dispatched and the block would have no reader.

### 1.6 Payload compression

`flags` bit `0x04` (`COMPRESSED`) means the **payload** is a compressed block. The
metadata block, the service name and the method name stay plain: routing,
deadlines and credentials are read before anybody would want to pay for a
decompression, and a compressed method name would make the frame unrouteable
without a decompression step on the receive path.

Rules:

- The algorithm is the one both sides advertised a bit for; the frame carries no algorithm
  id, because the negotiation already chose exactly one per connection.
- Compression is negotiated per connection (1.4). A frame with `COMPRESSED` from a
  peer that never advertised the feature is refused and the connection is closed:
  it is a protocol error, not a decoding accident.
- Only a payload of at least `RPC_COMPRESSION_MIN_PAYLOAD_SIZE` (512) bytes is
  worth a block; below that the block header costs more than the run it removes.
  An implementation that compresses and does not shrink the payload sends it
  plain instead, without the flag.
- The receiver bounds the expansion to
  `RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE` and reads the block's declared size
  **before** allocating, so a peer cannot turn one frame into an arbitrary
  allocation. A block that claims more is `LIMIT_EXCEEDED`; a block that does not
  decode is `MALFORMED_FRAME`.
- A control frame (`PING`, `STREAM_CANCEL`) never carries the flag; one that does
  is refused.

### 1.5 Metadata block

The block is a sequence of entries, each `tag u8`, `length u8`, then `length`
bytes of value. Multi byte values are little endian. An entry may appear at most
once; a reader skips a tag it does not know, which is what lets a later version
add one without a flag day.

| Tag | Name | Length | Value |
| --- | --- | --- | --- |
| 1 | `DEADLINE_UNIX_MS` | 8 | Absolute deadline, `u64` milliseconds since the unix epoch. |
| 2 | `TRACE_ID` | 16 | Binary trace id, same width as a W3C `traceparent` trace id. |
| 3 | `SPAN_ID` | 8 | Span id, `u64`. |
| 4 | `AUTH_TOKEN` | 1-255 | Credential the server presents to its authentication link. |
| 5 | `IDEMPOTENCY_KEY` | 16 | Dedup key of a call that may be repeated; any other width is refused. |
| 6 | `CALLER_IDENTITY` | 1-64 | Identity an upstream hop already authenticated. |
| 7 | `RETRY_HINT_MS` | 4 | Wait a peer suggests before another attempt, `u32` milliseconds. |

Tag 7 is the only entry that travels one way. It appears on a reply, written by a
server that refused on capacity and knows when that capacity comes back; a request
never reads it. The wait is a hint and not a schedule: it is what the peer would
like the caller to wait, and the caller may wait longer or give up. A zero is not
written -- an entry that says "no opinion" would cost bytes to say nothing -- so
an answer with no refusal behind it is the same size it always was.

The block is capped at `RPC_METADATA_MAX_SIZE` (1 KiB). The widest request this
build produces spends 10 bytes on the deadline, 18 on the trace, 10 on the span,
and at most 257 on the credential, 66 on the identity and 18 on the dedup key,
which leaves most of the cap to a later tag.

A deadline is absolute rather than a relative timeout on purpose: a request that
waited in a queue still carries the instant its caller gives up, so the server
can tell a stale request from a live one instead of granting it a fresh budget on
arrival.

Metadata is part of protocol version 1, the only version this build speaks, so
there is no gate around it:

- the client always sets `HAS_METADATA` on a request, because the block always
  carries the deadline;
- a receiver that does not know the block sees bit `0x02` as a reserved flag and
  refuses the frame with `MALFORMED_FRAME`, which is a loud failure rather than a
  silently dropped deadline;
- the length is checked against `RPC_METADATA_MAX_SIZE` before a single tag is
  read, so a hostile length cannot make the decoder walk past the block.

### 1.7 Streams

A stream is one request id used for every frame of it:

- `STREAM_START` carries the service and method names, the metadata block and, when the
  caller already has something to say, the first message in the payload. The names
  travel once, here, because the frames that follow would otherwise pay for routing on
  every chunk.
- `STREAM_MESSAGE` carries the request id and a payload. No routing, no metadata, no
  compression: a compressed chunk would need a decompression budget per stream to keep
  backpressure meaningful, and a chunk that small rarely shrinks. Later revisions can add
  it behind a flag.
- `STREAM_END` carries the request id and the status the writer ended with. The payload
  must be empty: an END with data is a message the peer meant to send before closing, so
  it is refused rather than read as a status frame.
- `END_STREAM` flag `0x01` is refused. One way to say "done" is what keeps a half closed
  peer unambiguous.
- Either side may send `STREAM_END` first; that is a half close. The other direction stays
  open until its own END. `STREAM_CANCEL` ends both directions at once.

Limits, all per stream unless stated:

- `RPC_STREAM_MAX_PER_CONNECTION` (32) open streams per connection. A START beyond it is
  answered with `STREAM_END` and status `RESOURCE_EXHAUSTED`.
- `RPC_STREAM_MAX_TOTAL_BYTES` (8 MiB) of payload in both directions together. Going over
  ends the stream with `RESOURCE_EXHAUSTED`.
- `RPC_STREAM_BUFFERED_MESSAGES` (64) messages a receiver buffers for a reader that has
  not consumed them. This is this revision's whole backpressure: a reader this far behind
  has its stream cancelled with `RESOURCE_EXHAUSTED` instead of the queue growing without a
  bound.
  Credit based flow control, where a reader advertises the room it has, is a later change.
- `RPC_STREAM_DEFAULT_DEADLINE_MS` (30 s) is the stream's deadline when the START frame
  carries none. When it fires the stream is ended with `DEADLINE_EXCEEDED`; a stream does
  not outlive it by staying quiet.

### 1.8 Frame checksum

Every frame carries a CRC-32 of itself in the last four bytes of its header.

- `checksum` (`u32`, LE) sits at offset 20, so the header is 24 bytes and `frame_size`
  counts all of it: a frame is 24 bytes plus its body.
- The value is the CRC-32 of the whole frame — polynomial `0xEDB88320`, reflected, initial
  value `0xFFFFFFFF`, final inversion, the one zlib and gzip use — computed over the header
  with the four checksum bytes read as zero, followed by the body. Header and body are
  covered together, so a flipped `request_id`, `status` or `frame_size` is caught as well;
  a body-only checksum would let those through.
- A receiver verifies the value before anything else is read out of the frame: after the
  structural checks of sections 6 and 7 and before the body is parsed. A mismatch is
  `FRAME_CHECKSUM_MISMATCH` and closes the connection — bytes that arrived wrong are not
  the same failure as a peer that broke the protocol. The server counts them as
  `tinyrpc_rpc_frame_checksum_mismatch_total` and logs one line per connection, so a
  corrupt link is one entry in the log and a number in the metrics.
- A short read can split the 24-byte header. Decoding then reports `TRUNCATED` and the read
  path waits for the missing bytes instead of closing the connection.
- A caller that assembles a frame by hand writes the body and then calls
  `codec::seal_frame`, which fills the field in; `encode_frame` does the same as it writes,
  so no caller ever sends a frame with a stale value.
- Cost, measured on a 302-byte request with `-O2` on g++ 13 (a WSL VM, so a slower box than
  a bare-metal CI runner): about `+150 ns` per frame on both encode and decode, roughly
  `0.5 ns` per byte. The CRC is sliced by eight; the byte-at-a-time loop it replaced
  measured `2 ns` per byte. The check is not optional: one that can be turned off is off in
  the incident it was added for, and the failure it prevents — a flipped `request_id`
  completing the wrong caller — is silent.

## 2. Varint encoding

Unsigned integers are encoded as LEB128 varints (`codec/varint.hpp`):

- Each byte carries 7 payload bits in bits 0..6. Bit 7 is the continuation
  bit: `1` means more varint bytes follow, `0` marks the last byte.
- The least significant group of 7 bits comes first.
- A varint is at most `VARINT_MAX_ENCODED_BYTES = 10` bytes, enough for a
  64-bit value.
- The 10th byte may only use its lowest bit; any other payload bit means the
  value overflows 64 bits.

### 2.1 Examples

| Value | Encoding (hex) | Notes |
| --- | --- | --- |
| 0 | `00` | Single byte, continuation bit clear. |
| 1 | `01` | |
| 127 | `7F` | Largest one-byte varint. |
| 128 | `80 01` | Low 7 bits `0x00` with continuation; next byte `0x01`. |
| 300 | `AC 02` | 300 = `0b100101100`: low 7 bits `0x2C` → `0xAC`, next `0x02`. |
| 16384 | `80 80 01` | |

### 2.2 Decode failure modes

| Condition | Error code |
| --- | --- |
| Input ends before the terminator byte is seen (`TRUNCATED`) | `TRUNCATED` |
| More than 10 continuation bytes | `MALFORMED_VARINT` |
| 10th byte carries payload bits outside a 64-bit value | `VALUE_OVERFLOW` |

## 3. ZigZag encoding

Signed integers travel as ZigZag plus varint (`codec/zigzag.hpp`). ZigZag
maps small-magnitude signed values (positive or negative) onto small
unsigned values:

```
0 -> 0, -1 -> 1, 1 -> 2, -2 -> 3, 2 -> 4, ...
```

Encode (32-bit): `encoded = (n << 1) ^ (n >> 31)`.
Decode: `magnitude = encoded >> 1`; odd `encoded` gives `-magnitude - 1`,
even gives `magnitude`. The 64-bit variants follow the same rule on 64-bit
words.

### 3.1 Examples

| Signed value | ZigZag unsigned | Varint bytes |
| --- | --- | --- |
| 0 | 0 | `00` |
| -1 | 1 | `01` |
| 1 | 2 | `02` |
| -2 | 3 | `03` |
| 2 | 4 | `04` |
| -12345 | 24689 | `F1 C0 01` |

`sint32` decoding additionally rejects a raw value above `0xFFFFFFFF` with
`VALUE_OVERFLOW`.

## 4. Length-prefixed byte strings

A byte string is a varint length followed by that many raw bytes
(`decode_length_prefixed` / `append_length_prefixed`):

- The length is decoded before any allocation.
- A length above the caller-supplied `max_length` is rejected with
  `LIMIT_EXCEEDED` before the bytes are touched.
- Declared length greater than the remaining input is `TRUNCATED`.

### 4.1 Map fields

A `map<K, V>` field travels as a repeated synthetic entry message, matching
the protobuf map layout:

- Each entry is itself a length-delimited message carried under the map
  field's field number. Inside the entry, the key is field `1` and the value
  is field `2`, both `optional`.
- An empty map serializes to nothing. On decode, entries that share a key
  are deduplicated: the later entry on the wire overwrites the earlier one
  (last-wins).
- An entry may leave either half out, and the missing one reads as its
  type's default: a keyless entry joins the entry keyed by the default key
  (so it takes part in last-wins as that key), and a value-less entry of a
  message-valued map reads as a default-constructed message. Neither drops
  the entry nor refuses the message.
- Key types are the scalar integral types and `string`; messages, enums,
  `bytes`, `float` and `double` are rejected by the parser with
  `IDL_INVALID_MAP_KEY_TYPE`.

### 4.2 Oneof groups

A `oneof` groups fields that are mutually exclusive:

- Every member keeps its own field number, and only the active member is
  serialized. Setting one member clears the rest of the group.
- On decode, when a second member of the same oneof appears, the previously
  active member is cleared and the new member wins (last-wins on the wire).
- A oneof member cannot be `repeated` or `required`, and a map cannot be a
  oneof member.

### 4.3 Proto3 presence and unknown fields

- In proto3, unlabelled scalar and enum fields have implicit presence: a default
  value is not written and decodes back to zero. Message fields and `optional`
  fields keep explicit presence. Repeated scalar and enum fields default to
  packed; proto2 repeated fields default to unpacked.
- Wire types `3` (`START_GROUP`) and `4` (`END_GROUP`) delimit proto2 groups.
  A group field carries a synthetic nested message descriptor and encodes its
  body between the two tags.
- Unknown field numbers, including unknown groups, are preserved as raw
  tag+value bytes and written back after known fields on encode. Unknown enum
  values are kept as their `int32` bit pattern.

## 5. Size limits

### 5.1 Frame and connection limits

| Limit | Value | Constant |
| --- | --- | --- |
| Frame header size | 24 bytes | `RPC_FRAME_HEADER_SIZE` |
| Maximum total frame size | 8 MiB | `RPC_FRAME_MAX_TOTAL_SIZE` |
| Maximum payload size | 8 MiB − 24 bytes | `RPC_FRAME_MAX_PAYLOAD_SIZE` |
| Maximum service name length | 128 bytes | `RPC_MAX_SERVICE_NAME_LENGTH` |
| Maximum method name length | 128 bytes | `RPC_MAX_METHOD_NAME_LENGTH` |
| Maximum varint length | 10 bytes | `VARINT_MAX_ENCODED_BYTES` |

### 5.2 Message serialization limits (IDL message codec)

| Limit | Value | Constant |
| --- | --- | --- |
| Maximum field number | `(1 << 29) - 1` | `MESSAGE_MAX_FIELD_NUMBER` |
| Maximum nesting depth | 16 | `MESSAGE_MAX_NESTING_DEPTH` |
| Maximum repeated elements | 65536 | `MESSAGE_MAX_REPEATED_ELEMENTS` |
| Maximum map entries | 65536 | `MESSAGE_MAX_MAP_ENTRIES` |
| Maximum string/bytes length | 1 MiB | `MESSAGE_MAX_STRING_BYTES` |

### 5.3 IDL source limits

| Limit | Value | Constant |
| --- | --- | --- |
| Source size | 1 MiB | `IDL_MAX_SOURCE_SIZE` |
| Identifier length | 128 bytes | `IDL_MAX_IDENTIFIER_LENGTH` |
| Messages per source | 256 | `IDL_MAX_MESSAGE_COUNT` |
| Fields per message | 256 | `IDL_MAX_FIELD_COUNT_PER_MESSAGE` |
| Enums per source | 128 | `IDL_MAX_ENUM_COUNT` |
| Enum values per enum | 256 | `IDL_MAX_ENUM_VALUE_COUNT` |
| Services per source | 64 | `IDL_MAX_SERVICE_COUNT` |
| Methods per service | 128 | `IDL_MAX_METHOD_COUNT_PER_SERVICE` |
| Oneof blocks per message | 16 | `IDL_MAX_ONEOF_COUNT_PER_MESSAGE` |
| Members per oneof | 64 | `IDL_MAX_ONEOF_MEMBER_COUNT` |

## 6. Header validation checkpoints

`decode_frame_header(BufferView)` parses and validates only the 24-byte
header; the full frame does not need to be buffered yet.

| # | Check | Failure error code |
| --- | --- | --- |
| 1 | Fewer than 24 bytes available | `TRUNCATED` |
| 2 | `magic` != `0x5452` | `MALFORMED_FRAME` |
| 3 | `version` != 1 | `UNSUPPORTED_VERSION` |
| 4 | `type` outside 1..7 | `MALFORMED_FRAME` |
| 5 | Reserved flag bits `0xF8` set | `MALFORMED_FRAME` |
| 6 | `status` > 8 (`CANCELLED`) | `MALFORMED_FRAME` |
| 7 | `reserved` (offset 6) nonzero | `MALFORMED_FRAME` |
| 8 | `frame_size` < 24 | `MALFORMED_FRAME` |
| 9 | `frame_size` > 8 MiB | `LIMIT_EXCEEDED` |

## 7. Full-frame validation checkpoints

`decode_frame(BufferView)` decodes one complete frame after the header
passes section 6.

| # | Check | Failure error code |
| --- | --- | --- |
| 1 | `END_STREAM` flag set | `UNSUPPORTED_FRAME_TYPE` |
| 2 | CRC-32 of the bytes differs from `checksum` | `FRAME_CHECKSUM_MISMATCH` |
| 3 | `STREAM_START` with an empty service or method name | `MALFORMED_FRAME` |
| 4 | `STREAM_MESSAGE` or `STREAM_END` with a service name, a method name or a metadata block | `MALFORMED_FRAME` |
| 5 | `STREAM_END` with a non-empty payload | `MALFORMED_FRAME` |
| 6 | `frame_size` > bytes available in the input | `TRUNCATED` |
| 7 | Service name length prefix > 128 bytes | `LIMIT_EXCEEDED` |
| 8 | Method name length prefix > 128 bytes | `LIMIT_EXCEEDED` |
| 9 | Length prefix larger than remaining body | `TRUNCATED` |
| 10 | `UNARY_REQUEST` with empty service or method name | `MALFORMED_FRAME` |
| 11 | `PING` with a non-empty service or method name | `MALFORMED_FRAME` |
| 12 | Body larger than `RPC_FRAME_MAX_PAYLOAD_SIZE` | `LIMIT_EXCEEDED` |

## 8. Encoding preconditions

`encode_frame(...)` validates before any byte is written, so a rejected
encode leaves the output buffer untouched.

| # | Precondition | Failure error code |
| --- | --- | --- |
| 1 | `STREAM_START` with an empty service or method name | `INVALID_ARGUMENT` |
| 2 | `STREAM_MESSAGE` or `STREAM_END` with a service or method name | `INVALID_ARGUMENT` |
| 3 | `STREAM_END` with a payload | `INVALID_ARGUMENT` |
| 4 | Reserved flag bits set | `INVALID_ARGUMENT` |
| 5 | Unknown `status` value | `INVALID_ARGUMENT` |
| 6 | Service or method name longer than 128 bytes | `LIMIT_EXCEEDED` |
| 7 | `UNARY_REQUEST` with empty service or method name | `INVALID_ARGUMENT` |
| 8 | `PING` with a name, or a payload that is neither `RPC_PING_PAYLOAD_SIZE` nor `RPC_PING_LEGACY_PAYLOAD_SIZE` bytes | `INVALID_ARGUMENT` |
| 9 | Computed total frame size > 8 MiB | `LIMIT_EXCEEDED` |

On success the header's `frame_size` is filled in with the computed total
before serialization.

## 9. Illegal-input handling summary

- Truncated input at any level (header, varint, length-prefixed string,
  body) reports `TRUNCATED`; the read path keeps the incomplete tail and
  waits for more bytes.
- A structurally impossible header (bad magic, version, type, status,
  reserved field, reserved flag, undersized frame) reports `MALFORMED_FRAME`
  and the connection is closed rather than desynchronized.
- A declared size above the configured cap reports `LIMIT_EXCEEDED`; the
  peer is rejected and the connection closed.
- A well formed frame whose shape its type does not allow — routing on a message, a
  payload on an END, a START without routing — reports `MALFORMED_FRAME`; the
  connection is closed rather than guessed at.
- `END_STREAM` on any frame reports `UNSUPPORTED_FRAME_TYPE`: a stream ends with a
  `STREAM_END` frame, and the flag has no second meaning.
- A malformed varint or overflowing integer reports `MALFORMED_VARINT` or
  `VALUE_OVERFLOW` respectively.
