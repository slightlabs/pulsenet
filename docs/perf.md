# Performance {#perf}

`bench_perf` (from `bench/perf.cpp`) measures TCP and UDP latency and
throughput with Pulse on both ends. It has three modes:

| Mode | What it does |
| --- | --- |
| `bench_perf` | Loopback suite: an in-process server and short runs of every test. `make bench` runs this. |
| `bench_perf server` | Serves every test on one port, TCP and UDP. Prints the receive rate each second. |
| `bench_perf client --host H --test T` | Runs one test against a server and prints one result line. `--json FILE` also writes it as JSON. |

| Test | Measures |
| --- | --- |
| `tcp-latency` | Ping-pong of `--size` byte messages; round trips per second and RTT percentiles. |
| `tcp-throughput` | Streams `--size` byte messages into the server, which reports the bytes it received. |
| `udp-latency` | Ping-pong of `--size` byte datagrams; a lost reply counts as lost after 200 ms. |
| `udp-throughput` | Sends `--size` byte datagrams as fast as the socket accepts them; the server reports how many arrived. |

Other options: `--port` (9000), `--connections`, `--threads`, `--duration`
(seconds, 5) and `--bind` (server address, 0.0.0.0). On the server,
`--threads N` runs N loops that each listen with `SO_REUSEPORT`, and
`--pool N` runs one accepting loop that hands TCP connections to N I/O
threads instead (`EventLoopThreadPool`, TS-07).

## Building for measurement

```sh
make bench-build BUILD=perf            # -O3, LTO, -march=native
make bench-build BUILD=perf NATIVE=0   # portable binary for another machine
```

`-march=native` tunes for the CPU that builds. Build on each machine, or use
`NATIVE=0` and copy the binary.

## Running across two machines

```sh
# On the server machine (here 10.96.20.11):
build/linux-gcc-c++11-perf/bin/bench_perf server --port 9000 --threads 2

# On the client machine:
B=build/linux-gcc-c++11-perf/bin/bench_perf
$B client --host 10.96.20.11 --test tcp-latency    --size 64
$B client --host 10.96.20.11 --test tcp-latency    --size 64 --connections 16 --threads 2
$B client --host 10.96.20.11 --test tcp-throughput --size 65536 --connections 4 --threads 2
$B client --host 10.96.20.11 --test udp-latency    --size 64
$B client --host 10.96.20.11 --test udp-throughput --size 1400
```

## Results: two machines on a 1 GbE LAN (2026-12-13)

- **Build:** `BUILD=perf` (GCC, `-O3 -flto -march=native`), epoll backend.
- **Server:** Intel N100 (4 cores), running `--threads 2`.
- **Client:** Intel Core i5-4300U (2 cores, 4 threads).
- **Network:** both on the same 1 Gbit/s switch; ping RTT is about 0.6 to 0.9 ms.
- **Runs:** 5 seconds each.
- **Raw data:** [perf/2026-12-13-lan-1gbe.json](perf/2026-12-13-lan-1gbe.json).

### Latency (round trip)

| Test | Size | Connections | Round trips/s | p50 | p90 | p99 | p99.9 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP | 64 B | 1 | 4,755 | 206 µs | 252 µs | 324 µs | 422 µs |
| TCP | 1 KiB | 1 | 4,107 | 233 µs | 296 µs | 404 µs | 496 µs |
| TCP | 64 B | 16 | 119,091 | 131 µs | 167 µs | 203 µs | 252 µs |
| UDP | 64 B | 1 | 5,590 | 174 µs | 197 µs | 260 µs | 366 µs |
| UDP | 64 B | 16 | 126,132 | 126 µs | 149 µs | 183 µs | 248 µs |

With one connection, the round trip is mostly the network and the NICs'
interrupt moderation. Sixteen concurrent ping-pongs on two client threads
reach about 120,000 round trips per second, with a lower median, because
the NICs and loops stay busy.

### Throughput

| Test | Size | Connections | Result |
| --- | ---: | ---: | --- |
| TCP | 64 KiB | 1 | 0.93 Gbit/s (line rate) |
| TCP | 64 KiB | 4 | 0.93 Gbit/s (line rate) |
| TCP | 64 B | 1 | 0.45 Gbit/s, 0.87 M messages/s |
| UDP | 1400 B | 1 | 0.96 Gbit/s, 85 k datagrams/s, 0.15% loss |
| UDP | 64 B | 1 | 435 k datagrams/s, 0.02% loss |
| UDP | 64 B | 4 | 639 k sent/s, 376 k received/s (41% loss) |

- **Line rate:** TCP and full-size UDP datagrams fill the 1 Gbit/s link with
  one connection on one thread.
- **Small TCP messages:** 64-byte messages are coalesced in the send queue,
  so the client sends 0.87 M messages a second with ordinary `send()` calls.
- **Small UDP datagrams, 4 senders:** the server drops datagrams in the
  kernel, because its receive buffers overflow on the N100. That is UDP
  working as designed. The client still sends 639 k datagrams a second.

## Loopback, for comparison

A single machine (i5-4300U), `make bench BUILD=perf` with 1-second runs:

| Test | Result |
| --- | --- |
| TCP latency, 64 B | 39,678 round trips/s, p50 22 µs, p99 46 µs |
| TCP throughput, 64 KiB | 25.4 Gbit/s |
| UDP latency, 64 B | 45,664 round trips/s, p50 18 µs, p99 41 µs |
| UDP throughput, 1400 B | 247 k datagrams/s, 2.8 Gbit/s |

The client and server share four hardware threads here, so these numbers
show the library's overhead, not the network's.

## Small UDP datagrams per loop (NF-07)

The target is one million small datagrams per second through one loop, with
batching. These runs use loopback on the N100 (4 cores), with the server
loop pinned to core 0 and each sender pinned to its own core. Each test
sends 64-byte datagrams for 5 seconds (`--size 64 --duration 5`):

| Senders | Sending with | Each sender | Received by the one server loop | Loss |
| --- | --- | --- | --- | --- |
| 1 | `send()`, one system call per datagram | 0.31 M/s | 0.31 M/s | 0% |
| 1 | `sendBatch()`, 64 per `sendmmsg()` (`--batch 64`) | 0.33 M/s | 0.33 M/s | 0% |
| 3 | `sendBatch()`, 64 per call | 0.29 M/s | **0.88 M/s** | 0% |

With three senders the server loop used 97% of its core: 79% in the kernel
(`recvmmsg()` copying datagrams) and 17% in user space (Pulse and the
benchmark's per-datagram bookkeeping).

What this shows:

- **Sending is kernel-bound.** `strace` confirms one `sendmmsg()` per 64
  datagrams, so batching removes the per-datagram system calls. On loopback
  the sending thread also does the receive-side kernel work for each packet,
  which batching cannot remove, so batching gains only 7% to 17% (the
  i5-4300U went from 0.26 to 0.31 M/s).
- **Receiving reaches 0.88 M/s per loop on the N100, and the loop is nearly
  saturated there.** Most of the cost is in the kernel, so on this low-power
  CPU one loop tops out a little under the 1 M/s target. Reaching it here
  would take kernel offloads that cut the per-packet cost (UDP GSO on the
  sender, GRO on the receiver), which Pulse does not use yet. A faster
  server CPU is likely to pass 1 M/s as is, but that has not been measured.

To reproduce (one server, three senders):

```sh
taskset -c 0 $B server --port 9310 &
for c in 1 2 3; do taskset -c $c $B client --port 9310 --test udp-throughput --size 64 --batch 64 & done
```
