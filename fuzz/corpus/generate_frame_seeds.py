#!/usr/bin/env python3
"""Generate the frame fuzz corpus.

The corpus is written down as this script rather than checked in as blobs: a seed is a
binary file, and a binary file in a diff cannot be reviewed. What can be reviewed is how
every byte is built, and that is what lives here. Two places run it:

    the test build   CMake target `tinyrpc_fuzz_corpus` writes the seeds into the build
                     tree, and tests/fuzz_corpus_test.cpp decodes every one of them
    scripts/fuzz.sh  writes the same seeds into the fuzzer's input directory

so a seed that drifts from the wire format fails a test instead of quietly widening the
fuzzer's starting point, and there is only one copy of the truth.

Two directories come out of it, under --output:

    frame          frames the decoder must accept
    frame-invalid  shapes the decoder must refuse

Both are fed to the fuzzer: valid seeds are where coverage feedback starts, and the
invalid ones put the rejection branches in reach of the first mutation. The split lives
in the directory name because a test has to know which verdict to expect.

The bytes here follow include/tinyrpc/codec/frame.hpp: a 24 byte header
(magic u16, version u8, type u8, flags u8, status u8, reserved u16, request id u64,
frame size u32, checksum u32, every number little endian), then an optional metadata
block behind a varint length, then a varint length and the service name, a varint length
and the method name, then the payload. The checksum covers the header with its own four
bytes read as zero, followed by the body.
"""

import argparse
import pathlib
import struct
import zlib

MAGIC = 0x5452  # 'TR' on the wire: low byte first
VERSION = 1
HEADER_SIZE = 24
CHECKSUM_SIZE = 4

UNARY_REQUEST = 1
UNARY_RESPONSE = 2
STREAM_START = 3
STREAM_MESSAGE = 4
STREAM_END = 5
STREAM_CANCEL = 6
PING = 7
STREAM_WINDOW_UPDATE = 8

FLAG_NONE = 0
FLAG_END_STREAM = 0x01
FLAG_HAS_METADATA = 0x02
FLAG_COMPRESSED = 0x04

STATUS_OK = 0
STATUS_SERVICE_NOT_FOUND = 2
STATUS_CANCELLED = 8

TAG_DEADLINE = 1
TAG_TRACE_ID = 2
TAG_SPAN_ID = 3
TAG_IDEMPOTENCY_KEY = 5


def varint(value):
    """LEB128, the encoding codec/varint.hpp writes."""
    out = bytearray()
    while value >= 0x80:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def entry(tag, value):
    """One metadata entry: tag u8, length u8, value."""
    return bytes([tag, len(value)]) + value


def frame(message_type, flags=FLAG_NONE, status=STATUS_OK, request_id=0, service=b"",
          method=b"", payload=b"", metadata=b"", frame_size=None, checksum=None):
    """Assembles one frame.

    `frame_size` overrides the honest size for broken seeds, and `checksum` the value a
    real sender would compute, which is how a seed that is refused for its checksum alone
    is built.
    """
    body = b""
    if metadata:
        body += varint(len(metadata)) + metadata
    body += varint(len(service)) + service
    body += varint(len(method)) + method
    body += payload

    total = HEADER_SIZE + len(body)
    fixed = struct.pack(
        "<HBBBBHQI",
        MAGIC,
        VERSION,
        message_type,
        flags,
        status,
        0,
        request_id,
        total if frame_size is None else frame_size,
    )
    if checksum is None:
        # The field reads as zero while the value is computed, because it cannot cover
        # itself; the bytes after it are the body unchanged.
        zeroed = struct.pack("<I", 0)
        checksum = zlib.crc32(fixed + zeroed + body) & 0xFFFFFFFF
    return fixed + struct.pack("<I", checksum) + body


