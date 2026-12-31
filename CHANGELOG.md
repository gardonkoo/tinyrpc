# Changelog

All notable changes to tinyrpc are recorded here, one section per release, newest
first.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). The
version rules — what a major, minor and patch release may change, and what counts as
the public interface — are in [docs/release_policy.md](docs/release_policy.md). The
numbers themselves are written down once, in
[include/tinyrpc/version.hpp](include/tinyrpc/version.hpp).

## [Unreleased]

### Added
- An HTTP/2 request head larger than the peer's frame size is written as HEADERS plus CONTINUATION
  frames instead of being refused with `LIMIT_EXCEEDED` (#207). A caller with a handful of large
  metadata values -- an `authorization` token, baggage, a trace state -- reached
  `SETTINGS_MAX_FRAME_SIZE`, and the call failed locally before anything was written, so a service
  that accepted those calls from every other gRPC client rejected them from this one. The block is
  now carried in as many frames as the peer's frame size needs, END_HEADERS only on the last
  fragment and END_STREAM on the first, all of it written as one uninterrupted sequence because
  nothing may be written between a header block's frames. Trailers take the same path. The client's
  own ceiling stays: a block beyond four times the header list budget it accepts is still
  `LIMIT_EXCEEDED`, so a caller cannot make one open write megabytes of frames.
- `AsyncDial` connects without a waiting thread (#195). It tries the addresses it is given in
  order on the loop's thread and answers through one callback with either the socket or why the
  last address refused; `IoDriver` grew the two-step `connect()` / `connect_settled()` seam it
  is built on, implemented by the readiness drivers (a non-blocking `connect()` then `SO_ERROR`)
  and by the completion driver (one `ConnectEx`, settled by its completion).
- `tls::resolve_tls` accepts the address sets a client already resolved (#195). The association
  check -- a configuration built for one peer name may dial another host only when the two resolve
  to a common address -- used to resolve both names inside `resolve_tls`, a blocking call the loop
  thread never makes. The two answers now travel in a `tls::Association`, the rule itself stays in
  one place (`shares_address`), and `association_name()` names the peer a dial has to resolve
  besides the host it dials. The existing `resolve_tls(Assembly, Custom, Endpoint)` forwards with
  no answer supplied, so synchronous callers are unchanged.
- TLS session resumption, both halves, on both backends, so `tls::Capabilities::session_reuse`
  describes something this framework does rather than something the library under it could do
  (#191). A client keeps the session a server issued -- keyed by the address and port reached, the
  SNI name and the ALPN offered, in a store bounded to `RPC_TLS_SESSION_CACHE_MAX_ENTRIES`
  entries and `RPC_TLS_SESSION_MAX_AGE_SECONDS` of age -- and offers it on the next dial to that
  peer; the server resumes instead of repeating the handshake. `[tls] ticket_key` moves the ticket
  material from the engine's per-process key to a file holding one 80-byte key written as one line
  of 160 hex characters (16-byte name, 32-byte AES key, 32-byte HMAC key), so a ticket outlives
  the process that issued it and survives a deploy. The same file format is read by OpenSSL and
  mbedTLS, so switching `provider` does not change what starts; rotating it means writing a new
  key, after which tickets wrapped in the old one fall back to a full handshake once. mbedTLS
  resumes over TLS 1.2 (its bundled configuration has TLS 1.3 off) and reports a resumption from
  its ticket-parse and session-cache callbacks. `tls::SessionStore::Counters` reports resumed
  versus full handshakes, plus hits, misses, stores, expiries and evictions, and
  `SessionStore::publish_to()` puts them on the metrics plane as
  `tinyrpc_tls_session_handshakes_total{result}`, `tinyrpc_tls_session_cache_events_total{event}`
  and `tinyrpc_tls_session_cache_entries` -- the store does not reach into the registry on its
  own, so a scrape-time call from the metrics refresher is what publishes them. What a resumed
  handshake keeps and what material a deployment must configure are stated in `docs/security.md`
  §2.5.

### Changed
- The client channel is driven by its own event loop instead of waiting inside the call (#195).
  `RpcChannel` used to resolve, connect, shake the handshake and write on whichever thread called
  it, so a call to an unreachable peer held that thread for the whole connect timeout and one
  thread could not serve two backends at once. Every connection of a channel now lives on a loop
  the channel starts with its first frame (`net/internal/client_endpoint.hpp`: one thread per
  channel, started lazily, joined with the channel), and the caller only builds the frame, registers its
  slot and waits for the answer: `call_async` returns without a socket in hand, the dial is
  `AsyncDial` on that loop, names are resolved off it, the handshake and the answer to the PING
  are driven by it, and arriving frames are dispatched to their slots from there. A frame handed
  over before the connection is up is staged and written once the negotiation finished, so a first
  call pays for the connection once; `close()` is a task on the loop rather than a teardown on the
  caller. Two consequences are worth naming. `AttemptReport::frame_written` now means the whole
  frame was handed to the connection -- queued for the socket, not necessarily out of it -- and is
  reported exactly when the attempt ends. A future destroyed before its frame left the wire sends
  nothing, because there is no request for the peer to cancel; one destroyed after the frame went
  out still sends the cancel. A channel that installed a compressor still waits for the handshake
  before it builds a frame, because a compressed frame's flag depends on the answer; a plain
  channel, which is the default, never waits.
- `Http2Client` runs on the same endpoint as `HttpClient` (#195). Its name resolution, dial,
  handshake, reads and writes belong to the loop the client starts with its first call, and every
  call posts one task and waits on its own budget instead of reading the socket on the caller's
  thread. Two consequences are worth naming. `StreamHandle::send()` and `finish()` return once the
  bytes are scheduled rather than once they are on the wire, and what the peer's windows will not
  take waits inside the stream for the grant that resumes it. A verb that finds the connection gone
  answers with the reason it ended rather than a flat `CONNECTION_CLOSED`, so a protocol error the
  peer's own frames produced is still reported as `HTTP2_PROTOCOL_ERROR`. An answer that arrives
  before its own body has finished is no longer lost: a finished stream's record leaves the table
  when its caller collects it, not when the last frame lands.
- An answer that arrived whole just before the peer closed is delivered instead of ending the call
  as a broken connection (#195). The loop sees the end of a socket in the same readable turn as
  the bytes that preceded it, so what was already read is parsed and handed to its owner before
  the connection is declared over.
- `RpcChannel` drives the endpoint its two HTTP siblings already drive, instead of a second copy of
  the same loop (#195). The lazily started loop, the one connection per attempt, the retirement of
  a connection that ends inside its own callback and the attempt numbering were written twice --
  once in the channel and once in the endpoint -- after the HTTP clients moved onto the endpoint.
  The channel is now an `EndpointOwner`: it keeps the slot table and the four-state protocol stage,
  and hands everything below them to the endpoint. Two doors on the endpoint say what each client
  knows about its bytes: an HTTP client hands whole requests over through `send()` and lets the
  endpoint slice them, while the channel writes one frame at a time through `write()` and acts on
  the backlog's refusal. No behaviour changes with it: `close()` still answers only after the
  connection was given back, a frame still waits for the PING to be answered before it travels, and
  a channel that never dialled still answers a cancel without starting a thread.
- A TLS handshake that failed stays failed instead of being retried (#195). `TlsTransport` reported
  a failed handshake as "nothing to do yet" (`WOULD_BLOCK`), so a caller looping on readiness kept
  re-entering the handshake until its deadline; the failure is now terminal: `read()` and `write()`
  answer -1 with `EPIPE` and `last_status()` is `FAILED`, which is what lets a connection driven
  from the event loop close as soon as the handshake is refused.
- `TimerWheel` is handed its time origin instead of assuming zero (#190). It computed
  `deadline = now_ms_ + delay` with `now_ms_` still 0 until the first `advance()`, so every
  timer armed before that tick was already overdue when the tick landed and fired immediately,
  whatever delay it asked for; both of this library's wheels hid that by subtracting their own
  base from a monotonic clock, and because each re-captured that base on `start()`, a restarted
  `ConnectionManager` left its own wheel's clock in the future -- its idle sweep, idle deadlines
  and handshake deadlines did not fire again until the second run had lasted as long as the
  first. `start(now_ms)` now gives the origin once, `schedule()` before it returns 0 instead of
  arming something with nothing to be relative to, and an `advance()` before it is the origin.
  The managers pass steady-clock milliseconds directly and keep no base of their own.
- `ThreadPool::stop()` no longer waits for the thread it was called on (#190). Called from
  inside one of the pool's own tasks it waited for `workers_ == 0`, and the caller is one of
  those workers: the call could only return after the task it was inside returned, so it never
  returned, and a pool destroyed from a task deadlocked the same way. The pool now recognises
  its own worker (a thread-local identity that `worker_loop` sets and restores) and, from
  there, closes admission and returns instead of waiting. `stop()` on any other thread keeps
  its contract unchanged, including draining every accepted task before it returns.
- The client advertises the codings it can decode instead of asking the caller for a table (#190).
  `ClientOptions::accept_encodings` is what a peer is allowed to answer compressed in, and the reply
  path only decodes a name that is in it -- so the advertised list and the set of decoders are one
  fact, and a caller had to spell both out by hand for every algorithm the build carried.
  `http2/grpc_encoding.hpp` builds that table from `compress::providers()`: one entry per compressor
  this build has, named as the wire names it, paired with the decoder for it, each built at the low
  end of its own scale because nothing here compresses with it. `identity` is deliberately absent --
  an uncompressed reply carries a zero flag byte and is read without a decoder. The default is
  unchanged: a client that advertises nothing still sends no `grpc-accept-encoding` and a peer still
  may not compress to it, because turning that on for every existing deployment is a wire change and
  not a gap being closed.
- The HTTP/2 client drives a call as the four verbs gRPC names, and says which thread drives it
  (#190). `http2::Client` already carried several streams, but a caller could only use them one
  message at a time and only through `unary`: `StreamHandle` sent, ended and cancelled a stream and
  had no way to read one, so the streamed surface was write-only and every read went through the
  one-shot call. A handle now reads its own answer (`StreamHandle::recv`); `unary` is those four
  verbs in one line -- open, write, end, read -- and `rpc::GrpcClient` grew the same shape, with
  `start` handing back a `GrpcStream` that `send`s, `finish`es, `recv`s and `cancel`s, and
  `call_path` driving it. Two consequences are worth naming. The deadline is now always written as
  `grpc-timeout` and spent locally as the same number: a caller-managed stream used to omit the
  header and keep its deadline to itself, which left the peer working towards a moment this client
  had already stopped waiting at. And an answer carrying more than one message is `NOT_SUPPORTED`
  rather than silently truncated to its first. The connection is still one thread's -- nothing here
  adds a lock -- and `docs/grpc_interop.md` now says so where a caller will read it.
- The gRPC message prefix's flag is judged as the two-valued field it is (#190). Both halves read
  any non-zero byte as "compressed" -- the client at the reply (`http2/client.hpp`) and the shared
  `parse_grpc_prefix` the server reads requests with -- so a peer that wrote 2 got its bytes sent
  to a decoder under an encoding it never named, and the caller had no way to notice. The flag is
  now 0 or 1 in `parse_grpc_prefix` itself, which is where both directions judge it, and 2 through
  255 is `GRPC_INVALID_MESSAGE`: `INVALID_ARGUMENT` on a request, a refused call on a reply. What
  is not changed is the copy a compressed reply still pays on its way into
  `CallResult::message`: `Compressor::decompress` fills a `Buffer` and the reply is a
  `std::string`, so removing it means changing one of those two contracts, and a single bounded
  copy per compressed reply is not worth that.
- A connection budget refusal names the node that hit it (#190). The ceiling is one
  `ConnectionBudget` shared by every pool of every client in the process, so `refused_count()`
  says that a refusal happened and nothing about which backend was asking for the channel: an
  operator holding a `RESOURCE_EXHAUSTED` could not tell a node being squeezed by its neighbours
  from one that spent the whole budget itself. Each pool now counts the refusals the budget made
  on its behalf, `RpcClient::publish_metrics()` publishes them per node as
  `tinyrpc_rpc_client_connection_budget_refused_total{node="..."}`, and the log line that reports
  the ceiling also reports the host and port it refused. The ceiling itself, and the cross-node
  coupling it implies, are unchanged and are now stated in `docs/rpc_usage.md`: a per-node cap
  bounds one backend, the budget bounds the process, and a burst at one node can spend what
  another would have used.
- Abandoning a future upgrades the channel's state instead of testing a flag beside it (#190).
  `AsyncLifetime` read a shared `alive` flag and then called `settle_abandoned` through a raw
  `RpcChannelCore*`. A true read proved the object had existed at that instant, not that it still
  did, so a teardown on another thread between the load and the call turned the abandon path --
  the one the flag was added to make safe -- into a use-after-free. The lifetime now holds a
  `weak_ptr` to the core and acts only on the `shared_ptr` it upgraded to, which is also what the
  collector does. The flag and the store in the destructor are gone: that path was their only
  reader. A future abandoned after its channel is gone runs the call's completion hooks from the
  slot it owns, which is the one thing left to do when there is nobody to be told.
- An asynchronous call outlives its channel without reading through it (#190). The
  future returned by `RpcChannel::call_async` was a deferred lambda over a raw `this`,
  so a channel destroyed before somebody collected its answer left that collector
  calling `await_result` on freed memory -- a use-after-free on the ordinary path, with
  no error code and no assertion anywhere between the two. The channel's state is now
  shared and the future holds it weakly: collecting after the channel is gone answers
  `CONNECTION_CLOSED` (the teardown already failed the call) and still runs the
  completion hooks an admission link registered, exactly once. The connection still
  dies with the channel -- what outlives it is the state a late collector reads, not
  the socket -- and the synchronous path is unchanged.
- A shared channel lends a reserved slot instead of promising one (#190). `SharedChannelPool`
  chose the channel with the fewest submitted calls and let the channel refuse the overflow
  afterwards, so every caller in a burst read the same idle channel and was handed it: the count
  that decided was a reading of the past, taken under one lock, consumed inside another, and the
  caller that lost the race found out only after the pool had already said yes. `acquire()` now
  returns a move-only `Loan` that reserves a slot under the pool's lock, keeps the slot while the
  call is out, gives it back on destruction or `reset()`, and the pool refuses with
  `RESOURCE_EXHAUSTED` at `CLIENT_MAX_INFLIGHT_PER_CONNECTION` per channel rather than
  overcommitting. `busy_count()` counts loans, which is what a caller can still be told about a
  channel.
- A channel with a call on it is not the pool's to drop (#190). Retirement read
  `inflight_count()` -- the count of calls already submitted -- and an entry lent a moment ago
  has none of those yet, so a sweep could drop a channel that was still dialling for somebody:
  the borrower kept the socket, the budget unit went back to the process with the socket still
  open, and another node could spend it. An entry carrying a loan is now left alone and its stamp
  refreshed; drops, and the `ConnectionBudget` release they carry, happen only on entries no call
  holds. `peer_closed()` is only asked about a channel this loan found with nobody else on it,
  and a dead one is marked rather than dropped, so the entry leaves on the next sweep with the
  budget returned exactly once.
- A call's trace ids ride with the request instead of on the channel (#190). A shared channel
  serves several calls at once, so the ids written per call were whichever caller wrote
  last: two overlapping calls could put one caller's trace on another caller's frame.
  `RpcClient` now carries the pair in the metadata block it already builds, and
  `RpcChannel::set_trace_context` keeps its meaning as the default of a channel one caller
  owns.
- A client does not lend a socket it cannot prove alive (#190). A parked socket whose peer
  closed accepts a write and then fails the call that borrowed it, and the caller pays a full
  wait to learn what one peek would have said: nothing on this side closes such a socket, and
  `connected()` only reports what this side did to it. Both pooled forms now prove a parked
  socket before handing it out -- readiness with no timeout, then `MSG_PEEK` of one byte, where
  an empty answer is the peer's end of file -- outside the pool lock, dropping the channel and
  taking another (or dialling, after the second dead one in a row) rather than lending it.
  `RpcChannel::peer_closed()` is that proof, public because a caller with its own parking has
  the same question. The default `idle_timeout_ms` drops from 30 s to 5 s
  (`CLIENT_CONNECTION_IDLE_TIMEOUT_MS`), which is below both idle deadlines the framework's own
  servers apply, so a parked socket is still open when it is lent and the peek stays off the
  common path.
- A spent budget is its own wire status (#190). `codec::RpcStatus` grows
  `RESOURCE_EXHAUSTED = 11`, and `to_rpc_status` stops folding `ErrorCode::RESOURCE_EXHAUSTED`
  into `OVERLOADED`: every count-based refusal -- a shed peer or identity, a spent method quota,
  a connection past its request share, a frame over its in-flight byte budget, a stream past
  `RPC_STREAM_MAX_PER_CONNECTION` or past its buffered-message backlog, a full worker queue --
  now says `RESOURCE_EXHAUSTED`, while `OVERLOADED` is left to mean the process is busy or
  draining. A caller can finally tell "try again with less" from "try another peer" off the
  status instead of off the server's log. Both statuses stay retryable, so
  `make_retry_interceptor` behaves as it did; the per-status metric gains a
  `status="resource_exhausted"` series and the metric slot table is sized off the last
  enumerator so the next status cannot be counted nowhere. The gRPC mapping needed no change --
  `ErrorCode::RESOURCE_EXHAUSTED` already answered `ResourceExhausted` there, which is what made
  the native protocol the outlier.
- The bounded tables that pick a victim by least recent use pick it in constant time (#190).
  `PeerRateLimiter`, `IdentityRateLimiter` and `EdgePolicy` each kept a `std::map` and walked it
  under their own lock for every key past the ceiling, so a peer that rotated keys made that walk
  -- not the insertion -- the cost of filling the table. They now keep the recency order in a list
  a lookup already points into (`util::internal::LruKeyTable`): a key that is used again moves to
  the front, and the coldest entry is the tail. A peer that still holds an open socket is pinned
  out of reach, so the edge policy's table can sit above `max_keys` while every peer in it is
  connected -- which is what it already did, now without the walk.
- A JSON string is text in both directions (#190). The configuration parser rejects a string
  whose bytes are not valid UTF-8 and one that holds a NUL, escaped or literal: a truncated
  sequence reaches consumers that index it or hand it to a syscall, and a NUL truncates the value
  for anything that treats a string as a C string. Both answer `CONFIG_PARSE_ERROR`.
- A log file keeps a numbered history instead of one generation it always overwrote (#190).
  `log::RotatingFileSink` rotates on a batch boundary -- so a line is never cut in half and a
  batch larger than `max_bytes` still lands whole -- moves the live file to `.1` and shifts
  `.1`..`.max_files-1` through the primitive the audit trail uses, drops what an operator who
  lowers `max_files` left above the count, and counts a write it could not land in
  `AsyncLogger::dropped_count()` instead of retrying it. `LogFilePolicy` carries `max_bytes`
  (`LOG_MAX_FILE_SIZE`), `max_files` (`LOG_MAX_FILES`), `max_age` (zero, off) and `compressor`
  (null, off); `AsyncLogger::set_file` takes one and keeps its old signature through the
  default. Age is the file's own last write, swept by the write loop on the wakes it already
  takes to flush, so a quiet service's history moves without a timer of its own. A codec
  compresses each generation as it rotates and names the file after the suffix the codec
  reports -- `codec::Compressor::suffix()` is new for that -- leaving the live file plain and
  appendable and counting a compression that fails.
- `HttpClient` hands its socket to a loop instead of working it itself (#195). The dial, the
  name resolution before it, the write and every read used to happen on whichever thread called
  `request()`: an unreachable peer held that thread for the whole connect timeout, a slow body
  held it for the whole read timeout, and a client used from a reactor blocked the reactor. The
  connection now lives on a loop the client starts with its first request
  (`net/internal/client_endpoint.hpp`), the request is handed over as bytes rather than written
  by the caller, and the response is parsed by a state machine that is fed instead of waiting
  (`http/internal/response_reader.hpp`) -- one `advance()` that answers "more bytes" or "the
  whole answer", so the same parser can be tested against any slicing of the same wire bytes
  without a socket. `request()` still returns the answer synchronously; what changed is where
  the waiting happens and who touches the descriptor. Framing, keep-alive decisions, redirect
  following, decoding and the error codes a caller sees are unchanged, and a connect that a
  closed port refused still reports `HTTP_CONNECTION_REFUSED` rather than a flat socket error.
  `HttpResponseMessage` moved from `http_client.hpp` to `http_message.hpp` so the reader and the
  client can share it without one including the other. `connect_timeout_ms` now bounds the whole
  attempt including name resolution, as `--connect-timeout` does elsewhere: previously the
  resolve ran before the timer started, so a slow resolver outlived the budget the caller set.

### Fixed
- An HTTP/2 client that reconnects no longer enforces the HPACK table budget the previous peer
  chose (#204). `Client::close()` cleared every other piece of per-connection state but left the
  decoder, so a `dynamic table size update` inside one connection's header block permanently
  lowered the ceiling `HTTP2_COMPRESSION_ERROR` is measured against -- and the next peer, whose
  header block announced the table size its own connection allows, was killed for it. The decoder
  now has `reset()`: `close()` restores the budget the constructor was given and drops the
  dynamic table, because no peer will reference an entry the closed connection put there. The
  sender needed no counterpart, since `HpackEncoder` only emits static-table indices and
  literals without indexing.
- A reply whose write fails now ends the connection it failed on (#205). `Connection` returned
  `SOCKET_IO_ERROR` from a failed scatter write without marking the connection closed, while the
  backlog path closed on the same failure, and three call sites in the request server threw the
  result away (`(void)manager->send_response(...)`). A reply that never reached the socket
  therefore left a peer listed, readable and apparently healthy, with the request's in-flight slot
  already given back -- the client waited out its own deadline and the server kept accepting work
  on a connection whose write path had broken once. Every writer now reports through one
  `fail_write()` that closes the connection, `ConnectionManager::send_response()` erases it on the
  spot so the close hook runs while per-connection state can still hear it, and the posted frames
  in `rpc_server_impl.hpp` report their failure instead of discarding it.
- A descriptor that leaves the reactor while a batch of events is in flight is no longer
  dispatched (#195). `EpollReactor::dispatch()` walked the array a single `epoll_wait()` returned
  and never asked whether the handler a tag named was still registered, but a wakeup in the middle
  of that array runs the tasks the loop was given, and a task is where a released connection is
  destroyed. The rest of the batch then called `handle_read()` on an object that was already gone:
  the loop test suite hit it as a `SIGSEGV` two runs in twenty. Every registration, descriptors
  and timers alike, is now recorded in one set the dispatcher checks before it calls anything, and
  `remove()` forgets the descriptor whether or not `EPOLL_CTL_DEL` still knew it, because an fd
  this reactor no longer watches must not keep a tag that a later reuse would dispatch to the
  wrong object. The kqueue, poll and WinSock poll backends already tested their registry this way.
- A log history that cannot be kept now says so instead of failing silently (#176). The sink
  counted a generation it could not compress and nothing else: `shift_numbered_history` and
  `prune_aged` threw every `rename` and `remove` failure away, the plain file a successful
  compression leaves behind when its removal fails was not counted at all, `rotations()` counted
  a rotation whose roll had not landed, and a read-only volume, a foreign owner or a full disk
  therefore turned the history into one growing file with nothing said about it -- while every
  later batch paid the whole failed shift again. Those steps now land in
  `RotatingFileSink::history_failures()`, a rotation that did not land is retried by the age
  sweep instead of by every batch, and `AsyncLogger` writes one bounded `WARN` line when the
  number moves. The thread promise in `LogFilePolicy` is corrected with it: the codec runs on the
  writer thread while the logger runs, and on the caller -- possibly a reactor -- while it does
  not.
- A reply is a JSON document whatever the value inside it (#190). The admin server kept its own
  escaper that handled `"`, `\\`, `\n`, `\r` and `\t` and passed every other control byte
  through, so an echoed key or a read-back value holding `0x08` or `0x1f` produced a body no
  parser accepts. It now delegates to `util::internal::json_text::append_escaped`, which escapes
  every byte below `0x20` and writes U+FFFD for a byte that is not part of a valid UTF-8
  sequence; valid sequences are copied whole.
- A TLS capability no longer overstates what this layer does (#190). Both providers report
  `session_reuse = false`: OpenSSL could resume a session, but nothing here caches one or asks
  for it, and a capability is a promise the seam can keep -- #191 is the work that makes it
  true for one backend instead of two answers that disagree.
- A handshake that outlives its deadline closes the connection instead of waiting for the idle
  sweep (#190). The deadline was a constant written into the record layer's configuration and
  never read again, so a peer that sent a byte of handshake every minute was never idle and
  never productive: it held a connection, a descriptor and whatever the record layer had
  allocated for as long as it liked. `ConnectionManager` now arms the deadline when it accepts
  a connection whose transport is not handing plaintext over yet, closes that connection when
  it elapses if it still is not, and counts the close in `handshake_timeout_closed_count()`.
  `ConnectionManager::Options::handshake_timeout_ms` carries the value
  (`CONNECTION_HANDSHAKE_TIMEOUT_MS`, 10 s, `0` disables), and it is armed once, so nothing the
  peer sends moves it. Removed: `RPC_TLS_HANDSHAKE_TIMEOUT_MS`,
  `tls::Options::handshake_timeout_ms`, and the provider ABI slot it was copied into -- neither
  backend read it. The provider ABI is version 3, and a provider built against version 1 or 2
  is refused rather than read through a struct whose fields moved.

### Added
- A retry path that can be counted (#190). `RpcClient::publish_metrics()` adds
  `tinyrpc_rpc_client_attempts_total` -- every attempt the facade started, the first try included --
  and `tinyrpc_rpc_client_retry_budget_exhausted_total`, the repeats a drained
  `RetryBudget` refused. The second is what the answer cannot show: a call the budget stopped
  looks exactly like one that never retried. Both go out as deltas, so a scrape that repeats adds
  nothing.
- A reply can say how long to wait (#190). A request that is refused because the peer is out of
  capacity -- a spent method quota is the shipped one -- is the one failure whose handler knows
  when the capacity comes back, and until now that number only reached the server's own DEBUG
  line. The metadata block grows tag 7, `RETRY_HINT_MS`: four bytes on the reply, nothing on a
  request, and no entry at all when there is nothing to say. `RpcClient` reads it back through
  `AttemptReport::server_hint_ms` and holds its backoff to it as a floor, so a repeat waits for
  the capacity it was told about instead of at whatever pace the caller configured. An
  asynchronous call learns the number when the future is collected, which is why the report it was
  handed has to outlive that collection.
- `call_async` repeats on the same terms as `call` (#190). A repeat cannot start before the attempt
  it repeats failed, so the attempts are made by whoever collects the future rather than by
  `call_async` itself, which would then block. The collector uses the same decision, the same
  budget and the same pause as the synchronous loop, and one span per attempt keeps a repeated
  asynchronous call readable. Because a repeat re-reads the request, a facade that may repeat keeps
  its own copy of the request bytes for the life of the future; `max_attempts = 1` copies nothing
  and leaves the caller's buffer free as soon as `call_async` returns, as before.
- The facade repeats an attempt that failed (#190). `RpcClientOptions::retry` takes the same
  `RetryPolicy` the channel-level retry link does -- three attempts by default, `max_attempts = 1`
  to turn it off -- and the loop sits around the whole governance path, so a repeat re-runs the
  bucket, the node choice, the lease and the breaker and lands on the next node instead of the one
  that just failed. What may be repeated depends on whether the frame went out: an attempt that
  wrote nothing is repeated on any failure that blames a backend (a dial that failed, a node with
  no local capacity), while one whose frame reached the peer is repeated only when the call
  declared itself repeatable -- with an idempotency key or `repeatable` -- or failed with a
  retryable status. `RpcChannel::call` now reports which of the two happened in an
  `AttemptReport`, and the caller's timeout bounds the call rather than each attempt, so three
  tries cannot make one call three times as long as asked. One span per attempt under one trace
  makes a retried call read as several hops of one request. `RpcClientOptions::retry_budget`
  optionally makes each repeat pay a shared `RetryBudget`, and a repeat the facade refuses before
  it starts no longer replaces the error the last attempt that reached a node reported.
- A facade call can declare what a repeat of it would mean (#190). `rpc::CallOptions` carries an
  `idempotency_key` -- exactly `codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE` bytes, refused with
  `INVALID_ARGUMENT` at any other width instead of truncated, so two different calls cannot be
  deduped into one -- and a `repeatable` flag for a call whose side effect a repeat cannot
  duplicate. `RpcClient::call` and `call_async` take it as an overload; the key reaches the frame
  metadata the server's `make_idempotency_interceptor` already reads, which until now only a
  hand-assembled channel could fill in. `RpcChannel::call` and `call_async` take the same
  declaration as a `codec::FrameMetadata` carry, whose deadline and trace pair the channel keeps
  for itself.
- The native listener answers to the same edge policy as the HTTP ones (#190).
  `RpcServer::Options::edge_policy` hands the policy to the connection manager, which asks it
  about each accepted socket before a transport is built: a peer over its connection share is
  refused there and reads EOF, and the charge that socket took is held by the connection and
  given back when it ends. A request over the connection's rate is answered `OVERLOADED` -- the
  status a full in-flight window already sends, and what `to_rpc_status` maps the local
  `RESOURCE_EXHAUSTED` to -- and the connection stays up, and a connection that falls behind its
  read budget is closed mid-frame without the frame it was sending being handed on.
  `rpc::EdgeAdmission` is the adapter that lets a connection ask in bytes what the policy answers
  about the connection it admitted. Off by default, and a `connections.admission_factory`
  installed by hand next to a policy is refused with `ALREADY_EXISTS` rather than silently
  disagreeing with it.
- The W3C pair is on every hop that crosses this implementation's boundary (#190): a gRPC
  caller's `traceparent` is read out of the HTTP/2 header block by the bridge and becomes the
  ids of the call it makes, an HTTP/1 request written by `HttpClient` carries the context the
  calling thread is inside, and `GrpcCallOptions::trace_parent` names one explicitly. The pair
  is consumed rather than passed on as a peer header, so a handler continues the trace by
  scoping the context it was given, and the exported span names the caller's span as its
  parent — `parentSpanId` in the OTLP encoding — which is the link a collector draws the tree
  from.
- A hop can join a trace it did not start, in the form other implementations read (#190):
  `trace::parse_traceparent` / `format_traceparent` speak W3C Trace Context,
  `inject_traceparent` / `extract_traceparent` put the pair on and off a header list (a
  `std::pair` list for HTTP/1, an `http2::HeaderField` block for HTTP/2), and
  `TraceParent::tracestate` rides along verbatim. Every refusal in the specification -- a
  version of `ff`, a width that is not 55, an id of all zeros, uppercase hex, a separator
  out of place, a version 0 value with anything after its flags -- is a `nullopt` rather
  than an error, so a malformed tracing header costs the trace and not the call. A
  `trace::ScopedTraceParent` makes a received context ambient for the thread that serves
  it, which is what lets an outbound hop carry it without being handed anything.
- Every frame carries a CRC-32 of itself in its header (#190): `checksum` (`u32`, LE) sits
  at offset 20, which makes the header 24 bytes instead of 20 and turns a flipped bit
  anywhere in the frame — `request_id`, `status`, routing or payload — into
  `FRAME_CHECKSUM_MISMATCH` instead of a request the peer never sent. A receiver verifies
  the value before it parses the body, counts a mismatch as
  `tinyrpc_rpc_frame_checksum_mismatch_total` and closes the connection with one log line.
  A header split across two reads is `TRUNCATED` and waits. `codec::seal_frame` fills the
  field in for a frame assembled by hand; `encode_frame` writes it as it goes. Cost on a
  302-byte frame is about `+150 ns` on encode and on decode, documented in
  `docs/codec_spec.md` §1.8.
- A method can be bounded by how many calls it holds in flight at once (#178):
  `ConcurrencyLimiter` takes a bound per method plus a default for everything the
  table does not name, keyed by `Package.Service/Method`, and
  `RpcServer::Options::use_method_quota` wires it under the
  `governance.method_quota` slot with `method_quota_limiter()` to read or move the
  bounds while the server runs. A refusal is `RESOURCE_EXHAUSTED` on the server and
  `OVERLOADED` on the wire, one DEBUG line per shed call, and
  `tinyrpc_rpc_method_quota_shed_total{method=…}` names the method that was turned
  away. The bound is a share of the shared worker pool, not a reservation: a method
  stays answerable while the overrides sum below `worker_count`, which
  `docs/configuration.md` states and `docs/security.md` §6 records as the gap.
- A generated stub can answer without copying the request's strings (#186): a `string` or `bytes`
  field annotated `[borrowed = true]` decodes into a `std::string_view` of the payload the frame
  arrived in, so a handler reads those bytes where they lie instead of owning a copy of them. The
  option is refused where it cannot mean anything — on a repeated field, on any type but `string`
  or `bytes`, and beside `[default = ...]` — and a field that is written to materializes a copy
  first, so code that mutates what it received sees no difference. The view lives as long as the
  request payload, which for a generated service is the length of the call; `docs/rpc_usage.md`
  says what that rules out and what it saves: on the same 64-byte echo a reply drops from eight
  allocations to four, counted by `bm_idl_reply_allocations_owned` and `_borrowed`.
- A local call can answer into a buffer the caller keeps (#175): `RpcServer::invoke_unary_into`
  writes the reply into a `Buffer&` instead of returning one, which is the shape
  `register_in_place_service` already gave a connection. A steady stream of replies then allocates
  nothing once the first one has grown the buffer, which is what a gateway looping over calls
  wants. The benchmark counts it instead of assuming it — a 64-byte echo costs two allocations per
  reply returned by value and none written in place — and `bench/baseline.json` keeps both cases so
  a regression shows up as a number rather than as a review argument. `docs/rpc_usage.md` says
  which shape to choose and what each one forbids.
- HTTP bodies can carry a content coding (#174), which until now nothing produced or negotiated:
  `HttpResponse::compressible` is a handler's statement that its bytes are worth compressing,
  `HttpServer::Options::content_coding` is the one coding a listener produces (name, injected
  compressor, size floor), and a response whose handler opted in goes out with `Content-Encoding`
  and a `Vary: Accept-Encoding` appended to whatever the handler already wrote. The decision is
  made once, before the head is serialized, so `Content-Length` and `Content-Encoding` describe the
  same bytes; identity is what a caller that asked for nothing gets, and a caller that refused
  identity while naming nothing this endpoint produces gets `406 Not Acceptable`. On the client
  side `HttpClientOptions::content_coding` holds the decoders, so the advertisement is derived from
  what the client can read rather than configured beside it: a reply under a coding it never
  advertised fails with the new `HTTP_UNSUPPORTED_CONTENT_CODING` instead of being handed back
  labelled plain, a reply it has a decoder for that refuses the bytes stays `MALFORMED_FRAME`, and
  the decoded body is bounded by `max_decoded_body_size`. The gRPC interop harness now proves the
  other plane's compression end to end: the fixture configures `grpc_compression`, the facade client
  sends gzip-encoded requests that grpc-go decodes, and the `grpcurl` leg counts what its answer
  costs on the wire -- `grpc-encoding` is a header every client consumes, so the bytes downstream
  are what separate a compressed answer from a plain one.
- The interoperability harness runs the other direction (#172): `tools/grpc_interop/goserver` is a
  grpc-go endpoint, `tools/grpc_interop/facade_client` drives it through `rpc::GrpcClient`, and the
  script grew a `9b` leg that starts one and runs the other. Until now every leg had this tree
  answering, so a mistake in what the library writes was read back by its own decoder; three
  checks now cross the other way -- a round trip, a status that is not OK, and 300 KB past the
  default flow-control window.
- The client side has a facade (#172): `rpc/grpc_client.hpp` takes `/package.Service/Method` as two
  names, borrows an `http2::Client` instead of owning a connection, and carries the caller's
  `PeerMetadata` and `auth_token` (`authorization: Bearer <token>`) through the same filter the
  server applies to a peer's headers, so a second `grpc-timeout` cannot be smuggled past the
  deadline the call was given. A refusal stays an answer: `GrpcFailure` carries the mapped
  `ErrorCode` beside the peer's `GrpcStatus`, and `to_string(GrpcFailure)` prints both, because
  FAILED_PRECONDITION, ABORTED and DATA_LOSS have no code of their own and would otherwise be one
  indistinguishable `INTERNAL_ERROR` in a log. `error_from_grpc_status` is the reverse of the
  mapping the server already had, and every status a server can produce round trips through the
  pair.
- The HTTP/2 client speaks the deadline and compression vocabulary of the server it talks
  to (#172): `unary(path, message, timeout_ms)` writes `grpc-timeout` from the budget
  (`NS` for whole seconds, `Nm` otherwise, so the unit never rounds it up),
  `ClientOptions::accept_encodings` becomes the `grpc-accept-encoding` list, and a
  compressed reply is decoded only when the `grpc-encoding` it names is one of those
  entries -- a name this client never advertised fails the call with
  `GRPC_INVALID_MESSAGE` instead of handing the caller a block it did not agree to.
  `ClientOptions::request_compressor`/`request_encoding` compress the request, injected
  rather than looked up in the registry so the client works in a build without one.
- gRPC streaming, all three shapes (#121): `Http2Server::route_stream()` answers a path message by
  message with a `GrpcStream` (`recv`/`send`/`finish`/`fail`, no five-byte prefix to spell), and
  the shape is declared where the route is registered -- `GrpcMethodKind` -- because the wire does
  not carry it: `ServerStreaming` refuses a second request message, `ClientStreaming` a second
  answer, and a `Unary` path is answered `UNIMPLEMENTED` the moment a stream is opened on it.
  Inbound credit is released when the handler reads, so an upload past the window is a window and
  not `RESOURCE_EXHAUSTED`; the answer side is bounded by `GRPC_STREAM_PENDING_BYTES` instead of
  growing with a peer that does not read. `GrpcBridge::serve()` hands a stream to
  `RpcServer::invoke_stream`, so a service registered with `register_stream_service` is reachable
  over gRPC -- worker pool, interceptors, cancel and deadline included -- and
  `grpc.health.v1.Health/Watch` became a real server stream, answering once per status change
  rather than `UNIMPLEMENTED`.
- The interoperability harness drives all three directions (#121): the fixture registered
  `ServerStream`, `ClientStream`, `BidiStream` and `Window`, `grpcurl` opens a server stream from
  the service descriptor alone, and the `grpc-go` client covers client streaming, bidirectional
  echo, a reader slower than the writer, a cancel, and a deadline on a live stream. The descriptor
  now carries `client_streaming`/`server_streaming`, the only place a client without a proto file
  can read a shape from.
- HTTP/1.x reads and writes bodies through one framing seam (#141): `http/body.hpp` carries
  `BodyReader`/`BodyWriter` over the five framings (`Content-Length`, chunked, close-delimited,
  bodyless, upgrade), with the read-ahead, limit and trailer rules in one place instead of three.
  `BodyReader::next()` reports "need more" as `TRUNCATED` and every limit as its own error, and a
  bodyless reader consumes nothing, so the bytes of the next request stay where they are.
- A chunked request body is decoded as it arrives (#141). `Transfer-Encoding` became a framing
  decision instead of a blanket `400`: a coding the server does not implement is a `501`, both
  framings at once is still a `400`, chunk extensions are validated and ignored, and the trailer
  section reaches the handler on `HttpRequest::trailers`. `Expect: 100-continue` is answered with
  `100` before a body byte is read, and an expectation the server cannot honour with `417`.
- Streamed responses (#141): `HttpServer::route_stream()` hands the handler an `HttpStream`, which
  writes the head early, the body in chunks and the trailers at the end, so an event feed or a
  large download no longer has to be buffered whole. HEAD gets the head and no body, a handler
  that writes nothing gets a `500`, and a peer slower than the handler is bounded rather than
  queued without limit.
- `HttpServer::Options::upgrade` (#141) receives a connection whose peer asked for `101` or
  `CONNECT`, together with the bytes already read past the head, after the switch answer has gone
  out. `ProtocolMux` wires `Upgrade: h2c` to its HTTP/2 arm through that hook, so a version switch
  no longer loses the bytes the peer sent with the request. With no hook registered the answer
  stays `501`.
- The HTTP/1.x client reads the framings it used to refuse (#141): interim `1xx` answers are
  skipped up to `HTTP_MAX_INTERIM_RESPONSES` instead of being returned, a body with no length and
  no chunking is read to the peer's close, and the trailer section of a chunked answer is exposed
  on `HttpResponseMessage::trailers`. `HttpClientOptions::chunked_upload` sends a body chunked,
  framed by the same writer the server decodes with.
- `docs/payload_copies.md` records where a payload is copied on each surface and which copies are
  deliberate (#141).
- TLS trust material can be rotated without a restart (#151). `[tls] reload_interval` (seconds,
  `0` meaning never, legal range `1..86400`) re-reads the configured files on a timer through
  `tls::Reloader`; `POST /admin/tls/reload` does the same on demand and answers `200` or `500`
  with the reason; `Assembly::reload_from_files()` is the one call both go through, and
  `tinyrpc_tls_reload_total{trigger,result}` counts every attempt. A reload swaps the engine and
  nothing else: `enabled`, `provider` and `role` stay as they were, and a file that no longer
  loads leaves the previous engine serving instead of stopping the listener. A successful reload
  now logs the paths it read, and a failed one names the file that refused it.
- `examples/` became executable: `TINYRPC_BUILD_EXAMPLES` (off by default) builds
  `tinyrpc_example_tls_server` and `tinyrpc_example_tls_client`, which read `examples/server.ini`
  and `examples/client.ini` and serve one request or ask for one. The `[tls]` section those
  files have carried since #146 now has a reader; a section the build cannot honour stops the
  start before a listener exists, naming the file and the key; and
  `scripts/tls_example_smoke.sh` runs the pair on both providers plus the three refusals and
  the unbound port, on one CI leg that reuses the tree it just built. The switch refuses to be
  on with `TINYRPC_ENABLE_TLS=OFF`, because `make_assembly` needs the `tinyrpc_tls` archive.
- A verifying TLS client now refuses to be built with no name to check (#150):
  `verify_peer = true` with an empty `server_name` is `CONFIG_KEY_NOT_FOUND` at startup (and
  `INVALID_ARGUMENT` for a context built directly), because checking the chain without
  comparing the name accepts any certificate a trusted CA ever signed. `verify_hostname`
  (default `true`) is the documented opt-out and keeps the chain check, which is what an IP
  literal or a SAN-less certificate needs; `tls::describe()` marks such a process
  `chain-only`. The comparison itself is now stated in `docs/security.md`: DNS names against
  SAN dNSName, IP literals against iPAddress, and CN-only certificates no longer match. The
  failure matrix — wrong host, expired certificate, untrusted CA, required-but-absent client
  certificate, and client-certificate identity extraction — is pinned on both providers with
  committed PEM material.
- `tinyrpc_tls_alpn_rejections_total{side,protocol}` counts an ALPN refusal once per
  connection, plus one warning naming the protocol, wired through the new
  `Http2Server::set_metrics` and `ClientOptions::metrics`. `Transport::plaintext_ready()`
  reports whether a stream may carry plaintext yet, so a caller waits for a handshake instead
  of assuming one happened.
- The startup INI gained a `[tls]` section (#146): `tls::parse_tls_settings()`
  (`net/tls/config.hpp`) resolves `enabled`, `provider`, `role`, the PEM paths,
  `require_client_certificate`, `verify_peer`, `min_version`, `alpn` and
  `server_name` into the same `TlsSettings` the programmatic interface takes.
  Values are validated whether or not the switch is on, the presence checks
  follow it, and a key the section does not know is refused by name instead of
  ignored — the one section in the dialect that does not tolerate typos.
  Documented in
  [`docs/config_spec.md`](docs/config_spec.md#26-tls-section).
- The Winsock readiness poller is a selectable backend (#111): `-DTINYRPC_IO_BACKEND=winpoll`
  builds the `WSAPoll` reactor that already existed but was reachable only as the former
  native-Windows default, so a Windows or Cygwin build can choose readiness (`winpoll`) or
  completions (`iocp`) from the same source. `IoBackend` gained `WinPoll`,
  `default_io_backend()` and `io_backend_name()` report it, and a test pins every backend
  name so a rename cannot drift. Cygwin CI builds all three backends (`poll`, `winpoll`,
  `iocp`) as required checks from one cached Cygwin installation.
- HTTP/1.1 message semantics (#112): the method travels as a token instead of a
  `GET`/`POST` enum, so `get/head/post/put/patch/del/options` and
  `request(method_token, ...)` reach the wire verbatim and `OPTIONS *` is expressible;
  the request target is classified into origin/absolute/authority/asterisk form; header
  names and values are validated as tokens and field-values on both sides, with a
  caller `Content-Length` required to match the body and `Transfer-Encoding` refused;
  the parser and client limits are configurable through `HttpLimits`; the serializer
  emits the version it was given with a complete reason phrase and suppresses 204/304
  bodies; the client follows 301/302/303/307/308 with a bounded hop count and refuses
  cross-authority targets instead of silently dialling them; and a response with no
  framing is refused rather than truncated. The method and target-form names that
  would collide with the `DELETE` and `ABSOLUTE` macros `<windows.h>` defines are
  spelled `HttpMethod::DEL` and `HttpTargetForm::*_FORM` instead, so a Windows
  translation unit compiles. Documented in
  [`docs/http_protocol.md`](docs/http_protocol.md) and
  [`docs/http_usage.md`](docs/http_usage.md).
- HTTP/1.1 server semantics (#113): the server routes on the method token instead of a
  `GET`/`POST` fallback, so `HEAD` is answered from the `GET` route with the body
  suppressed, a known path under another method answers 405 with a deduplicated `Allow`,
  `OPTIONS` on a path and `OPTIONS *` advertise what the table actually serves, and an
  unknown path stays 404. A bodyless status (1xx/204/205/304) carries neither a body nor
  a `Content-Type`, and a 205 advertises `Content-Length: 0`. Statuses are an
  `HttpStatus{code, phrase}` from one `codes` table rather than a bare integer. A
  connection is bounded twice through `HttpLimits`: `max_pending_input_size` caps what it
  may buffer while a request is incomplete and `max_pipelined_requests` caps how far the
  server runs ahead of a peer that pipelines faster than it reads, answered 431 and 503
  respectively (413 for a declared body over the cap, 400 for a malformed message). A
  handler that throws is caught at the dispatch boundary: one 500, that connection
  closed, the reactor and its other connections untouched. A connection now ends through
  a single path that cancels its timer, unregisters its descriptor and retires it from
  the live set, so `connection_count()` drops the moment a peer sees EOF.
- RPC call lifecycle guarantees: every call settles exactly once at its terminal state —
  the handler's answer, an admission or interceptor refusal, a queue refusal, a caller
  cancel, a peer close, a `shutdown(grace)` retirement or the deadline — and the winner
  runs the completion hooks, records the latency and outcome metrics, exports the trace
  span, writes the stream's audit line and returns the connection window and limiter
  slots. Streams follow the same one-exit rule: a stream handler that returns without a
  verdict ends the stream with `OK`, and `finish()`/`fail()` after the stream is over are
  no-ops. Documented in
  [`docs/rpc_usage.md`](docs/rpc_usage.md#handler-exceptions-and-call-lifecycle).
- `governance::AttemptGuard` and `LoadBalancer::report_abandoned()`: the attempt a
  selection opened is a scoped object, settled as a success, a failure, or neither. A
  custom balancer can adopt the same shape instead of tracking down every early return.
- Full-platform packaging matrix: `conanfile.py` and the vcpkg overlay port now expose
  the unified `header-only` option/feature (Conan `header-only=False`, vcpkg opt-in)
  alongside `compression` and `tls`, accept all eight combinations, and package a
  header-only core without `libtinyrpc.a` as an INTERFACE `tinyrpc::tinyrpc` target
  carrying `TINYRPC_HEADER_ONLY=1`. A pure header-only Conan package clears
  compiler/build-type settings from `package_id()` while component archives keep ABI
  settings. The vcpkg port supports `linux | osx | freebsd | netbsd | openbsd | windows`;
  Conan accepts all ten platforms in `cmake/support_matrix.json`, including the
  `Cygwin -> CYGWIN` mapping.
- BSD and generic Unix support: `KqueueReactor` now covers FreeBSD, NetBSD,
  OpenBSD and DragonFlyBSD in addition to macOS; `PollReactor` provides the
  `poll(2)` fallback for other POSIX systems (e.g. SunOS, AIX), with
  level-triggered read readiness, latched write/hangup re-arm and poll-timeout
  periodic timers; `DefaultReactor` selects the backend automatically. Added a
  `solaris / gcc` CI job for the generic Unix poll path and a `freebsd / clang`
  CI job for BSD.
- macOS support: `KqueueReactor` (`kevent` with `EV_CLEAR`, `EVFILT_TIMER` native
  periodic timers), a self-pipe `Wakeup` fallback where `eventfd` is unavailable,
  portable socket setup without `SOCK_NONBLOCK`/`SOCK_CLOEXEC` or `MSG_NOSIGNAL`, and
  a `macos / clang` CI job. `DefaultReactor` selects epoll on Linux and kqueue on
  macOS; the Conan recipe accepts `Macos` as well as `Linux`.
- Full proto2 and proto3 IDL support: explicit `syntax` selection with proto2
  defaults, implicit and explicit presence, proto3 packed defaults, nested
  message/enum definitions with qualified name resolution, validated proto2
  `[default = ...]` values, `import public` / `import weak` visibility,
  `extensions` / `extend` declarations, proto2 `group` syntax and group wire
  encoding, preservation of unknown fields and unknown enum values, and
  permissive option parsing. `idl/parser` and `idl/loader` now build out of line
  as slice 4 of the compiled-core plan.
- `TINYRPC_HEADER_ONLY` (default `OFF`): the core is delivered as `libtinyrpc.a`, and turning
  the switch on restores the original include-only build. Both modes compile the same
  `include/tinyrpc/detail/*_impl.hpp` bodies through `TINYRPC_CORE_INLINE`, so they cannot
  describe different code. `config/json.hpp` and `config/ini.hpp` are the first two headers
  whose bodies moved; the rest follow one unit at a time (see
  [docs/compiled_core.md](docs/compiled_core.md)). A build that sets the switch and also
  links the archive is a compile error rather than a duplicate-symbol link error.
- `scripts/compile_cost.sh`: what each public header costs to parse, measured as the fastest
  of several `-fsyntax-only` runs against a trivial translation unit. It reports; it does not
  gate, because a wall clock number that fails a build fails it for reasons unrelated to the
  change.
- A `header-only build` CI job that builds two translation units into one executable, both
  including the implementation headers. A definition that loses its `inline` links fine in a
  single unit and only collides in the second, so one unit is not a gate.
- [docs/compiled_core.md](docs/compiled_core.md) and
  [docs/cross_platform.md](docs/cross_platform.md): the two plans behind the current work,
  with every figure measured against `4b0489a` rather than carried over from the issues they
  came from.
- `reserved` in the IDL: a message or enum can retire a field number, a span of numbers
  (`9 to 11`, `100 to max`) or a quoted name, and the parser refuses a schema that reuses
  any of them. A field, oneof or enum value that lands on a reserved number or name is
  `IDL_RESERVED_CONFLICT`, as are two overlapping spans; a span outside the legal range or
  with its end before its start is `IDL_INVALID_FIELD_NUMBER`; mixing numbers and names in
  one statement is `IDL_SYNTAX_ERROR`. The tags reach the runtime through
  `MessageDescriptor::is_reserved_number()` / `MessageDescriptor::is_reserved_name()`
  (and the enum equivalents), so a proxy can recognise a retired field rather than forward
  it blindly.
- `import "file.idl";` in the IDL, and `tinyrpc/idl/loader.hpp`: `parse_idl_file(path,
  schema)` reads a document and everything it imports, resolving each path relative to the
  file that issued it. A document reached twice is read once, a cycle, a missing file and a
  chain deeper than `IDL_MAX_IMPORT_DEPTH` are `IDL_IMPORT_FAILED`, and two documents with
  different packages are `IDL_DUPLICATE_SYMBOL`. `parse_idl` keeps its single-document
  meaning, where an `import` without a loader is `IDL_IMPORT_FAILED`; `idlc` now uses the
  file entry point, so a schema split across files generates one header like a single file.
- `P2CLoadBalancer`: power of two choices over the latency the client measured. A node now
  carries an exponentially weighted average of its call latency (`CLIENT_LATENCY_EWMA_DECAY_PERCENT`
  per sample, one sample clamped to `CLIENT_MAX_LATENCY_SAMPLE_US`) and a gauge of calls handed
  to it that have not reported back; the strategy draws two distinct nodes and takes the lower
  `ewma_latency_us * (inflight + 1)`, so a fast node that already has a queue loses to a slower
  one that is free. Two choices rather than one best node is what bounds a stampede onto a node
  nobody has measured yet. `select()` counts an attempt and `report_success()` /
  `report_failure()` close it; an attempt nobody reported is written off after
  `CLIENT_ATTEMPT_IDLE_RESET_MS`, so a lost report cannot make a healthy node look busy.
  `report_latency()` takes the sample, because how long a node takes and whether the call
  succeeded are different observations.
- `RetryBudget`, a token bucket shared by the retry links of one client: a retry spends a
  token, a call that returns earns `token_ratio_percent` of one (default 10%), and retries stop
  at `floor_percent` of the ceiling (default half) so the reserve is not spendable by one burst.
  `make_retry_interceptor` takes an optional budget as its third argument and asks it before
  every repeat; a denied retry returns the failure as it stands. That is the bound on retry
  amplification across calls, which `max_attempts` (one call) cannot express.
- Per-stream byte window. A peer that advertises `RPC_FEATURE_STREAM_WINDOW` is flow
  controlled: the side that consumes grants credit in `STREAM_WINDOW_UPDATE` frames as it
  reads, and the side that produces waits for that credit in `send()` instead of queueing
  ahead of a reader that is not keeping up. The window is 256 KiB, half a window is
  granted per update, and one message larger than the whole window still goes through when
  nothing is in flight, because a message is never split. A peer without the bit sees no
  new frame and keeps the older behaviour, where the receiver's message queue is the only
  bound. `tinyrpc_rpc_stream_window_stalls_total` counts the sends that waited.
- A frame fuzz corpus, written down as a script instead of committed as blobs.
  `fuzz/corpus/generate_frame_seeds.py` produces thirteen shapes the decoder must accept,
  one per message type plus the metadata and compression variants, and ten it must refuse.
  The test build generates them into the build tree (`tinyrpc_fuzz_corpus`), and
  `scripts/fuzz.sh` seeds the fuzzer from the same script; `tests/fuzz_corpus_test.cpp`
  decodes every generated file on each test run, so a seed that stops matching the wire
  format fails a test instead of quietly widening the fuzzer's starting point.
- A conformance target: `tests/conformance_test.cpp`, built as its own executable
  (`tinyrpc_conformance`) from the public headers only. It states the wire contract an
  external implementation has to reproduce — the twenty byte header byte for byte, the
  message type and status numbers, frame size arithmetic, a round trip per type, the shapes
  the version refuses, four byte little endian credit, the eight byte negotiation with its
  four byte fallback, and the constants a peer has to agree on.
- The admin plane answers two lifecycle questions it did not before. `GET /admin/status`
  returns the build, the uptime, the configuration version being served, the plane's own
  request, error, connection and active-request counters, whether a drain has been requested,
  and whatever the application reports through the new `set_status_source` hook; the audit ring
  depth appears when a ring is attached and is omitted when none is, because "nothing recorded"
  and "nothing attached" are different answers. `POST /admin/drain` is the step a signal
  usually takes, asked for over HTTP: it answers `202`, writes an audit record with scope
  `admin.drain`, calls the new `set_drain_handler` once with the requested grace (default five
  seconds, allowed range `0..300000`), and from then on `/ready` answers `503` while `/health`
  and every other route keep answering -- the instance leaves the rotation without dying, which
  is what a rolling restart needs the two steps apart for. A repeat call answers
  `{"already":true}` and runs nothing. The plane never stops itself: deciding when the process
  dies stays with the code that owns the reactor. `reason_phrase(202)` now says `Accepted`
  instead of `Unknown`.
- Payload compression asks an estimator before it asks a compressor
  (`tinyrpc/compress/estimator.hpp`, `compress::worth_compressing`). A payload that starts
  with the header of an already compressed container, or whose first
  `RPC_COMPRESSION_PROBE_BYTES` bytes repeat fewer than
  `RPC_COMPRESSION_PROBE_REPEAT_PERCENT` of their four byte sequences, travels plain and
  the compressor is never called. All five call sites go through it -- the unary request,
  a stream message from the client, the unary reply, a stream message from a handler and
  the asynchronous reply -- so an encrypted field or a media blob no longer pays for a
  block that is then thrown away.
- `RetryPolicy::wait` with `WaitMode::sleep` / `WaitMode::none`, and
  `tinyrpc/util/blocking.hpp` with `BlockingForbiddenScope`: a retry link can now be
  installed where the thread is shared. `WaitMode::none` repeats without parking at all,
  and `EpollReactor` marks its thread while it dispatches events and posted tasks, so a
  link that finds itself on a loop skips the wait instead of stalling every connection
  that loop serves.
- `tinyrpc::AsyncResolver` (`include/tinyrpc/net/async_resolver.hpp`): getaddrinfo on a
  worker instead of on the caller. `submit()` queues a name or refuses it when
  `DNS_RESOLVER_QUEUE_MAX` requests are already outstanding, `drain()` returns the answers
  that finished, and neither blocks, so a loop that owns more than one object never parks
  inside a lookup. `drain()` rather than a callback keeps the work on the caller's thread,
  which is the point of moving the wait in the first place.
- `DnsRegistry` no longer calls `getaddrinfo` on its poll thread. A refresh is one request
  per name into the `AsyncResolver`, answers are folded in on a later tick, and the table is
  rebuilt and diffed from there, so a name whose name server has gone quiet costs a worker
  thread instead of every other name's deltas for the length of a resolver timeout.
- A name that has not answered keeps the address it last gave, and leaves the table only
  after `REGISTRY_DNS_MAX_MISSED_POLLS` consecutive failures (3). A resolver blip used to
  withdraw every replica of a service and re-add them a poll later, which made clients drop
  their pools mid-deploy while nothing about the deployment had changed.
- `Resolver::resolve` refuses a thread that has declared it must not block
  (`BlockingForbiddenScope`, the scope a reactor holds while it dispatches) with
  `WOULD_BLOCK` instead of parking an event loop for the length of a name server timeout.
  The refusal is not cached: the next call on a thread that may wait does the lookup.
- OTLP metrics push (`include/tinyrpc/metrics/otlp_pusher.hpp`):
  `encode_otlp_metrics_json` turns a registry snapshot into an
  `ExportMetricsServiceRequest` body, `OtlpMetricsExporter` posts it to a collector over
  `http::HttpClient`, and `OtlpMetricsPusher` repeats that on `METRICS_PUSH_INTERVAL_MS`
  (60 seconds) from one thread. Counters travel as a monotonic `Sum` with cumulative
  temporality and as `asInt` so they stay exact past 2^53; histograms travel as a
  `Histogram` whose `bucketCounts` are the registry's own non-cumulative counts with the
  bounds beside them. A failed push is counted, never retried, because the next snapshot of
  a cumulative encoding is already a complete answer. `Registry::snapshot()` is the new
  read: descriptors, label pairs and values copied out under the lock, so neither encoder
  holds it while it formats or posts.
- The admin plane identifies its callers instead of only authenticating them:
  `AdminServerOptions::identities` is a table of named callers, each with a role
  (`viewer` / `operator` / `admin`) and a set of bearer tokens. Reading `/metrics` and
  `GET /admin/*` needs a viewer, `POST /admin/config` an operator, `POST /admin/drain` an
  admin, and a recognised credential whose role is too weak answers `403` naming the held
  and the required role rather than `401`. `set_identities()` replaces the table at
  runtime, which is how a token is rotated without a restart: publish the new secret next to
  the old one, move the clients, publish the table without the old one. An invalid table --
  nameless, duplicately named, tokenless, or one token held by two identities -- is refused
  with `INVALID_ARGUMENT` and the previous table keeps serving. `AdminServerOptions::auth_token`
  remains as one identity named `default` with the `admin` role; setting both it and
  `identities` makes `start()` refuse.
- gRPC over HTTP/2 (`include/tinyrpc/http2`): a service implemented for the native protocol
  is reachable from `grpcurl`, from Envoy or a service mesh, and from any of the language
  SDKs -- the clients the native protocol never covered. `http2/frame.hpp` is the frame
  layer as pure functions over bytes: the nine byte header, SETTINGS with its six
  identifiers and the five entry table this endpoint advertises (server push off, table
  size, stream cap, frame size, header list size), WINDOW_UPDATE, RST_STREAM, PING, GOAWAY
  with a debugging string capped at 256 bytes, and the padding and priority prefixes a
  HEADERS fragment may carry. `http2/hpack.hpp` is RFC 7541: the decoder implements all
  four field representations, the dynamic table with its eviction and the size update a peer
  may send, and Huffman coded strings, which is what a grpcurl or Go client sends and
  therefore not optional; the encoder writes literals without indexing and only indexes the
  static table, so nothing it emits can grow a peer's table. A header list is bounded by
  `HTTP2_MAX_HEADER_LIST_SIZE` after decoding rather than before, because the peer chooses
  the compression ratio and only the expanded size means anything. `http2/grpc.hpp` carries
  the five byte length prefix, the sixteen statuses, the `ErrorCode` to status mapping, and
  the `grpc-status` / `grpc-message` trailer pair with a message folded to printable ASCII
  and capped at 128 bytes. `http2/server.hpp` is the endpoint: h2c by preface detection,
  SETTINGS acknowledged and applied (including a changed `INITIAL_WINDOW_SIZE` applied to
  the streams already open), PING echoed, HEADERS reassembled across CONTINUATION, the
  message decoded from DATA, the handler called once the message is whole, the reply written
  as HEADERS, DATA and a trailing HEADERS, Trailers-Only for a call refused before it
  produces a message, and `415` for a request whose `content-type` is not gRPC. Flow control
  is respected in both directions: credit is returned for every DATA frame consumed, and a
  reply larger than the peer's window is held per stream and released by WINDOW_UPDATE in
  frames no larger than the peer's `SETTINGS_MAX_FRAME_SIZE`. A connection that neither side
  speaks on for `Options::idle_timeout_ms` (60 seconds by default) is closed, swept against
  the timestamp of the last byte it moved once per `TIMER_WHEEL_TICK_MS`, so a client that
  vanished cannot hold a slot for the life of the process.
- Six error codes for the HTTP/2 layer, so a failure in it reads as itself in a log instead
  of `UNKNOWN_ERROR`: `HTTP2_MALFORMED_FRAME` (220), `HTTP2_PROTOCOL_ERROR` (221),
  `HTTP2_COMPRESSION_ERROR` (222), `HTTP2_STREAM_ERROR` (223), `GRPC_INVALID_MESSAGE` (224)
  and `GRPC_UNSUPPORTED_CONTENT_TYPE` (225), with `TRUNCATED` now mapping to
  `INVALID_ARGUMENT` on the gRPC side because a body that stops inside its own prefix is the
  caller's fault.
- Packaging the optional components: `cmake --install` now exports `tinyrpc::compress` and
  `tinyrpc::tls` next to `tinyrpc::tinyrpc`, installs the archives built for them together
  with the zstd/zlib/lz4/OpenSSL/mbedTLS statics they were linked against
  (`lib/tinyrpc/vendor/`), and generates `tinyrpcVendored.cmake` so `find_package(tinyrpc
  COMPONENTS tls compression)` links in a project that has none of those libraries
  installed. A core-only package reports the components as not found at configure time
  instead of failing at link time. `-DTINYRPC_DEPS_USE_SYSTEM=ON` produces the other
  package shape a packager needs: nothing vendored, dependencies resolved by
  `find_dependency` in the consumer's build.
- `conanfile.py` gained `header-only`, `compression` and `tls` options (defaults
  `False/True/True`) that package the same components as Conan components and all eight
  combinations, so a Conan consumer of `tinyrpc::compress` needs no separate
  `zlib`/`zstd`/`lz4` requirement; `vcpkg/` carries an overlay port with the same three
  features built against vcpkg's own copies.
- A `vcpkg package` CI job bootstraps a pinned vcpkg release and runs
  `scripts/check_vcpkg.sh`: the overlay port is installed with `compression` and `tls`, its
  headers/config/version are checked, and a separate CMake consumer links every exported
  component. The README dependency table now lists all optional components and packaging
  tools, not only the test and benchmark downloads.
- Complete third-party copyright notices and verbatim license texts: `THIRD_PARTY_NOTICES.md`
  now embeds every component's notice and full license text instead of only an inventory.
  `cmake --install` installs both `LICENSE` and `THIRD_PARTY_NOTICES.md` under
  `share/doc/tinyrpc/`; Conan packages both under `licenses/`; vcpkg combines both through
  `vcpkg_install_copyright`. README gained a build/install/consumer quick start example.
- `scripts/check_components.sh` and `scripts/check_system_deps.sh`: install a component
  build into a throwaway prefix, assert the layout (archives, vendored statics, no
  third-party headers in `include/`), then build and run a separate project against it.
  `scripts/check_package.sh` additionally asserts that a core-only package refuses
  `COMPONENTS tls`. CI runs the second shape as its own `packaging (system deps)` job.
- `http2/headers.hpp`: `parse_request_head` decides whether a decoded header list is a
  request at all, as a pure function over the fields. A field name with an uppercase byte, a
  repeated `:path`, a pseudo header after a regular one, an unknown pseudo header, a
  connection specific header, a `te` other than `trailers` and a `content-length` that
  disagrees with itself are `HTTP2_PROTOCOL_ERROR`. The endpoint uses it for its request
  head, so a malformed request is a protocol error rather than a `400`.
- `http2/client.hpp`: `http2::Client`, a synchronous gRPC client for the same endpoint.
  `connect()` completes the preface and SETTINGS exchange, `unary()` sends one length
  prefixed message and returns the gRPC status, message and trailers, and `send_body()`
  splits a request to the smallest of the stream window, the connection window and the
  peer's `SETTINGS_MAX_FRAME_SIZE`, waiting for WINDOW_UPDATE when one runs out. Calls are
  sequential rather than multiplexed and there is no streaming, which is what the server
  side supports today.
- `rpc/grpc_bridge.hpp`: `rpc::GrpcBridge` attaches to an `RpcServer` and answers gRPC on
  the same handler table as the native protocol. `/pkg.Service/Method` resolves to
  `RpcServer::invoke_unary`, which runs the configured interceptor chain; `authorization:
  Bearer <token>` and `x-tinyrpc-token` become `metadata.auth_token`, so an authorization
  interceptor does not need to know which protocol a request arrived on. A service that
  completes on a worker thread cannot be awaited from a reactor caller, so async and
  stream-only services answer `UNIMPLEMENTED` instead of stalling the loop.
- `http/protocol_mux.hpp`: `http::ProtocolMux` serves HTTP/1 and HTTP/2 on one listener.
  Behind TLS the choice is ALPN (`h2` or `http/1.1`, and anything else is closed); in
  plaintext it is the first four bytes, `PRI ` being the HTTP/2 preface. A connection that
  does not decide within `Options::decision_timeout_ms` is dropped, and
  `http1_connection_count()` / `http2_connection_count()` /
  `refused_connection_count()` report the split.
- `RpcServer::service_names()` and `RpcServer::invoke_unary(service, method, request,
  metadata)`: the handler table reached from outside the wire protocol, with the same
  interceptors and the same `in_place_handler` path a native call takes.
- `tls::Session::negotiated_alpn()` and `Transport::negotiated_protocol()`: what a handshake
  agreed to, carried on the connection a caller already holds.
- `Http2Server::drain(grace)`: the HTTP/2 goodbye. The listener is unregistered and every live
  connection is sent `GOAWAY` naming the last stream this endpoint will answer, so a peer knows
  to send no more calls and which of the ones it already sent may be moved elsewhere; `drain()`
  then waits, up to `grace`, until the streams still open have finished -- the reply held by
  flow control, the body still arriving -- and logs what it could not finish. The sockets stay
  for `stop()`, the same division of labour `HttpServer::drain()` makes.
  `Http2Server::open_stream_count()` is what it waits on, and `draining()` reports the state.
  A stream opened above the id the `GOAWAY` named is answered `RST_STREAM(REFUSED_STREAM)`
  rather than half served, because the peer was told that call never ran.
- Exemplars on metric data points (`include/tinyrpc/metrics/exemplar.hpp`): a measurement can
  carry the trace that produced it, and the OTLP/JSON encoder writes it as an `exemplars`
  entry next to the value -- trace and span ids as lowercase hex, the value on the same arm
  the data point uses (`asInt` for a counter's increment, `asDouble` for a histogram's
  seconds or a gauge's value), which is what turns a spike in a latency chart into a request
  an operator can open. The exemplar carries the measurement rather than the state after it:
  the data point already publishes the running total, and a total drawn on a chart whose
  subject is a rate lands nowhere near the line. `Series::observe(seconds, context)`,
  `add(delta, context)` and `set(value, context)` take a `metrics::TraceContext`; a histogram
  keeps one exemplar per bucket rather than one for the series, so a burst of fast requests
  cannot evict the slow one, and `METRICS_MAX_EXEMPLARS_PER_SERIES` sizes the slots. Storage
  is allocated on the first traced measurement, a registry nobody feeds trace contexts pays
  one pointer per series, and an all-zero context is refused: an exemplar naming a span that
  was never exported opens an empty trace, which costs more than no link at all. `RpcServer`
  fills them in by itself for its latency and queue-time histograms, for the spans its
  sampler kept, so the correlation exists without an application change. Prometheus scrapes
  are untouched -- exemplars belong to OpenMetrics and the renderer still emits Prometheus
  text.
- `scripts/tidy.sh` and `scripts/iwyu_check.sh` now refuse an analyser from a release line
  other than the one the gates were measured against (clang-tidy 18, include-what-you-use
  0.21) instead of judging by another rule book. `.clang-tidy` turns every check into an
  error, so a newer clang-tidy reported hundreds of findings in code a change never
  touched, and a newer IWYU still ships the gcc mappings the launcher demands while judging
  by different rules — a red run that said nothing about the change under review. The
  expected line is what Ubuntu 24.04 packages, which is what CI installs and what a
  developer's `apt install clang-tidy-18 iwyu` gives them.
- CI builds and runs the suite on arm64 as well, on the same terms as x86-64: every
  toolchain and mode that runs on x86-64 runs once more on arm64. The reactor is epoll and
  the sockets are POSIX, so arm64 is supported on the same terms as x86-64: a header one of
  the two refuses, or an atomic that stops being lock-free on one of them, is a defect for
  half the callers. The dependency and ccache keys name the architecture, so the two legs run
  the same steps without handing each other object bytes.
- Server edge protection and runtime isolation (#117): one `governance::EdgePolicy` owns the
  questions a global connection cap cannot answer -- how many sockets one aggregated peer may
  hold, how fast one connection may ask, and whether a connection that started a request keeps
  sending it -- and `admit_edge()` is the single admission path, so HTTP/1 and HTTP/2 do not grow
  two divergent answers. The policy is opt in: a master switch keeps every refusal off, the
  quotas are separate (`max_connections_per_peer`, an accept rate that is off by default because
  the right value depends on how a deployment's clients reconnect, `requests_per_second`,
  `min_read_rate_bytes_per_second` with `read_progress_grace_ms`), the peer key table is bounded
  by `EDGE_MAX_KEYS`, and every knob is an `edge_policy.*` key the admin server allows and seeds
  so a value can be changed without a rebuild. HTTP/1 admits a peer before a transport exists,
  answers a refused request with 429 and closes a connection that stops making read progress with
  408; HTTP/2 admits at the connection, sheds a call with trailers `RESOURCE_EXHAUSTED` instead of
  dropping the socket, and closes a connection that stalls mid frame. A quiet HTTP/2 connection is
  now asked whether it is still there: one `PING`, and `HTTP2_KEEPALIVE_PROBE_TIMEOUT_MS` of grace
  before it is closed. Handlers leave the reactor: `Options::handler_pool` runs a gRPC handler on
  a worker, `deliver_reply` flushes what the worker produced, and `offloaded_call_count`,
  `dropped_reply_count` and `shed_call_count` say what became of each call. A call can carry a
  deadline its handler can see and the reactor can enforce -- `grpc-timeout` is parsed into a
  budget, `Options::default_call_deadline_ms` supplies one when the peer sent none, and
  `CallContext::cancelled()` / `remaining_ms()` let a handler stop early while the reactor answers
  `DEADLINE_EXCEEDED` and drops whatever arrives after the fact. Placement is now observable
  rather than guessed: `Options::accept_shadow` scores the pool per accept and counts how often
  that pick differs from the round robin one while still placing by round robin, and
  `tinyrpc_server_reactor_load` / `tinyrpc_server_accept_mode` /
  `tinyrpc_rpc_accept_divergence_total` publish the decision. Documented in
  [`docs/rpc_usage.md`](docs/rpc_usage.md) and
  [`docs/http_admin_api.md`](docs/http_admin_api.md).
- The admin plane slows down a credential guess (#118). A failed attempt is charged against a
  per-source-address bucket (`ADMIN_AUTH_SOURCE_FAILURE_RATE_PER_SECOND` 0.5/s, burst 5) and
  one plane-wide bucket (5/s, burst 20), both bounded by `ADMIN_AUTH_MAX_SOURCES`, and a spent
  budget answers `429` with `Retry-After` instead of `401`. The charge happens after the
  comparison, so a correct token is never refused by a bucket that guessing armed.
  `auth_failure_count()`, `auth_throttled_count()` and `auth_expired_count()` separate the
  three cases, and `HttpRequest::peer` carries the address captured at accept.
- A token can be given an identity and a validity window (#118).
  `AdminToken{id, secret, not_before, expires_at}` keeps the old implicit constructors, so an
  existing table compiles unchanged. A token presented outside its window is `401` like any
  other bad secret -- never a distinct status -- counted in `auth_expired_count()`, audited
  with its token id, and deliberately not charged to the throttle. `set_identities()` audits
  both outcomes as a diff, and `GET /admin/status` lists each identity's token ids and windows
  while never rendering a secret.
- Mutations are refused when their shape is one a page could have produced (#118).
  `internal::CsrfGuard` runs as the last step of authorisation, so every mutating route
  inherits it: a form content type is `415` with `required: application/json`, an `Origin`
  that disagrees with `Host` is `403 cross_origin`, and a request carrying an `Origin` without
  `x-tinyrpc-admin` is `403 missing_csrf_header`. A client with no `Origin` is unaffected, and
  there is no switch to turn the guard off.
- `audit::AsyncFileSink` writes the durable audit copy off the caller's thread (#118): a
  bounded queue (`AUDIT_ASYNC_QUEUE_CAPACITY`), one writer, one `fwrite` per batch, size
  rotation, `flush(timeout)` and a `close()` that drains before it syncs. `Durability`
  (`EveryRecord`, `SyncCritical` -- the default, `OnRotation`, `OnShutdown`) makes the crash
  trade explicit, `submitted()`/`written()`/`dropped()` account for every record, and a
  dropped record still consumes its sequence number so the gap in the file is visible.
- [`docs/admin_hardening.md`](docs/admin_hardening.md) is the deployment side of the admin
  plane (#118): exposure and the proxy arrangements, rotation with windows, the `429`
  contract and what to alert on, the three browser rules, and which `Durability` to pick.
- A gRPC caller's own headers reach the call, and the call's own headers reach the reply
  (#119): `include/tinyrpc/rpc/peer_metadata.hpp` carries `PeerMetadata` (names folded,
  repeated keys kept, `GRPC_METADATA_MAX_ENTRIES`/`GRPC_METADATA_MAX_BYTES`/per-value limits
  enforced as entries are taken, and the fields the protocol owns — `grpc-*`, pseudo headers,
  connection-specific fields, `content-type`, the two credential headers — never included) and
  `ReplyMetadata` (a bounded, replacing `set()`, rendered into the reply's header block).
  `GrpcBridge` fills the first from the request and the second becomes the reply's metadata.
  `rpc::CallContext::peer_metadata()` and `reply_metadata()` expose the channel to links, and
  `rpc::current_call()` publishes the call a thread is serving for the handlers whose signature
  is `(method, bytes)` and has no room for context. `RpcServer::invoke_unary` takes both ends
  as one `CallHeaders`. The RPC metadata block (`codec::FrameMetadata`) is unchanged: HTTP/2
  headers are a transport fact and do not belong in a cross-language wire struct.
- gRPC messages negotiate compression instead of refusing it (#119). `Http2Server::Options::
  grpc_compression` names one payload encoding together with the compressor that implements it;
  a request body whose prefix says compressed is decoded with it, bounded by
  `GRPC_MESSAGE_LIMIT` on the way in, and a request that names an encoding this endpoint does
  not speak is answered `UNIMPLEMENTED` rather than `INVALID_ARGUMENT` (a compressed message
  that names no encoding at all stays `INVALID_ARGUMENT`, and a block that expands past the
  limit is `RESOURCE_EXHAUSTED`). Replies use the encoding when the caller listed it in
  `grpc-accept-encoding`, the message is at least `RPC_COMPRESSION_MIN_PAYLOAD_SIZE`, and the
  compressor agrees; the flag in the prefix and `grpc-encoding` move together, so a caller that
  never sent `grpc-accept-encoding` still gets byte for byte the plain reply it got before.
  `parse_grpc_prefix` now reports the flag instead of judging it — the verdict needs the
  header and the build, neither of which a parser holds — and `encode_grpc_message` takes the
  flag to set.
- The rich status a handler writes reaches the caller (#119). `GrpcReply::status_details`
  carries `GrpcStatusDetail` entries, a `type_url` and an opaque `value`, which the HTTP/2
  endpoint renders as a `google.rpc.Status` — the code, the message and the repeated `Any` —
  base64 encoded into `grpc-status-details-bin`: in the trailing block of a message reply and
  in the head block of a trailers-only reply, so both shapes carry it. The message inside the
  Status is the text the `grpc-message` trailer states, so a caller reading either reads the
  same sentence. `include/tinyrpc/util/base64.hpp` is the encoder and decoder the tree lacked.
  `http2::Client` parses the trailer into `CallResult::status_details` and keeps the raw
  trailer too, for a caller with its own protobuf runtime. A status past
  `GRPC_STATUS_DETAILS_MAX_BYTES` or `GRPC_STATUS_DETAILS_MAX_ENTRIES` is dropped rather than
  truncated — the status itself still arrives — while a value the client cannot decode, or one
  that names a code outside the sixteen the protocol defines, fails the call instead of being
  quietly forgotten.
- `grpc.health.v1.Health/Check` is served (#119). `include/tinyrpc/http2/grpc_wellknown.hpp`
  carries `GrpcHealth`: a bounded table of `HealthStatus` per service, with the empty name as the
  server's own health, attached to an endpoint as one route. An unset empty name answers
  `SERVING` — the only claim an object that is reachable only while the endpoint answers can
  keep — while a named service nobody registered answers `NOT_FOUND`, so a deployment that
  forgets to register its services fails closed instead of claiming health it cannot check.
  `HealthCheckRequest`/`HealthCheckResponse` are encoded and decoded in four lines rather than by
  a protobuf runtime, and a request carrying a field the message does not have is
  `INVALID_ARGUMENT` rather than a `SERVING` answer to something that was not understood. A
  drain writes `NOT_SERVING` for the empty name by itself, through the new
  `Http2Server::add_drain_observer`, which runs on the reactor thread before the listener is
  unregistered — told first, a load balancer has somewhere else to send the next request; told
  after GOAWAY, it retries on the connection that is going away.
  `Health/Watch` answers `UNIMPLEMENTED` with a message naming the gap (#121) — the timing of
  that answer moves to HEADERS time with the stream-shaped handler, in #121.
- `grpc.reflection.v1(alpha).ServerReflection` is served, one message per stream (#119).
  `include/tinyrpc/http2/grpc_reflection.hpp` carries the two messages and their wire form, and
  `include/tinyrpc/http2/grpc_reflection_service.hpp` carries `GrpcReflection`, attached as both
  protocol versions at once. The service list is what the route table implies — a gRPC path is
  `/package.Service/Method`, so the part between the first two slashes is a service the endpoint
  answers for — so a deployment that routes `/tinyrpc.Echo/Once` is described without a second
  registry to keep in step; `/healthz` is not a service and what a gateway installed as one prefix
  route is named by `add_service()`. A query this tree cannot answer comes back inside
  `error_response`, where the protocol puts it, rather than as a failed call; a request that asks
  no question or two questions at once is `INVALID_ARGUMENT`, because the message has one `oneof`
  and an answer to both would be attributable to neither. `refuse_reflection()` and its two path
  constants are gone.
- The file half of reflection: `GrpcReflection::add_file()` takes the serialized
  `FileDescriptorProto` a deployment already generates and serves it to `file_by_filename` and
  `file_containing_symbol` byte for byte, along with the files it declares in `dependency`, first,
  so a client that indexes in order has the types before the importer. Registering a file indexes
  the package-qualified names inside it once, which is what makes a symbol query a lookup; a
  re-registration replaces the entry and drops the names the old bytes declared. `NotFound` for a
  file or symbol this endpoint does not describe, `Unimplemented` for the two extension queries --
  this tree models no extensions, and `NotFound` there would read as a symbol left unregistered.
  The table is bounded by file count (`GRPC_REFLECTION_MAX_FILES`), file size
  (`GRPC_REFLECTION_MAX_FILE_BYTES`), indexed symbols (`GRPC_REFLECTION_MAX_SYMBOLS`) and names
  per file, and a descriptor whose own lengths overrun it is refused instead of indexed as far as
  it parsed.
- A grpcurl and grpc-go interoperability harness (#119): `TINYRPC_BUILD_INTEROP=ON` builds
  `tools/grpc_interop/server.cpp`, a fixture endpoint that answers five methods of
  `tinyrpc.interop.Interop` -- one per transport fact: bytes, a failing status with a detail, a
  300 KB answer, metadata in both directions, and a sleep a deadline cuts -- with health and
  reflection attached. `scripts/grpc_interop.sh` drives it with `grpcurl` (no `-proto`, so the
  reflection legs are real) and with the `grpc-go` program in `tools/grpc_interop/client`, which
  carries its own codec rather than generated stubs. The fixture's descriptor is assembled field by
  field in C++, so nothing here depends on a `protoc` on the box or on a generator's version. The
  new `grpc-interop` job in `ci-linux.yml` runs the same script with a pinned `grpcurl` archive and
  the Go toolchain `go.mod` asks for; `docs/grpc_interop.md` records what each leg is the only
  place to catch, and what the harness does not cover yet (streaming, client certificates).
- The same harness over TLS (#119): the fixture takes `--tls-cert` / `--tls-key` and serves the same
  methods as an https listener that offers ALPN `h2` and nothing else, and `scripts/grpc_interop.sh`
  now runs three legs against it -- `grpcurl -cacert` with `-authority localhost` (the handshake,
  ALPN and reflection in one call), the same call with no trust anchor, which must fail, and
  `openssl s_client -alpn http/1.1`, which must be answered with nothing at all rather than with
  HTTP/2. The
  certificate is the one `tests/tls_fixture.hpp` already carries, extracted at run time exactly as
  `scripts/tls_example_smoke.sh` does, so no second private key enters the tree. A TLS-enabled build
  is now a configure-time requirement of `TINYRPC_BUILD_INTEROP=ON`, alongside compression: the
  fixture links `tinyrpc::tls` to assemble its record layer, and a plaintext build has no provider
  symbol to do it with.
- IPv6 transport, end to end (#165): the server and both clients speak both families. A listener,
  a dial, an accepted peer and a peer identity are now one `SocketAddress` -- family and length
  travel with the bytes -- so `bind`/`listen`/`connect`/`accept` are family-neutral primitives
  (`listen_tcp`, `Listener`, `Acceptor`, `dial_socket`) instead of four IPv4-shaped call sites. An
  IPv6 literal parses and dials; an endpoint, a `Host` header and an `:authority` carry it
  bracketed (`[::1]`); a zone id stays `INVALID_ARGUMENT` rather than silently dialling the wrong
  link. `IPV6_V6ONLY` is set to `SERVE_ONE_FAMILY` on every v6 listener, so a socket serves one
  family and dual stack is two listeners -- there is no `listen_dual()`, because opening a second
  listener is a deployment decision. A v4-mapped peer over a v6 socket is reported and aggregated
  as the v4 address it carries.
- A name that answers with both families registers both answers (#165): `can_dial()` became "this
  literal parses" rather than "this is v4", and the node-name suffix `host/address` keeps the two
  nodes apart. The socket budget is the process-wide `ConnectionBudget` applied per node, not
  halved -- a dual-stack name really does hold two nodes' worth. A name whose AAAA answer reaches a
  v4-only listener leaves one node that fails once and stays out (`SOCKET_IO_ERROR` is not
  retryable); Happy Eyeballs is out of scope and the two ways out are to publish the families as
  two entries or to listen on both.
- `peer_key()` derives its block from the address bytes (#165): v4 to `/24`, native v6 to `/64`,
  v4-mapped to the v4 peer it is. A compressed literal (`::1`) or another spelling of the same
  address now hashes to the same bucket, which closes a hole where a peer could shift spelling to
  escape its bucket. The new keys cover a superset of the old ones, so a limiter only got stricter.
- TLS identity for an IP literal is executed, not just documented (#165): OpenSSL compares the
  literal against `iPAddress` SANs byte for byte, so `::1` and `0:0:0:0:0:0:0:1` both match an
  `IP:::1` entry while `::2` does not, and a certificate naming only `localhost` cannot vouch for
  an address. mbedTLS 3.5 compares dNSName/CN only and refuses every IP literal -- fail-closed, with
  `verify_hostname = false` as the documented escape -- so reaching a v6 endpoint by address needs
  the OpenSSL provider today; teaching mbedTLS to compare `iPAddress` means a new
  `TINYRPC_TLS_ABI_VERSION` and is not part of this change.
- Two gates keep the property from eroding (#165): `scripts/check_socket_family.sh` fails a build
  when `AF_INET`/`AF_INET6`/`sockaddr_in`/`in6_addr` appears outside `net/socket.hpp`,
  `net/internal/` and `tests/`, or when a raw `recv`/`send`/`accept`/`sendmsg`/`WSASend` call does
  -- a transport that spells the io itself is the same bug from the other side -- and
  `scripts/v6_gate.sh` runs the v6 cases and fails on a single
  `SKIPPED` line, so the one leg that claims to prove v6 cannot pass by skipping. The quality tier
  runs the first and the gcc/release Linux leg runs the second, on the tree it just built.

### Removed
- The environment variables that used to carry the TLS configuration (`TINYRPC_TLS*`) and
  `tls::tls_settings_from_environment()` are gone, with no compatibility layer: the
  `[tls]` section of the startup INI is the only way to enable TLS, choose a backend or
  name material, so what a process trusts is in the same file as every other deployment
  decision instead of in whatever environment the launcher happened to set.
- The memory pool: `include/tinyrpc/memory/memory_pool.hpp`, `MemoryPool` and `MemoryBlock`,
  the `[memory_pool]` INI section, the `MEMORY_POOL_*` constants and
  `MEMORY_POOL_INVALID_BLOCK`. Nothing acquired a block -- the pool had no consumer anywhere in
  the tree -- and it could not have served a request even if something had: blocks are fixed at
  4 KiB and a block never spans a boundary, while an ordinary request body is larger. A surface
  that nothing consumes and no caller can reach is removed outright rather than deprecated, per
  `docs/release_policy.md`, so there is no window to wait out. Code `180` is retired and will not
  be reused. A configuration file that still carries `[memory_pool]` keeps loading, because the
  INI layer has no section whitelist.

### Changed
- `encode_message` writes into the buffer it is given instead of encoding into a temporary and
  appending that (#186). The contract on failure changed with it: the output is restored to the
  length it had before the call rather than left untouched, which a new test pins, and a caller
  that only looks at the return value sees no difference.
- A `FieldValue` keeps one representation in one piece of storage (#186): the three scalar
  widths share eight bytes because the descriptor already says which one a field means, and the
  owning string, the borrowed view, the elements of a repeated field and the nested message take
  the place of each other instead of each owning a member. A value drops from 120 bytes to 40 and
  `sizeof(DynamicMessage)` from 1024 to 384, so the inline table no longer costs a KiB of address
  space per message; a test pins both bounds. The accessors read a `kind` byte first, which is
  what a value that can hold one of five things has to do.
- A `DynamicMessage` keeps its field table inline (#186): the first `MESSAGE_INLINE_FIELDS` (8)
  values live inside the object and the rest move to a block grown only when a message actually
  reaches that many fields, so building a message no longer allocates its field table. The trade
  is the object's size instead of a heap block, and `MESSAGE_INLINE_FIELDS` is the knob.
- Packaging proves the fully enabled feature combination instead of all eight (#183). Each of the
  four chains -- Conan and vcpkg, on Linux and on Windows -- had an eight-entry matrix, so one
  library was built thirty-two times per packaging run, twice over: `TINYRPC_DEPS_USE_SYSTEM`
  defaults to `OFF` in the recipe, so every Conan leg rebuilt OpenSSL, mbedTLS, zlib and zstd
  through `ExternalProject`, and every vcpkg leg installed its dependencies into a per-combination
  `installed_root`. Seven of the eight combinations are strict subsets of
  `header-only=False/compression=True/tls=True`, so a pull request, `main` and the nightly now
  prove that one; the remaining seven are still provable, by a `workflow_dispatch` run with
  `packaging_combinations: all`, which fans them out over eight parallel jobs rather than
  thirty-two serial ones. Both scripts take `--index 0..7`, so the workflow names a position in
  one sequence instead of repeating the flag triple it means.
- An HTTP/2 endpoint refuses a transport whose ALPN it did not agree with, including the empty
  negotiation a TLS peer produces when it offers no protocol this endpoint speaks (#119). The
  verdict used to exist only on `Http2Server::adopt`, so a transport that arrived through the
  server's own accept loop was served without one: an `http/1.1`-only client over TLS got 39 bytes
  of HTTP/2 -- SETTINGS, sent before anything was parsed -- and the connection was then closed for
  the reason it should have been refused at the door. `Http2Server::alpn_admits()` now holds the
  one rule (a protocol it does not speak, and *over TLS* an empty negotiation, since RFC 9113
  section 3.2 makes `h2` the ALPN of `https`; plaintext keeps reading empty as h2c, prior
  knowledge), and it is applied both in the accept loop, once the record layer's handshake settles,
  and by `adopt`. An h2 connection also stays silent until that handshake settles, so nothing it
  queued can leave before the question is answered -- previously the first write was itself what
  could finish the handshake, which made "not even SETTINGS" impossible to keep. `http2::Client`
  applies the same rule to a dial whose handshake settled on nothing, where it used to send its
  preface to an `https` server that had declined.
- A gRPC route can answer before its caller half-closes (#119): `Http2Server::route_after_first_message()`
  registers a handler that runs as soon as one complete message is on the wire, and
  `answers_on_first_message()` reports which paths are registered that way. `route()` keeps the
  old moment -- END_STREAM -- because a unary call really is over when the caller says so, and a
  handler that wants the whole body still wants that. Reflection is the route that needed the
  earlier trigger: grpcurl and grpc-go open the reflection stream, send one request and wait,
  because the protocol lets them ask again, so an endpoint that waited for END_STREAM answered
  them only at the connection's idle timeout. The handler still runs once per stream, and DATA
  that arrives after an early answer is ignored rather than dispatched twice.
- The socket ABI is derived from the backend selection instead of being inferred from
  whichever backend happened to be on (#111). `TINYRPC_IO_WINSOCK` marks a build whose
  sockets are Winsock `SOCKET` handles and `TINYRPC_IO_POSIX` marks a build whose sockets
  are file descriptors; the event model (`TINYRPC_IO_IOCP` or one of the readiness
  reactors) is orthogonal, and mixing the two ABIs, or asking for an ABI with no event
  model, is a compile error instead of a link error. The Winsock ioctl codes became scoped
  constants instead of `#undef`/`#define FIONBIO`, and `TINYRPC_IO_IOCP` no longer doubles as
  the socket-ABI switch, so Winsock code stops compiling into builds that cannot use it.
- What the runtime wires by default is now stated in one place, and two defaults moved.
  `RpcServer::Options` can build and install the peer limiter itself (`use_peer_limit`,
  with `peer_limit` carrying its knobs), so a deployment that knows the rate it can
  serve gets a shed without adding a link; both limiters are off by default, because a
  budget is a capacity decision the library cannot make for its embedder — a single
  loopback connection reached 5.1 million calls a second in `bm_unary_echo_pipelined`
  while the shipped bucket refills at 200/s, so a default that sheds refuses clients
  doing their job (#144). The identity limiter stays off for its own reason: with no
  auth link in front it falls back to the peer key at its own tighter 100/s, which would
  halve the peer budget by default. Hand-wiring either limiter while the built-in
  switch is on is refused at `start()` with `ALREADY_EXISTS` naming the slot instead of
  running two buckets.
  `RpcClient` pools charge the process-wide `shared_connection_budget()` unless a budget
  is named or `use_shared_budget` is cleared, and `ConnectionBudget::refused_count()`
  separates a budget refusal from a per node one.
  `governance::RuntimeConfigBinder` is what makes `POST /admin/config` all-or-nothing:
  every key's `check` runs before any `commit`, commits run in `ConfigPhase` order, and a
  refused snapshot leaves the version and every component unchanged. Refusals and invalid
  bodies are audited and counted
  (`tinyrpc_admin_config_apply_total{outcome=…}`, `tinyrpc_admin_config_version`), the
  governance sheds are published (`tinyrpc_rpc_peer_shed_total{reason=…}`,
  `tinyrpc_rpc_identity_shed_total`), and
  `tinyrpc_rpc_governance_builtin_wired{link=…}` reports whether each built-in link is
  installed, the zero included. Documented in
  [`docs/config_spec.md`](docs/config_spec.md) and [`docs/security.md`](docs/security.md).
- `governance::LoadBalancer` is safe to share between threads: one mutex guards the node
  table and the strategy state, and node health, latency and attempt counters are atomic,
  so a selection may be settled on a thread other than the one that made it. `pick()` is
  called with that mutex held and must not call back into the balancer, which is not
  recursive. `BackendNode::zone()` returns the string by value and a node is move-only, so
  a registry may move a replica between zones while a selection reads it.
- Compression and TLS are default capabilities on all ten platforms declared by
  `cmake/support_matrix.json`: `TINYRPC_ENABLE_COMPRESSION` and `TINYRPC_ENABLE_TLS`
  default to `ON` (including Windows and Cygwin), and TLS-enabled builds always bundle
  both OpenSSL and mbedTLS with runtime provider selection through
  `TINYRPC_TLS_PROVIDER`. `TINYRPC_DEPS_USE_SYSTEM=ON` remains the explicit
  whole-package system-library packager mode; the old per-backend build selector and
  TLS-only system-library escape hatch are removed.
- The default delivery of the core is a static archive. A consumer that only links
  `tinyrpc::tinyrpc` no longer re-parses 32k lines of header per translation unit;
  `rpc_server.hpp` alone was 4.4 s to include. Nothing in the public API changed, and the
  compiled-core Conan package now carries `libtinyrpc.a` and keeps compiler/build-type
  settings in its `package_id` — an archive is a binary a consumer must not mix across
  compilers or build types; only the pure header-only combination clears those settings.
- `TINYRPC_LOG_DISABLE` and `TINYRPC_ENABLE_REFLECTION` are `PUBLIC` on the core target
  instead of `INTERFACE`. With the bodies inside the archive, an `INTERFACE`-only define
  would have compiled the archive with the switch off and the consumer's headers with it on.
- Coverage is measured over `include/tinyrpc/` **and** `src/config/`: a body that moves out
  of a header is still the library's code, and leaving it out would make moving one improve
  the number by forgetting it.
- `TINYRPC_ENABLE_REFLECTION` defaults to on. The first question a new server is asked is
  what it can be called with, and a build that can only answer after a rebuild is discovered
  by reading the caller's source instead. The handler is header only and registers one more
  service, so what a default build keeps is the code of a handler nobody calls;
  `-DTINYRPC_ENABLE_REFLECTION=OFF` still removes it and answers `SERVICE_NOT_FOUND` exactly
  as a build without the handler always has. The test build pins the option on regardless,
  so the handler's coverage cannot depend on how the library was configured.
- `HTTP2_MAX_STREAM_BODY_SIZE` is 6 MiB instead of 4 MiB, so the per-stream budget and
  `GRPC_MAX_MESSAGE_SIZE` (4 MiB) no longer coincide: a message at the limit plus its
  framing always fits in the stream that carries it, and the two limits can be tuned
  independently. The message bound is now enforced on the server as well -- once when the
  five byte prefix declares a length the stream cannot complete, and again in `dispatch` on
  the assembled body -- rather than only inside the prefix parser.
- The HTTP/2 endpoint rejects frames a cooperative peer would never send: a client stream id
  that is even or does not increase, a second HEADERS on a stream, DATA or WINDOW_UPDATE on
  an idle stream, and DATA after the peer's END_STREAM are now connection or stream errors
  instead of being tolerated.
- The HTTP/2 layer's constants are spelled the way the rest of the project spells a
  constant: `FLAG_END_STREAM`, `FRAME_HEADER_SIZE`, `CLIENT_PREFACE`, `GRPC_PREFIX_SIZE`,
  `SETTING_MAX_FRAME_SIZE`, `HTTP2_ALPN` and their neighbours replace the header-local
  `k`-prefixed names in `http2/frame.hpp`, `http2/grpc.hpp`, `http2/hpack.hpp`,
  `http2/{server,client}.hpp` and `http/protocol_mux.hpp`. A limit now reads the same
  wherever it is declared, whether it sits in `constants.hpp` or beside the code that
  spends it.
- The unreleased TLS provider ABI stays at version 1 with `negotiated_alpn` included
  in the single v1 schema; the loader requires exact `abi_version` equality and has no
  legacy descriptor fallback.
- `HttpServer` and `Http2Server` expose `prepare()` and `adopt(transport, preloaded)` plus
  `feed()`, and the HTTP/2 endpoint gained `route_prefix()` with longest-prefix resolution.
  Together these let a listener that has already read a connection's first bytes hand it to
  a server that has not opened a socket of its own, which is what the mux does.
- `DnsRegistry::snapshot()` answers the table as of the last poll instead of re-resolving on
  the calling thread. It is the view subscribers have been told about, so a client that reads
  the table and one that follows deltas cannot disagree, and neither pays a lookup; `open()`
  is the only step that blocks.
- An admin audit record names the identity behind the request instead of the constant
  `admin-plane`, and carries the role that acted in its detail; `GET /admin/status` reports the
  names and roles in the table in force, never the tokens.

- The retry backoff no longer spends the caller's deadline. `FrameMetadata::deadline_unix_ms`
  is compared with the clock before every wait, and a pause that does not fit in the time
  left ends the retries, so a call with a 100 ms budget answers with its error at 100 ms
  instead of handing it back 150 ms late. `RetryPolicy::honour_deadline` turns the rule off
  for a link whose calls never set a deadline.
- The unit-test matrix compiles through ccache. Six jobs recompile the same 82 translation
  units on every run while a change touches a handful of them, and the sanitizer build was the
  longest job in a round — 353s to 544s across seven consecutive runs of identical work, of
  which the tests themselves are 30s to 40s. A cache entry per `(toolchain, mode)` is restored
  by every run and written only by a push to main, so a review round restores and uploads
  nothing; `scripts/build.sh` puts the launcher in front of the compiler whenever ccache is
  installed and stays a no-op elsewhere, and `iwyu` and `fuzz` keep their own front ends
  because theirs are not the compiler's.
- A documentation-only pull request no longer builds anything. A new `changes` job
  classifies the diff — Markdown, `docs/`, `LICENSE` and `THIRD_PARTY_NOTICES.md` are
  documentation, everything else is code — and the build gates skip their build steps when
  only documentation moved. The jobs still run and still report, which is the difference
  between this and `paths-ignore`: a workflow that never starts produces no check run, and
  a required check that never reports keeps a pull request unmergeable forever. The
  classification is pessimistic on purpose: an unrecognized path counts as code, and a diff
  that cannot be taken, or comes back empty, builds everything.
- clang-tidy runs as two shards, `clang-tidy (1/2)` and `clang-tidy (2/2)`. `scripts/tidy.sh
  --shard i/n` keeps the units where `cksum(path) % n == i-1`, a partition that is stable
  across runs and independent of the order the compile database lists the units in, so the two
  jobs together cover exactly what one job covered and neither checks anything twice.
- An analyser run no longer compiles the tree it analyses. `scripts/tidy.sh` builds only the new
  `tinyrpc_idl_generated` target — the IDL fixtures have to exist or every includer reports a
  missing header — because the compile database comes from configure and clang-tidy never reads
  an object file. Compiling all of it was the largest single line item in the job, about two
  minutes of a five-minute shard; what was 8m30s as one job is now roughly 3m30s as two, with a
  fallback to the full build for a tree that does not declare the target.
- The apt block every job repeated is one composite action, `.github/actions/setup`, which takes
  the package list as its input. The two third-party repositories are still dropped before
  `apt-get update`, a flaky index is still tolerated, and each job still names only what it
  needs; ten copies of the same six lines became ten one-line calls, so changing a package or
  moving off the `ubuntu-24.04` image is one edit instead of ten.
- The fuzz gate runs one job per entry point instead of one job looping over all of them.
  `fuzz-targets` reads the names through `scripts/fuzz.sh --list-targets`, which parses them out
  of `fuzz/CMakeLists.txt`, and the matrix is `toolchain × target`. Each target keeps its four
  engine threads and its sixty seconds, so what a target is given per run is unchanged and the
  wall clock becomes one window instead of the sum of five; the trade is runner minutes, not
  fuzzing done. A matrix that parsed to nothing fails the job that builds it rather than
  checking nothing.
- A pull request now runs clang-tidy over the translation units it reaches rather than over
  all of them. `scripts/tidy.sh --changed --base <sha>` walks the include graph: a unit is
  kept when its own source changed, when it includes a changed header, or when it reaches a
  changed header through another header, so editing `include/tinyrpc/util/buffer_view.hpp`
  still brings in the units that only inherit it two headers down. A change to
  `CMakeLists.txt`, `.clang-tidy`, the script itself or an IDL document makes the script
  report the full pass instead, because each of those re-aims every unit at once. A push to
  main, and a pull request whose base commit is not in the clone, also take the full pass,
  so the narrowing costs wall clock and never coverage.
- A reply and a stream message now leave from the buffer the handler already filled. The
  frame is written as a prefix queued in the connection plus the body where it lives, in one
  scatter write, so the common path copies no payload at all; only a blocked or short write
  falls back to copying the unwritten tail into the backlog. `Transport::write_scatter` is
  the new seam, and a transport without scatter support of its own writes each part in
  order.
- Over TLS a frame below 1 KiB still leaves as one record: the record layer merges the parts
  first, because a copy that small is cheaper than a second record's header, tag, cipher call
  and send. A larger body keeps its own records rather than being copied to save one.
- Stream messages travel compressed as well. A `STREAM_MESSAGE` at or above
  `RPC_COMPRESSION_MIN_PAYLOAD_SIZE` is squeezed when both sides advertised the feature bit,
  on the way out of `send()` and on the way into `recv()`, and the frame's `COMPRESSED` flag
  says so. The window keeps counting the plain bytes, so a compressed stream is flow
  controlled exactly like a plain one; a message that does not shrink is sent as it is, and
  a compressed frame of any other type on a stream is refused.
- An audit record now says who acted and from where (#118). `audit::Record` carries `role`,
  `token_id`, `peer` and `config_version` beside the existing fields, `method` holds the verb
  and path together, and the `role=` text that used to be appended to `detail` is gone because
  a field does the job. A refused credential is recorded with caller `anonymous` and scope
  `admin.auth`; a refusal of the CSRF guard is `admin.csrf`. One refusal episode writes one
  line, not one per attempt, so a guesser cannot flush a bounded ring.
- `GET /admin/status` reports the credential table as data (#118): each identity's name, role
  and the id and validity window of every token it holds, so "which key is in use" and "which
  key expires before the rotation ends" are answerable from the plane. Secrets stay unrendered.
- The Linux matrix runs x86-64 only, and include-what-you-use gained the narrowed pass
  clang-tidy already had (#118). `scripts/changed_tus.py` answers "which translation units does
  this change reach" for both gates -- fixing the one hop the previous bash walk could not
  follow, a nested header included by bare name -- and `scripts/iwyu.sh --changed` replays the
  recorded compile command of each selected unit, so flags, mappings and the version gate stay
  the build's own. A change the walk cannot judge falls back to the full pass, and every push
  to main takes it.

### Fixed
- The IDL generator no longer dereferences a message type that is not there (#190): three sites
  spelled out `message_type->name` - a plain `MESSAGE` field in `to_message` as well as in
  `from_message`, and a map's message value in both directions - so a `Schema` assembled or edited
  by hand crashed `idlc` instead of reporting the problem. The parser cannot produce one, since
  `resolve_type` answers `IDL_UNKNOWN_TYPE` first. The emitters now check every field once, before
  anything is written, and return `IDL_UNKNOWN_TYPE`.
- A map entry that omits one of its two halves decodes to that half's default (#190): an entry
  carrying only a key and no value used to reach the generated conversion as a null message and
  dereference it, which a peer could trigger with a single entry: one entry that carried only
  its key under a `map<string, EntryMeta>` killed the decoding thread. The value-less entry now
  reads as a
  default-constructed nested message, matching how protobuf fills a missing map value, and a
  keyless entry (which already read as the default key) joins the entry keyed by that default
  under the last-wins rule. Both are pinned by tests; `docs/codec_spec.md` states the rule.
- An IDL `import` can no longer leave its tree (#190): the loader joined paths but confined
  nothing, so `../../../../etc/passwd` in a document handed to it came out as `/etc/passwd` and
  was read. `parse_idl_file` now confines every import to the directory of the entry file, and a
  request that climbs out of it - or that starts at the filesystem root - is
  `IDL_IMPORT_FAILED`. A tree wider than one directory states its root with the new
  `LoaderOptions::import_root`, which `idlc` takes as `--import-root`, and the boundary is also
  available on its own as `resolve_import_path_within`. This changes behaviour: a schema that
  reached a sibling directory through `../` fails under the default root until the caller names
  the wider one. The check is textual, so a symlink below the root is still followed.
- The per endpoint in-flight counter moves by an atomic read-modify-write (#190): the three
  sites that write it - dispatch, the async completion and the inline reply - used a store of a
  load, which only holds while one thread writes. Nothing about today's behaviour changes (they
  all run on that endpoint's reactor), but `RpcServer::inflight_requests()`, the graceful
  shutdown drain predicate and the basis of the method quota no longer rest on that accident.
- An uncompressed request that does not fit the byte budget is refused before it is queued
  (#190): the check a compressed frame gets against its block's declared size now also applies to
  the payload that arrives plain, which is what makes
  `SERVER_MAX_INFLIGHT_BYTES_PER_CONNECTION` a ceiling rather than an approximation that
  overshoots by up to one frame. The request is answered `OVERLOADED` and the connection stays
  open, the same as a full window; no refusal reaches a handler.
- A peer that pipelines frames no longer has its connection closed for it (#190): `Connection`
  decoded only once the socket ran dry, so one burst had to fit in the read buffer, and the bound
  it enforced - twice `RPC_FRAME_MAX_TOTAL_SIZE` - is what two legal frames back to back reach.
  The buffer is now decoded at the bound, and a full in-flight window leaves the surplus bytes in
  the kernel instead of reading them into a buffer nothing may consume.
- A compressed request is refused on the size its block declares, before it is inflated (#190):
  `codec::Compressor::declared_size()` reads the claim out of the block header - the zstd frame
  header, the four byte length lz4 already writes, the gzip trailer's ISIZE - without decoding
  anything, and `RpcServer` checks it against `SERVER_MAX_INFLIGHT_BYTES_PER_CONNECTION` before
  it allocates. A request bigger than what is left of the budget is answered `OVERLOADED` with
  the connection left open, a stream message takes its stream down with `RESOURCE_EXHAUSTED`,
  and `LIMIT_EXCEEDED` from the decoder now means the budget refused it rather than the peer's
  framing being unreadable. A peer used to be able to spend 8 MiB of allocation and
  decompression on the reactor from a few KiB of wire before any budget applied; the expansion
  can no longer outgrow the room the frame is charged to. Adding the method to
  `codec::Compressor` is a source break for a backend outside this tree.
- A field's message teardown no longer stops the build on gcc 11 (#186). The value storage holds a
  `std::string` and the nested message it owns in the same bytes, and libstdc++'s string keeps a
  pointer to its own small buffer there, so the delete inlined from `~unique_ptr()` read as freeing
  an interior pointer: `-Wfree-nonheap-object` at `-O3` on the one branch that ends an owned
  message, which is what refused the build on ubuntu-22.04 and centos-stream-9. The teardown now
  runs in a frame of its own, and the storage keeps the one representation's worth of bytes it is
  held to.
- The required-gate check reads `abandoned` the way it reads `cancelled`: a reusable workflow
  call whose legs were torn down reports the second word, and the gate counted it as a code
  failure. Both words now send the gate to the jobs API to ask whether any job under it began a
  step. A leg whose jobs all ended before one did is a pool fact: the gate stays green and the
  summary names the verdict it still owes. A leg that ran stays red, and an answer that lists no
  job for the gate stays red too, because an unreadable answer is not an acquittal.
- The async worker pool keeps its books under the lock that stops it (#173). `submit()` read the
  admission flag and then pushed, so a stop that landed between the two lost the task it had just
  answered for, and the pending count was a separate pass that could wrap when a task was rejected
  after being counted. Admission and counting now happen in the same critical section as the
  decision to stop, `start()` is refused while workers exist, and the stopping flag is set once
  rather than cleared on the way out. A pool whose `stop_for()` deadline passes is retired instead
  of leaked: `park_pool` used to keep that pool -- and every worker inside it -- alive for the rest
  of the process, so one handler that never returned pinned a pool forever. The pool state now
  lives in a block the last worker releases, the pool object can be destroyed while that worker is
  still inside caller code, `start()` answers `THREAD_POOL_NOT_RUNNING` from then on, and what a
  handler that never returns costs is that one thread.
- A stream's handler is reachable by the shutdown that cancels it (#173). The gRPC bridge handed a
  `ServerStream::State` to its handler without registering it where `cancel_all_streams()` looks,
  so a stop could not wake a handler parked in the transport and had to wait out the grace period;
  the state is tracked for the life of the call and the cancellation reaches the transport the
  handler is waiting on. A settled stream also stops hanging: `recv()`, `send()`, `finish()` and
  `fail()` answer `RPC_CANCELLED` once the call has settled, and the state drops its reactor, so a
  handler that outlives its stream cannot follow a freed pointer.
- A request whose message is empty is sent uncompressed (#174). `http2::Client` compressed
  whatever it was handed once `request_compressor` was set, and every compressor in this tree
  refuses an empty input, so a call whose message was zero bytes failed on the caller's side
  before a byte reached the wire -- which is what the grpc-go leg of the interop harness caught,
  since gRPC's own empty request is legal. The prefix flag, not the `grpc-encoding` header, is
  what a peer reads per message, so an empty message now travels as it is.
- A transport that moved no bytes now says why in its own words (#149). `Transport` gained
  `last_status()` (an `IoStatus`, or nothing when the socket's error code is the only source
  of truth) and `TlsTransport` fills it for every read, write and scatter write, so a
  handshake that is merely waiting is `WOULD_BLOCK` instead of a broken stream; on Winsock,
  where the code read was `WSAGetLastError()` and a silent transport left it at `0`, the old
  path classified "wait for the handshake" as `IO_ERROR`. Both HTTP clients and
  `net::internal::ReactorIoDriver` now classify through the transport first, which also
  repairs every RPC channel that rides the driver.
- Both HTTP/2 ends refuse a TLS handshake that settled on an ALPN other than `h2` before
  they write a frame, with the new `TLS_ALPN_MISMATCH` code: `http2::Client` no longer sends
  the preface over a protocol it did not agree on, and `Http2Server::adopt` no longer creates
  a connection (and answers SETTINGS) for one. An empty ALPN is still admitted, so h2c and a
  peer that names nothing keep working; requiring `h2` on a TLS listener is left to #150.

- A throwing HTTP handler no longer takes the server with it, and the server's count of
  answers in flight is balanced again: only handler-served requests were counted while
  every answer paid one back, so a 404 or an `OPTIONS` request wrapped the unsigned total
  and `drain()` waited out its whole grace period for responses nobody owed.
- An HTTP connection that ended was unregistered from the reactor but left in the
  connection map until some later accept ran the reaper, so `connection_count()` kept
  reporting a peer that had already seen EOF; the idle timer and `stop()` also
  unregistered the same descriptor twice. Teardown is now one path per connection.
- `ClientStream::close()` hands the connection and the attempt back. Closing a stream
  settles its outcome once, returns the pooled lease and spends the handle, so `valid()`
  turns false and a later `send()`/`recv()`/`finish()` answers `CONNECTION_CLOSED`
  instead of writing on a stream that was already over. Before this, the lease stayed
  with the destructor, so a caller that closed and kept the handle held a pool slot and
  its share of the connection budget for as long as the handle lived — a pool with one
  connection could not serve the next stream.
- Every selection now closes its attempt on every way out of a call. An attempt is
  opened when the balancer returns a node and was previously closed only by a success or
  a backend failure; an open breaker, a pool out of local capacity, a request the peer
  rejected or a stream the caller abandoned left the count raised, so a latency-aware
  strategy (P2C) counted the node as busy until the 60 s idle reset and `inflight()` never
  returned to zero. `governance::AttemptGuard` closes the count structurally, and a
  refusal still says nothing about node health: it returns the count without isolating a
  node or moving the shared breaker.
- A retry recreates the connection it lost. Connecting and version negotiation moved
  inside the attempt, so a peer that hung up no longer ends a repeatable call with
  `IO_ERROR`: the repeat dials again on the same channel, which before this left the
  transport empty and the retry with nothing to send on.
- Handler and interceptor exceptions no longer escape the RPC dispatch boundary. A
  synchronous, async or stream handler that throws is logged and answered
  `INTERNAL_ERROR` (a stream gets one `STREAM_END`), a refusal path still runs the
  completion hooks, and `shutdown(grace)` retires the calls it can no longer wait for as
  `RPC_CANCELLED` instead of leaving their slots and deadline timers behind.
- A stream's deadline timer is cancelled at every exit instead of staying on the wheel. A
  timer that fired after the stream had ended could reach `drop_stream()` with a request
  id the peer had already reused for its next stream on the same connection and end that
  stream instead; the callback now checks the settled state first. Stream metrics, the
  audit line and the limiter slot are recorded at settlement rather than when the handler
  eventually returns.
- The protocol mux no longer closes a refused connection before rolling back the counts it
  raised for it. `HttpServer::adopt` and `Http2Server::adopt` take the transport by reference
  and leave it with the caller on a refusal, so `http1_connection_count()` drops and
  `refused_connection_count()` rises before the peer can observe the close; previously a peer
  fast enough to read the closed socket could still find the connection counted as adopted,
  which made `ProtocolMuxAttachTest` fail intermittently under the sanitizers.
- HTTP/2 header blocks from real gRPC clients decode again. The HPACK decoder treated any
  byte with bit 5 set as a dynamic table size update, so a literal field that indexed a name
  above 31 -- grpc-go sends `user-agent` as `0x7a` -- was read as a resize and the rest of
  the block fell out of sync, ending in `GOAWAY COMPRESSION_ERROR`. Only the `001xxxxx`
  prefix counts as a size update now, with fixtures covering all four representations on
  both sides of index 32.
- A gRPC handler that throws on the HTTP/2 endpoint now gets an `INTERNAL` reply
  instead of unwinding through the connection loop and terminating the server. The
  exception is logged and counted in `error_count()`, while the HTTP/2 connection
  remains usable for subsequent calls.
- HTTP/2 flow control now enforces the peer-visible receive windows on DATA and checks
  every window update for overflow. DATA beyond the connection or stream window ends
  the connection with `FLOW_CONTROL_ERROR`; a connection-level window overflow sends
  `GOAWAY`, while a stream-level overflow resets only that stream. `SETTINGS`
  `INITIAL_WINDOW_SIZE` changes may drive a stream window negative but cannot grow it
  past `2^31-1`, and accepted DATA returns receive credit so bodies larger than the
  initial window keep flowing across batches. A `WINDOW_UPDATE` for an open stream
  before its response is ready no longer flushes empty trailers and closes the stream.
- HTTP/2 frame validation now follows the frame definitions. `PADDED` is read only on
  `HEADERS` and `DATA`: the same bit on a `CONTINUATION` frame is an undefined flag and
  is ignored instead of eating HPACK bytes as a padding length. `DATA` padding is
  stripped from the request body while still counting against both receive windows, and
  padding longer than its frame ends the connection. `PRIORITY` frames are checked for a
  stream identifier, a five byte length and a dependency that is not the stream itself;
  a wrong length or a self dependency resets only that stream, and the header block of
  a `HEADERS` frame that names itself as its own dependency is still decoded before the
  reset, so the HPACK dynamic table stays in sync. A `PING` on a stream is a connection
  error.
- A gRPC unary call now has to carry exactly one message. Bytes after the one the
  five byte prefix describes used to be ignored; they are now refused with
  `INVALID_ARGUMENT` before the handler runs. Reply metadata that is not a valid
  header field -- an uppercase or empty name, a pseudo-header, a connection-specific
  field, a value with a line break or padded with spaces -- is dropped with a log
  line and a count in `error_count()` instead of putting a malformed header on the
  wire, and the endpoint's own `content-type` and status fields cannot be overridden
  from metadata. `grpc-message` is percent-encoded as the gRPC wire format asks
  (`\n` as `%0A`, `%` as `%25`), so a client that decodes it reads the text the
  handler wrote instead of a `?` placeholder; the trailer stays capped at 128 bytes
  on the wire.
- HTTP/2 connections now carry a frame budget per RFC 9113 section 10.5. PING, SETTINGS,
  zero length frames, CONTINUATION and PRIORITY frames are counted per connection and
  per window (60 seconds by default); a peer that spends one of these budgets is closed
  with `GOAWAY ENHANCE_YOUR_CALM` and a log line naming the budget instead of being
  answered again. Acknowledgements are exempt, and `Http2Server::Options`
  `frame_budget_window_ms` sets the window length.
- The HTTP/2 client reads the frames a gRPC server may legally send that the server in
  this tree does not: a response header block split across `CONTINUATION` frames is
  reassembled before it is decoded, with the same per block fragment bound as the server
  and a refusal of anything but `CONTINUATION` inside an open block; `DATA` padding is
  stripped from the reply body; `grpc-message` is decoded from its percent encoding so a
  caller reads the text the handler wrote; a `WINDOW_UPDATE` that would grow a send
  window past `2^31-1` and `DATA` on a stream the client did not open end the call
  instead of being accepted. The checked window arithmetic now lives beside the frame
  helpers and is shared by both ends.

- Windows and Cygwin TLS/compression packaging now works end to end: TLS sockets use
  `NativeSocket`/Winsock error mapping and `ProtocolMux` drains driver-buffered bytes
  before switching protocols so ALPN h2 survives the handoff on IOCP. CI covers
  compression and TLS on Windows MSVC/MinGW/Cygwin and all supported POSIX platforms.
- `RpcChannel::close()` no longer races with the call that is still using the connection.
  The teardown reset the transport and the socket without a lock, while a sender held
  `send_mutex_` and dereferenced the same `unique_ptr` — a data race that ThreadSanitizer
  reported on the failure path of a multiplexed call (`unique_ptr::_ptr()` against
  `unique_ptr::reset()`), and a use-after-free one allocation away. A read or a write now
  takes a reference to the stream under a short connection lock and blocks in the syscall
  with that reference, so a teardown on another thread releases one nobody is standing on;
  the owned pointer became a `shared_ptr`, and the negotiated version and peer feature bits
  are published under the same lock so a reader sees them as one answer. `close()` itself
  takes only that lock and can therefore be called from every failure path, including the
  one that already holds the send lock. The read buffer is no longer cleared there: it
  belongs to whoever holds the read role, and the next connect discards it.
- The documents no longer describe a tree that is two releases old. `docs/security.md`
  said there was no TLS, that streaming and ping were unimplemented, that handlers only
  ever ran on the reactor thread and that admin changes left no audit trail; all four are
  in the tree, and each entry now says what exists and what it still does not cover — TLS
  is opt-in and is not bound to the credential a call carries, keepalive is negotiated but
  never probed, the handler pool is opt-in and cannot preempt a slow handler, and the audit
  ring is in memory and names no principal. `docs/design.md` had the same drift (TLS "not
  planned", `HttpClient` without reuse, resolution or TLS), and the README inventory
  listed neither the transport seam, the server-side interceptor chain, the dispatch
  pools, nor `/admin/status`, `/admin/drain` and `/admin/audit`.
- A second `STREAM_START` for an id that is still open is ignored. The server used to
  replace the entry for that id, so the first stream kept running with nobody left to
  answer it and the id silently pointed at the new state. The id now belongs to the
  first start until it ends, which is what the peer's own view of the ids assumes.
- The frames a version does not allow at this point in a session are now pinned by
  tests instead of by convention: an unknown message type, a compressed control frame
  and a stream message that carries routing all close the connection, while a
  `STREAM_MESSAGE`, `STREAM_END`, `STREAM_WINDOW_UPDATE` or `STREAM_CANCEL` for an id
  that was never opened is dropped and the session keeps serving.

- `TlsTransport` answered "try later" for a socket that had already died. A send failure
  while the handshake was producing bytes was dropped instead of being recorded, so the
  connection kept its write interest and handed the next frame to the same dead peer. The
  failure and its `errno` are now kept, and every later `read()`, `write()` and
  `write_scatter()` reports it as an error rather than as back pressure.
- A failed HTTP/2 connection now finishes its ending instead of dropping it (#118).
  `fail_connection()` queued the GOAWAY, flushed once and closed whatever the flush returned,
  so a peer that was not reading -- the state a frame-budget burst leaves behind, its own
  acknowledgements filling the socket -- saw a bare EOF with no reason. The connection stays
  registered for its write side until the queue drains or `HTTP2_GOAWAY_FLUSH_GRACE_MS` runs
  out, and the idle sweep reclaims a peer that will not read with a warning naming it. The
  re-arm is write-only on purpose: a level-triggered readable socket nobody reads wakes the
  reactor on every turn, which would turn the grace into a spin.
- A stream server's `stop()` can no longer wait forever (#118). A `STREAM_START` admitted
  between the sweep of open streams and the pool join was registered into the emptied table,
  dispatched, and parked in `recv()` with nothing left to fail it, holding the join until the
  stream's own deadline. Registration is now closed inside the same critical section that
  sweeps, a refused start is answered `OVERLOADED` without dispatching a handler (`start()`
  reopens registration), and the join itself is bounded by
  `ThreadPool::stop_for(THREAD_POOL_STOP_GRACE_MS)`: a pool that does not come back is
  reported and kept alive rather than joined, because its detached threads still point at it.

### Changed
- A request this server serves mints its own span id and records the caller's as its parent
  (#190), instead of both sides of one hop sharing the caller's id. The equality a collector
  used to see between client and server becomes a parent link, which is the shape a W3C trace
  has, so `server.parent_span_id == client.span_id` and the two ids differ. The in-process
  entry — what the gRPC bridge hands a call to — exported no span at all before: it now starts
  one from the ids the transport delivered and exports it with the status the call returned.

## [0.9.0] - 2026-12-14

The first release a consumer can pin. Before this the tree carried `0.1.0` in CMake
only, had no tag, and no changelog, so there was nothing to state compatibility
against; from here the header tree, the packaged CMake config and the tag all report
the same number.

### Added

**Transport and protocol**

- Frame codec with a fixed 20 byte header, hard limits on total frame size, payload
  size and name lengths, layered validation before the payload is read, and
  `RpcStatus` mapping for every failure.
- Edge triggered epoll reactor with `eventfd` wakeup, bounded read and write buffers,
  inline writes with `EPOLLOUT` fallback, and per-connection incremental decoding.
- Multi reactor server: one listener, connections handed to reactors round robin, one
  immutable service table behind an atomic pointer.
- Protocol negotiation on connect: version range plus feature bits in the `PING`
  payload, negotiated once per connection.

**Streaming**

- Server, client and bidirectional streams over `STREAM_START` / `STREAM_MESSAGE` /
  `STREAM_END`: blocking `recv` / `send` / `finish` / `fail` / `cancel`, half close in
  either direction, per connection and per stream byte caps, bounded receive queue and
  a deadline timer.
- Mixed services (`register_mixed_service`) that answer unary calls and stream under
  one service name, and generated stubs that bind streaming methods through
  `register_with`.
- Streams run the same interceptor chain as calls, take one rate limiter token, hold a
  pool lease for their lifetime, and report their outcome to the breaker and the
  balancer when they close.

**IDL and code generation**

- Hand written IDL lexer and recursive descent parser for `package`, `message`,
  `enum`, `service`, `map<K, V>`, `oneof`, field options and `stream` markers, with two
  phase descriptor construction and typed validation errors.
- Descriptor driven message codec covering all scalar types, nested messages, packed
  and unpacked repeated fields, maps and oneof, with unknown field skipping and limits
  on depth, element counts and string size.
- `idlc` emits typed structs, client stubs, server interfaces and dispatchers, and a
  built-in reflection service is available behind `TINYRPC_ENABLE_REFLECTION`.

**Security**

- TLS record layer with two backends — OpenSSL and mbedTLS — both built into the
  binary when the switch is on, with the backend chosen at run time by configuration
  or by name through the provider registry. Mutual TLS is supported
  (`TINYRPC_TLS_REQUIRE_CLIENT_CERT`, `TINYRPC_TLS_VERIFY_PEER`).
- Optional TLS on the admin plane as well as the RPC plane; a non-loopback admin bind
  requires TLS or an explicit plaintext opt-in.
- Authorization and audit: per-method identity checks, an audit trail that records
  caller identity, method and outcome, and a bearer token guard for the admin plane.

**Governance**

- Rate limiter (token bucket with fractional cost), per-identity quotas, per-service
  worker isolation, and accept weighting driven by reactor load.
- Circuit breaker with a single half-open probe, backend health isolation with timed
  recovery probes, and round robin, random and smooth weighted round robin selection
  under a node count cap. Least-in-flight, latency EWMA and consistent hashing are not
  implemented yet, and neither is zone or locality awareness.
- Payload compression: zstd, lz4 and gzip behind `TINYRPC_ENABLE_COMPRESSION`, selected
  per request with a size threshold, plus decompression limits.

**Observability and operations**

- Counter / gauge / histogram registry with Prometheus rendering, published from the
  server and labeled by listening endpoint.
- Tracing: one span per request, a trace-id hash sampler, `LineExporter`, a hand encoded
  OTLP/HTTP exporter, and a batching exporter on its own thread with a bounded queue.
- Admin HTTP plane with `/health`, `/ready`, `/metrics` and `GET` / `POST`
  `/admin/config` (allowlist, range validation, read-only keys, versioned snapshots and
  a change callback), plus a `/ready` probe that turns `503` as soon as `drain()`
  begins.
- Service discovery: `FileRegistry` (mtime-triggered reload) and `DnsRegistry`
  (periodic re-expansion), both publishing added / removed / reweighted deltas to
  watchers.
- Synchronous HTTP client with chunked response framing, `Content-Length`, keep-alive
  reuse, DNS resolution through the shared resolver and an optional TLS context; the
  admin HTTP server serves several requests per connection with an idle reaper.

**Runtime**

- Async logger on a bounded multi-producer lock-free queue with batch drains, atomic
  level hot swap, size based rotation, and a `TINYRPC_LOG_DISABLE` no-op build.
- Thread pool with soft growth, idle reclaim, fast failure on a full queue and
  per-pool metrics; fixed block memory pool with double-release detection; move-only
  connection pool leases; hashed timing wheel.
- Request payloads are pinned rather than copied out of the connection read buffer
  (`Buffer::pin`), so a worker reads the bytes the socket read; a lender detaches when
  it needs to compact or grow under a live share.

**Packaging**

- `conanfile.py`: a Conan 2 recipe for the header-only core. It reads the version out of
  `include/tinyrpc/version.hpp`, rejects any `os` other than Linux in `validate()`,
  switches off tests, benchmarks, fuzz, `idlc`, compression and TLS, packages through the
  project's own `install()` rules so a Conan consumer and a CMake consumer get the same
  files, and pins `CMAKE_INSTALL_LIBDIR` to `lib`.
- `scripts/check_conan.sh` and `scripts/conan-consumer/`: create the package, resolve it
  from a generated `conanfile.txt`, build a consumer against
  `find_package(tinyrpc 0.9 CONFIG)`, run it, and assert the installed layout — headers,
  CMake config and version file, the license — and that the package carries no archives.
  A Conan job in CI runs this on every change.

### Changed

- Project version is `0.9.0` and is read by CMake from `include/tinyrpc/version.hpp`,
  so the installed `tinyrpcConfigVersion.cmake` cannot disagree with the headers.
- `project(tinyrpc VERSION ...)` no longer hardcodes a number; the header is the single
  source of truth, and `scripts/check_version.sh` holds the changelog and the release
  tag to it.

### Known limitations

This release is pre 1.0 and is honest about what is missing. There is no HTTP/2 and no
gRPC interop, so `grpcurl`, Envoy and service meshes cannot talk to it; there is no
second language SDK; the platform is Linux only (epoll, POSIX); and there is no soak,
fault injection or benchmark-threshold gate in CI, only the unit, sanitizer, fuzz and
static analysis jobs that exist today.

Packaging is partial on purpose: a Conan 2 recipe ships and CI builds and consumes it, but
it carries the header-only core without compression or TLS, and it is not published to any
Conan remote, so a consumer still runs `conan create` against the tag. There is no vcpkg
port. docs/release_policy.md states the boundary.

[Unreleased]: https://github.com/gardonkoo/tinyrpc/compare/v0.9.0...HEAD
[0.9.0]: https://github.com/gardonkoo/tinyrpc/releases/tag/v0.9.0
