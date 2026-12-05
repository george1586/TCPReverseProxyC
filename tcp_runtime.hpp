#pragma once
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include "health_monitor.hpp"
#include "proxy_config.hpp"
#include "tls_transport.hpp"

namespace tcp {
constexpr size_t BUFFER_LIMIT = 256 * 1024;
using Clock = std::chrono::steady_clock;
inline volatile std::sig_atomic_t stopping = 0;
inline volatile std::sig_atomic_t reloading = 0;
inline void stop(int) { stopping = 1; }
inline void reload(int) { reloading = 1; }
inline int port(const char *text) {
  std::string s(text);
  size_t used = 0;
  int p = std::stoi(s, &used);
  if (used != s.size() || p < 1 || p > 65535)
    throw std::runtime_error("Port must be in 1..65535");
  return p;
}
inline sockaddr_in address(const std::string &host, int p) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(p));
  if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1)
    throw std::runtime_error("Expected numeric IPv4 address: " + host);
  return a;
}
struct Endpoint {
  int fd = -1;
  uint64_t token = 0;
  uint32_t interests = 0;
  std::string output;
  bool eof = false, write_closed = false, connecting = false, read_paused = false;
  std::unique_ptr<TLS> tls;
};
struct Backend {
  Target target;
  sockaddr_in addr{};
  size_t active = 0;
  bool healthy = false, reported = false;
};
struct Connection {
  std::array<Endpoint, 2> ends;
  std::shared_ptr<Backend> backend;
  Clock::time_point started = Clock::now();
};
enum class Algorithm { RoundRobin, LeastConnections };

class Runtime {
  bool echo;
  Algorithm algorithm;
  Config config;
  std::string config_path;
  TLSContext tls;
  int listener = -1, epoll = -1;
  uint64_t next_token = 1, next_id = 1;
  size_t cursor = 0;
  std::vector<std::shared_ptr<Backend>> backends;
  std::unordered_map<std::string, std::weak_ptr<Backend>> backend_registry;
  std::unique_ptr<HealthMonitor> health;
  std::unordered_map<uint64_t, std::unique_ptr<Connection>> connections;
  struct Reference { uint64_t id; int side; };
  std::unordered_map<uint64_t, Reference> references;
  struct Sticky { std::weak_ptr<Backend> backend; Clock::time_point expires; };
  struct Bucket { double tokens; Clock::time_point updated; };
  std::unordered_map<uint32_t, Sticky> sticky;
  std::unordered_map<uint32_t, Bucket> buckets;
  Clock::time_point last_prune = Clock::now();

  void prune() {
    auto now = Clock::now();
    if (now-last_prune < std::chrono::seconds(1)) return;
    last_prune = now;
    for (auto it = sticky.begin(); it != sticky.end();)
      if (it->second.expires <= now || it->second.backend.expired()) it = sticky.erase(it); else ++it;
    double ttl = config.rate_per_second ? std::max(60.0, double(config.rate_burst)/config.rate_per_second) : 60.0;
    for (auto it = buckets.begin(); it != buckets.end();)
      if (std::chrono::duration<double>(now-it->second.updated).count() >= ttl) it = buckets.erase(it); else ++it;
    for (auto it = backend_registry.begin(); it != backend_registry.end();)
      if (it->second.expired()) it = backend_registry.erase(it); else ++it;
  }
  bool allow(uint32_t ip) {
    for (const auto &rule : config.blocked) if (rule.contains(ip)) {
      std::cerr << "rejected reason=blocked-ip\n"; return false;
    }
    if (!config.rate_per_second) return true;
    auto now = Clock::now();
    auto it = buckets.find(ip);
    if (it == buckets.end()) {
      if (buckets.size() >= 10000) { std::cerr << "rejected reason=rate-table-full\n"; return false; }
      it = buckets.emplace(ip, Bucket{double(config.rate_burst), now}).first;
    }
    auto &b = it->second;
    b.tokens = std::min(double(config.rate_burst), b.tokens + std::chrono::duration<double>(now-b.updated).count()*config.rate_per_second);
    b.updated = now;
    if (b.tokens < 1) { std::cerr << "rejected reason=rate-limit\n"; return false; }
    b.tokens -= 1;
    return true;
  }
  void apply_reload() {
    if (config_path.empty()) { std::cerr << "reload rejected: start with --config\n"; return; }
    try {
      auto next = load_config(config_path);
      if (next.listen_host != config.listen_host || next.listen_port != config.listen_port)
        throw std::runtime_error("Listener address/port cannot change during reload");
      auto next_tls = tls_context(next.tls_cert, next.tls_key);
      auto monitor = std::make_unique<HealthMonitor>(next.backends, next.health_interval_ms, next.health_timeout_ms);
      std::vector<std::shared_ptr<Backend>> targets;
      for (const auto &target : next.backends) {
        std::shared_ptr<Backend> b;
        auto old = backend_registry.find(target.host+":"+std::to_string(target.port));
        if (old != backend_registry.end()) b = old->second.lock();
        if (!b) { b = std::make_shared<Backend>(); b->target = target; }
        targets.push_back(std::move(b));
      }
      // All parsing, certificate validation and new monitor creation succeeded.
      // Removed backends stay alive through existing Connection shared_ptrs.
      if (next.sticky_seconds != config.sticky_seconds) sticky.clear();
      if (next.rate_per_second != config.rate_per_second || next.rate_burst != config.rate_burst) buckets.clear();
      config = std::move(next);
      algorithm = config.algorithm == "round-robin" ? Algorithm::RoundRobin : Algorithm::LeastConnections;
      tls = std::move(next_tls);
      backends = std::move(targets);
      for (const auto &b : backends)
        backend_registry[b->target.host+":"+std::to_string(b->target.port)] = b;
      health.swap(monitor);
      cursor = 0;
      update_health();
      std::cerr << "reload applied\n";
    } catch (const std::exception &e) { std::cerr << "reload rejected: " << e.what() << '\n'; }
  }