def valid_seeds():
    deadline = struct.pack("<Q", 1_700_000_000_000)
    trace_id = bytes(range(16))
    span = struct.pack("<Q", 0x0123456789ABCDEF)
    idempotency = bytes(range(16, 32))
    request_metadata = (
        entry(TAG_DEADLINE, deadline)
        + entry(TAG_TRACE_ID, trace_id)
        + entry(TAG_SPAN_ID, span)
        + entry(TAG_IDEMPOTENCY_KEY, idempotency)
    )
    start_metadata = entry(TAG_DEADLINE, deadline) + entry(TAG_TRACE_ID, trace_id)
    negotiation = struct.pack("<HHI", 1, 1, 0x0000_0008)
    compressed_body = b"stream message " * 43  # 602 bytes, past the compression floor

    return {
        "ping": frame(PING, request_id=1, payload=negotiation),
        "unary_request": frame(UNARY_REQUEST, request_id=2, service=b"Echo", method=b"call",
                               payload=b"hello"),
        "unary_request_with_metadata": frame(
            UNARY_REQUEST, flags=FLAG_HAS_METADATA, request_id=3, service=b"Echo",
            method=b"call", payload=b"hello", metadata=request_metadata),
        "unary_response": frame(UNARY_RESPONSE, request_id=2, payload=b"hello"),
        "unary_response_error": frame(UNARY_RESPONSE, status=STATUS_SERVICE_NOT_FOUND,
                                      request_id=4),
        "stream_start": frame(STREAM_START, request_id=9, service=b"Chat", method=b"Chat"),
        "stream_start_with_metadata": frame(
            STREAM_START, flags=FLAG_HAS_METADATA, request_id=10, service=b"Chat",
            method=b"Chat", metadata=start_metadata),
        "stream_message": frame(STREAM_MESSAGE, request_id=9, payload=b"hi"),
        "stream_message_compressed": frame(STREAM_MESSAGE, flags=FLAG_COMPRESSED,
                                           request_id=9, payload=compressed_body),
        "stream_end": frame(STREAM_END, request_id=9, status=STATUS_OK),
        "stream_end_cancelled": frame(STREAM_END, request_id=11, status=STATUS_CANCELLED),
        "stream_cancel": frame(STREAM_CANCEL, request_id=12),
        "stream_window_update": frame(STREAM_WINDOW_UPDATE, request_id=9,
                                      payload=struct.pack("<I", 65_536)),
    }


def invalid_seeds():
    return {
        # Type 9 is past the last type this version defines.
        "unknown_message_type": frame(9, request_id=21),
        # Reserved flag bits must reach a peer as an error, not as a silently ignored field.
        "reserved_flag": frame(STREAM_MESSAGE, flags=0x08, request_id=22, payload=b"x"),
        # END_STREAM is the second, weaker spelling of STREAM_END and stays refused.
        "end_stream_flag": frame(STREAM_MESSAGE, flags=FLAG_END_STREAM, request_id=23,
                                 payload=b"x"),
        # A header cut in half: the read path's resynchronization point.
        "truncated_header": frame(STREAM_MESSAGE, request_id=24, payload=b"x")[:10],
        # More bytes announced than the input holds.
        "frame_size_past_end": frame(STREAM_MESSAGE, request_id=25, payload=b"x",
                                     frame_size=64),
        # START without routing: the id alone does not say which method runs.
        "stream_start_without_routing": frame(STREAM_START, request_id=26),
        # END is a state change; a payload on it is a message that arrived too late.
        "stream_end_with_payload": frame(STREAM_END, request_id=27, payload=b"late"),
        # Credit is exactly four bytes; nothing else can be read out of it.
        "window_update_wrong_width": frame(STREAM_WINDOW_UPDATE, request_id=28,
                                           payload=struct.pack("<I", 1) + b"\x00"),
        # A PING is answered before anything is dispatched, so it routes nowhere.
        "ping_with_routing": frame(PING, request_id=29, service=b"Echo"),
        # Past RPC_MAX_SERVICE_NAME_LENGTH (128).
        "service_name_over_limit": frame(UNARY_REQUEST, request_id=30, service=b"S" * 200,
                                         method=b"call"),
        # Every other byte is a legal frame; only the CRC-32 is wrong, which is what a
        # corrupted link hands to the decoder.
        "checksum_mismatch": frame(STREAM_MESSAGE, request_id=31, payload=b"x",
                                    checksum=0xDEADBEEF),
    }


def write(directory, seeds):
    target = pathlib.Path(directory)
    target.mkdir(parents=True, exist_ok=True)
    for name, content in seeds.items():
        (target / f"{name}.bin").write_bytes(content)


def main():
    parser = argparse.ArgumentParser(description="Write the frame fuzz corpus.")
    parser.add_argument("--output", required=True,
                        help="directory the frame and frame-invalid seed bags go into")
    args = parser.parse_args()

    write(pathlib.Path(args.output) / "frame", valid_seeds())
    write(pathlib.Path(args.output) / "frame-invalid", invalid_seeds())
    print(f"{len(valid_seeds())} accepted and {len(invalid_seeds())} refused seeds "
          f"in {args.output}")


if __name__ == "__main__":
    main()