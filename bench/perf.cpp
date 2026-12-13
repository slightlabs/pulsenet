// pulse perf: TCP and UDP throughput and latency, built on Pulse itself.
//
//   bench_perf                         quick loopback suite (what `make bench` runs)
//   bench_perf server [options]        serve every test on --port (TCP and UDP)
//   bench_perf client --host H [options] --test T
//
// Tests (client):
//   tcp-latency     ping-pong of --size byte messages on each connection
//   tcp-throughput  stream --size byte messages; the server reports what it received
//   udp-latency     ping-pong of --size byte datagrams
//   udp-throughput  blast --size byte datagrams; the server reports what arrived
//
// Options: --port P (9000)  --threads N (1)  --connections C (1)
//          --pool N (server): one accepting loop that hands TCP connections
//          to N I/O threads (TS-07), instead of N SO_REUSEPORT listeners
//          --duration S (5)  --size B  --bind A (server, 0.0.0.0)  --json FILE
//          --batch N (udp-throughput: send N datagrams per UdpSocket::sendBatch() call)
//
// Wire protocol. TCP: the first byte selects the mode, 'E' (echo) or 'S'
// (sink: count bytes until the client half-closes, then send the count as
// 8 big-endian bytes). UDP: the first byte of each datagram is 'E' (echo it),
// 'S' (count it) or 'R' (reply with 'R' + datagrams + bytes counted from this
// sender, and forget the sender).
#include "pulsenet/pulsenet.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

typedef std::chrono::steady_clock Clock;
using std::chrono::milliseconds;

std::int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct Options {
    Options()
        : mode("suite"), host("127.0.0.1"), bind("0.0.0.0"), port(9000), threads(1), pool(0), connections(1),
          duration(5.0), size(0), batch(1) {}
    std::string mode;
    std::string test;
    std::string host;
    std::string bind;
    std::uint16_t port;
    int threads;
    int pool;
    int connections;
    double duration;
    std::size_t size;
    int batch; // UDP throughput: datagrams per sendBatch() call; 1 = send()
    std::string json;
};

[[noreturn]] void usage() {
    std::fprintf(stderr,
                 "usage: bench_perf [server|client] [--host H] [--bind A] [--port P] [--threads N] [--pool N]\n"
                 "                  [--connections C] [--duration S] [--size B] [--batch N] [--test T] [--json FILE]\n"
                 "tests: tcp-latency tcp-throughput udp-latency udp-throughput\n");
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    int i = 1;
    if (i < argc && argv[i][0] != '-') o.mode = argv[i++];
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) usage();
        const char* v = argv[++i];
        if (a == "--host") o.host = v;
        else if (a == "--bind") o.bind = v;
        else if (a == "--port") o.port = static_cast<std::uint16_t>(std::atoi(v));
        else if (a == "--threads") o.threads = std::max(1, std::atoi(v));
        else if (a == "--pool") o.pool = std::max(0, std::atoi(v));
        else if (a == "--connections") o.connections = std::max(1, std::atoi(v));
        else if (a == "--duration") o.duration = std::atof(v);
        else if (a == "--size") o.size = static_cast<std::size_t>(std::atol(v));
        else if (a == "--test") o.test = v;
        else if (a == "--batch") o.batch = std::max(1, std::atoi(v));
        else if (a == "--json") o.json = v;
        else usage();
    }
    if (o.mode != "suite" && o.mode != "server" && o.mode != "client") usage();
    return o;
}

void putU64(char* p, std::uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<char>(v & 0xff);
        v >>= 8;
    }
}