  void update_health() {
    if (!health) return;
    auto results = health->snapshot();
    for (size_t i = 0; i < backends.size(); ++i) {
      auto &b = *backends[i];
      if (!b.reported || b.healthy != results[i].up) {
        std::cerr << "health backend=" << b.target.host << ':' << b.target.port
                  << " state=" << (results[i].up ? "UP" : "DOWN") << '\n';
        b.reported = true;
      }
      b.healthy = results[i].up;
      if (b.healthy) b.addr = results[i].address;
    }
  }
  int select_backend(uint32_t ip) const {
    if (config.sticky_seconds) {
      auto it = sticky.find(ip);
      if (it != sticky.end() && it->second.expires > Clock::now()) {
        auto previous = it->second.backend.lock();
        for (size_t i = 0; i < backends.size(); ++i)
          if (backends[i] == previous && previous->healthy) return static_cast<int>(i);
      }
    }
    int best = -1;
    for (size_t offset = 0; offset < backends.size(); ++offset) {
      size_t candidate = (cursor + offset) % backends.size();
      if (!backends[candidate]->healthy) continue;
      if (best < 0 || backends[candidate]->active < backends[best]->active)
        best = static_cast<int>(candidate);
      if (algorithm == Algorithm::RoundRobin) break;
    }
    return best;
  }

