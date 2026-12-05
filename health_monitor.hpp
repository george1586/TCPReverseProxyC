#pragma once
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tcp {
struct Target { std::string host; int port; };
struct Health { sockaddr_in address{}; bool up = false; };

// DNS and TCP probes run outside the forwarding loop. Probe sockets are never
// counted as client sessions. Resolve names every cycle for Docker recreation.
class HealthMonitor {
  std::vector<Target> targets;
  int interval_ms, timeout_ms;
  std::mutex mutex;
  std::condition_variable wake;
  bool stopping = false;
  std::vector<Health> latest;
  std::thread worker;

  std::vector<Health> probe() const {
    std::vector<Health> results(targets.size());
    std::vector<pollfd> pending(targets.size(), {-1, POLLOUT, 0});
    for (size_t i = 0; i < targets.size(); ++i) {
      addrinfo hint{}, *resolved = nullptr;
      hint.ai_family = AF_INET;
      hint.ai_socktype = SOCK_STREAM;
      auto service = std::to_string(targets[i].port);
      if (getaddrinfo(targets[i].host.c_str(), service.c_str(), &hint, &resolved)) continue;
      results[i].address = *reinterpret_cast<sockaddr_in *>(resolved->ai_addr);
      freeaddrinfo(resolved);
      int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
      if (fd < 0) continue;
      int rc = connect(fd, reinterpret_cast<sockaddr *>(&results[i].address), sizeof(sockaddr_in));
      if (rc == 0) { results[i].up = true; close(fd); }
      else if (errno == EINPROGRESS) pending[i].fd = fd;
      else close(fd);
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
      bool any = false;
      for (const auto &p : pending) any = any || p.fd >= 0;
      if (!any) break;
      auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) break;
      int rc = poll(pending.data(), pending.size(), static_cast<int>(left));
      if (rc < 0 && errno == EINTR) continue;
      if (rc <= 0) break;
      for (size_t i = 0; i < pending.size(); ++i) {
        auto &p = pending[i];
        if (p.fd < 0 || !p.revents) continue;
        int error = 0;
        socklen_t len = sizeof(error);
        results[i].up = (p.revents & POLLOUT) &&
            getsockopt(p.fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0;
        close(p.fd);
        p.fd = -1;
      }
    }
    for (auto &p : pending) if (p.fd >= 0) close(p.fd);
    return results;
  }
public:
  HealthMonitor(std::vector<Target> endpoints, int interval, int timeout)
      : targets(std::move(endpoints)), interval_ms(interval), timeout_ms(timeout), latest(probe()) {
    worker = std::thread([this] {
      std::unique_lock<std::mutex> lock(mutex);
      while (!wake.wait_for(lock, std::chrono::milliseconds(interval_ms), [this] { return stopping; })) {
        lock.unlock();
        auto results = probe();
        lock.lock();
        latest = std::move(results);
      }
    });
  }
  ~HealthMonitor() {
    { std::lock_guard<std::mutex> lock(mutex); stopping = true; }
    wake.notify_one();
    worker.join();
  }
  std::vector<Health> snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    return latest;
  }
};
} // namespace tcp
