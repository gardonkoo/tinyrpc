#ifndef TINYRPC_CONSTANTS_HPP
#define TINYRPC_CONSTANTS_HPP

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace tinyrpc {

// ---------------------------------------------------------------------------
// RPC frame protocol
//
// Frame header layout (little endian, 24 bytes):
//   offset 0  : magic       u16   RPC_FRAME_MAGIC ('T','R')
//   offset 2  : version     u8    RPC_FRAME_VERSION
//   offset 3  : type        u8    MessageType
//   offset 4  : flags       u8    FrameFlags bit set (streaming reserved)
//   offset 5  : status      u8    RpcStatus
//   offset 6  : reserved    u16   must be zero
//   offset 8  : request_id  u64   client generated correlation id
//   offset 16 : frame_size  u32   total frame size including this header
//   offset 20 : checksum    u32   CRC-32 of the whole frame, read as zero while it is
//                                 computed; on every frame
//
// Frame body layout, in this order:
//   [metadata]  varint size + TLV block, present when flags has HAS_METADATA
//   varint service_name_size + bytes
//   varint method_name_size  + bytes
//   payload     the rest of the frame
// ---------------------------------------------------------------------------
inline constexpr std::uint16_t RPC_FRAME_MAGIC = 0x5452;  // 'T' | ('R' << 8)
inline constexpr std::uint8_t RPC_FRAME_VERSION = 1;
// The fixed part of a header: magic through frame_size.
inline constexpr std::size_t RPC_FRAME_HEADER_PREFIX_SIZE = 20;
// The CRC-32 that closes every header, over the header and the body together.
inline constexpr std::size_t RPC_FRAME_CHECKSUM_SIZE = 4;
// What a header costs on the wire, and where a body starts.
inline constexpr std::size_t RPC_FRAME_HEADER_SIZE =
    RPC_FRAME_HEADER_PREFIX_SIZE + RPC_FRAME_CHECKSUM_SIZE;
inline constexpr std::size_t RPC_FRAME_MAX_TOTAL_SIZE = 8U * 1024U * 1024U;
inline constexpr std::size_t RPC_FRAME_MAX_PAYLOAD_SIZE =
    RPC_FRAME_MAX_TOTAL_SIZE - RPC_FRAME_HEADER_SIZE;
// Payload of a PING frame: the version range the sender speaks followed by the
// feature bits it can afford, see codec::Negotiation. A PING carries no service name,
// no method name and nothing else.
//
// The range alone was the whole payload until features existed, so a reader still
// accepts those four bytes and reads them as "no features": the shape grew at the tail,
// which is the one direction a peer that predates it cannot notice.
inline constexpr std::size_t RPC_PING_PAYLOAD_SIZE = 8;
inline constexpr std::size_t RPC_PING_LEGACY_PAYLOAD_SIZE = 4;
// The protocol version this build speaks, advertised in the PING that opens a
// connection. There is one, and it names the whole feature set: unary request/response,
// the metadata block, several requests in flight on one connection, and a cancel for a
// request its caller stopped waiting for.
//
// The PING still carries a range rather than a single number, because a second version is
// added by widening the range and not by a flag day. Nothing is widened today: a version
// is a promise about every frame it names, made to a peer somebody else runs, and this
// build has no such peer yet. Code that would need a version gate lives in one version
// instead, where it is a branch that has been run rather than a branch to test.
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION = 1;
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION_MIN = RPC_PROTOCOL_VERSION;
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION_MAX = RPC_PROTOCOL_VERSION;
// Upper bound on the whole metadata block. Three fixed size entries need 44 bytes and a
// credential or a dedup key needs a couple of hundred, so the cap is 1 KiB with room for
// a dozen future tags; the receiver checks the number before it reads a single tag.
inline constexpr std::size_t RPC_METADATA_MAX_SIZE = 1024;
// A trace id is a 16 byte binary id (W3C traceparent compatible width), a span id
// is 8 bytes carried as a u64. Both travel raw rather than hex encoded so the
// metadata block stays small.
inline constexpr std::size_t RPC_TRACE_ID_SIZE = 16;
inline constexpr std::size_t RPC_MAX_SERVICE_NAME_LENGTH = 128;
inline constexpr std::size_t RPC_MAX_METHOD_NAME_LENGTH = 128;
inline constexpr std::size_t VARINT_MAX_ENCODED_BYTES = 10;

// ---------------------------------------------------------------------------
// Server side limits
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Payload compression
// ---------------------------------------------------------------------------
// Optional features, negotiated per connection rather than per frame: a PING answer
// carries the bits the answering side can handle, so the sender knows before it writes
// whether the receiver will be able to read a compressed payload.
//
// One bit per algorithm, so a deployment picks one by configuration and two peers that
// share only one of them still find a common one. Both are shipped by the compression
// component: enabling compression means both exist, and a build that carries only one
// would be a different component.
inline constexpr std::uint32_t RPC_FEATURE_ZSTD_COMPRESSION = 0x0000'0001U;
inline constexpr std::uint32_t RPC_FEATURE_GZIP_COMPRESSION = 0x0000'0002U;
inline constexpr std::uint32_t RPC_FEATURE_LZ4_COMPRESSION = 0x0000'0004U;
// Both sides enforce a byte window per stream and understand STREAM_WINDOW_UPDATE. A
// peer without the bit never sees the frame and never waits: what it sends is bounded
// by the receiver's queue as before, so the two versions coexist on one build.
inline constexpr std::uint32_t RPC_FEATURE_STREAM_WINDOW = 0x0000'0008U;
// Below this size a compressed payload is usually larger than the plain one: the block
// header and the frame of the compressor cost more than the run of bytes it removes.
inline constexpr std::size_t RPC_COMPRESSION_MIN_PAYLOAD_SIZE = 512;
// Ceiling on what one decompressed payload may become. A receiver enforces its own
// bound before it allocates, so a peer cannot turn one frame into an arbitrary
// allocation; it is the frame payload bound because that is what a plain payload could
// have been.
inline constexpr std::size_t RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE = RPC_FRAME_MAX_PAYLOAD_SIZE;
// How much of a payload the estimator reads before deciding whether a compressor call is
// worth making. Four kilobytes covers the framing, the field names and the first records of
// a batch, which is what tells structured bytes from entropy coded ones, and costs a few
// microseconds against the compressor call it may avoid.
inline constexpr std::size_t RPC_COMPRESSION_PROBE_BYTES = 4096;
// The same floor for HTTP bodies. The framing that makes compression worth it -- the coding
// header, the compressor's own block header -- costs the same bytes whatever the transport,
// so an HTTP response under this size travels plain unless the operator raises the floor or
// the caller refuses identity outright.
inline constexpr std::size_t HTTP_COMPRESSION_MIN_BODY_SIZE = 512;
// Share of the sampled four byte sequences that must repeat for a payload to be worth a
// compressor call, in percent. Text, JSON and protobuf repeat at ten percent and above;
// random and already compressed bytes repeat far below one. One percent sits in the gap.
inline constexpr std::uint32_t RPC_COMPRESSION_PROBE_REPEAT_PERCENT = 1;
// Levels are read on the algorithm's own scale, not on a normalized one: an operator who
// writes 9 for zstd and 9 for gzip means two different efforts, and pretending otherwise
// would make the configured number lie. The widest range any provider accepts is the one
// the configuration parser checks; the provider checks its own before a compressor is
// built.
inline constexpr int RPC_COMPRESSION_LEVEL_MIN = 1;
inline constexpr int RPC_COMPRESSION_LEVEL_MAX = 19;

// zstd levels: 1 is the fast end, 19 the small end. Default 1 because these payloads sit
// on a request path, not in an archive.
inline constexpr int RPC_ZSTD_LEVEL = RPC_COMPRESSION_LEVEL_MIN;
inline constexpr int RPC_ZSTD_LEVEL_MIN = RPC_COMPRESSION_LEVEL_MIN;
inline constexpr int RPC_ZSTD_LEVEL_MAX = RPC_COMPRESSION_LEVEL_MAX;

// gzip (zlib) levels: 1 the fast end, 9 the small end, and 15 window bits, which is both
// the format's maximum and what the wrapper expects.
inline constexpr int RPC_GZIP_LEVEL = 1;
inline constexpr int RPC_GZIP_LEVEL_MIN = 1;
inline constexpr int RPC_GZIP_LEVEL_MAX = 9;
inline constexpr int RPC_GZIP_WINDOW_BITS = 15;

// lz4 levels are its acceleration factor: 1 is the default balance, 9 is the fastest and
// least thorough. The number means the same thing to no other provider, which is why each
// one validates its own range instead of the configuration normalizing them.
inline constexpr int RPC_LZ4_LEVEL = RPC_COMPRESSION_LEVEL_MIN;
inline constexpr int RPC_LZ4_LEVEL_MIN = RPC_COMPRESSION_LEVEL_MIN;
inline constexpr int RPC_LZ4_LEVEL_MAX = 9;

// ---------------------------------------------------------------------------
// Streaming limits
// ---------------------------------------------------------------------------
// One stream is one request id reused for every frame of the stream, so the id space is
// shared with unary calls: a stream is not a separate connection, it is a long-lived call.
//
// The per connection cap is what keeps a peer from turning one socket into thousands of
// streams; it is deliberately far below the request id space and above what a fan-out
// handler needs.
inline constexpr std::size_t RPC_STREAM_MAX_PER_CONNECTION = 32;
// Total payload bytes both directions of one stream may carry. A stream is bounded work,
// so a peer that keeps sending is refused instead of being allowed to hold memory for as
// long as it likes.
inline constexpr std::size_t RPC_STREAM_MAX_TOTAL_BYTES = 8U * 1024U * 1024U;
// How many messages a receiver buffers before it stops accepting more. This is the whole
// of this version's backpressure: a reader that falls this far behind has its stream
// cancelled with OVERLOADED rather than the queue growing without a bound. Credit based
// flow control, where the reader tells the writer how much room it has, is a later change.
inline constexpr std::size_t RPC_STREAM_BUFFERED_MESSAGES = 64;
// How long a stream may live when its START frame carried no deadline. A stream is one
// call, so one deadline covers it: the reactor arms a timer when the stream opens, and
// when it fires the stream is ended with DEADLINE_EXCEEDED instead of pinning a worker
// and a registry slot for as long as the peer stays quiet.
inline constexpr std::uint32_t RPC_STREAM_DEFAULT_DEADLINE_MS = 30'000;
// Byte credit one open stream may have in flight towards its peer before the sender
// waits for a WINDOW_UPDATE. Two sides that both advertise RPC_FEATURE_STREAM_WINDOW
// settle on this window; a peer that does not advertise it keeps the older behaviour,
// where the receiver's message queue is the only limit and a sender that overruns it
// has its stream cancelled.
//
// Large enough that a generator writing ordinary chunks never waits, small enough
// that a consumer which stops reading cannot be buried: the window is what turns
// "queue is full, cancel the stream" into "the reader is behind, wait for it".
inline constexpr std::size_t RPC_STREAM_WINDOW_BYTES = 256U * 1024U;
// A window update is four bytes of credit, little endian, and no other content.
inline constexpr std::size_t RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE = 4;

// lz4's block format carries no length and no magic, so the block this protocol writes is
// four little endian bytes of original size followed by the block itself.
inline constexpr std::size_t RPC_LZ4_SIZE_PREFIX = 4;

// ---------------------------------------------------------------------------
// TLS
// ---------------------------------------------------------------------------
// One plaintext record this layer asks the backend to produce. The value is the read
// buffer the connection already uses, so a record never has to be re-chunked on the way in;
// TLS 1.3 allows up to 16 KiB of plaintext per record, which is what 16384 means here.
inline constexpr std::size_t RPC_TLS_MAX_PLAINTEXT_RECORD = 16'384;
// Bytes of a peer certificate identity this layer keeps for the interceptor chain. A
// subject longer than this is truncated rather than rejected: it is an audit field, not a
// trust decision.
inline constexpr std::size_t RPC_TLS_MAX_PEER_IDENTITY = 256;
// Bytes of an ALPN protocol name this layer keeps. The wire format allows 255 and both names
// a server cares about -- `h2` and `http/1.1` -- are shorter than this by an order of
// magnitude; a longer one is truncated, because the value is read to choose a protocol and
// compared against a list this layer wrote in the first place.
inline constexpr std::size_t RPC_TLS_MAX_PROTOCOL_NAME = 64;
// Bytes of session material this layer moves between two connections. Sized for a whole TLS
// 1.2 session rather than for a ticket: that shape carries the peer's certificate chain, so
// the bound has to fit a chain and a ticket, not the ticket alone. Material larger than this
// is dropped with a log line rather than truncated, because half a session is not a session.
inline constexpr std::size_t RPC_TLS_MAX_SESSION_MATERIAL = 8'192;
// Peers whose session material one process keeps. One entry is one peer, so this is the width
// of the fleet a process can remember; it is also the bound that keeps the store from growing
// with every address ever dialed. Big enough that a healthy client fleet is remembered whole,
// small enough that the map is a rounding error next to a connection.
inline constexpr std::size_t RPC_TLS_SESSION_CACHE_MAX_ENTRIES = 256;
// How long session material is offered for. A ticket's own lifetime is what really decides
// when a server stops accepting it (see below); the client keeps a tighter bound so an idle
// process stops presenting material it no longer needs.
inline constexpr std::uint32_t RPC_TLS_SESSION_MAX_AGE_SECONDS = 3'600;
// Lifetime hint a server writes into the tickets and session cache entries it issues, and the
// timeout after which its TLS 1.2 session-id cache drops an entry. A day matches what the
// engines pick on their own and lets a ticket stay useful across an idle night without letting
// a leaked one live for weeks.
inline constexpr std::uint32_t RPC_TLS_SERVER_SESSION_LIFETIME_SECONDS = 86'400;
// TLS 1.2 session-id entries one server context keeps. Stateless tickets do not touch this
// bound; it is the in-process cache a client resuming by session id lands on, and the ceiling
// that keeps that map from growing with every client that ever connected.
inline constexpr std::size_t RPC_TLS_SERVER_SESSION_CACHE_MAX_ENTRIES = 1'024;
// Bounds on `[tls] reload_interval`, the periodic re-read of the material files. A second is
// the shortest interval that is not a busy loop, and a day is the longest that still counts as
// "periodic" -- a certificate that rotates less often than that has a restart in its future
// anyway, and an interval nobody would set is a value that only appears in a typo.
inline constexpr std::uint32_t RPC_TLS_RELOAD_INTERVAL_MIN_SECONDS = 1;
inline constexpr std::uint32_t RPC_TLS_RELOAD_INTERVAL_MAX_SECONDS = 86'400;

// ---------------------------------------------------------------------------
// Server side limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t SERVER_MAX_ENDPOINT_COUNT = 64;
inline constexpr std::size_t SERVER_MAX_CONNECTION_COUNT = 65536;
inline constexpr std::size_t SERVER_MAX_SERVICE_COUNT = 256;
inline constexpr std::size_t SERVER_MAX_METHOD_COUNT_PER_SERVICE = 256;
// Ceiling on the per (service, method) metric series one endpoint resolves. It
// bounds the label cardinality a stream of distinct method names can create.
inline constexpr std::size_t SERVER_MAX_METHOD_METRIC_COUNT = 256;
inline constexpr std::uint32_t SERVER_LISTEN_BACKLOG = 1024;
inline constexpr std::uint32_t SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS = 120;
// Requests one connection may have inside an async handler at the same time.
// The window bounds the work, and the payload copies, a single peer can queue;
// at the limit the connection stops reading so the peer is pushed back by TCP
// instead of being rejected or queued without bound. Synchronous handlers never
// occupy a slot.
inline constexpr std::size_t SERVER_MAX_INFLIGHT_PER_CONNECTION = 64;
// Payload bytes those requests may hold at the same time. The count above says how
// many calls a peer can keep outstanding, this says what they cost: the count alone
// admits SERVER_MAX_INFLIGHT_PER_CONNECTION full size frames, which is hundreds of
// megabytes of pinned payload per connection. A request that would cross this budget
// waits in the read buffer, exactly like one that arrives at a full count window. For a
// compressed frame the budget is spent before the frame is inflated: the size the block
// declares is checked against what is left here, so a peer cannot turn a few KiB of wire
// into a frame worth more than the room it was charged to.
inline constexpr std::size_t SERVER_MAX_INFLIGHT_BYTES_PER_CONNECTION = 32U * 1024U * 1024U;
// Services that may get a worker pool of their own. The cap is small on purpose: a pool is
// a thread group, and an operator who isolates twelve services has not isolated anything,
// they have built twelve queues with twelve chances to be starved.
inline constexpr std::size_t SERVER_MAX_SERVICE_POOL_COUNT = 4;
// Queue slots handed to each worker of a dedicated pool. A pool sized to four workers
// absorbs short bursts without turning into an unbounded parking lot for a stuck handler.
inline constexpr std::size_t THREAD_POOL_QUEUE_PER_WORKER = 64;
// What one accepted connection costs the reactor it lands on, relative to one more
// connection: a live stream moves bytes for its whole duration and keeps state on both
// sides, so it counts this many connections when accept picks an endpoint.
inline constexpr std::uint32_t RPC_ACCEPT_STREAM_WEIGHT = 2;

// ---------------------------------------------------------------------------
// Reactor and connection limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t REACTOR_MAX_EVENT_COUNT = 256;
inline constexpr std::uint32_t REACTOR_POLL_TIMEOUT_MS = 100;
// AcceptEx needs room for two socket addresses plus the padding Windows asks
// for; the padding is shared by the buffer size check and the accept call.
inline constexpr std::size_t IOCP_ACCEPT_ADDRESS_PADDING = 16;
// Completion key reserved by ::tinyrpc::net::internal::IocpEventLoop for internal wakeups. Socket
// associations use their own keys and never collide with zero plus a null
// overlapped pointer.
inline constexpr std::uintptr_t IOCP_INTERNAL_COMPLETION_KEY = 0;
// Largest single read a connection asks for. The buffer grows towards this
// size instead of allocating it up front, so a peer that sends one small
// request does not cost a full 64 KiB allocation.
inline constexpr std::size_t CONNECTION_READ_BUFFER_SIZE = 64U * 1024U;
inline constexpr std::size_t CONNECTION_MAX_WRITE_BACKLOG_SIZE = 8U * 1024U * 1024U;
inline constexpr std::uint32_t CONNECTION_IDLE_SWEEP_INTERVAL_MS = 1000;
// How long the bytes of one frame may sit in the read buffer without completing it.
// The idle timeout measures quiet time, so a peer that trickles the bytes of a single
// frame in small pieces stays "active" for ever while the buffer it makes us hold grows
// to the frame limit. This deadline measures the frame, and it is checked on every read
// event, which a trickling peer produces by definition.
inline constexpr std::uint32_t CONNECTION_FRAME_ASSEMBLY_TIMEOUT_MS = 10000U;
// How long an accepted connection may go without producing plaintext. A record layer that
// has not finished its handshake is the one state where a peer holds a connection open
// while the idle timeout sees activity: every byte of a half written ClientHello refreshes
// it, and a peer that sends one byte a minute is never idle and never productive. The
// deadline is armed once, at accept, and nothing the peer sends moves it; it is generous
// because the client may be behind a slow link, and short enough that a scan of the port
// costs the scanner more than it costs us.
inline constexpr std::uint32_t CONNECTION_HANDSHAKE_TIMEOUT_MS = 10'000U;

// ---------------------------------------------------------------------------
// Buffer growth
// ---------------------------------------------------------------------------
// Smallest storage a buffer allocates for an append of known size.
inline constexpr std::size_t BUFFER_MIN_CAPACITY = 64U;
// Smallest first chunk handed out by Buffer::writable(); the storage doubles
// from there up to whatever the caller asked for.
inline constexpr std::size_t BUFFER_STREAM_MIN_CHUNK = 4U * 1024U;

// ---------------------------------------------------------------------------
// Client side limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t CLIENT_MAX_BACKEND_NODE_COUNT = 256;
inline constexpr std::size_t CLIENT_MAX_CONNECTION_PER_NODE = 64;
inline constexpr std::uint32_t CLIENT_DEFAULT_CONNECT_TIMEOUT_MS = 1000;
inline constexpr std::uint32_t CLIENT_DEFAULT_REQUEST_TIMEOUT_MS = 3000;
inline constexpr std::uint32_t CLIENT_HEALTH_CHECK_INTERVAL_MS = 2000;
inline constexpr std::uint32_t CLIENT_ISOLATION_WINDOW_MS = 5000;
inline constexpr std::uint32_t CLIENT_FAILURE_THRESHOLD = 3;
inline constexpr std::uint32_t CLIENT_MAX_REQUEST_ID = 0x7FFFFFFFU;
// How often a client owner's loop wakes to expire what its connections are still waiting for:
// a name being resolved, an address being dialed, a handshake in progress. The loop reads and
// writes when a socket says so, so this interval only bounds how late a connect deadline is
// noticed, and it is short enough to be invisible beside a call's own budget.
inline constexpr std::uint32_t CLIENT_LOOP_TICK_MS = 20;

// Load balancing state. The decay is the weight a new sample carries in the latency average,
// in percent: 20 keeps roughly the last five observations, which is short enough to notice a
// node that turned slow and long enough not to chase one slow call.
inline constexpr std::uint32_t CLIENT_LATENCY_EWMA_DECAY_PERCENT = 20;
// A call that was handed a node and never reported back would leave that node looking busy
// forever, so an attempt older than this is written off.
inline constexpr std::uint32_t CLIENT_ATTEMPT_IDLE_RESET_MS = 60000;
// Upper bound on one latency sample, so a hung call cannot dominate the average (one minute).
inline constexpr std::uint64_t CLIENT_MAX_LATENCY_SAMPLE_US = 60000000ULL;

// ---------------------------------------------------------------------------
// Retry budget
// ---------------------------------------------------------------------------
// A retry costs one token and a successful call earns a fraction of one, so the client can
// only amplify itself by the ratio it is configured with. The floor is where retries stop:
// the last stretch of the bucket is a reserve, not something one burst can spend.
inline constexpr std::uint32_t RETRY_BUDGET_MAX_TOKENS = 100;
inline constexpr std::uint32_t RETRY_BUDGET_TOKEN_RATIO_PERCENT = 10;
inline constexpr std::uint32_t RETRY_BUDGET_FLOOR_PERCENT = 50;

// ---------------------------------------------------------------------------
// Discovery: name resolution and registry
// ---------------------------------------------------------------------------
// Longest name a resolver is asked about: the DNS wire limit for a host name, so a
// longer string is a configuration mistake rather than something to hand to
// getaddrinfo and wonder about afterwards.
inline constexpr std::size_t DNS_MAX_HOST_NAME_LENGTH = 253;
// Resolved sets are cached because a call path must not pay for a lookup. The ceiling
// is a memory bound (256 keys of a handful of addresses each), not a hit rate target;
// the oldest entry is evicted when it is reached.
inline constexpr std::size_t DNS_CACHE_MAX_ENTRIES = 256;
// How long a positive answer is reused. Thirty seconds rides out a burst of new
// connections while still following a deploy within one refresh cycle.
inline constexpr std::uint32_t DNS_CACHE_TTL_MS = 30'000U;
// Negative answers are cached for much less: a name that does not resolve during a
// rolling deploy is usually a race with the record, not a fact about it.
inline constexpr std::uint32_t DNS_NEGATIVE_TTL_MS = 5'000U;
// Addresses kept per name. Records beyond this are dropped with a warning rather than
// turned into an unbounded node set.
inline constexpr std::size_t DNS_MAX_ENDPOINTS_PER_NAME = 16;
// Threads that may sit inside getaddrinfo at once, for callers that cannot afford to park
// their own. Two is enough that one slow name does not queue behind another; more only buys
// throughput when a table is large and the resolver is the bottleneck, and each one is a
// thread that spends a hung lookup doing nothing else.
inline constexpr std::size_t DNS_RESOLVER_WORKERS = 2;
// Lookups accepted but not yet answered. This is the bound that turns a hanging resolver
// into a refused submit -- one cycle of no news, which the next cycle repeats anyway --
// rather than a queue that grows for as long as the outage lasts.
inline constexpr std::size_t DNS_RESOLVER_QUEUE_MAX = 64;

// Registry files are re-read whenever their mtime moves, and the poll that notices it
// runs this often. One second is the granularity a deploy needs, and it costs one
// stat() per watched file at that rate.
inline constexpr std::uint32_t REGISTRY_FILE_POLL_MS = 1'000U;
// A DNS-backed registry re-resolves every name this often. Five seconds is short enough
// that a moved replica leaves the pool within a scrape, and long enough that the lookup
// cache -- whose positive TTL is the real bound on queries -- absorbs the polling.
inline constexpr std::uint32_t REGISTRY_DNS_POLL_MS = 5'000U;
// Consecutive lookups a name may fail before its nodes leave the table. Three polls is long
// enough that a blip or a rolling deploy is not a withdrawal, and short enough that a replica
// which is really gone stops taking calls within a few cycles.
inline constexpr std::uint32_t REGISTRY_DNS_MAX_MISSED_POLLS = 3;
// A registry is a client side table, so it is bounded like one: the same ceiling the
// balancer enforces, checked before a delta is applied rather than after.
inline constexpr std::size_t REGISTRY_MAX_NODES = CLIENT_MAX_BACKEND_NODE_COUNT;
// Longest zone label a registry row may declare. A zone is a rack or a region name, not a
// free form note, and the bound keeps one row from growing the parsed table without limit.
inline constexpr std::size_t REGISTRY_MAX_ZONE_LENGTH = 64;
// Size of a registry document this framework is willing to read. A node line is a few
// dozen bytes, so 64 KiB covers a table far larger than REGISTRY_MAX_NODES allows.
inline constexpr std::size_t REGISTRY_MAX_FILE_SIZE = 64U * 1024U;
// Deltas wait in this queue between the registry thread and the caller that applies
// them. A full queue drops the delta and says so: the registry resends on its next
// snapshot, which is recoverable, while an unbounded queue is not.
inline constexpr std::size_t REGISTRY_DELTA_QUEUE_MAX = 64;
// Deltas applied per pass. The work happens on the calling thread, so a burst of
// changes is spread over several calls instead of stalling one of them.
inline constexpr std::size_t REGISTRY_MAX_DELTAS_PER_APPLY = 8;

// ---------------------------------------------------------------------------
// Reflection
// ---------------------------------------------------------------------------
// What one introspection answer may describe. The catalogue is checked when a service
// is added, so an answer never has to be truncated for the common case; the caps exist
// because an endpoint that allocates on request is a denial of service with extra steps.
inline constexpr std::size_t REFLECTION_MAX_SERVICES = 256;
inline constexpr std::size_t REFLECTION_MAX_METHODS = 1'024;
inline constexpr std::size_t REFLECTION_MAX_RESPONSE_BYTES = 64U * 1024U;
// Calls one connection may keep in flight. One number for both ends of the pipe: the
// client stops registering new calls at this size, and a server that reaches the same
// size stops reading, so neither side is the only one under pressure. Every call is
// multiplexed on the connection -- there is one protocol version in the tree and no
// serial mode to fall back to -- so this cap is the only thing that keeps a caller from
// running arbitrarily far ahead of a peer. Sized for a few hundred microseconds of
// pipelining, not for bulk transfer, which is what streams are for.
inline constexpr std::size_t CLIENT_MAX_INFLIGHT_PER_CONNECTION = 64;
// How long a client leaves a socket parked before it stops lending it out. A parked socket
// whose peer has moved on is not free: the call that takes it spends a write and a wait before
// it learns the peer is gone. Five seconds sits below both idle deadlines this framework's own
// servers apply -- `HTTP_KEEP_ALIVE_TIMEOUT_SECONDS` (10 s) on a reused HTTP connection and
// `SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS` (120 s) on a native one -- so a parked socket is
// almost always still open, and the peek that proves it (see `RpcChannel::peer_closed`) is what
// covers the peer this client cannot reason about.
inline constexpr std::uint32_t CLIENT_CONNECTION_IDLE_TIMEOUT_MS = 5000;
// Default process wide ceiling on pooled client channels. A per node cap alone
// cannot bound the socket count of a client that fans out to many nodes. Four nodes' worth:
// enough for a client across a small cluster, small enough that a process at this ceiling is
// still far inside a default descriptor limit.
//
// A node draws against it twice: once for the pool streams lease from, once for the pool
// unary calls share. The two caps are per pool, so a node may hold CLIENT_MAX_CONNECTION_PER_NODE
// of each -- a shared connection carries CLIENT_MAX_INFLIGHT_PER_CONNECTION calls, which is
// what keeps that second pool small in practice.
inline constexpr std::size_t CLIENT_DEFAULT_CONNECTION_BUDGET = CLIENT_MAX_CONNECTION_PER_NODE * 4;

// ---------------------------------------------------------------------------
// Pool limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t THREAD_POOL_MIN_WORKER_COUNT = 2;
inline constexpr std::size_t THREAD_POOL_MAX_WORKER_COUNT = 64;
inline constexpr std::size_t THREAD_POOL_MAX_PENDING_TASK_COUNT = 65536;
inline constexpr std::uint32_t THREAD_POOL_IDLE_TIMEOUT_MS = 60000;
// How long a shutdown waits for the workers of one pool to come back before it gives up
// on them. A worker that is inside a task is not interruptible, and the one task that can
// stay inside forever is a stream handler parked on a peer that owes it nothing -- so the
// wait is bounded and the pool is leaked instead of joined, which keeps stop() from
// turning one lost frame into a shutdown that never returns.
inline constexpr std::uint32_t THREAD_POOL_STOP_GRACE_MS = 5000;

// ---------------------------------------------------------------------------
// Configuration input limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t INI_MAX_FILE_SIZE = 256U * 1024U;
inline constexpr std::size_t INI_MAX_LINE_LENGTH = 1024;
inline constexpr std::size_t INI_MAX_SECTION_COUNT = 64;
inline constexpr std::size_t INI_MAX_KEY_COUNT_PER_SECTION = 128;
inline constexpr std::size_t INI_MAX_KEY_LENGTH = 64;
inline constexpr std::size_t INI_MAX_VALUE_LENGTH = 512;

inline constexpr std::size_t JSON_MAX_DOCUMENT_SIZE = 64U * 1024U;
inline constexpr std::size_t JSON_MAX_RECURSION_DEPTH = 16;
inline constexpr std::size_t JSON_MAX_STRING_LENGTH = 4096;
inline constexpr std::size_t JSON_MAX_ARRAY_ELEMENTS = 256;
inline constexpr std::size_t JSON_MAX_OBJECT_MEMBERS = 256;

// ---------------------------------------------------------------------------
// HTTP management interface limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t HTTP_MAX_REQUEST_LINE_LENGTH = 1024;
inline constexpr std::size_t HTTP_MAX_HEADER_SIZE = 8U * 1024U;
inline constexpr std::size_t HTTP_MAX_HEADER_COUNT = 64;
inline constexpr std::size_t HTTP_MAX_BODY_SIZE = 64U * 1024U;
// Most bytes one connection may hold while a request is still incomplete: the request
// line, the headers of that request and the body it named, with room to spare. A peer
// that pushes past this is answered and disconnected rather than buffered.
inline constexpr std::size_t HTTP_MAX_PENDING_INPUT_SIZE = 128U * 1024U;
inline constexpr std::size_t HTTP_MAX_RESPONSE_SIZE = 256U * 1024U;
inline constexpr std::uint32_t HTTP_KEEP_ALIVE_TIMEOUT_SECONDS = 10;
inline constexpr std::size_t HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION = 1000;
// How far the server runs ahead of a client that pipelines without waiting for the
// answers: past this depth the burst is refused as busy instead of being queued.
inline constexpr std::size_t HTTP_MAX_PIPELINED_REQUESTS = 32;
// How many redirects one client request follows before giving up. The bound is a
// budget, not a clock: a peer that keeps pointing elsewhere gets an error, not a loop.
inline constexpr std::size_t HTTP_MAX_REDIRECTS = 5;
// The largest slice one body chunk carries. It bounds both the write a chunk adds and the
// tail a peer keeps parsed-but-undelivered, so a streaming response reaches the peer in
// pieces instead of one buffer the size of the whole payload.
inline constexpr std::size_t HTTP_MAX_BODY_CHUNK_SIZE = 16U * 1024U;
// Room for the chunk extensions (`;name=value`) a sender may attach to a size line.
inline constexpr std::size_t HTTP_MAX_CHUNK_EXTENSION_BYTES = 256;
// The trailer section a chunked body may carry, counted both in bytes and in fields so a
// peer cannot buy unbounded work with one long line or with a million short ones.
inline constexpr std::size_t HTTP_MAX_TRAILER_BYTES = 4U * 1024U;
inline constexpr std::size_t HTTP_MAX_TRAILER_COUNT = 32;
// How many interim answers (`100`, `103`) a client reads past before it calls the peer
// non-terminating. The final answer is the only answer; this bounds the waiting, not the work.
inline constexpr std::size_t HTTP_MAX_INTERIM_RESPONSES = 8;

// ---------------------------------------------------------------------------
// HTTP/2 and gRPC interop limits
// ---------------------------------------------------------------------------
// Largest frame payload a peer may send. The protocol's own default: a frame above
// it is a FRAME_SIZE_ERROR rather than something to buffer and look at.
inline constexpr std::uint32_t HTTP2_MAX_FRAME_SIZE = 16'384;
// We advertise this in SETTINGS and accept nothing larger. One setting is six bytes,
// so a settings frame at the default size holds 2730 of them; a peer that sends more
// than this is not configuring anything a server understands.
inline constexpr std::size_t HTTP2_MAX_SETTINGS_COUNT = 64;
// Decoded header list a request may carry. A grpcurl request is about 300 bytes; this
// leaves room for a long :path, a large bearer token and a couple of trace headers
// while still bounding what one peer can make the decoder allocate.
inline constexpr std::size_t HTTP2_MAX_HEADER_LIST_SIZE = 16U * 1024U;
inline constexpr std::size_t HTTP2_MAX_HEADER_COUNT = 64;
// The HPACK decoder's dynamic table, in bytes. The RFC's default, and the value we
// put in SETTINGS: a client that indexes aggressively sizes its table to this.
inline constexpr std::size_t HTTP2_HEADER_TABLE_SIZE = 4U * 1024U;
// Header block fragments one request may span. A block is allowed to cross as many
// CONTINUATION frames as it needs; a client that needs more than this is streaming a
// header set, not naming a method.
inline constexpr std::size_t HTTP2_MAX_CONTINUATION_COUNT = 16;
// How long one frame budget window lasts. RFC 9113 section 10.5 asks an endpoint to track
// the frames that cost more to answer than to send -- PING, SETTINGS, zero length frames,
// CONTINUATION and PRIORITY -- and to set limits on them; a spent budget closes the
// connection with ENHANCE_YOUR_CALM. The counters start over each window, so a long
// lived connection is not closed for a lifetime of legitimate keepalive traffic.
inline constexpr std::uint32_t HTTP2_FRAME_BUDGET_WINDOW_MS = 60'000;
// PING frames one connection may receive per window. A keepalive PING every few seconds
// stays well under this.
inline constexpr std::uint32_t HTTP2_MAX_PINGS_PER_WINDOW = 100;
// SETTINGS frames one connection may receive per window, not counting acknowledgements.
inline constexpr std::uint32_t HTTP2_MAX_SETTINGS_PER_WINDOW = 100;
// Zero length frames one connection may receive per window, for the frame types without a
// budget of their own. An empty DATA frame that ends a stream is legitimate; a stream of
// them costs the receiver a frame header each and nothing else.
inline constexpr std::uint32_t HTTP2_MAX_EMPTY_FRAMES_PER_WINDOW = 500;
// CONTINUATION frames one connection may receive per window across every stream; the per
// block limit above still applies.
inline constexpr std::uint32_t HTTP2_MAX_CONTINUATIONS_PER_WINDOW = 1000;
// PRIORITY frames one connection may receive per window. This endpoint ignores them, so
// only the cost of reading them is what has to be bounded.
inline constexpr std::uint32_t HTTP2_MAX_PRIORITY_PER_WINDOW = 200;
// Streams one connection may have open at a time, advertised in SETTINGS. gRPC clients
// multiplex per connection, and 64 concurrent calls is what the RPC server already
// allows in flight on one connection.
inline constexpr std::size_t HTTP2_MAX_CONCURRENT_STREAMS = 64;
// Request body one stream may buffer before it is reset with ENHANCE_YOUR_CALM. This is the
// stream's own budget, not the message budget: it is what bounds memory when a peer sends
// bytes that never add up to one message, and it is deliberately larger than
// GRPC_MAX_MESSAGE_SIZE so that the message limit is the one a well formed peer meets and
// the two failures stay distinguishable in a log. The 50% of headroom covers the five
// byte prefix and the bytes a peer may keep sending after the message it declared; those
// are refused at dispatch as a body longer than its prefix declares, and this budget is
// what bounds them on the stream before that point.
inline constexpr std::size_t HTTP2_MAX_STREAM_BODY_SIZE = 6U * 1024U * 1024U;
// Largest gRPC message, the payload behind the five byte prefix. Kept under the stream
// budget so a message that fits the prefix always fits the stream.
inline constexpr std::size_t GRPC_MAX_MESSAGE_SIZE = 4U * 1024U * 1024U;
// What one call may carry as headers of its own, in each direction. The peer chooses the
// request side, so it is bounded before a byte of it is copied anywhere: a caller that wants
// to spend more than this on headers is not describing the call, it is testing the endpoint.
// 32 entries and 4 KiB is what a gateway forwards without thinking about it, and it is larger
// than any metadata set this library's own documentation asks a caller to send.
inline constexpr std::size_t GRPC_METADATA_MAX_ENTRIES = 32;
inline constexpr std::size_t GRPC_METADATA_MAX_BYTES = 4096;
// One header's worth. An entry past either limit is dropped rather than cropped: half a
// tracing id reads exactly like a whole one, and the difference would be invisible.
inline constexpr std::size_t GRPC_METADATA_MAX_NAME_LENGTH = 64;
inline constexpr std::size_t GRPC_METADATA_MAX_VALUE_LENGTH = 1024;
// The reply side is smaller because the peer did not ask for it: these are the call's own
// additions, and a reply that spends kilobytes on headers is one whose body arrived late.
inline constexpr std::size_t GRPC_REPLY_METADATA_MAX_ENTRIES = 16;
inline constexpr std::size_t GRPC_REPLY_METADATA_MAX_BYTES = 2048;
// Idle gap after which a connection with no open stream is closed.
inline constexpr std::uint32_t HTTP2_IDLE_TIMEOUT_SECONDS = 60;
// How long a keepalive probe waits for its acknowledgement before the peer is taken for dead.
// Ten seconds is longer than a congested path takes to return nine bytes and far shorter than
// any idle timeout worth configuring, so a dead peer is reclaimed long before the sweep looks.
inline constexpr std::uint32_t HTTP2_KEEPALIVE_PROBE_TIMEOUT_MS = 10000;
// Longest call deadline a gRPC endpoint honours, in milliseconds. `grpc-timeout` allows eight
// digits, which in hours is far past any call a deployment means to serve, and the cap is what
// keeps the deadline arithmetic on the request path bounded.
inline constexpr std::uint32_t HTTP2_CALL_DEADLINE_MAX_MS = 86400000;
// How long a connection that has failed may keep the socket open waiting for the kernel to take
// the frames already queued -- the GOAWAY that says why, and the acknowledgements queued before it.
// A peer that has stopped reading is the case this bounds: the ending is worth a moment, not a
// connection's lifetime, and one second is longer than a blocking write of a frame takes on every
// path this library runs on.
inline constexpr std::uint32_t HTTP2_GOAWAY_FLUSH_GRACE_MS = 1000;

// ---------------------------------------------------------------------------
// Runtime component limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t LOG_RING_BUFFER_CAPACITY = 8192;  // power of two
inline constexpr std::size_t LOG_MAX_MESSAGE_LENGTH = 1024;
inline constexpr std::size_t LOG_BATCH_FLUSH_COUNT = 256;
inline constexpr std::uint32_t LOG_FLUSH_INTERVAL_MS = 200;
// One log file, live or rotated: the batch that would push the live file past this rotates
// first, so a file overshoots by at most one batch. The history beside it is counted rather
// than aged unless a caller sets `LogFilePolicy::max_age`, so what a log costs on disk by
// default is this times LOG_MAX_FILES -- compressed generations are the same bytes, smaller.
inline constexpr std::size_t LOG_MAX_FILE_SIZE = 64U * 1024U * 1024U;
inline constexpr std::uint32_t LOG_MAX_FILES = 4;
// How long one aggregated diagnostic line covers. A refused call or a dropped stream is
// worth a line, but a peer flooding at a million a second turns that into a line per call:
// one benchmark run against a shedding server wrote 1.6 GB of stderr in 40 seconds and the
// CI runner was killed by it. One line per second per reason keeps the first occurrence, the
// shape of the flood and the count, and costs a handful of lines a minute under a flood.
inline constexpr std::uint32_t DIAGNOSTIC_LOG_INTERVAL_MS = 1000;

inline constexpr std::size_t TIMER_WHEEL_SLOT_COUNT = 512;  // power of two
inline constexpr std::uint32_t TIMER_WHEEL_TICK_MS = 100;
// Longest delay the request deadline timer asks the wheel for. A deadline further
// away than this is clamped: a request does not outlive that by design, and an
// unbounded delay would only pin a wheel slot.
inline constexpr std::uint64_t RPC_MAX_DEADLINE_TIMER_MS = 3'600'000;

// Granularity of the trace sampler: a trace id hashes into one of this many
// buckets and a ratio sampler keeps the first share of them. Ten thousand buckets
// resolves a one in ten thousand rate, which is finer than any deployment tunes by
// hand, and keeps the decision to one modulo on a 64 bit hash.
inline constexpr std::uint32_t TRACE_SAMPLE_BUCKET_COUNT = 10'000;

// Batching of finished spans on their way to a sink. The queue is what keeps a slow
// collector from stalling a reactor: it is bounded, and a full queue drops instead of
// blocking. 8192 records of roughly 200 bytes is a couple of megabytes — enough to ride
// out a collector restart, small enough that a dead one cannot eat the process.
inline constexpr std::size_t TRACE_BATCH_MAX_SPANS = 256;
inline constexpr std::size_t TRACE_BATCH_QUEUE_MAX_SPANS = 8192;
inline constexpr std::uint32_t TRACE_BATCH_FLUSH_INTERVAL_MS = 500;

// Bounds a `[trace]` section may ask for. They are checked once at startup, because a
// value that is out of range here fails much later and somewhere that cannot explain
// itself: a queue the size of the process, a flush interval of zero that turns the
// exporter into a spin, an endpoint whose port is not a port. The upper bounds are far
// above any sane deployment and stay well inside the INI value length, so a refusal to
// start is a configuration mistake rather than a design limit.
inline constexpr std::size_t TRACE_MAX_SERVICE_NAME_LENGTH = 128;
inline constexpr std::size_t TRACE_MAX_HTTP_PATH_LENGTH = 256;
inline constexpr std::size_t TRACE_CONFIG_MAX_BATCH_SPANS = 4096;
inline constexpr std::size_t TRACE_CONFIG_MAX_QUEUE_SPANS = 65'536;
inline constexpr std::uint32_t TRACE_CONFIG_MAX_FLUSH_INTERVAL_MS = 60'000;
inline constexpr std::uint32_t TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS = 60'000;

inline constexpr std::size_t METRICS_MAX_LABEL_COUNT = 16;
// One series is roughly a hundred bytes, so the cap is a memory bound rather
// than a performance one. The server's worst case, with every metric family
// labeled by listening endpoint, is
//   SERVER_MAX_ENDPOINT_COUNT * (5 + statuses) + SERVER_MAX_METHOD_METRIC_COUNT * 2
// = 64 * 14 + 512 = 1408 series for the RPC server alone, so the budget leaves
// room for a client's series and the application's own metrics next to it.
inline constexpr std::size_t METRICS_MAX_METRIC_COUNT = 4096;
inline constexpr std::size_t METRICS_MAX_NAME_LENGTH = 128;
inline constexpr std::size_t METRICS_MAX_HELP_LENGTH = 256;
// Exemplars kept per series: one per histogram bucket, one for a counter or a gauge, whose
// data point has nothing to bucket. Per bucket because a burst of fast requests must not evict
// the one slow request an operator would want to open a trace for, and a bucket is the
// granularity a latency chart already has. Storage is allocated on the first traced
// observation, so a series that never sees a trace pays a pointer and nothing else.
inline constexpr std::size_t METRICS_MAX_EXEMPLARS_PER_SERIES = 22;

// How often a pushed deployment sends the registry to a collector. The OpenTelemetry SDKs
// default a periodic metric reader to sixty seconds, and a collector's own default scrape
// interval is the same order; a shorter one buys resolution nobody looks at and multiplies
// the payload against a table of up to METRICS_MAX_METRIC_COUNT series. The bounds are what
// keeps a typo from turning the push into a spin (one second is already faster than any
// collector wants) or from leaving the collector with no data for an hour.
inline constexpr std::uint32_t METRICS_PUSH_INTERVAL_MS = 60'000;
inline constexpr std::uint32_t METRICS_PUSH_MIN_INTERVAL_MS = 1'000;
inline constexpr std::uint32_t METRICS_PUSH_MAX_INTERVAL_MS = 3'600'000;

// ---------------------------------------------------------------------------
// Authorization, audit and peer limits
// ---------------------------------------------------------------------------
// A rule table is configuration, not a registry: a few hundred methods, each with one
// scope. The bound exists so a loop that feeds the table cannot grow it without end.
inline constexpr std::size_t AUTHORIZATION_MAX_RULES = 256;
inline constexpr std::size_t AUTHORIZATION_MAX_SCOPES_PER_CALLER = 32;

// The ring is what GET /admin/audit pages over, and a page is what one operator reads in
// one response. At roughly two hundred bytes a record the ring is under a megabyte, which
// is the point: "recent" is a tail, and the durable copy is the file.
inline constexpr std::size_t AUDIT_RING_CAPACITY = 4096;
inline constexpr std::size_t AUDIT_PAGE_MAX_ENTRIES = 256;
// Every text field of a record is truncated to this: an audit line is a record, not a
// place to smuggle a payload, and a caller name comes off the wire.
inline constexpr std::size_t AUDIT_RECORD_MAX_TEXT = 256;
inline constexpr std::size_t AUDIT_FILE_MAX_BYTES = 64U << 20U;
inline constexpr std::uint32_t AUDIT_FILE_MAX_FILES = 4;
// The durable copy is written by a thread of its own, so what a caller pays is a queue push
// rather than a write. The queue is bounded for the same reason the ring is: a sink that grew
// without end under a flood would be a memory leak with a pleasant name. Past capacity the
// record is counted and dropped -- an audit sink never slows a caller down, it only reports.
inline constexpr std::size_t AUDIT_ASYNC_QUEUE_CAPACITY = 4096;
// How many queued records one write call carries. The batch is what turns a write per record
// into a write per batch, which is the whole reason the file has a thread of its own.
inline constexpr std::size_t AUDIT_ASYNC_BATCH_MAX = 64;

// Who may call the admin plane. The identity table is a few people and a couple of automation
// accounts, not a directory service, so the bound is small on purpose: a table that could grow
// to thousands of entries is one nobody reads, and every entry is another secret in memory.
// The token list per identity is what makes a rotation a two step edit -- add the new secret
// next to the old one, move the clients, drop the old one -- which needs room for the one being
// introduced and the one being retired at the same time, not for a history of them.
inline constexpr std::size_t ADMIN_MAX_IDENTITIES = 32;
inline constexpr std::size_t ADMIN_MAX_TOKENS_PER_IDENTITY = 4;
inline constexpr std::size_t ADMIN_MAX_IDENTITY_NAME_LENGTH = 64;
// Long enough for any base64 or hex secret a secret store hands out, short enough that a
// pasted blob cannot become the identity table's memory budget.
inline constexpr std::size_t ADMIN_MAX_TOKEN_LENGTH = 512;
// A token id is a label an operator types, not a secret: it goes into every audit line that the
// token authenticates, so it is bounded like the other text fields rather than trusted to be short.
inline constexpr std::size_t ADMIN_MAX_TOKEN_ID_LENGTH = 64;

// What a wrong credential costs the caller. Two dimensions, because the two attacks differ:
// one caller working through a word list is bounded per source address (half a token per second,
// five in hand), while a spray that moves between sources is bounded only by the plane-wide
// bucket. There is no per-secret dimension on purpose: a bucket per presented secret would mint a
// fresh one for every new guess, so guessing more would buy more budget. Both are small on
// purpose: this sheds a caller working through a word list, it is not a quota for an operator who
// mistyped.
inline constexpr double ADMIN_AUTH_SOURCE_FAILURE_RATE_PER_SECOND = 0.5;
inline constexpr double ADMIN_AUTH_SOURCE_FAILURE_BURST = 5.0;
inline constexpr double ADMIN_AUTH_GLOBAL_FAILURE_RATE_PER_SECOND = 5.0;
inline constexpr double ADMIN_AUTH_GLOBAL_FAILURE_BURST = 20.0;
// Source buckets kept at once. Oldest goes first, so a sprayer cycling addresses still cannot make
// the map grow: the plane-wide bucket is what stops the spray, this is only the memory ceiling.
inline constexpr std::size_t ADMIN_AUTH_MAX_SOURCES = 1024;
// What a refused caller is told to wait. One second: the buckets refill in the same order, so a
// longer hint would keep an honest client away for no reason.
inline constexpr std::uint32_t ADMIN_AUTH_RETRY_AFTER_SECONDS = 1;

// The header a browser cannot set on a cross-site request without a preflight, which this plane
// never answers. It is required on a mutation that shows browser evidence -- an Origin -- and it is
// named after the plane so a reverse proxy in front can allow exactly it by name. The name is
// lower case because header lookup folds case: the constant is the wire spelling, not a
// suggestion about how a client writes it.
inline constexpr std::string_view ADMIN_CSRF_HEADER = "x-tinyrpc-admin";

// One bucket per aggregated address block. The map is bounded because its key is chosen
// by the peer, and the rate is generous because this sheds a peer that has stopped
// behaving rather than enforcing a per-call quota.
inline constexpr std::size_t PEER_LIMIT_MAX_KEYS = 4096;
inline constexpr double PEER_LIMIT_RATE_PER_SECOND = 200.0;
inline constexpr double PEER_LIMIT_BURST = 400.0;
inline constexpr std::size_t PEER_LIMIT_MAX_IN_FLIGHT_PER_CONNECTION = 64;

// The edge policy a server installs on its accept and read paths. The connection quota is per
// aggregated peer because the global cap answers a different question: that one bounds the
// process, this one bounds one caller. The table is bounded for the same reason the peer
// limiter's is -- its key is chosen by the peer.
inline constexpr std::size_t EDGE_MAX_KEYS = 4096;
inline constexpr std::size_t EDGE_MAX_CONNECTIONS_PER_PEER = 256;
// Long enough for a client on a slow link to look different from one that has started a
// request and walked away, short enough that the walked-away socket does not keep its quota
// for a minute.
inline constexpr std::uint32_t EDGE_READ_PROGRESS_GRACE_MS = 10000;

// One bucket per caller identity. The identity is whatever the auth link resolved, so the
// map is bounded for the same reason the peer map is: the key comes from the caller. The
// rate sits below the per peer rate on purpose -- a peer is a network, an identity is one
// tenant inside it.
inline constexpr std::size_t IDENTITY_LIMIT_MAX_KEYS = 4096;
inline constexpr double IDENTITY_LIMIT_RATE_PER_SECOND = 100.0;
inline constexpr double IDENTITY_LIMIT_BURST = 200.0;

// Calls one method may hold in flight at once when the per method quota is on. Deliberately
// generous: this sheds a method that climbs while its own callers wait, not one that is merely
// busy, and a default that refuses early is a default that refuses a deployment doing its job.
// A deployment that relies on the quota to keep one method from taking every worker sets its
// overrides so the sum stays below `worker_count`.
inline constexpr std::size_t METHOD_QUOTA_DEFAULT_LIMIT = 64;
// How long a refused caller is told to wait, in milliseconds. Advisory only: a native frame
// carries no reply metadata block, so the number reaches the caller through the debug line
// and the operator's own dashboards, not through the wire.
inline constexpr std::uint32_t METHOD_QUOTA_RETRY_HINT_MS = 100;

// ---------------------------------------------------------------------------
// Message serialization limits
// ---------------------------------------------------------------------------
inline constexpr std::uint32_t MESSAGE_MAX_FIELD_NUMBER = (1U << 29U) - 1U;
// Field numbers protobuf reserves for its own implementation. They are rejected in
// every syntax, like the numbers outside 1..MESSAGE_MAX_FIELD_NUMBER.
inline constexpr std::uint32_t MESSAGE_RESERVED_FIELD_NUMBER_FIRST = 19000;
inline constexpr std::uint32_t MESSAGE_RESERVED_FIELD_NUMBER_LAST = 19999;
inline constexpr std::size_t MESSAGE_MAX_NESTING_DEPTH = 16;
inline constexpr std::size_t MESSAGE_MAX_REPEATED_ELEMENTS = 65536;
inline constexpr std::size_t MESSAGE_MAX_MAP_ENTRIES = 65536;
inline constexpr std::size_t MESSAGE_MAX_STRING_BYTES = 1U << 20;
// Field slots a DynamicMessage keeps inside itself, so a message that declares at most this
// many fields is built without touching the heap. A wider message allocates one block for the
// slots past this point and keeps the first ones inline.
inline constexpr std::size_t MESSAGE_INLINE_FIELDS = 8;

// ---------------------------------------------------------------------------
// IDL parsing limits
// ---------------------------------------------------------------------------
inline constexpr std::size_t IDL_MAX_SOURCE_SIZE = 1U << 20;
inline constexpr std::size_t IDL_MAX_IDENTIFIER_LENGTH = 128;
inline constexpr std::size_t IDL_MAX_MESSAGE_COUNT = 256;
inline constexpr std::size_t IDL_MAX_FIELD_COUNT_PER_MESSAGE = 256;
inline constexpr std::size_t IDL_MAX_ENUM_COUNT = 128;
inline constexpr std::size_t IDL_MAX_ENUM_VALUE_COUNT = 256;
inline constexpr std::size_t IDL_MAX_SERVICE_COUNT = 64;
inline constexpr std::size_t IDL_MAX_METHOD_COUNT_PER_SERVICE = 128;
inline constexpr std::size_t IDL_MAX_ONEOF_COUNT_PER_MESSAGE = 16;
inline constexpr std::size_t IDL_MAX_ONEOF_MEMBER_COUNT = 64;
// `reserved` spans and names one message may declare. A list longer than this is a schema
// that has outlived its numbering, not a limit anyone reaches on purpose.
inline constexpr std::size_t IDL_MAX_RESERVED_RANGE_COUNT = 64;
inline constexpr std::size_t IDL_MAX_RESERVED_NAME_COUNT = 64;
// Import graph limits: documents pulled in by one root, and how deep the chain may nest.
// Both are counted per parse, so a diamond import costs one document, not one per path.
inline constexpr std::size_t IDL_MAX_IMPORT_COUNT = 32;
inline constexpr std::size_t IDL_MAX_IMPORT_DEPTH = 8;
inline constexpr std::size_t IDL_MAX_IMPORT_PATH_LENGTH = 256;

}  // namespace tinyrpc

#endif  // TINYRPC_CONSTANTS_HPP