std::uint64_t getU64(const unsigned char* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

struct ServerStats {
    std::atomic<std::uint64_t> tcpBytes{0};
    std::atomic<std::uint64_t> udpDatagrams{0};
    std::atomic<std::uint64_t> connections{0};
};

struct ConnState {
    ConnState() : mode(0), received(0) {}
    char mode;
    std::uint64_t received;
};

// One server loop: a TCP listener and a UDP socket, both with SO_REUSEPORT so
// several threads share the port and the kernel spreads the load.
class ServerLoop {
public:
    ServerLoop(pulse::EventManager& loop, const pulse::Endpoint& ep, ServerStats& stats, bool sharePort)
        : stats_(stats), tcp_(loop, ep, tcpOptions(sharePort)), udp_(loop, udpOptions(sharePort)) {
        tcp_.onAccept([this](const pulse::TcpConnectionPtr& c) {
            c->setContext(std::make_shared<ConnState>());
            stats_.connections.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        tcp_.onData([this](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) { onTcpData(c, in); });
        tcp_.onPeerShutdown([](const pulse::TcpConnectionPtr& c) {
            std::shared_ptr<ConnState> st = c->contextAs<ConnState>();
            if (st->mode == 'S') {
                char reply[8];
                putU64(reply, st->received);
                c->send(pulse::ByteView(reply, 8));
            }
            c->shutdown();
        });
        udp_.onDatagram([this](pulse::UdpSocket& s, const pulse::Datagram& d) { onDatagram(s, d); });
    }

    std::error_code start(const pulse::Endpoint& ep) {
        std::error_code ec = tcp_.start();
        if (!ec) ec = udp_.bind(ep);
        return ec;
    }

    void setLoopPool(pulse::EventLoopThreadPool& pool) { tcp_.setLoopPool(pool); }

    pulse::Endpoint tcpEndpoint() const { return tcp_.localEndpoint(); }
    pulse::Endpoint udpEndpoint() const { return udp_.localEndpoint(); }

private:
    static pulse::TcpServerOptions tcpOptions(bool sharePort) {
        pulse::TcpServerOptions o;
        o.reusePort = sharePort;
        return o;
    }
    static pulse::UdpOptions udpOptions(bool sharePort) {
        pulse::UdpOptions o;
        o.reusePort = sharePort;
        o.receiveBufferSize = 8 << 20;
        o.sendBufferSize = 8 << 20;
        o.batchSize = 32;
        o.maxDatagramSize = 65507;
        return o;
    }

    void onTcpData(const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        std::shared_ptr<ConnState> st = c->contextAs<ConnState>();
        if (st->mode == 0) {
            st->mode = in.peek()[0];
            in.retrieve(1);
        }
        stats_.tcpBytes.fetch_add(in.readable(), std::memory_order_relaxed);
        if (st->mode == 'E') {
            c->send(in);
        } else {
            st->received += in.readable();
            in.retrieveAll();
        }
    }

    void onDatagram(pulse::UdpSocket& s, const pulse::Datagram& d) {
        if (d.data.empty()) return;
        stats_.udpDatagrams.fetch_add(1, std::memory_order_relaxed);
        const char kind = static_cast<char>(d.data[0]);
        if (kind == 'E') {
            s.sendTo(d.from, d.data);
        } else if (kind == 'S') {
            std::pair<std::uint64_t, std::uint64_t>& c = senders_[d.from];
            ++c.first;
            c.second += d.data.size();
        } else if (kind == 'R') {
            std::pair<std::uint64_t, std::uint64_t> c = senders_[d.from];
            senders_.erase(d.from);
            char reply[17];
            reply[0] = 'R';
            putU64(reply + 1, c.first);
            putU64(reply + 9, c.second);
            s.sendTo(d.from, pulse::ByteView(reply, sizeof reply));
        }
    }

    ServerStats& stats_;
    pulse::TcpServer tcp_;
    pulse::UdpSocket udp_;
    std::map<pulse::Endpoint, std::pair<std::uint64_t, std::uint64_t>> senders_;
};

int runServer(const Options& o) {
    pulse::IpAddress address;
    if (!pulse::IpAddress::parse(o.bind, address)) usage();
    const pulse::Endpoint ep(address, o.port);
    ServerStats stats;
    std::atomic<int> started(0);
    std::atomic<bool> failed(false);

    if (o.pool > 0) {
        // One loop accepts (and serves UDP); TCP connections go to the pool.
        pulse::EventManager loop;
        pulse::EventLoopThreadPool pool(loop, static_cast<std::size_t>(o.pool));
        pool.start();
        ServerLoop server(loop, ep, stats, false);
        server.setLoopPool(pool);
        const std::error_code ec = server.start(ep);
        if (ec) {
            std::fprintf(stderr, "cannot listen on %s: %s\n", ep.toString().c_str(), ec.message().c_str());
            return 1;
        }
        std::printf("pulse perf server on %s (TCP and UDP), 1 accept loop + %d I/O thread(s)\n", ep.toString().c_str(),
                    o.pool);
        std::uint64_t lastBytes = 0;
        loop.runEvery(std::chrono::seconds(1), [&] {
            const std::uint64_t b = stats.tcpBytes.load();
            if (b != lastBytes)
                std::printf("tcp %8.1f MB/s  connections %llu\n", static_cast<double>(b - lastBytes) / 1e6,
                            static_cast<unsigned long long>(stats.connections.load()));
            std::fflush(stdout);
            lastBytes = b;
        });
        loop.run();
        return 0;
    }

    std::vector<std::thread> threads;
    for (int t = 0; t < o.threads; ++t) {
        threads.push_back(std::thread([&, t] {
            pulse::EventManager loop;
            ServerLoop server(loop, ep, stats, o.threads > 1);
            const std::error_code ec = server.start(ep);
            if (ec) {
                std::fprintf(stderr, "thread %d: cannot listen on %s: %s\n", t, ep.toString().c_str(),
                             ec.message().c_str());
                failed = true;
                ++started;
                return;
            }
            ++started;
            loop.run();
        }));
    }
    while (started.load() < o.threads) std::this_thread::sleep_for(milliseconds(10));
    if (failed) std::exit(1);
    std::printf("pulse perf server on %s (TCP and UDP), %d thread(s)\n", ep.toString().c_str(), o.threads);

    std::uint64_t lastBytes = 0, lastDgrams = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const std::uint64_t b = stats.tcpBytes.load(), d = stats.udpDatagrams.load();
        if (b != lastBytes || d != lastDgrams)
            std::printf("tcp %8.1f MB/s  udp %9llu dgram/s  connections %llu\n", (b - lastBytes) / 1e6,
                        static_cast<unsigned long long>(d - lastDgrams),
                        static_cast<unsigned long long>(stats.connections.load()));
        std::fflush(stdout);
        lastBytes = b;
        lastDgrams = d;
    }
}

// ---------------------------------------------------------------------------
// Client tests. Each worker thread owns a loop and some connections; results
// are merged under a mutex.
// ---------------------------------------------------------------------------

struct Result {
    Result() : size(0), connections(0), threads(0), batch(1), messages(0), bytes(0), sent(0), lost(0), seconds(0) {}
    std::string test;
    std::size_t size;
    int connections;
    int threads;
    int batch;
    std::uint64_t messages; // round trips, or datagrams/messages delivered
    std::uint64_t bytes;    // payload bytes delivered
    std::uint64_t sent;     // datagrams sent (UDP throughput)
    std::uint64_t lost;     // UDP datagrams lost
    double seconds;
    std::vector<std::int64_t> rtt; // nanoseconds
};

struct Shared {
    std::mutex mutex;
    Result total;
    void merge(Result& r) {
        std::lock_guard<std::mutex> lock(mutex);
        total.messages += r.messages;
        total.bytes += r.bytes;
        total.sent += r.sent;
        total.lost += r.lost;
        total.seconds = std::max(total.seconds, r.seconds);
        total.rtt.insert(total.rtt.end(), r.rtt.begin(), r.rtt.end());
    }
};

// --- TCP latency: ping-pong ---------------------------------------------------

void tcpLatencyWorker(const Options& o, const pulse::Endpoint& server, int conns, Shared& shared) {
    pulse::EventManager loop;
    Result r;
    const std::string message(o.size, 'x');
    const std::int64_t end = nowNs() + static_cast<std::int64_t>(o.duration * 1e9);
    int finished = 0;
    std::vector<std::unique_ptr<pulse::TcpClient>> clients;
    for (int i = 0; i < conns; ++i) {
        clients.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, server)));
        std::shared_ptr<std::int64_t> sentAt = std::make_shared<std::int64_t>(0);
        clients.back()->onConnect([&, sentAt](const pulse::TcpConnectionPtr& c) {
            c->send(pulse::ByteView("E"));
            *sentAt = nowNs();
            c->send(pulse::ByteView(message));
        });
        clients.back()->onData([&, sentAt](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
            while (in.readable() >= message.size()) {
                in.retrieve(message.size());
                const std::int64_t now = nowNs();
                r.rtt.push_back(now - *sentAt);
                ++r.messages;
                r.bytes += message.size();
                if (now >= end) {
                    ++finished;
                    c->close();
                    return;
                }
                *sentAt = now;
                c->send(pulse::ByteView(message));
            }
        });
        clients.back()->onConnectError([&](std::error_code ec) {
            std::fprintf(stderr, "connect: %s\n", ec.message().c_str());
            ++finished;
        });
        clients.back()->connect();
    }
    const std::int64_t start = nowNs();
    while (finished < conns) loop.runOnce(milliseconds(100));
    r.seconds = (nowNs() - start) / 1e9;
    shared.merge(r);
}