  void interest(Endpoint &e, bool read) {
    epoll_event event{};
    event.data.u64 = e.token;
    event.events = EPOLLET;
    if (e.tls && !e.tls->ready) event.events |= e.tls->handshake_want;
    else {
      if (read && !e.eof && !e.connecting) event.events |= e.tls ? e.tls->read_want : uint32_t(EPOLLIN);
      if (e.connecting || !e.output.empty()) event.events |= e.tls ? e.tls->write_want : uint32_t(EPOLLOUT);
      if (e.tls) event.events |= e.tls->shutdown_want;
    }
    bool rearm = e.read_paused && read && !e.eof && !e.connecting;
    if (event.events == e.interests && !rearm) return;
    if (epoll_ctl(epoll, EPOLL_CTL_MOD, e.fd, &event) < 0)
      throw std::runtime_error("epoll MOD failed");
    e.interests = event.events;
    if (rearm) e.read_paused = false;
  }
  void add(uint64_t id, int side, Endpoint &e) {
    e.token = next_token++;
    epoll_event event{};
    event.data.u64 = e.token;
    event.events = EPOLLET | (e.connecting ? EPOLLOUT : EPOLLIN);
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, e.fd, &event) < 0)
      throw std::runtime_error("epoll ADD failed");
    e.interests = event.events;
    references.emplace(e.token, Reference{id, side});
  }
  void close_connection(uint64_t id) {
    auto it = connections.find(id);
    if (it == connections.end()) return;
    auto &c = *it->second;
    for (auto &e : c.ends) if (e.fd >= 0) {
      epoll_ctl(epoll, EPOLL_CTL_DEL, e.fd, nullptr);
      references.erase(e.token);
      close(e.fd);
    }
    if (c.backend) --c.backend->active;
    connections.erase(it);
  }
  bool update(Connection &c) {
    for (int i = 0; i < (echo ? 1 : 2); ++i) {
      auto &e = c.ends[i];
      if (e.tls && !e.tls->ready) continue;
      // Try writes immediately; subscribe to EPOLLOUT only after backpressure.
      if (!e.connecting && !flush(e)) return false;
      auto &source = c.ends[echo ? 0 : 1-i];
      if (source.eof && e.output.empty() && !e.connecting && !e.write_closed) {
        if (e.tls) {
          int rc = e.tls->shutdown();
          if (rc < 0) return false;
          e.write_closed = rc == 1;
        } else {
          if (shutdown(e.fd, SHUT_WR) < 0) return false;
          e.write_closed = true;
        }
      }
    }
    if (c.ends[0].eof && c.ends[0].output.empty() && c.ends[0].write_closed &&
        (echo || (c.ends[1].eof && c.ends[1].output.empty() && c.ends[1].write_closed))) return false;
    for (int i = 0; i < (echo ? 1 : 2); ++i)
      interest(c.ends[i], c.ends[echo ? 0 : 1-i].output.size() < BUFFER_LIMIT);
    return true;
  }
  bool flush(Endpoint &e) {
    size_t sent = 0;
    while (sent < e.output.size()) {
      ssize_t n = e.tls ? e.tls->write(e.output.data()+sent, e.output.size()-sent)
                       : send(e.fd, e.output.data()+sent, e.output.size()-sent, MSG_NOSIGNAL);
      if (n > 0) sent += static_cast<size_t>(n);
      else if (e.tls && n == -2) break;
      else if (e.tls) return false;
      else if (n < 0 && errno == EINTR) continue;
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      else return false;
    }
    e.output.erase(0, sent);
    return true;
  }
  bool process(Connection &c, int side, uint32_t events) {
    auto &e = c.ends[side];
    if (events & EPOLLERR) return false;
    if (e.tls && !e.tls->ready) {
      int rc = e.tls->handshake();
      if (rc < 0) return false;
      if (rc == 0) return update(c);
      std::cerr << "tls handshake complete\n";
      events |= EPOLLIN;
    }
    if (e.connecting) {
      int error = 0;
      socklen_t length = sizeof(error);
      if (getsockopt(e.fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error)
        return false;
      e.connecting = false;
    }
    if (events & (e.tls ? e.tls->write_want : uint32_t(EPOLLOUT))) {
      if (!flush(e)) return false;
    }
    if (!e.eof && (events & (e.tls ? e.tls->read_want | uint32_t(EPOLLHUP) : uint32_t(EPOLLIN | EPOLLHUP)))) {
      auto &destination = c.ends[echo ? 0 : 1-side];
      char buf[16384];
      while (destination.output.size() < BUFFER_LIMIT) {
        size_t capacity = std::min(sizeof(buf), BUFFER_LIMIT-destination.output.size());
        ssize_t n = e.tls ? e.tls->read(buf, capacity) : recv(e.fd, buf, capacity, 0);
        if (n > 0) destination.output.append(buf, static_cast<size_t>(n));
        else if (n == 0) { e.eof = true; break; }
        else if (e.tls && n == -2) break;
        else if (e.tls) return false;
        else if (errno == EINTR) continue;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        else return false;
      }
      // With EPOLLET, hitting our buffer limit before EAGAIN needs a new edge
      // when the destination drains, even if an immediate flush freed space.
      if (destination.output.size() == BUFFER_LIMIT) e.read_paused = true;
    }
    return update(c);
  }
  void accept_clients() {
    for (int batch = 0; batch < 64; ++batch) {
      sockaddr_in peer{};
      socklen_t length = sizeof(peer);
      int fd = accept4(listener, reinterpret_cast<sockaddr *>(&peer), &length, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) perror("accept4");
        return;
      }
      uint32_t ip = ntohl(peer.sin_addr.s_addr);
      if (connections.size() >= static_cast<size_t>(config.max_connections) || (!echo && !allow(ip))) { close(fd); continue; }
      auto c = std::make_unique<Connection>();
      c->ends[0].fd = fd;
      if (!echo) {
        int best = select_backend(ip);
        if (best < 0) { close(fd); continue; }
        int upstream = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (upstream < 0) { close(fd); continue; }
        int result = connect(upstream, reinterpret_cast<sockaddr *>(&backends[best]->addr), sizeof(sockaddr_in));
        if (result < 0 && errno != EINPROGRESS) { close(upstream); close(fd); continue; }
        c->ends[1].fd = upstream;
        c->ends[1].connecting = result < 0;
        c->backend = backends[best];
        ++backends[best]->active;
        if (config.sticky_seconds && (sticky.count(ip) || sticky.size() < 10000))
          sticky[ip] = {backends[best], Clock::now()+std::chrono::seconds(config.sticky_seconds)};
        cursor = (best+1) % backends.size();
        std::cerr << "assigned connection=" << next_id << " backend="
                  << backends[best]->target.host << ':' << backends[best]->target.port
                  << " active=" << backends[best]->active << '\n';
        if (tls) {
          try { c->ends[0].tls = std::make_unique<TLS>(tls.get(), fd); }
          catch (...) { close(upstream); close(fd); --c->backend->active; throw; }
        }
      }
      uint64_t id = next_id++;
      auto &connection = *c;
      connections.emplace(id, std::move(c));
      try {
        add(id, 0, connection.ends[0]);
        if (!echo) add(id, 1, connection.ends[1]);
        if (!update(connection)) close_connection(id);
      } catch (...) { close_connection(id); throw; }
    }
  }
