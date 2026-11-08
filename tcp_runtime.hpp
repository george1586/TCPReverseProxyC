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

namespace tcp {
constexpr size_t BUFFER_LIMIT = 256 * 1024, MAX_CONNECTIONS = 100;
using Clock = std::chrono::steady_clock;
inline volatile std::sig_atomic_t stopping = 0;
inline void stop(int) { stopping = 1; }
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
};
struct Connection {
  std::array<Endpoint, 2> ends;
  int backend = -1;
  Clock::time_point started = Clock::now();
};
struct Backend { sockaddr_in addr; size_t active = 0; };

class Runtime {
  bool echo;
  int listener = -1, epoll = -1;
  uint64_t next_token = 1, next_id = 1;
  size_t cursor = 0;
  std::vector<Backend> backends;
  std::unordered_map<uint64_t, std::unique_ptr<Connection>> connections;
  struct Reference { uint64_t id; int side; };
  std::unordered_map<uint64_t, Reference> references;

  void interest(Endpoint &e, bool read) {
    epoll_event event{};
    event.data.u64 = e.token;
    event.events = EPOLLET;
    if (read && !e.eof && !e.connecting) event.events |= EPOLLIN;
    if (e.connecting || !e.output.empty()) event.events |= EPOLLOUT;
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
    if (c.backend >= 0) --backends[c.backend].active;
    connections.erase(it);
  }
  bool update(Connection &c) {
    for (int i = 0; i < (echo ? 1 : 2); ++i) {
      auto &e = c.ends[i];
      // Try writes immediately; subscribe to EPOLLOUT only after backpressure.
      if (!e.connecting && !flush(e)) return false;
      auto &source = c.ends[echo ? 0 : 1-i];
      if (source.eof && e.output.empty() && !e.connecting && !e.write_closed) {
        if (shutdown(e.fd, SHUT_WR) < 0) return false;
        e.write_closed = true;
      }
    }
    if (c.ends[0].eof && c.ends[0].output.empty() &&
        (echo || (c.ends[1].eof && c.ends[1].output.empty()))) return false;
    for (int i = 0; i < (echo ? 1 : 2); ++i)
      interest(c.ends[i], c.ends[echo ? 0 : 1-i].output.size() < BUFFER_LIMIT);
    return true;
  }
  bool flush(Endpoint &e) {
    size_t sent = 0;
    while (sent < e.output.size()) {
      ssize_t n = send(e.fd, e.output.data()+sent, e.output.size()-sent, MSG_NOSIGNAL);
      if (n > 0) sent += static_cast<size_t>(n);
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
    if (e.connecting) {
      int error = 0;
      socklen_t length = sizeof(error);
      if (getsockopt(e.fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error)
        return false;
      e.connecting = false;
    }
    if (events & EPOLLOUT) {
      if (!flush(e)) return false;
    }
    if (!e.eof && (events & (EPOLLIN | EPOLLHUP))) {
      auto &destination = c.ends[echo ? 0 : 1-side];
      char buf[16384];
      while (destination.output.size() < BUFFER_LIMIT) {
        size_t capacity = std::min(sizeof(buf), BUFFER_LIMIT-destination.output.size());
        ssize_t n = recv(e.fd, buf, capacity, 0);
        if (n > 0) destination.output.append(buf, static_cast<size_t>(n));
        else if (n == 0) { e.eof = true; break; }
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
      int fd = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) perror("accept4");
        return;
      }
      if (connections.size() >= MAX_CONNECTIONS) { close(fd); continue; }
      auto c = std::make_unique<Connection>();
      c->ends[0].fd = fd;
      if (!echo) {
        size_t best = cursor;
        for (size_t offset = 1; offset < backends.size(); ++offset) {
          size_t candidate = (cursor+offset) % backends.size();
          if (backends[candidate].active < backends[best].active) best = candidate;
        }
        int upstream = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (upstream < 0) { close(fd); continue; }
        int result = connect(upstream, reinterpret_cast<sockaddr *>(&backends[best].addr), sizeof(sockaddr_in));
        if (result < 0 && errno != EINPROGRESS) { close(upstream); close(fd); continue; }
        c->ends[1].fd = upstream;
        c->ends[1].connecting = result < 0;
        c->backend = static_cast<int>(best);
        ++backends[best].active;
        cursor = (best+1) % backends.size();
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
  Runtime(bool is_echo, const sockaddr_in &listen_address, std::vector<Backend> targets)
      : echo(is_echo), backends(std::move(targets)) {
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
  }
  ~Runtime() {
    while (!connections.empty()) close_connection(connections.begin()->first);
    close(listener);
    close(epoll);
  }
  void loop() {
    epoll_event events[128];
    while (!stopping) {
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
      for (auto &[id, c] : connections)
        if (!echo && c->ends[1].connecting && Clock::now()-c->started > std::chrono::seconds(5))
          expired.push_back(id);
      for (auto id : expired) close_connection(id);
    }
  }
};
inline int run(int argc, char **argv, bool echo, int default_port) {
  try {
    if (argc > 1 && std::string(argv[1]) == "--help") {
      std::cout << "Usage: " << argv[0] << " [listen-port [listen-ipv4"
                << (echo ? "]]\n" : " [backend-ipv4:port ...]]]\n");
      return 0;
    }
    if (echo && argc > 3) throw std::runtime_error("Too many arguments; use --help");
    int p = argc > 1 ? port(argv[1]) : default_port;
    auto listen_address = address(argc > 2 ? argv[2] : "127.0.0.1", p);
    std::vector<Backend> backends;
    if (!echo) {
      for (int i = 3; i < argc; ++i) {
        std::string target(argv[i]);
        size_t colon = target.find(':');
        if (colon == std::string::npos) throw std::runtime_error("Backend requires IPv4:port");
        backends.push_back({address(target.substr(0, colon), port(target.c_str()+colon+1)), 0});
      }
      if (backends.empty()) for (int bp : {3491, 3492, 3493})
        backends.push_back({address("127.0.0.1", bp), 0});
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    Runtime runtime(echo, listen_address, std::move(backends));
    std::cout << (echo ? "Echo backend" : "Least-connections proxy") << " listening on "
              << (argc > 2 ? argv[2] : "127.0.0.1") << ':' << p << std::endl;
    runtime.loop();
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
} // namespace tcp