// --- TCP throughput: stream into a sink ---------------------------------------------

void tcpThroughputWorker(const Options& o, const pulse::Endpoint& server, int conns, Shared& shared) {
    pulse::EventManager loop;
    Result r;
    const std::string message(o.size, 'x');
    const std::size_t target = 4u << 20; // keep this much queued per connection
    const std::int64_t end = nowNs() + static_cast<std::int64_t>(o.duration * 1e9);
    int finished = 0;
    std::int64_t start = 0;
    std::vector<std::unique_ptr<pulse::TcpClient>> clients;

    auto fill = [&](const pulse::TcpConnectionPtr& c) {
        if (nowNs() >= end) {
            c->shutdown(); // the server answers with its byte count
            return;
        }
        // Bounded per call: when the socket takes everything at once the
        // queue stays empty, and onWriteComplete brings us back.
        for (int i = 0; i < 1024 && c->bytesQueued() < target; ++i) {
            if (c->send(pulse::ByteView(message))) return;
            ++r.sent;
        }
    };

    for (int i = 0; i < conns; ++i) {
        clients.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, server)));
        clients.back()->onConnect([&](const pulse::TcpConnectionPtr& c) {
            if (start == 0) start = nowNs();
            c->send(pulse::ByteView("S"));
            fill(c);
        });
        clients.back()->onWriteComplete([&](const pulse::TcpConnectionPtr& c) { fill(c); });
        clients.back()->onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) {
            if (in.readable() < 8) return;
            const std::uint64_t got = in.readUInt64();
            r.bytes += got;
            r.messages += got / message.size();
            ++finished;
        });
        clients.back()->onConnectError([&](std::error_code ec) {
            std::fprintf(stderr, "connect: %s\n", ec.message().c_str());
            ++finished;
        });
        clients.back()->connect();
    }
    while (finished < conns) loop.runOnce(milliseconds(100));
    r.seconds = (nowNs() - start) / 1e9;
    shared.merge(r);
}