public:
  Runtime(bool is_echo, const sockaddr_in &listen_address, std::vector<Backend> targets,
          Algorithm selected, int interval_ms, int timeout_ms, Config options = {}, std::string path = {})
      : echo(is_echo), algorithm(selected), config(std::move(options)), config_path(std::move(path)),
        tls(tls_context(config.tls_cert, config.tls_key)) {
    for (auto &b : targets) {
      auto backend = std::make_shared<Backend>(std::move(b));
      backend_registry[backend->target.host+":"+std::to_string(backend->target.port)] = backend;
      backends.push_back(std::move(backend));
    }
    listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) throw std::runtime_error("socket failed");
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(listener, reinterpret_cast<const sockaddr *>(&listen_address), sizeof(listen_address)) < 0 ||
        listen(listener, 128) < 0) {
      close(listener);
      throw std::runtime_error("bind/listen failed (port occupied?)");
    }
    epoll = epoll_create1(EPOLL_CLOEXEC);
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = 0;
    if (epoll < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, listener, &event) < 0) {
      if (epoll >= 0) close(epoll);
      close(listener);
      throw std::runtime_error("epoll initialization failed");
    }
    if (!echo) {
      std::vector<Target> endpoints;
      for (const auto &b : backends) endpoints.push_back(b->target);
      try {
        health = std::make_unique<HealthMonitor>(std::move(endpoints), interval_ms, timeout_ms);
        update_health();
      } catch (...) { close(epoll); close(listener); throw; }
    }
  }
  ~Runtime() {
    health.reset();
    while (!connections.empty()) close_connection(connections.begin()->first);
    close(listener);
    close(epoll);
  }
  void loop() {
    epoll_event events[128];
    while (!stopping) {
      if (reloading) { reloading = 0; apply_reload(); }
      prune();
      update_health();
      int n = epoll_wait(epoll, events, 128, 250);
      if (n < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("epoll_wait failed");
      }
      for (int i = 0; i < n; ++i) {
        uint64_t token = events[i].data.u64;
        if (token == 0) { accept_clients(); continue; }
        auto ref = references.find(token);
        if (ref == references.end()) continue; // A closed fd may already have been reused.
        auto [id, side] = ref->second;
        if (!process(*connections.at(id), side, events[i].events)) close_connection(id);
      }
      std::vector<uint64_t> expired;
      for (auto &[id, c] : connections) {
        auto &client = c->ends[0];
        if (client.tls && !client.tls->ready && Clock::now()-c->started > std::chrono::milliseconds(config.handshake_timeout_ms)) {
          std::cerr << "tls handshake timeout\n";
          expired.push_back(id);
          continue;
        }
        if (client.tls && client.tls->ready && !client.eof && client.tls->pending() && c->ends[1].output.size() < BUFFER_LIMIT)
          if (!process(*c, 0, EPOLLIN)) { expired.push_back(id); continue; }
        if (!echo && c->ends[1].connecting && Clock::now()-c->started > std::chrono::seconds(5))
          expired.push_back(id);
      }
      for (auto id : expired) close_connection(id);
    }
  }
};
inline int run(int argc, char **argv, bool echo, int default_port) {
  try {
    Algorithm algorithm = Algorithm::RoundRobin;
    std::string config_path;
    int interval_ms = 1000, timeout_ms = 500;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
      std::string arg(argv[i]);
      if (!echo && arg == "--config") {
        if (++i >= argc) throw std::runtime_error("Missing configuration path");
        if (argc != 3) throw std::runtime_error("--config cannot be combined with CLI settings");
        config_path = argv[i];
        continue;
      }
      if (arg == "--help") {
        std::cout << "Usage: " << argv[0] << " [listen-port [listen-ipv4"
                  << (echo ? "]]\n" : " [backend-host:port ...]]]\n")
                  << (echo ? "" : "Options: --config FILE (exclusive), or --algorithm round-robin|least-connections --health-interval-ms N --health-timeout-ms N\n");
        return 0;
      }
      if (!echo && (arg == "--algorithm" || arg == "--health-interval-ms" || arg == "--health-timeout-ms")) {
        if (++i >= argc) throw std::runtime_error("Missing value for " + arg);
        std::string value(argv[i]);
        if (arg == "--algorithm") {
          if (value == "round-robin") algorithm = Algorithm::RoundRobin;
          else if (value == "least-connections") algorithm = Algorithm::LeastConnections;
          else throw std::runtime_error("Unknown algorithm: " + value);
        } else {
          size_t used = 0;
          int ms = std::stoi(value, &used);
          if (used != value.size() || ms < 50 || ms > 60000)
            throw std::runtime_error("Health timing must be in 50..60000 ms");
          (arg == "--health-interval-ms" ? interval_ms : timeout_ms) = ms;
        }
      } else if (arg.rfind("--", 0) == 0) throw std::runtime_error("Unknown option: " + arg);
      else args.push_back(arg);
    }
    if (echo && args.size() > 2) throw std::runtime_error("Too many arguments; use --help");
    int p = !args.empty() ? port(args[0].c_str()) : default_port;
    std::string host = args.size() > 1 ? args[1] : "127.0.0.1";
    auto listen_address = address(host, p);
    Config config;
    std::vector<Backend> backends;
    if (!echo) {
      for (size_t i = 2; i < args.size(); ++i) {
        std::string target(args[i]);
        size_t colon = target.find(':');
        if (colon == std::string::npos || colon == 0) throw std::runtime_error("Backend requires host:port");
        backends.push_back({{target.substr(0, colon), port(target.c_str()+colon+1)}});
      }
      if (backends.empty()) for (int bp : {3491, 3492, 3493})
        backends.push_back({{"127.0.0.1", bp}});
      config.listen_host = host;
      config.listen_port = p;
      config.algorithm = algorithm == Algorithm::RoundRobin ? "round-robin" : "least-connections";
      config.health_interval_ms = interval_ms;
      config.health_timeout_ms = timeout_ms;
      for (auto &b : backends) config.backends.push_back(b.target);
      if (!config_path.empty()) {
        config = load_config(config_path);
        host = config.listen_host;
        p = config.listen_port;
        listen_address = address(host, p);
        algorithm = config.algorithm == "round-robin" ? Algorithm::RoundRobin : Algorithm::LeastConnections;
        interval_ms = config.health_interval_ms;
        timeout_ms = config.health_timeout_ms;
        backends.clear();
        for (auto &target : config.backends) backends.push_back({target});
      }
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGHUP, reload);
    Runtime runtime(echo, listen_address, std::move(backends), algorithm, interval_ms, timeout_ms, config, config_path);
    std::cout << (echo ? "Echo backend" : algorithm == Algorithm::RoundRobin ? "Round-robin proxy" : "Least-connections proxy")
              << " listening on " << host << ':' << p << std::endl;
    runtime.loop();
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
} // namespace tcp
