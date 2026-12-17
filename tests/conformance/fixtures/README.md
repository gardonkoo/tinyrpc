# tinyrpc conformance fixtures

This directory holds language-independent conformance vectors for the bytes and
behavior that an external tinyrpc peer or adapter has to reproduce. The fixtures are
loaded by `tests/conformance_fixture_test.cpp` through public headers only; they do
not name or depend on tinyrpc internal namespaces or C++ types.

These files describe the **currently implemented baseline only**. Features that are
specified as future work in `docs/wire_protocol.md` and `docs/http_protocol.md` (for
example HTTP methods beyond GET/POST, chunked framing, redirects, interim responses,
Upgrade, HTTP/2 stream behaviors and Thrift profiles) get fixtures in the issue that
implements them. A fixture for unimplemented behavior would be an unverified claim
rather than a conformance check.

## File format

- UTF-8, LF line endings, no BOM.
- Blank lines and lines whose first non-whitespace character is `#` are ignored.
- Every other line has exactly four fields separated by ` | `:

  ```text
  name | operation | input | expectation
  ```

  `name` is unique within a fixture file and is shown in test failure output.
  Leading and trailing whitespace around a field is ignored.

- Byte values are written in one of two forms:

  - `hex:<2n hex digits>`: raw bytes, case-insensitive. Empty bytes are `hex:`.
  - `text:<escaped text>`: UTF-8 text with `\r`, `\n`, `\t`, `\\` and `\xHH`
    escapes. Raw printable ASCII is kept as-is so HTTP requests stay readable.

- Symbolic expectations are either `ok`, a canonical error code name from
  `tinyrpc/error_code.hpp` (for example `MALFORMED_FRAME`, `TRUNCATED`,
  `HTTP_MALFORMED_REQUEST`), or a semicolon-separated `key=value` field list whose
  fields are defined by the operation below.

## Native v1 operations (`native_v1.txt`)

- `header_encode`: input is
  `type=<u8>;flags=<u8>;status=<u8>;request_id=<u64>;frame_size=<u32>` (numbers are
  decimal). Expectation is the 20-byte frame header as `hex:`.
- `window_update_encode`: input is a decimal uint32 credit. Expectation is the
  four-byte little-endian `hex:` payload.
- `window_update_decode`: input is a four-byte little-endian `hex:` payload.
  Expectation is the decimal uint32 credit.
- `negotiation_encode`: input is `min=<u16>;max=<u16>;features=<u32>`. Expectation
  is the eight-byte PING negotiation `hex:` payload.
- `negotiation_decode`: input is a four-byte (legacy) or eight-byte PING payload.
  Success expectation is `min=<u16>;max=<u16>;features=<u32>`; failure expectation
  is an error code name.
- `frame_roundtrip`: input is a complete frame as `hex:`. Success expectation is
  `ok`: the frame must decode, then re-encode byte-for-byte to the same bytes.
  Failure expectation is an error code name.

## gRPC framing operations (`grpc_framing.txt`)

- `grpc_encode_message`: input is the message bytes. Expectation is the
  five-byte-prefixed message as `hex:`.
- `grpc_prefix_decode`: input is five or more bytes. Success expectation is
  `ok;compressed=<0|1>;length=<u32>`; failure expectation is an error code name.
- `grpc_prefix_peek`: input is five or more bytes. Success expectation is the
  decimal length from the prefix; failure expectation is an error code name.
- `grpc_status_name`: input is a decimal gRPC status number. Expectation is the
  canonical status name returned by the framework (unknown numbers map to
  `UNKNOWN`).
- `grpc_status_from_error`: input is an `ErrorCode` name. Expectation is the
  canonical gRPC status name it maps to.
- `grpc_trailers`: input is `status=<u32>;message=<value>` where `message` may be
  `text:...`/`hex:...` bytes or literal text (omitted means an empty message).
  Expectation lists the serialized trailer fields in order as `name=value` joined by
  semicolons, for example `grpc-status=7;grpc-message=denied`.

## HTTP/1 baseline operations (`http1_baseline.txt`)

- `http_request_parse`: input is the full request bytes. Failure expectation is an
  error code name. Success expectation is a semicolon-separated field list in this
  exact order:

  ```text
  ok;method=<GET|POST>;target=<request-target>;minor=<0|1>;keep_alive=<0|1>;body=hex:<body>;consumed=<decimal>;header=<name>:<value>[;header=...]
  ```

  Headers keep their wire order, trimmed name and value; `consumed` is the number of
  bytes belonging to this request, excluding pipelined trailing bytes.