// --- UDP latency: ping-pong with a timeout -----------------------------------------------

void udpLatencyWorker(const Options& o, const pulse::Endpoint& server, int conns, Shared& shared) {
    pulse::EventManager loop;
    Result r;
    const std::int64_t end = nowNs() + static_cast<std::int64_t>(o.duration * 1e9);
    const std::size_t size = std::max<std::size_t>(o.size, 9);
    int finished = 0;

    struct Pinger {
        std::unique_ptr<pulse::UdpSocket> socket;
        std::uint64_t seq;
        std::int64_t sentAt;
        pulse::TimerHandle timeout;
    };
    std::vector<std::unique_ptr<Pinger>> pingers;
    std::string payload(size, 'x');
    payload[0] = 'E';

    for (int i = 0; i < conns; ++i) {
        pingers.push_back(std::unique_ptr<Pinger>(new Pinger()));
        Pinger* p = pingers.back().get();
        p->socket.reset(new pulse::UdpSocket(loop));
        p->seq = 0;
        if (p->socket->connect(server)) {
            std::fprintf(stderr, "udp connect failed\n");
            ++finished;
            continue;
        }
        std::shared_ptr<std::function<void()>> ping = std::make_shared<std::function<void()>>();
        *ping = [&, p, ping]() {
            if (nowNs() >= end) {
                ++finished;
                return;
            }
            ++p->seq;
            std::string m = payload;
            putU64(&m[1], p->seq);
            p->sentAt = nowNs();
            p->socket->send(pulse::ByteView(m));
            std::weak_ptr<std::function<void()>> weak = ping;
            p->timeout = loop.runAfter(milliseconds(200), [&, weak] { // lost: count and go on
                ++r.lost;
                std::shared_ptr<std::function<void()>> again = weak.lock();
                if (again) (*again)();
            });
        };
        p->socket->onDatagram([&, p, ping](pulse::UdpSocket&, const pulse::Datagram& d) {
            if (d.data.size() < 9 || getU64(d.data.data() + 1) != p->seq) return; // late reply
            p->timeout.cancel();
            r.rtt.push_back(nowNs() - p->sentAt);
            ++r.messages;
            r.bytes += d.data.size();
            (*ping)();
        });
        (*ping)();
    }
    const std::int64_t start = nowNs();
    while (finished < conns) loop.runOnce(milliseconds(100));
    r.seconds = (nowNs() - start) / 1e9;
    for (std::size_t i = 0; i < pingers.size(); ++i) pingers[i]->timeout.cancel();
    shared.merge(r);
}

