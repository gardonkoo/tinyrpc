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
  `ConnectionPool` variant) on the calling thread, real request/response frames. It
  also counts what a generated stub allocates to answer, with no socket in the path.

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

Two cases in the same executable take a generated stub instead of a socket:
`bm_idl_reply_allocations_owned` and `bm_idl_reply_allocations_borrowed` send the same
64-byte `text` and 64-byte `note` through `dispatch_into` and report `allocs_per_reply`
rather than a rate, because the count is what the pair is about and it does not move
with the machine. The only difference between them is `[borrowed = true]` on the note
(see [docs/rpc_usage.md](rpc_usage.md#answering-without-a-copy-a-borrowed-field)). Both
are built only when `idlc` is part of the build, since the service they call is
generated; without the IDL compiler the rest of the benchmarks still build.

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

The numbers below are a snapshot of the `benchmark` job at commit `170b648`
(run [50273410492](https://github.com/gardonkoo/tinyrpc/actions/runs/50273410492)),
rendered from that job's `benchmark-report` artifact.

## Charts

![Unary echo throughput against payload size](assets/bench/unary_qps_vs_payload.svg)

Unary echo throughput against payload size. With one call in flight the curve
tracks the two scheduler wakeups per call, not the bytes copied, which is why the
256 B point sits below 4 KiB.

![Pipelined throughput against in-flight depth](assets/bench/pipelined_qps_vs_depth.svg)

Pipelined throughput against in-flight depth on a single client and a single
reactor: aggregate QPS grows with depth until the server cores saturate.

![Throughput against reactor count](assets/bench/reactor_pool_qps.svg)

Throughput against server reactor count with four clients.

Regenerate the charts from any report with:

```bash
python3 scripts/bench_gate.py chart --report bench-report.json \
    --out-dir docs/assets/bench \
    --label "ubuntu-24.04, 4 vCPU at 2600 MHz, gcc release, 0.2 s per case, median of 3; commit <sha>, run <id>"
```

The renderer takes every number from the report, so a chart can never disagree
with the tables below; it writes deterministic SVG, so regenerating from the same
report produces the same file.

## Results

Codec primitives, no socket involved:

| Benchmark | CPU time | bytes_per_second |
| --- | --- | --- |
| `bm_varint_encode` | 1.34 ns | 3.7 Gi/s |
| `bm_varint_decode` | 1.94 ns | 2.6 Gi/s |
| `bm_frame_encode` | 25.37 ns | 11.7 Gi/s |
| `bm_frame_decode` | 29.33 ns | 10.2 Gi/s |

Synchronous unary echo, one call in flight per connection:

| Benchmark | QPS | us/call |
| --- | --- | --- |
| `bm_unary_echo/16 B` | 84.1k | 11.9 |
| `bm_unary_echo/256 B` | 42.9k | 23.3 |
| `bm_unary_echo/4 KiB` | 59.8k | 16.7 |
| `bm_unary_echo/64 KiB` | 26.0k | 38.5 |
| `bm_unary_echo/512 KiB` | 3.14k | 318.3 |
| `bm_unary_echo/1 MiB` | 1.26k | 794.2 |

| Benchmark | QPS | us/call |
| --- | --- | --- |
| `bm_unary_echo_pooled/256 B` | 43.8k | 22.8 |
| `bm_unary_echo_pooled/4 KiB` | 54.0k | 18.5 |
| `bm_unary_echo_pooled/64 KiB` | 16.3k | 61.3 |

More client threads and more reactor threads, still one request in flight per
connection:

| Benchmark | QPS |
| --- | --- |
| `bm_unary_echo_concurrent/1 thread` | 44.9k |
| `bm_unary_echo_concurrent/2 threads` | 142.7k |
| `bm_unary_echo_concurrent/4 threads` | 186.8k |
| `bm_unary_echo_concurrent/8 threads` | 197.6k |
| `bm_unary_echo_reactor_pool/1 reactor` | 184.8k |
| `bm_unary_echo_reactor_pool/2 reactors` | 223.5k |
| `bm_unary_echo_reactor_pool/4 reactors` | 340.4k |
| `bm_unary_echo_reactor_pool/8 reactors` | 382.4k |

Pipelined echo, depth is per connection and QPS is summed over clients:

| Depth | Reactors | Threads | QPS | Bytes per call (measured) |
| --- | --- | --- | --- | --- |
| 1 | 1 | 1 | 85.2k | 969 B |
| 8 | 1 | 1 | 513.3k | 1057 B |
| 32 | 1 | 1 | 1.21M | 1186 B |
| 128 | 1 | 1 | 2.07M | 1351 B |
| 128 | 1 | 4 | 3.54M | 818 B |
| 128 | 2 | 4 | 5.11M | 452 B |
| 128 | 4 | 4 | 6.53M | 533 B |
| 128 | 8 | 4 | 6.91M | 469 B |
| 512 | 1 | 1 | 2.73M | 1118 B |
| 512 | 1 | 4 | 4.04M | 995 B |
| 512 | 2 | 4 | 7.48M | 524 B |
| 512 | 4 | 4 | 8.03M | 555 B |
| 512 | 4 | 8 | 7.24M | 528 B |
| 512 | 8 | 4 | 8.34M | 550 B |
| 512 | 8 | 8 | 8.17M | 506 B |
| 1024 | 1 | 1 | 3.24M | 1192 B |
| 1024 | 4 | 8 | 8.11M | 519 B |
| 1024 | 8 | 8 | 7.97M | 558 B |
| 1024 | 8 | 16 | 8.22M | 497 B |

The peak in this snapshot is 8.34M requests/s at depth 512, eight reactors and four
client threads. The `Bytes per call` column is measured (`bytes_per_second` over
`qps`) and counts request plus response, so rows that use a larger payload or a
different client count are not comparable on that column alone; it is there to show
what each row actually moved.

Two caveats. CPU scaling is enabled on the runner, so absolute values move by a
few percent between runs. And 256 B comes out slower than 4 KiB in the
synchronous table: with a single request in flight the cost is dominated by the
two scheduler wakeups rather than by bytes copied, so that pair is a noise
artifact of the runner, not a payload effect — read the synchronous rows as
±10 %.
