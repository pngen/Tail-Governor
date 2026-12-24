// Multiprocess proof of Tail Governor over framed TCP on the loopback interface.
//   tailgov_d driver <statefile> <resultfile>
// The driver starts a coordinator, which starts workers A and B, governs a queue tail,
// loses worker A and ends after saving its state; the driver then starts a fresh
// coordinator that continues from that state with the workers that survived.
//   tailgov_d coordinator <statefile> <endpointfile> <partial>
//   tailgov_d coordinator-resume <statefile> <endpointfile> <partial> <resultfile>
//   tailgov_d worker <A|B> <endpointfile> <boot>
// A coordinator writes the port it listens on and a mark of its own into the endpoint
// file. A worker whose connection has ended waits there for the next coordinator, and ends
// itself when the file is gone.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "tailgovernor/tailgovernor.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace tailgovernor;
namespace fs = std::filesystem;

namespace {

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <typename T>
bool parse_number(const std::string& text, T& out) {
    const char* end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, out);
    return !text.empty() && error == std::errc() && stop == end;
}

// ---- sockets ---------------------------------------------------------------
#ifdef _WIN32
using socket_t = SOCKET;
constexpr socket_t kNoSocket = INVALID_SOCKET;
void close_handle(socket_t s) { ::closesocket(s); }
struct Network {
    Network() { WSADATA d; if (::WSAStartup(MAKEWORD(2, 2), &d) != 0) throw std::runtime_error("no winsock"); }
    ~Network() { ::WSACleanup(); }
};
#else
using socket_t = int;
constexpr socket_t kNoSocket = -1;
void close_handle(socket_t s) { ::close(s); }
struct Network { Network() { std::signal(SIGPIPE, SIG_IGN); } };
#endif

// A socket and the only one to close it.
class Sock {
public:
    explicit Sock(socket_t s = kNoSocket) : s_(s) {}
    ~Sock() { reset(); }
    Sock(Sock&& o) noexcept : s_(std::exchange(o.s_, kNoSocket)) {}
    Sock& operator=(Sock&& o) noexcept { if (this != &o) { reset(); s_ = std::exchange(o.s_, kNoSocket); } return *this; }
    bool valid() const { return s_ != kNoSocket; }
    socket_t get() const { return s_; }
    void reset() { if (valid()) close_handle(std::exchange(s_, kNoSocket)); }
private:
    socket_t s_;
};