// --- UDP throughput: blast, then ask the server what arrived ----------------------------------

void udpThroughputWorker(const Options& o, const pulse::Endpoint& server, int conns, Shared& shared) {
    pulse::EventManager loop;
    Result r;
    const std::size_t size = std::max<std::size_t>(o.size, 1);
    std::string payload(size, 'x');
    payload[0] = 'S';
    const std::int64_t start = nowNs();
    const std::int64_t end = start + static_cast<std::int64_t>(o.duration * 1e9);

    pulse::UdpOptions uo;
    uo.sendBufferSize = 4 << 20;
    uo.sendQueueLimit = 1 << 20;
    uo.batchSize = 32;
    std::vector<std::unique_ptr<pulse::UdpSocket>> sockets;
    int reported = 0;
    for (int i = 0; i < conns; ++i) {
        sockets.push_back(std::unique_ptr<pulse::UdpSocket>(new pulse::UdpSocket(loop, uo)));
        pulse::UdpSocket& s = *sockets.back();
        s.connect(server);
        s.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
            if (d.data.size() == 17 && d.data[0] == 'R') {
                r.messages += getU64(d.data.data() + 1);
                r.bytes += getU64(d.data.data() + 9);
                ++reported;
            }
        });
    }

    // Send in bursts from posted tasks, so the loop still services I/O.
    std::shared_ptr<std::function<void()>> burst = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weakBurst = burst;
    const std::vector<pulse::UdpMessage> batch(static_cast<std::size_t>(o.batch),
                                               pulse::UdpMessage(pulse::ByteView(payload)));
    *burst = [&, weakBurst]() {
        if (nowNs() >= end) return;
        for (std::size_t i = 0; i < sockets.size(); ++i) {
            for (int k = 0; k < 64 && sockets[i]->bytesQueued() < (512u << 10); k += o.batch) {
                if (o.batch == 1) {
                    if (!sockets[i]->send(pulse::ByteView(payload))) ++r.sent;
                } else {
                    const std::uint64_t before = sockets[i]->stats().datagramsSent + sockets[i]->bytesQueued() / size;
                    sockets[i]->sendBatch(batch.data(), batch.size());
                    r.sent += sockets[i]->stats().datagramsSent + sockets[i]->bytesQueued() / size - before;
                }
            }
        }
        std::shared_ptr<std::function<void()>> again = weakBurst.lock();
        if (again) loop.post([again] { (*again)(); });
    };
    (*burst)();
    while (nowNs() < end) loop.runOnce(milliseconds(10));
    r.seconds = (nowNs() - start) / 1e9;

    // Let queued datagrams drain, then ask for the counts (retrying: 'R' is UDP too).
    loop.runOnce(milliseconds(200));
    const char report = 'R';
    for (int attempt = 0; attempt < 10 && reported < conns; ++attempt) {
        for (std::size_t i = 0; i < sockets.size(); ++i) sockets[i]->send(pulse::ByteView(&report, 1));
        const std::int64_t wait = nowNs() + 300000000;
        while (reported < conns && nowNs() < wait) loop.runOnce(milliseconds(50));
    }
    if (reported < conns) std::fprintf(stderr, "warning: %d of %d reports missing\n", conns - reported, conns);
    r.lost = r.sent > r.messages ? r.sent - r.messages : 0;
    shared.merge(r);
}

