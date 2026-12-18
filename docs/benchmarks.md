# Benchmarks

How tinyrpc is measured, on what hardware, and what the numbers mean.
The tables are a snapshot produced by the CI `benchmark` job from
`scripts/bench_gate.py`; regenerate them with the command documented below
instead of editing numbers by hand.

## Methodology and results

`scripts/build.sh bench` builds and runs two google-benchmark executables:

- `tinyrpc_bench` — codec primitives (varint, frame encode/decode).
- `tinyrpc_rpc_bench` — end to end unary RPC over a loopback socket: a real
  `RpcServer` on its own reactor thread, a real `RpcChannel` (and a
  `ConnectionPool` variant) on the calling thread, real request/response frames.

```bash
cmake -S . -B build/gcc/bench -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_BENCHMARK=ON
cmake --build build/gcc/bench -j
./build/gcc/bench/bench/tinyrpc_rpc_bench --benchmark_min_time=0.1s
```

The RPC benchmark covers three axes:

| Benchmark | Axis | Arguments |
| --- | --- | --- |
| `bm_unary_echo` | payload size vs QPS | 16 B, 256 B, 4 KiB, 64 KiB, 512 KiB, 1 MiB |
| `bm_unary_echo_pooled` | pool acquire/release overhead | 256 B, 4 KiB, 64 KiB |
| `bm_unary_echo_concurrent` | connection count | 1, 2, 4, 8 threads, 256 B payload |
| `bm_unary_echo_reactor_pool` | server reactors (round-robin dispatch) | 1, 2, 4, 8 reactors, 4 clients |
| `bm_unary_echo_pipelined` | in-flight depth vs aggregate QPS | depth 1..1024, 1..16 clients, 1..8 reactors |

`qps` is measured as calls divided by the wall clock time of the loop itself
(the concurrent case sums the per-thread rates), `us_per_call` is its reciprocal
for single threaded cases, and `bytes_per_second` counts request plus response
payload. Numbers are loopback results on the build machine, collected as a
baseline rather than a hard target; every iteration includes two syscall
wakeups (client read, server read), so absolute QPS depends on the box.

Both sides set `TCP_NODELAY`, so a synchronous call costs exactly one loopback
round trip and the ceiling is two syscall wakeups per call. Pipelining removes
that ceiling: with `depth` requests in flight per connection the reactor keeps
decoding while other answers are still on the wire, so aggregate QPS grows with
depth until the server cores saturate.

The `benchmark` job in CI (ubuntu-24.04, 4 vCPU at 2600 MHz, CPU scaling
enabled, 0.2 s per case, median of three repetitions) runs
`scripts/bench_gate.py run --summary "$GITHUB_STEP_SUMMARY"`. The summary is a
Markdown table with the columns `Benchmark | CPU time | Real time | QPS`; the
same table is printed in the job log, and the machine-readable report is
published as the `benchmark-report` artifact. Rows without a request rate (the
codec primitives) show `-` in the QPS column.

The numbers below are a snapshot of that job.

Codec primitives, no socket involved:

| Benchmark | Time | bytes_per_second |
| --- | --- | --- |
| `bm_varint_encode` | 2.17 ns | 2.15Gi/s |
| `bm_varint_decode` | 1.80 ns | 2.58Gi/s |
| `bm_frame_encode` | 6.92 ns | 40.1Gi/s |
| `bm_frame_decode` | 21.9 ns | 12.7Gi/s |

Synchronous unary echo, one call in flight per connection:

| Benchmark | QPS | us_per_call |
| --- | --- | --- |
| `bm_unary_echo/16 B` | 41.5k | 24.1 |
| `bm_unary_echo/256 B` | 27.2k | 36.7 |
| `bm_unary_echo/4 KiB` | 37.9k | 26.4 |
| `bm_unary_echo/64 KiB` | 16.8k | 59.6 |
| `bm_unary_echo/512 KiB` | 3.39k | 295 |
| `bm_unary_echo/1 MiB` | 1.26k | 794 |
| `bm_unary_echo_pooled/256 B` | 32.4k | 30.9 |
| `bm_unary_echo_pooled/4 KiB` | 38.1k | 26.2 |
| `bm_unary_echo_pooled/64 KiB` | 17.1k | 58.6 |

More client threads and more reactor threads, still one request in flight per
connection — this is the ceiling for a request/response caller:

| Benchmark | QPS | Notes |
| --- | --- | --- |
| `bm_unary_echo_concurrent/1 thread` | 32.3k | |
| `bm_unary_echo_concurrent/2 threads` | 66.3k | |
| `bm_unary_echo_concurrent/4 threads` | 120.0k | |
| `bm_unary_echo_concurrent/8 threads` | 120.1k | |
| `bm_unary_echo_reactor_pool/1 reactor` | 121k | 4 clients |
| `bm_unary_echo_reactor_pool/2 reactors` | 132k | 4 clients |
| `bm_unary_echo_reactor_pool/4 reactors` | 211k | 4 clients |
| `bm_unary_echo_reactor_pool/8 reactors` | 345k | 4 clients |

Pipelined echo — the number worth quoting. Depth is per connection, QPS is the
sum over all clients, payload is 256 B unless noted:

| Depth | Reactors | Clients | QPS | Payload |
| --- | --- | --- | --- | --- |
| 1 | 1 | 1 | 33.2k | 256 B |
| 8 | 1 | 1 | 269k | 256 B |
| 32 | 1 | 1 | 847k | 256 B |
| 128 | 1 | 1 | 2.00M | 256 B |
| 512 | 1 | 1 | 3.64M | 256 B |
| 1024 | 1 | 1 | 4.56M | 256 B |
| 512 | 4 | 4 | 8.93M | 1 KiB |
| 128 | 8 | 4 | 11.6M | 1 KiB |
| 512 | 8 | 8 | 11.0M | 1 KiB |
| 1024 | 8 | 16 | 10.8M | 4 KiB |

The peak of 11.6M requests/s comes from eight reactor threads and four client
threads on four vCPUs: 512 requests in flight per client keeps the server busy
without starving it. Sixteen client threads at 4 KiB still reach 10.8M, so
throughput is bounded by in-flight depth and cores rather than by connections —
but every one of these rows includes the loopback client's own cost, since it
runs on the same four cores.

Two caveats. CPU scaling is enabled on the runner, so absolute values move by a
few percent between runs. And 256 B comes out slower than 4 KiB in the
synchronous table: with a single request in flight the cost is dominated by the
two scheduler wakeups rather than by bytes copied, so that pair is a noise
artifact of the runner, not a payload effect — read the synchronous rows as
±10 %.
