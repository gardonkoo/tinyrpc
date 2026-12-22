# Where a payload is copied

Every hop that carries a payload copies it somewhere; the question a budget asks is which of
those copies buys something and which is only there because the layers were written apart. This
file records, per surface, where the bytes of a request or response body are copied and why.

Nothing here is a promise about *zero* copies. A byte arrives from the kernel in a buffer it
does not control, and leaves through one; the copies between those two are what this file
accounts for.

## HTTP/1

### Request, server side

| Hop | Copy | Why |
| --- | --- | --- |
| kernel → `HttpConnection::incoming_` | 1 (unavoidable) | `recv` has to land somewhere. |
| `incoming_` → `HttpRequest::body` | 1 | The request outlives the read buffer: the connection appends to it for the next read before the handler runs, so a view into it would name bytes that moved. |
| `BodyReader` → `HttpRequest::body` (chunked) | 1 per payload byte, no per-chunk overhead | Decoding is a scan of the framed bytes, not a second buffer: the chunk payload is appended straight from the read buffer. |

A `Content-Length` body is one copy of the payload out of the read buffer. A chunked body is one
copy of the payload plus the framing scan. Neither allocates a buffer per chunk.

### Response, server side

| Hop | Copy | Why |
| --- | --- | --- |
| handler's `HttpResponse::body` → `HttpConnection::outgoing_` | 1 | `serialize()` writes head and body into the one buffer the write path drains. A second buffer would only mean copying again later. |
| `outgoing_` → transport | 0 for a plain socket (`write(BufferView)`), 1 record copy under TLS | The record layer has to build records; that copy is the record layer's, and it is what TLS is. |

A streaming answer (`route_stream`) copies each piece twice: once into the `BodyWriter` that
frames it and once into `outgoing_`. That is deliberate as of this commit -- the framed bytes
have to exist before the write, and the write buffer is the connection's. Removing the second
copy means letting the writer hand its buffer to the transport directly, which is the write-path
work of the gather write, not something a framing change can decide.

### Client, both directions

The client builds the whole request in one string (head and body) and sends it in one
`write(BufferView)`; the response is decoded out of the same `incoming_` buffer the server uses,
with the body copied out once. A chunked upload pays the framing copy and nothing else.

## HTTP/2 and gRPC

A DATA frame's payload is copied out of the read buffer into the stream's buffer, and a gRPC
message is a string built from those bytes: one copy per message, plus the frame header scan.
The h2 write path gathers the frame header and the payload into the socket write, so a message
is not copied again on the way out.

## The adapter contract

An adapter (Thrift is the one tracked in #131) receives the message as a `std::string_view` over
the decoded body and hands its reply back as a string. The seam owns the body, the adapter owns
the encoding: one copy at the boundary, none inside the seam.

## What is deliberately not shared

The three surfaces cannot share the copy out of the read buffer, because they own their read
buffers differently: HTTP/1 keeps one buffer per connection with a consumed-prefix cursor, h2
keeps one per connection with per-stream assembly, and the serving layer above the seam is
synchronous. They do share the framing rules (`BodyReader`/`BodyWriter`) and the buffer type,
which is where the disagreements used to live.