Result runTest(const Options& o, const pulse::Endpoint& server) {
    Shared shared;
    std::vector<std::thread> threads;
    const int perThread = std::max(1, o.connections / o.threads);
    for (int t = 0; t < o.threads; ++t) {
        const int conns = (t == o.threads - 1) ? o.connections - perThread * (o.threads - 1) : perThread;
        if (conns <= 0) continue;
        threads.push_back(std::thread([&, conns] {
            if (o.test == "tcp-latency") tcpLatencyWorker(o, server, conns, shared);
            else if (o.test == "tcp-throughput") tcpThroughputWorker(o, server, conns, shared);
            else if (o.test == "udp-latency") udpLatencyWorker(o, server, conns, shared);
            else if (o.test == "udp-throughput") udpThroughputWorker(o, server, conns, shared);
        }));
    }
    for (std::size_t i = 0; i < threads.size(); ++i) threads[i].join();
    Result r = shared.total;
    r.test = o.test;
    r.size = o.size;
    r.connections = o.connections;
    r.threads = o.threads;
    r.batch = o.batch;
    std::sort(r.rtt.begin(), r.rtt.end());
    return r;
}

double percentileUs(const std::vector<std::int64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    std::size_t i = static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1) + 0.5);
    return static_cast<double>(sorted[std::min(i, sorted.size() - 1)]) / 1000.0;
}

std::string describe(const Result& r) {
    char buf[512];
    const double secs = r.seconds > 0 ? r.seconds : 1;
    if (r.test.find("latency") != std::string::npos) {
        std::snprintf(buf, sizeof buf,
                      "%-15s %6llu B  conns %-3d  %10.0f rt/s  p50 %7.1f us  p90 %7.1f  p99 %7.1f  p99.9 %7.1f  "
                      "max %8.1f%s",
                      r.test.c_str(), static_cast<unsigned long long>(r.size), r.connections, r.messages / secs,
                      percentileUs(r.rtt, 50), percentileUs(r.rtt, 90), percentileUs(r.rtt, 99),
                      percentileUs(r.rtt, 99.9), percentileUs(r.rtt, 100),
                      r.lost ? (" lost " + std::to_string(r.lost)).c_str() : "");
    } else if (r.test == "tcp-throughput") {
        std::snprintf(buf, sizeof buf, "%-15s %6llu B  conns %-3d  %9.2f Gbit/s  %9.3f M msg/s", r.test.c_str(),
                      static_cast<unsigned long long>(r.size), r.connections, r.bytes * 8 / secs / 1e9,
                      r.messages / secs / 1e6);
    } else {
        std::snprintf(
            buf, sizeof buf,
            "%-15s %6llu B  conns %-3d  batch %-3d  sent %8.3f M pkt/s  received %8.3f M pkt/s  %7.2f Gbit/s  "
            "loss %5.2f%%",
            r.test.c_str(), static_cast<unsigned long long>(r.size), r.connections, r.batch, r.sent / secs / 1e6,
            r.messages / secs / 1e6, r.bytes * 8 / secs / 1e9, r.sent ? 100.0 * r.lost / r.sent : 0.0);
    }
    return buf;
}