bool send_all(socket_t s, const std::uint8_t* p, std::size_t n) {
    while (n > 0) {
        const auto r = ::send(s, reinterpret_cast<const char*>(p), static_cast<int>(n), 0);
        if (r <= 0) return false;
        p += r; n -= static_cast<std::size_t>(r);
    }
    return true;
}
bool recv_exact(socket_t s, std::uint8_t* p, std::size_t n) {
    while (n > 0) {
        const auto r = ::recv(s, reinterpret_cast<char*>(p), static_cast<int>(n), 0);
        if (r <= 0) return false;
        p += r; n -= static_cast<std::size_t>(r);
    }
    return true;
}

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(port);
    return a;
}
Sock connect_to(std::uint16_t port) {
    Sock s(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in a = loopback(port);
    if (s.valid() && ::connect(s.get(), reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) s.reset();
    return s;
}
Sock listen_on_free_port(std::uint16_t& port) {
    Sock s(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in a = loopback(0);
    socklen_t len = sizeof(a);
    if (!s.valid() || ::bind(s.get(), reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(s.get(), 8) != 0 ||
        ::getsockname(s.get(), reinterpret_cast<sockaddr*>(&a), &len) != 0) throw std::runtime_error("cannot listen");
    port = ntohs(a.sin_port);
    return s;
}

// ---- frames ----------------------------------------------------------------
constexpr std::uint32_t kFrameMagic = 0x5447564Eu;  // TGVN
constexpr std::uint16_t kFrameVersion = 2u;
constexpr std::uint32_t kMaxFrame = 512u * 1024u;   // 512 KiB
constexpr std::size_t kHeaderSize = 4 + 2 + 4 + 4;  // magic, ver, len, crc

std::uint32_t crc32(const std::uint8_t* d, std::size_t n) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        crc ^= d[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc ^ 0xFFFFFFFFu;
}

enum class Msg : std::uint8_t {
    HELLO = 1, LATENCY = 2, INTERVENTION = 3, INTERVENTION_ACK = 4, REPORT = 5, SHUTDOWN = 7, SET_EPOCH = 9
};

struct Buf {
    std::vector<std::uint8_t> v;
    explicit Buf(Msg m) { v.push_back(static_cast<std::uint8_t>(m)); }
    Buf& u32(std::uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(static_cast<std::uint8_t>(x >> (8 * i))); return *this; }
    Buf& u64(std::uint64_t x) { for (int i = 0; i < 8; ++i) v.push_back(static_cast<std::uint8_t>(x >> (8 * i))); return *this; }
    Buf& i64(std::int64_t x) { return u64(static_cast<std::uint64_t>(x)); }
    Buf& str(const std::string& s) { u32(static_cast<std::uint32_t>(s.size())); v.insert(v.end(), s.begin(), s.end()); return *this; }
};
// Reads what follows the message type. complete(): everything was there and nothing is left.
struct Rd {
    explicit Rd(const std::vector<std::uint8_t>& body) : p(body.data()), n(body.size()) {}
    const std::uint8_t* p; std::size_t n; std::size_t pos = 1; bool ok = true;
    bool take(std::size_t k) { if (!ok || k > n - pos) { ok = false; return false; } pos += k; return true; }
    std::uint32_t u32() { if (!take(4)) return 0; std::uint32_t x = 0; for (int i = 0; i < 4; ++i) x |= static_cast<std::uint32_t>(p[pos - 4 + i]) << (8 * i); return x; }
    std::uint64_t u64() { if (!take(8)) return 0; std::uint64_t x = 0; for (int i = 0; i < 8; ++i) x |= static_cast<std::uint64_t>(p[pos - 8 + i]) << (8 * i); return x; }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }
    std::string str() { const std::uint32_t k = u32(); if (k > 65536u || !take(k)) { ok = false; return {}; } return std::string(reinterpret_cast<const char*>(p + pos - k), k); }
    bool complete() const { return ok && pos == n; }
};

bool send_msg(const Sock& s, const Buf& b) {
    if (b.v.size() > kMaxFrame) return false;
    std::vector<std::uint8_t> frame;
    const auto put = [&frame](std::uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) frame.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    put(kFrameMagic, 4); put(kFrameVersion, 2); put(static_cast<std::uint32_t>(b.v.size()), 4); put(crc32(b.v.data(), b.v.size()), 4);
    frame.insert(frame.end(), b.v.begin(), b.v.end());
    return send_all(s.get(), frame.data(), frame.size());
}
// A whole message of the given type (any type: Msg{}); false also for a damaged frame.
bool recv_msg(const Sock& s, std::vector<std::uint8_t>& body, Msg expected = Msg{}) {
    std::uint8_t h[kHeaderSize];
    if (!recv_exact(s.get(), h, kHeaderSize)) return false;
    const auto get = [&h](int at, int bytes) { std::uint32_t v = 0; for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint32_t>(h[at + i]) << (8 * i); return v; };
    const std::uint32_t len = get(6, 4);
    if (get(0, 4) != kFrameMagic || get(4, 2) != kFrameVersion || len == 0 || len > kMaxFrame) return false;
    body.resize(len);
    if (!recv_exact(s.get(), body.data(), len) || crc32(body.data(), len) != get(10, 4)) return false;
    return expected == Msg{} || body[0] == static_cast<std::uint8_t>(expected);
}

// ---- messages --------------------------------------------------------------
struct HelloInfo { std::string name; WorkerId wk; WorkerBootId boot; std::uint64_t epoch = 0; };
Buf encode(const HelloInfo& h) { return std::move(Buf(Msg::HELLO).str(h.name).u64(h.wk.value()).u64(h.boot.value()).u64(h.epoch)); }
bool decode(const std::vector<std::uint8_t>& body, HelloInfo& h) {
    Rd r(body);
    h.name = r.str(); h.wk = WorkerId(r.u64()); h.boot = WorkerBootId(r.u64()); h.epoch = r.u64();
    return r.complete();
}

Buf encode(const RequestLatency& r) {
    Buf b(Msg::LATENCY);
    b.u64(r.request_id.value()).u64(r.request_class.value()).u64(r.worker.value()).u64(r.worker_boot.value()).u64(r.epoch.value());
    b.u64(r.service_generation.value()).u64(r.workload_generation.value());
    b.i64(r.arrival_ns).i64(r.completion_ns).i64(r.publication_ns).i64(r.captured_ns).i64(r.total_latency.nanos());
    b.u32(static_cast<std::uint32_t>(r.status)).u32(r.retry_count).u32(static_cast<std::uint32_t>(r.phases.size()));
    for (const auto& p : r.phases) b.u32(static_cast<std::uint32_t>(p.phase)).i64(p.duration.nanos());
    return b;
}
bool decode(const std::vector<std::uint8_t>& body, RequestLatency& r) {
    Rd rd(body);
    r.request_id = RequestId(rd.u64()); r.request_class = RequestClassId(rd.u64());
    r.worker = WorkerId(rd.u64()); r.worker_boot = WorkerBootId(rd.u64()); r.epoch = CoordinatorEpoch(rd.u64());
    r.service_generation = ServiceGeneration(rd.u64()); r.workload_generation = WorkloadGeneration(rd.u64());
    r.arrival_ns = rd.i64(); r.completion_ns = rd.i64(); r.publication_ns = rd.i64(); r.captured_ns = rd.i64();
    r.total_latency = Duration(rd.i64());
    r.status = static_cast<RequestStatus>(rd.u32()); r.retry_count = rd.u32();
    const std::uint32_t phases = rd.u32();
    if (phases > 64u) return false;
    for (std::uint32_t i = 0; rd.ok && i < phases; ++i) { const Phase p = static_cast<Phase>(rd.u32()); r.phases.push_back({p, Duration(rd.i64())}); }
    return rd.complete();
}

// ---- processes -------------------------------------------------------------
std::string g_self;   // the path of this program

class Child {
public:
    // With a job, the child and everything it starts end with this process.
    Child(const std::vector<std::string>& args, bool in_job) {
#ifdef _WIN32
        std::string cmd = "\"" + g_self + "\"";
        for (const auto& a : args) cmd += " \"" + a + "\"";
        STARTUPINFOA si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
            throw std::runtime_error("cannot start a process");
        if (in_job) {
            static const HANDLE job = [] {
                const HANDLE j = ::CreateJobObjectA(nullptr, nullptr);
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                ::SetInformationJobObject(j, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
                return j;
            }();
            ::AssignProcessToJobObject(job, pi.hProcess);
        }
        ::ResumeThread(pi.hThread);
        ::CloseHandle(pi.hThread);
        process_ = pi.hProcess;
#else
        (void)in_job;   // left workers end with the endpoint file
        process_ = ::fork();
        if (process_ < 0) throw std::runtime_error("cannot start a process");
        if (process_ == 0) {
            std::vector<char*> argv{g_self.data()};
            for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            ::execv(g_self.c_str(), argv.data());
            ::_exit(127);
        }
#endif
    }
    ~Child() { if (running()) kill(); }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    void kill() {
#ifdef _WIN32
        ::TerminateProcess(process_, 9);
#else
        ::kill(process_, SIGKILL);
#endif
        wait();
    }
    int wait() {
#ifdef _WIN32
        DWORD code = 0;
        ::WaitForSingleObject(process_, INFINITE);
        ::GetExitCodeProcess(process_, &code);
        detach();
        return static_cast<int>(code);
#else
        int status = 0;
        ::waitpid(process_, &status, 0);
        detach();
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    }
    // Lets go of the process without ending it.
    void detach() {
#ifdef _WIN32
        ::CloseHandle(process_);
        process_ = nullptr;
#else
        process_ = -1;
#endif
    }
private:
#ifdef _WIN32
    bool running() const { return process_ != nullptr; }
    HANDLE process_ = nullptr;
#else
    bool running() const { return process_ > 0; }
    pid_t process_ = -1;
#endif
};

// ---- worker ----------------------------------------------------------------
int run_worker(const std::string& name, const std::string& endpoint, std::uint64_t boot) {
    Network net;
    const WorkerId wk(name == "A" ? 100 : 200);
    std::uint64_t epoch = 1;
    std::uint32_t counter = 0;
    std::int64_t queue_bound_ns = std::numeric_limits<std::int64_t>::max();   // what an intervention has set
    std::string tried;   // an incarnation of the coordinator is tried once
    while (fs::exists(endpoint)) {
        std::uint16_t port = 0;
        std::string text, incarnation;
        { std::ifstream in(endpoint); in >> text >> incarnation; }
        if (incarnation.empty() || incarnation == tried || !parse_number(text, port)) { pause_ms(5); continue; }
        tried = incarnation;
        Sock s = connect_to(port);
        if (!s.valid() || !send_msg(s, encode(HelloInfo{name, wk, WorkerBootId(boot), epoch}))) continue;
        std::vector<std::uint8_t> body;
        bool connected = true;
        while (connected && recv_msg(s, body)) {
            Rd r(body);
            switch (static_cast<Msg>(body[0])) {
                case Msg::SHUTDOWN: return 0;
                case Msg::SET_EPOCH: epoch = r.u64(); connected = r.complete(); break;
                case Msg::INTERVENTION: {
                    const auto type = static_cast<InterventionType>(r.u32());
                    connected = r.complete() && type == InterventionType::BOUND_QUEUE_WAIT;   // the only one it can carry out
                    if (connected) queue_bound_ns = 1'000'000;
                    connected = connected && send_msg(s, Buf(Msg::INTERVENTION_ACK).u32(static_cast<std::uint32_t>(type)));
                    break;
                }
                case Msg::REPORT: {
                    const std::uint32_t count = r.u32();
                    const std::int64_t queue_ns = r.i64(), exec_ns = r.i64();
                    connected = r.complete() && count <= 100000u && queue_ns >= 0 && exec_ns >= 0;
                    const std::int64_t queued = std::min(queue_ns, queue_bound_ns);
                    for (std::uint32_t i = 0; connected && i < count; ++i) {
                        RequestLatency lr;
                        lr.request_id = RequestId((wk.value() << 48) | (boot << 32) | ++counter);
                        lr.worker = wk; lr.worker_boot = WorkerBootId(boot); lr.epoch = CoordinatorEpoch(epoch);
                        lr.service_generation = ServiceGeneration(1); lr.workload_generation = WorkloadGeneration(1);
                        lr.completion_ns = lr.publication_ns = lr.captured_ns = now_ns();
                        lr.total_latency = Duration(queued + exec_ns);
                        lr.arrival_ns = lr.publication_ns - lr.total_latency.nanos();
                        if (queued > 0) lr.phases.push_back({Phase::QUEUE_WAIT, Duration(queued)});
                        if (exec_ns > 0) lr.phases.push_back({Phase::EXECUTION, Duration(exec_ns)});
                        connected = send_msg(s, encode(lr));
                    }
                    break;
                }
                default: connected = false;
            }
        }
    }
    return 3;
}

// ---- coordinator -----------------------------------------------------------
struct Worker { Sock sock; HelloInfo hello; };

class Listener {
public:
    explicit Listener(const std::string& endpoint) {
        std::uint16_t port = 0;
        sock_ = listen_on_free_port(port);
        const std::string tmp = endpoint + ".new";
        { std::ofstream out(tmp, std::ios::trunc); out << port << " " << now_ns() << "\n"; if (!out.flush()) throw std::runtime_error("cannot write the endpoint file"); }
        fs::rename(tmp, endpoint);
    }
    // The next connection that says who it is.
    Worker accept_worker() {
        for (;;) {
            Sock s(::accept(sock_.get(), nullptr, nullptr));
            if (!s.valid()) throw std::runtime_error("cannot accept");
            std::vector<std::uint8_t> body;
            HelloInfo h;
            if (recv_msg(s, body, Msg::HELLO) && decode(body, h)) return Worker{std::move(s), h};
        }
    }
private:
    Sock sock_;
};

struct Report { std::uint64_t accepted = 0, stale = 0, received = 0; };
// Has a worker report `count` requests and hands them to the governor.
Report report(const Worker& w, std::uint32_t count, std::int64_t queue_ns, std::int64_t exec_ns, TailGovernor& g) {
    Report out;
    if (!send_msg(w.sock, Buf(Msg::REPORT).u32(count).i64(queue_ns).i64(exec_ns))) return out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::uint8_t> body;
        RequestLatency lr;
        if (!recv_msg(w.sock, body, Msg::LATENCY) || !decode(body, lr)) break;
        ++out.received;
        const Status s = g.ingest(lr);
        if (s.ok()) ++out.accepted;
        if (s.code == StatusCode::STALE_AUTHORITY) ++out.stale;
    }
    return out;
}

GovernorConfig make_config() {
    GovernorConfig c;
    c.clock = std::make_shared<SystemClock>();
    c.epoch = CoordinatorEpoch(1);
    c.service = ServiceId(1);
    c.service_generation = ServiceGeneration(1);
    c.workload = WorkloadId(1);
    c.workload_generation = WorkloadGeneration(1);
    return c;
}
TailPolicy make_policy() {
    TailObjective obj;
    obj.id = TailObjectiveId(1);
    obj.generation = TailObjectiveGeneration(1);
    obj.percentile = Percentile(99.0);
    obj.target = Duration(10'000'000);
    obj.window.mode = WindowMode::ROLLING_COUNT;
    obj.window.fixed_count = 200;
    obj.window.max_samples = 400;
    obj.freshness = Duration(30'000'000'000LL);
    TailPolicy pol;
    pol.id = TailPolicyId(1);
    pol.generation = TailPolicyGeneration(1);
    pol.name = "distributed policy";
    pol.objectives.push_back(obj);
    return pol;
}

RequestLatency request(std::uint64_t id, WorkerId wk, WorkerBootId boot, std::int64_t latency_ns) {
    RequestLatency r;
    r.request_id = RequestId(id);
    r.worker = wk; r.worker_boot = boot; r.epoch = CoordinatorEpoch(1);
    r.service_generation = ServiceGeneration(1); r.workload_generation = WorkloadGeneration(1);
    r.completion_ns = r.publication_ns = r.captured_ns = now_ns();
    r.total_latency = Duration(latency_ns);
    r.arrival_ns = r.publication_ns - latency_ns;
    return r;
}

// Worker B queues; the governor decides, B carries the decision out, and its next
// requests show whether it worked.
bool scenario_queue_tail(const Worker& a, const Worker& b, TailGovernor& g) {
    if (report(a, 200, 0, 2'000'000, g).accepted != 200 || report(b, 200, 12'000'000, 1'000'000, g).accepted != 200) return false;
    auto d = g.decide();
    if (!d || d->evaluation.state != TailState::VIOLATING || d->evaluation.causes.empty() ||
        d->evaluation.causes[0].category != TailCauseCategory::QUEUEING || !d->would_act) return false;
    const InterventionId id = d->intervention.id;
    auto sent = g.dispatch(id);
    if (!sent || !send_msg(b.sock, Buf(Msg::INTERVENTION).u32(static_cast<std::uint32_t>(sent->type)))) return false;
    std::vector<std::uint8_t> body;
    if (!recv_msg(b.sock, body, Msg::INTERVENTION_ACK)) return false;
    Rd ack(body);
    if (ack.u32() != static_cast<std::uint32_t>(sent->type) || !ack.complete() || !g.acknowledge(id).ok()) return false;
    // The same load is offered again. Recovery needs a sustained run.
    TailState last = TailState::UNKNOWN;
    for (int run = 0; run < 2; ++run) {
        if (report(b, 200, 12'000'000, 1'000'000, g).accepted != 200) return false;
        auto after = g.evaluate(TailObjectiveId(1));
        if (!after || after->observed > after->recovered_threshold) return false;
        if (run == 0 && after->state != TailState::RECOVERING) return false;
        last = after->state;
    }
    return last == TailState::HEALTHY && g.record_outcome(id, PostOutcome::EFFECTIVE) == PostOutcome::EFFECTIVE;
}

bool scenario_stale_intervention() {
    TailGovernor g(make_config());
    if (!g.set_policy(make_policy()).ok()) return false;
    auto ev = g.evaluate(TailObjectiveId(1));
    if (!ev) return false;
    Intervention prop;
    prop.type = InterventionType::QUEUE_SHAPE;
    prop.objective = TailObjectiveId(1);
    prop.objective_generation = TailObjectiveGeneration(1);
    prop.authority = ev->authority;
    auto a = g.authorize(prop);
    if (!a) return false;
    TailPolicy p2 = g.policy();
    p2.generation = TailPolicyGeneration(2);
    if (!g.set_policy(p2).ok()) return false;
    auto d = g.dispatch(a->id);
    return !d && d.error().code == StatusCode::STALE_AUTHORITY;
}

bool scenario_conflicting_action() {
    TailGovernor g(make_config());
    if (!g.set_policy(make_policy()).ok() || !g.register_worker(WorkerId(200), WorkerBootId(1)).ok()) return false;
    ResourceFacts f; f.failover_candidate = false;
    g.set_resource_facts(f);
    for (std::uint64_t i = 1; i <= 200; ++i) {
        RequestLatency r = request(i, WorkerId(200), WorkerBootId(1), 13'000'000);
        r.phases.push_back({Phase::RECOVERY_WAIT, Duration(12'000'000)});
        r.phases.push_back({Phase::EXECUTION, Duration(1'000'000)});
        if (!g.ingest(r).ok()) return false;
    }
    auto ev = g.evaluate(TailObjectiveId(1));
    return ev && ev->selected_intervention == InterventionType::ACCELERATE_RECOVERY &&
           ev->binding_hard_constraint == Infeasibility::NO_FAILOVER_CANDIDATE;
}

struct Results {
    std::vector<std::string> lines;
    bool record(const char* name, bool pass) { lines.push_back(std::string(name) + (pass ? ": PASS" : ": FAIL")); return pass; }
    void write(const std::string& path) const {
        std::ofstream out(path, std::ios::trunc);
        for (const auto& l : lines) out << l << "\n";
        if (!out.flush()) throw std::runtime_error("cannot write the results");
    }
    bool all_pass() const {
        return !lines.empty() && std::all_of(lines.begin(), lines.end(), [](const std::string& l) { return l.size() > 6 && l.compare(l.size() - 6, 6, ": PASS") == 0; });
    }
};

int run_coordinator(const std::string& statefile, const std::string& endpoint, const std::string& partial) {
    Network net;
    Results results;
    Listener listener(endpoint);
    TailGovernor g(make_config());
    if (!g.set_policy(make_policy()).ok()) return 1;

    const auto start = [&](const char* name, const char* boot) {
        return std::make_unique<Child>(std::vector<std::string>{"worker", name, endpoint, boot}, false);
    };
    auto child_a = start("A", "1");
    auto child_b = start("B", "1");
    // The two worker processes connect in arbitrary order: each says who it is.
    Worker a = listener.accept_worker(), b = listener.accept_worker();
    if (a.hello.name == "B") std::swap(a, b);
    if (!results.record("SCENARIO_WORKER_HELLO", a.hello.name == "A" && b.hello.name == "B" &&
            g.register_worker(a.hello.wk, a.hello.boot).ok() && g.register_worker(b.hello.wk, b.hello.boot).ok())) { results.write(partial); return 1; }
    results.record("SCENARIO_A_QUEUE_TAIL", scenario_queue_tail(a, b, g));

    // Worker A is killed and comes back as a new process with a boot of its own.
    child_a->kill();
    std::vector<std::uint8_t> body;
    results.record("SCENARIO_B_WORKER_KILL", !recv_msg(a.sock, body));
    auto child_a2 = start("A", "2");
    Worker a2 = listener.accept_worker();
    results.record("SCENARIO_B_FRESH_BOOT", a2.hello.name == "A" && a2.hello.boot == WorkerBootId(2) &&
        g.register_worker(a2.hello.wk, a2.hello.boot).ok() && report(a2, 50, 0, 2'000'000, g).accepted == 50 &&
        g.ingest(request(1, a.hello.wk, a.hello.boot, 4'000)).code == StatusCode::STALE_AUTHORITY);
    // A process that still runs under the old boot is not let in again.
    {
        auto zombie = start("A", "1");
        Worker z = listener.accept_worker();
        const bool refused = z.hello.boot == WorkerBootId(1) && g.register_worker(z.hello.wk, z.hello.boot).code == StatusCode::STALE_AUTHORITY;
        results.record("SCENARIO_B_OLD_BOOT_REFUSED", refused);
        zombie->kill();
    }
    results.record("SCENARIO_C_STALE_INTERVENTION", scenario_stale_intervention());
    results.record("SCENARIO_E_CONFLICTING_ACTION", scenario_conflicting_action());
    results.record("SCENARIO_D_PERSIST_STATE", g.save(statefile).ok());
    results.write(partial);
    // This process ends; the workers go on and look for its successor.
    child_b->detach();
    child_a2->detach();
    return 0;
}

// The fresh incarnation: it reloads durable state, takes the next epoch, and needs fresh
// evidence from the workers that survived before it evaluates again.
int run_coordinator_resume(const std::string& statefile, const std::string& endpoint, const std::string& partial, const std::string& final_file) {
    Network net;
    Results results;
    { std::ifstream in(partial); for (std::string l; std::getline(in, l);) results.lines.push_back(l); }
    TailGovernor g(make_config());
    if (!g.load(statefile).ok()) return 1;
    g.advance_epoch();
    if (!g.save(statefile).ok()) return 1;   // the epoch is taken before anybody hears of it
    const std::vector<Intervention> history = g.intervention_history();
    results.record("SCENARIO_D_HISTORY", history.size() == 1 && history[0].status == InterventionStatus::EFFECTIVE &&
        history[0].type == InterventionType::BOUND_QUEUE_WAIT && history[0].authority.epoch == CoordinatorEpoch(1));

    Listener listener(endpoint);
    Worker a = listener.accept_worker(), b = listener.accept_worker();
    if (a.hello.name == "B") std::swap(a, b);
    bool pass = a.hello.name == "A" && a.hello.boot == WorkerBootId(2) && b.hello.name == "B" && b.hello.boot == WorkerBootId(1) &&
        g.register_worker(a.hello.wk, a.hello.boot).ok() && g.register_worker(b.hello.wk, b.hello.boot).ok();
    results.record("SCENARIO_D_WORKERS_RECONNECT", pass);

    // The workers have not heard of the new epoch yet: what they report is stale.
    const Report old = report(b, 200, 0, 2'000'000, g);
    results.record("SCENARIO_D_OLD_EPOCH_REFUSED", g.epoch() == CoordinatorEpoch(2) && old.received == 200 && old.stale == 200);
    auto before = g.evaluate(TailObjectiveId(1));
    results.record("SCENARIO_D_REVALIDATION", before && before->state == TailState::REVALIDATION_REQUIRED);

    const Buf set_epoch = std::move(Buf(Msg::SET_EPOCH).u64(g.epoch().value()));
    pass = send_msg(a.sock, set_epoch) && send_msg(b.sock, set_epoch) &&
        report(a, 100, 0, 2'000'000, g).accepted == 100 && report(b, 100, 12'000'000, 1'000'000, g).accepted == 100;   // B still bounds its queue
    auto after = g.evaluate(TailObjectiveId(1));
    results.record("SCENARIO_D_COORDINATOR_RESTART", pass && after && after->state == TailState::HEALTHY && after->sample_count == 200);

    send_msg(a.sock, Buf(Msg::SHUTDOWN));
    send_msg(b.sock, Buf(Msg::SHUTDOWN));
    results.write(final_file);
    return results.all_pass() ? 0 : 1;
}

int run_driver(const std::string& statefile, const std::string& final_file) {
    const std::string partial = statefile + ".partial", endpoint = statefile + ".endpoint";
    // Nothing of an earlier run may pass for a result of this one.
    for (const auto& f : {statefile, final_file, partial, endpoint}) fs::remove(f);
    int code = 1;
    if (Child(std::vector<std::string>{"coordinator", statefile, endpoint, partial}, true).wait() == 0)
        code = Child(std::vector<std::string>{"coordinator-resume", statefile, endpoint, partial, final_file}, true).wait();
    else std::printf("the first coordinator failed\n");
    std::error_code ec;
    fs::remove(endpoint, ec);   // a worker that is left ends now
    std::ifstream in(fs::exists(final_file) ? final_file : partial);
    bool any = false;
    for (std::string l; std::getline(in, l); any = true) std::printf("%s\n", l.c_str());
    std::printf("RESULT: %s\n", code == 0 && any ? "PASS" : "FAIL");
    return code == 0 && any ? 0 : 1;
}

int usage() {
    std::fprintf(stderr, "usage: tailgov_d driver <statefile> <resultfile> | coordinator <statefile> <endpointfile> <partial> | "
                         "coordinator-resume <statefile> <endpointfile> <partial> <resultfile> | worker <A|B> <endpointfile> <boot>\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
#ifdef _WIN32
    char self[MAX_PATH + 1] = {};
    ::GetModuleFileNameA(nullptr, self, MAX_PATH);
    g_self = self;
#else
    g_self = fs::absolute(argv[0]).string();
#endif
    try {
        if (args.size() == 3 && args[0] == "driver") return run_driver(args[1], args[2]);
        if (args.size() == 4 && args[0] == "coordinator") return run_coordinator(args[1], args[2], args[3]);
        if (args.size() == 5 && args[0] == "coordinator-resume") return run_coordinator_resume(args[1], args[2], args[3], args[4]);
        std::uint64_t boot = 0;
        if (args.size() == 4 && args[0] == "worker" && (args[1] == "A" || args[1] == "B") && parse_number(args[3], boot) && boot != 0 && boot < 65536)
            return run_worker(args[1], args[2], boot);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tailgov_d: %s\n", e.what());
        return 1;
    }
    return usage();
}
