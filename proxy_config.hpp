#pragma once
#include "health_monitor.hpp"
#include <arpa/inet.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace tcp {
struct Network {
  uint32_t address, mask;
  bool contains(uint32_t ip) const { return (ip & mask) == address; }
};
inline int number(const std::string &s, int low, int high) {
  size_t used = 0;
  int n = std::stoi(s, &used);
  if (used != s.size() || n < low || n > high) throw std::runtime_error("Invalid number: " + s);
  return n;
}
inline Network network(const std::string &s) {
  auto slash = s.find('/');
  std::string host = s.substr(0, slash);
  int bits = slash == std::string::npos ? 32 : number(s.substr(slash+1), 0, 32);
  in_addr ip{};
  if (inet_pton(AF_INET, host.c_str(), &ip) != 1) throw std::runtime_error("Invalid IPv4/CIDR: " + s);
  uint32_t mask = bits == 0 ? 0 : 0xffffffffu << (32-bits);
  return {ntohl(ip.s_addr) & mask, mask};
}
struct Config {
  std::string listen_host = "127.0.0.1", algorithm = "round-robin";
  int listen_port = 3490, health_interval_ms = 1000, health_timeout_ms = 500;
  int sticky_seconds = 0, rate_per_second = 0, rate_burst = 10, handshake_timeout_ms = 5000;
  int max_connections = 100;
  std::vector<Target> backends;
  std::vector<Network> blocked;
  std::string tls_cert, tls_key;
};
inline std::string trim(const std::string &s) {
  auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return "";
  return s.substr(first, s.find_last_not_of(" \t\r\n")-first+1);
}
inline Config load_config(const std::string &path) {
  std::ifstream file(path);
  if (!file) throw std::runtime_error("Cannot open configuration: " + path);
  Config c;
  std::set<std::string> seen, targets;
  std::string line;
  while (std::getline(file, line)) {
    line = trim(line.substr(0, line.find('#')));
    if (line.empty()) continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) throw std::runtime_error("Expected key=value: " + line);
    auto key = trim(line.substr(0, eq)), value = trim(line.substr(eq+1));
    if (value.empty()) throw std::runtime_error("Empty value: " + key);
    if (key != "backend" && key != "blocked_ip" && !seen.insert(key).second)
      throw std::runtime_error("Duplicate key: " + key);
    if (key == "listen_host") { network(value); if (value.find('/') != std::string::npos) throw std::runtime_error("Listener requires an IPv4 address"); c.listen_host = value; }
    else if (key == "listen_port") c.listen_port = number(value, 1, 65535);
    else if (key == "algorithm") {
      if (value != "round-robin" && value != "least-connections") throw std::runtime_error("Unknown algorithm: " + value);
      c.algorithm = value;
    }
    else if (key == "backend") {
      auto colon = value.find(':');
      if (colon == std::string::npos || colon == 0 || value.find(':', colon+1) != std::string::npos || !targets.insert(value).second)
        throw std::runtime_error("Invalid/duplicate backend: " + value);
      c.backends.push_back({value.substr(0, colon), number(value.substr(colon+1), 1, 65535)});
      if (c.backends.size() > 128) throw std::runtime_error("At most 128 backends allowed");
    }
    else if (key == "health_interval_ms") c.health_interval_ms = number(value, 50, 60000);
    else if (key == "health_timeout_ms") c.health_timeout_ms = number(value, 50, 60000);
    else if (key == "sticky_seconds") c.sticky_seconds = number(value, 0, 86400);
    else if (key == "rate_per_second") c.rate_per_second = number(value, 0, 1000000);
    else if (key == "rate_burst") c.rate_burst = number(value, 1, 1000000);
    else if (key == "max_connections") c.max_connections = number(value, 1, 10000);
    else if (key == "handshake_timeout_ms") c.handshake_timeout_ms = number(value, 100, 60000);
    else if (key == "blocked_ip") c.blocked.push_back(network(value));
    else if (key == "tls_cert") c.tls_cert = value;
    else if (key == "tls_key") c.tls_key = value;
    else throw std::runtime_error("Unknown configuration key: " + key);
  }
  if (file.bad()) throw std::runtime_error("Failed to read configuration");
  if (c.backends.empty()) throw std::runtime_error("At least one backend is required");
  if (c.tls_cert.empty() != c.tls_key.empty()) throw std::runtime_error("TLS requires both tls_cert and tls_key");
  auto folder = std::filesystem::absolute(path).parent_path();
  for (auto *name : {&c.tls_cert, &c.tls_key})
    if (!name->empty()) *name = (folder / *name).lexically_normal().string();
  return c;
}
} // namespace tcp