std::string toJson(const Result& r) {
    char buf[768];
    const double secs = r.seconds > 0 ? r.seconds : 1;
    std::snprintf(buf, sizeof buf,
                  "{\"test\":\"%s\",\"size\":%llu,\"connections\":%d,\"threads\":%d,\"batch\":%d,\"seconds\":%.3f,"
                  "\"messages_per_sec\":%.1f,\"gbit_per_sec\":%.4f,\"sent_per_sec\":%.1f,\"loss_pct\":%.3f,"
                  "\"p50_us\":%.2f,\"p90_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,\"max_us\":%.2f}",
                  r.test.c_str(), static_cast<unsigned long long>(r.size), r.connections, r.threads, r.batch, r.seconds,
                  r.messages / secs, r.bytes * 8 / secs / 1e9, r.sent / secs, r.sent ? 100.0 * r.lost / r.sent : 0.0,
                  percentileUs(r.rtt, 50), percentileUs(r.rtt, 90), percentileUs(r.rtt, 99), percentileUs(r.rtt, 99.9),
                  percentileUs(r.rtt, 100));
    return buf;
}

void writeJson(const std::string& path, const std::vector<Result>& results) {
    if (path.empty()) return;
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "[\n");
    for (std::size_t i = 0; i < results.size(); ++i)
        std::fprintf(f, "  %s%s\n", toJson(results[i]).c_str(), i + 1 < results.size() ? "," : "");
    std::fprintf(f, "]\n");
    std::fclose(f);
}

std::size_t defaultSize(const std::string& test) { return test == "tcp-throughput" ? 65536 : 64; }

int runClient(Options o) {
    pulse::IpAddress address;
    if (!pulse::IpAddress::parse(o.host, address)) usage();
    if (o.test.empty()) usage();
    if (o.size == 0) o.size = defaultSize(o.test);
    const Result r = runTest(o, pulse::Endpoint(address, o.port));
    std::printf("%s\n", describe(r).c_str());
    writeJson(o.json, std::vector<Result>(1, r));
    return 0;
}

// Loopback suite: an in-process server thread and short runs of each test.
int runSuite(Options o) {
    pulse::Endpoint server;
    std::atomic<bool> ready(false);
    std::atomic<pulse::EventManager*> serverLoop(nullptr);
    ServerStats stats;
    std::thread serverThread([&] {
        pulse::EventManager loop;
        // Ephemeral TCP port first, then UDP on the same number.
        const pulse::Endpoint any(pulse::IpAddress::loopbackV4(), 0);
        pulse::TcpServer probe(loop, any);
        probe.start();
        const pulse::Endpoint ep(pulse::IpAddress::loopbackV4(), probe.localEndpoint().port());
        probe.stop();
        ServerLoop s(loop, ep, stats, false);
        if (s.start(ep)) std::exit(1);
        server = ep;
        serverLoop = &loop;
        ready = true;
        loop.run();
    });
    while (!ready) std::this_thread::sleep_for(milliseconds(5));

    if (o.duration == 5.0) o.duration = 2.0;
    struct Case {
        const char* test;
        std::size_t size;
        int connections;
        int batch;
    } cases[] = {
        {"tcp-latency", 64, 1, 1},     {"tcp-latency", 1024, 1, 1},    {"tcp-throughput", 65536, 1, 1},
        {"tcp-throughput", 64, 1, 1},  {"udp-latency", 64, 1, 1},      {"udp-throughput", 64, 1, 1},
        {"udp-throughput", 64, 1, 64}, {"udp-throughput", 1400, 1, 1},
    };
    std::printf("pulse perf loopback suite (%.0f s per test)\n", o.duration);
    std::vector<Result> results;
    for (std::size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        Options c = o;
        c.test = cases[i].test;
        c.size = cases[i].size;
        c.connections = cases[i].connections;
        c.batch = cases[i].batch;
        c.threads = 1;
        results.push_back(runTest(c, server));
        std::printf("%s\n", describe(results.back()).c_str());
        std::fflush(stdout);
    }
    writeJson(o.json, results);
    serverLoop.load()->stop();
    serverThread.join();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const Options o = parse(argc, argv);
    if (o.mode == "server") return runServer(o);
    if (o.mode == "client") return runClient(o);
    return runSuite(o);
}
