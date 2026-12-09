# Coordinator fan-out on a fixed thread pool

## What was built

The coordinator ran every replica call (write fan-out, read fan-out and read repair) on a new
`std::thread` that it detached. A quorum write at N=3 started two threads per request, more with read
repair. It now queues those calls on its own fixed-size `ThreadPool` (`QuorumConfig::fanout_threads`,
default 32). Only `Coordinator::spawnBackground` changed, so all three call sites moved at once. The
background counter that lets the destructor wait for outstanding work is unchanged; the destructor now
also stops the pool after the count reaches zero.

Tier 4.3 had already pooled the server's connection threads and the replica *sockets*; the coordinator's
per-call threads were the remaining unbounded thread source on the request path.

## Key design choices

### A dedicated pool, not the server's
**Chose:** the coordinator owns a separate pool.
**Rejected:** reusing the TCP server's connection pool. A server worker blocks inside `coordinatePut`
waiting for W acknowledgements. If replica calls queued behind those same workers, a burst of requests
could occupy every worker and starve the replica calls they are waiting on: a deadlock that only shows
up under load.

### Fixed size, sized by the quorum timeout
**Chose:** 32 workers by default. A replica call holds a worker for at most the quorum timeout (500 ms),
so the pool needs roughly (requests in flight) × (N − 1) workers.
**Rejected:** an unbounded or growing pool. Bounding the thread count is half the point; a node that
falls behind should queue and time out (a retryable `quorum_not_met`), not spawn threads until it runs
out of memory.

### Queue time counts against the deadline
The quorum deadline is measured from when the coordinator starts the fan-out, so time spent waiting in
the pool's queue is part of the 500 ms budget. Under overload that turns into `quorum_not_met` instead of
unbounded latency, which is the behaviour clients already handle.

## Measured effect

`bench/micro/coordinator_bench.cpp` drives `coordinatePut` with a fake replica client that acknowledges
after 200 µs, so it measures the coordinator alone, without the network. Medians of three 3-second runs
on a 2-core cloud VM:

| Concurrent clients | Before: puts/s | After: puts/s | Before: p99 | After: p99 |
|---:|---:|---:|---:|---:|
| 1 | 2,259 | 2,463 | 0.63 ms | 0.62 ms |
| 8 | 9,476 | 21,891 | 2.9 ms | 0.62 ms |
| 32 | 8,324 | 48,920 | 15.8 ms | 2.7 ms |

With one client the gain is small: thread creation costs tens of microseconds against a 400 µs request.
With many clients, thread creation and teardown were what limited throughput, and the tail latency
followed. These numbers isolate the coordinator; end-to-end throughput through nginx and the gateway is
still bounded by those layers (see `bench/RESULTS.md`).

## Where it could break

- **A slow or partitioned peer that liveness hasn't caught yet** holds a worker for the full timeout on
  every call to it. With enough such calls the pool saturates and healthy requests start timing out.
  Sloppy quorum avoids peers that gossip has marked dead, but the window before detection remains.
- **Pool too small for the load.** Requests then fail fast with `quorum_not_met` rather than slowly.
  `fanout_threads` is a config knob, but there is no metric yet for queue depth; that would be the next
  thing to add.
