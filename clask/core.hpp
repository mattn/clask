#ifndef INCLUDE_CLASK_HPP_
#define INCLUDE_CLASK_HPP_

#define _CRT_SECURE_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>
#include <string>
#include <optional>
#include <unordered_map>
#include <exception>
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <thread>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <atomic>
#include <filesystem>
#include <chrono>
#include <limits>
#include <cstring>
#include <stdexcept>

#ifdef _WIN32
# include <ws2tcpip.h>
inline static void socket_perror(const char *s) {
  char buf[512];
  FormatMessageA(
      FORMAT_MESSAGE_FROM_SYSTEM,
      nullptr,
      WSAGetLastError(),
      0,
      buf,
      sizeof(buf) / sizeof(buf[0]),
      nullptr);
  std::cerr << s << ": " << buf << "\n";
}
typedef char sockopt_t;
# ifndef SHUT_WR
#  define SHUT_WR SD_SEND
# endif
#else
# include <unistd.h>
# include <sys/fcntl.h>
# include <sys/types.h>
# include <sys/socket.h>
# include <poll.h>
# include <netinet/in.h>
# include <arpa/inet.h>
# include <netdb.h>
#define closesocket(fd) close(fd)
#define socket_perror(s) perror(s)
typedef int sockopt_t;
#endif

#include "picohttpparser.h"
#include "picohttpparser.c"

#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif

namespace clask {

constexpr int keep_alive_timeout_ms = 5000;
// Requests with a larger Content-Length are rejected with 413 before the body
// is read, so a single client cannot make the server buffer unbounded memory.
// Use server_t::max_body_size(0) to opt out of the limit.
constexpr size_t default_max_body_size = 16 * 1024 * 1024;
// An error response can be sent while the request body is still unread. Closing
// a socket that has unread data makes Linux discard it and send RST, which can
// hide the response from the client, so the remaining input is flushed first.
// The budget is bounded in both time and bytes because the body may be
// arbitrarily large, or may never finish arriving.
constexpr int lingering_close_timeout_ms = 1000;
constexpr size_t lingering_close_max_bytes = 256 * 1024;
constexpr size_t accept_queue_factor = 64;
constexpr unsigned int default_worker_count = 4;

struct socket_wait_event {
  int fd;
  bool readable;
  bool closed;
};

struct socket_wait_result {
  bool server_readable;
  std::vector<socket_wait_event> events;
  bool worker_completed = false;
};

struct connection_state {
  int fd;
  std::string remote;
  std::chrono::steady_clock::time_point idle_since = std::chrono::steady_clock::now();
};

struct completed_connection {
  connection_state conn;
  bool keep_alive;
};

// A nonblocking socket pair lets worker completions interrupt poll/select.
class event_loop_wakeup {
  int reader_ = -1;
  int writer_ = -1;
public:
  event_loop_wakeup() = default;
  event_loop_wakeup(const event_loop_wakeup&) = delete;
  event_loop_wakeup& operator=(const event_loop_wakeup&) = delete;
  ~event_loop_wakeup() {
    if (reader_ >= 0) closesocket(reader_);
    if (writer_ >= 0) closesocket(writer_);
  }
  int fd() const { return reader_; }
  void open() {
    if (reader_ >= 0) return;
#ifdef _WIN32
    auto listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == INVALID_SOCKET) throw std::runtime_error("wakeup socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(addr);
    if (bind(listener, (sockaddr*) &addr, size) != 0
        || getsockname(listener, (sockaddr*) &addr, &size) != 0
        || listen(listener, 1) != 0) {
      closesocket(listener);
      throw std::runtime_error("wakeup listener");
    }
    writer_ = (int) socket(AF_INET, SOCK_STREAM, 0);
    if (writer_ < 0 || connect(writer_, (sockaddr*) &addr, size) != 0) {
      closesocket(listener);
      throw std::runtime_error("wakeup connect");
    }
    reader_ = (int) accept(listener, nullptr, nullptr);
    closesocket(listener);
    if (reader_ < 0) throw std::runtime_error("wakeup accept");
    const int nodelay = 1;
    if (setsockopt(writer_, IPPROTO_TCP, TCP_NODELAY,
        (const char*) &nodelay, sizeof(nodelay)) != 0) {
      throw std::runtime_error("wakeup nodelay");
    }
    u_long nonblocking = 1;
    if (ioctlsocket(reader_, FIONBIO, &nonblocking) != 0
        || ioctlsocket(writer_, FIONBIO, &nonblocking) != 0) {
      throw std::runtime_error("wakeup nonblocking");
    }
#else
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
      throw std::runtime_error("wakeup socketpair");
    }
    reader_ = pair[0];
    writer_ = pair[1];
    for (int fd : pair) {
      auto flags = fcntl(fd, F_GETFL, 0);
      if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        throw std::runtime_error("wakeup nonblocking");
      }
    }
#endif
  }
  void notify() {
    while (send(writer_, "x", 1, MSG_NOSIGNAL) < 0) {
#ifdef _WIN32
      if (WSAGetLastError() == WSAEINTR) continue;
#else
      if (errno == EINTR) continue;
#endif
      // A full socket is already readable, so another byte is unnecessary.
      break;
    }
  }
  void drain() {
    char buf[256];
    for (;;) {
      auto n = recv(reader_, buf, sizeof(buf), 0);
      if (n > 0) continue;
      if (n < 0) {
#ifdef _WIN32
        if (WSAGetLastError() == WSAEINTR) continue;
#else
        if (errno == EINTR) continue;
#endif
      }
      break;
    }
  }
};

struct server_runtime_state {
  std::mutex ready_queue_mu;
  std::condition_variable ready_queue_cv;
  std::deque<connection_state> ready_queue;
  size_t waiting_workers = 0;
  bool stop = false;
  std::mutex completed_queue_mu;
  std::deque<completed_connection> completed_queue;
  std::unordered_map<int, connection_state> idle_connections;
  std::atomic<size_t> tracked_connections{0};
  event_loop_wakeup wakeup;
};

struct ip_network {
  int family;
  unsigned char addr[16];
  int prefix;
};

// Where to find the client address when the server sits behind proxies.
// The header is honored only for connections from a trusted proxy.
struct real_ip_config {
  std::vector<ip_network> trusted_proxies;
  std::string header;
};

struct server_runtime_config {
  unsigned int worker_count;
  size_t accept_queue_limit;
  int socket_timeout_ms;
  size_t max_body_size;
  real_ip_config real_ip;
};

struct listen_address {
  std::string host;
  int port;
};

struct static_path_resolution {
  bool matched;
  bool forbidden;
  std::string path;
};

struct path_segment {
  std::string value;
  size_t next_offset;
  bool placeholder;
  bool has_more;
};

enum class route_method {
  get,
  post,
  query,
};

inline void drain_completed_connections(server_runtime_state& runtime);
inline void expire_idle_connections(
    server_runtime_state& runtime,
    int idle_timeout_ms,
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
inline void accept_ready_connection(
    int server_fd,
    size_t accept_queue_limit,
    server_runtime_state& runtime,
    int socket_timeout_ms = keep_alive_timeout_ms);
inline void requeue_readable_idle_connections(
    const std::vector<socket_wait_event>& events,
    server_runtime_state& runtime);

inline bool set_socket_timeout(int s, int optname, int timeout_ms) {
#ifdef _WIN32
  DWORD timeout = (DWORD) timeout_ms;
  return setsockopt(s, SOL_SOCKET, optname, (const char*) &timeout, sizeof(timeout)) == 0;
#else
  struct timeval timeout = {
    .tv_sec = timeout_ms / 1000,
    .tv_usec = (timeout_ms % 1000) * 1000,
  };
  return setsockopt(s, SOL_SOCKET, optname, &timeout, sizeof(timeout)) == 0;
#endif
}

inline socket_wait_result wait_socket_events(
    int server_fd,
    const std::unordered_map<int, connection_state>& idle_connections,
    int timeout_ms,
    int wakeup_fd = -1) {
  socket_wait_result result{
    .server_readable = false,
    .events = {},
  };
#ifdef _WIN32
  fd_set readfds;
  FD_ZERO(&readfds);
  FD_SET((SOCKET) server_fd, &readfds);
  SOCKET maxfd = (SOCKET) server_fd;
  size_t fd_count = 1;
  if (wakeup_fd >= 0 && fd_count < FD_SETSIZE) {
    FD_SET((SOCKET) wakeup_fd, &readfds);
    maxfd = std::max(maxfd, (SOCKET) wakeup_fd);
    ++fd_count;
  }
  for (const auto& conn : idle_connections) {
    if (fd_count >= FD_SETSIZE) break;
    auto fd = (SOCKET) conn.second.fd;
    FD_SET(fd, &readfds);
    ++fd_count;
    if (fd > maxfd) {
      maxfd = fd;
    }
  }
  timeval timeout = {
    .tv_sec = timeout_ms / 1000,
    .tv_usec = (timeout_ms % 1000) * 1000,
  };
  auto ready = select((int) maxfd + 1, &readfds, nullptr, nullptr, &timeout);
  if (ready < 0) {
    throw std::runtime_error("select");
  }
  result.server_readable = FD_ISSET((SOCKET) server_fd, &readfds);
  result.worker_completed = wakeup_fd >= 0 && FD_ISSET((SOCKET) wakeup_fd, &readfds);
  result.events.reserve(idle_connections.size());
  for (const auto& conn : idle_connections) {
    if (FD_ISSET((SOCKET) conn.second.fd, &readfds)) {
      result.events.push_back(socket_wait_event {
        .fd = conn.second.fd,
        .readable = true,
        .closed = false,
      });
    }
  }
#else
  std::vector<pollfd> fds;
  fds.reserve(idle_connections.size() + 1 + (wakeup_fd >= 0 ? 1 : 0));
  fds.push_back(pollfd {
    .fd = server_fd,
    .events = POLLIN,
    .revents = 0,
  });
  for (const auto& conn : idle_connections) {
    fds.push_back(pollfd {
      .fd = conn.second.fd,
      .events = POLLIN,
      .revents = 0,
    });
  }
  const auto connection_fds = fds.size();
  if (wakeup_fd >= 0) {
    fds.push_back(pollfd{wakeup_fd, POLLIN, 0});
  }
  auto ready = poll(fds.data(), fds.size(), timeout_ms);
  if (ready < 0) {
    if (errno == EINTR) {
      return result;
    }
    throw std::runtime_error("poll");
  }
  result.server_readable = ready > 0 && (fds.front().revents & POLLIN);
  result.worker_completed = wakeup_fd >= 0 && (fds.back().revents & POLLIN);
  result.events.reserve(idle_connections.size());
  for (size_t i = 1; i < connection_fds; i++) {
    if (fds[i].revents == 0) {
      continue;
    }
    result.events.push_back(socket_wait_event {
      .fd = fds[i].fd,
      .readable = (fds[i].revents & POLLIN) != 0,
      .closed = (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0,
    });
  }
#endif
  return result;
}

// Send the FIN, then read and discard whatever the peer is still sending, so
// that closing the socket does not turn the already written response into a RST.
inline void lingering_close(int s, int timeout_ms) {
  shutdown(s, SHUT_WR);
  const auto budget = timeout_ms > 0 && timeout_ms < lingering_close_timeout_ms
      ? timeout_ms
      : lingering_close_timeout_ms;
  // Without this the socket timeout of the connection would apply to each recv.
  set_socket_timeout(s, SO_RCVTIMEO, budget);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(budget);
  char buf[4096];
  size_t drained = 0;
  while (drained < lingering_close_max_bytes
      && std::chrono::steady_clock::now() < deadline) {
    ssize_t rret;
    while ((rret = recv(s, buf, sizeof(buf), 0)) == -1 && errno == EINTR);
    // EOF, a reset, or the recv timeout: there is nothing left worth waiting for.
    if (rret <= 0) break;
    drained += (size_t) rret;
  }
  closesocket(s);
}

inline bool send_all(int s, const char* data, size_t size) {
  while (size > 0) {
    const auto chunk = (int) std::min(size, (size_t) std::numeric_limits<int>::max());
    auto sent = send(s, data, chunk, MSG_NOSIGNAL);
    if (sent < 0) {
#ifdef _WIN32
      if (WSAGetLastError() == WSAEINTR) continue;
#else
      if (errno == EINTR) continue;
#endif
      return false;
    }
    if (sent == 0) return false;
    data += sent;
    size -= (size_t) sent;
  }
  return true;
}

inline void send_service_unavailable_response(int s) {
  static const std::string busy_response =
      "HTTP/1.1 503 Service Unavailable\r\n"
      "Content-Type: text/plain\r\n"
      "Connection: Close\r\n"
      "Content-Length: 19\r\n\r\n"
      "Service Unavailable";
  send_all(s, busy_response.data(), busy_response.size());
}

inline bool accept_connection(
    int server_fd,
    connection_state& conn) {
  struct sockaddr_in client_address{};
  socklen_t client_addrlen = sizeof(client_address);
  auto s = (int) accept(server_fd, (struct sockaddr *)&client_address, &client_addrlen);
  if (s < 0) {
    return false;
  }
  char addr_buf[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &client_address.sin_addr, addr_buf, INET_ADDRSTRLEN);
  conn = connection_state {
    .fd = s,
    .remote = std::string(addr_buf),
  };
  return true;
}

inline int create_listening_socket(const std::string& host, int port) {
  int server_fd;
  struct sockaddr_in address{};
  sockopt_t opt = 1;

  if ((server_fd = (int) socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    throw std::runtime_error("socket failed");
  }

  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, (int) sizeof(opt))) {
    throw std::runtime_error("setsockopt");
  }
  address.sin_family = AF_INET;
  if (host.empty()) {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else {
    struct addrinfo hints{}, *result = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
      if (result) freeaddrinfo(result);
      throw std::runtime_error("getaddrinfo failed");
    }
    address.sin_addr = ((struct sockaddr_in*)result->ai_addr)->sin_addr;
    freeaddrinfo(result);
  }
  address.sin_port = htons((u_short) port);

  if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
    throw std::runtime_error("bind failed");
  }
  if (listen(server_fd, SOMAXCONN) < 0) {
    throw std::runtime_error("listen");
  }
  return server_fd;
}

inline listen_address parse_listen_address(const std::string& addr) {
  auto pos = addr.find_last_of(':');
  if (pos == std::string::npos) {
    throw std::runtime_error("invalid host:port");
  }
  return listen_address{
    .host = addr.substr(0, pos),
    .port = std::stoi(addr.substr(pos + 1)),
  };
}

inline listen_address make_listen_address(int port) {
  return listen_address{
    .host = "",
    .port = port,
  };
}

inline bool contains_parent_reference(const std::string& path) {
  return path.find("..") != std::string::npos;
}

inline bool contains_nul(const std::string& s) {
  return s.find('\0') != std::string::npos;
}

inline bool is_valid_utf8(const std::string& input) {
  size_t i = 0;
  const size_t n = input.size();
  while (i < n) {
    unsigned char c = static_cast<unsigned char>(input[i]);
    if (c < 0x80) {
      i++;
    } else if (c >= 0xC2 && c <= 0xDF) {
      if (i + 1 >= n) return false;
      unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
      if ((c1 & 0xC0) != 0x80) return false;
      i += 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      if (i + 2 >= n) return false;
      unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
      unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
      if (c == 0xE0 && c1 < 0xA0) return false;
      if (c == 0xED && c1 >= 0xA0) return false;
      i += 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      if (i + 3 >= n) return false;
      unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
      unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
      unsigned char c3 = static_cast<unsigned char>(input[i + 3]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      if (c == 0xF0 && c1 < 0x90) return false;
      if (c == 0xF4 && c1 >= 0x90) return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

inline bool is_path_within_dir(
    const std::filesystem::path& candidate,
    const std::filesystem::path& base_dir) {
  std::error_code ec;
  auto base = std::filesystem::weakly_canonical(base_dir, ec);
  if (ec) return false;
  auto target = std::filesystem::weakly_canonical(candidate, ec);
  if (ec) return false;

  auto collect_parts = [](const std::filesystem::path& p) {
    std::vector<std::filesystem::path> parts;
    for (const auto& part : p) {
      if (!part.empty() && part != ".") {
        parts.push_back(part);
      }
    }
    return parts;
  };
  auto base_parts = collect_parts(base);
  auto target_parts = collect_parts(target);
  if (target_parts.size() < base_parts.size()) {
    return false;
  }
  for (size_t i = 0; i < base_parts.size(); ++i) {
    if (target_parts[i] != base_parts[i]) {
      return false;
    }
  }
  return true;
}

inline path_segment parse_path_segment(const std::string& path, size_t offset) {
  auto pos = path.find('/', offset + 1);
  auto has_more = pos != std::string::npos;
  if (!has_more) {
    pos = path.size();
  }

  auto raw = path.substr(offset + 1, pos - offset - 1);
  auto placeholder = !raw.empty() && raw[0] == ':';
  if (placeholder) {
    raw = raw.substr(1);
  }

  return path_segment{
    .value = std::move(raw),
    .next_offset = pos,
    .placeholder = placeholder,
    .has_more = has_more,
  };
}

inline std::optional<route_method> parse_route_method(const std::string& method) {
  if (method == "GET" || method == "HEAD") {
    return route_method::get;
  }
  if (method == "POST") {
    return route_method::post;
  }
  if (method == "QUERY") {
    return route_method::query;
  }
  return std::nullopt;
}

inline void initialize_network_runtime() {
#ifdef _WIN32
  WSADATA wsa;
  (void) WSAStartup(MAKEWORD(2, 0), &wsa);
#endif
}

inline unsigned int resolve_worker_count(unsigned int configured_worker_count) {
  auto worker_count = configured_worker_count;
  if (worker_count == 0) {
    worker_count = std::thread::hardware_concurrency();
    if (worker_count == 0) {
      worker_count = default_worker_count;
    } else {
      worker_count *= 2;
    }
  }
  return worker_count;
}

inline size_t resolve_accept_queue_limit(
    size_t configured_accept_queue_limit,
    unsigned int worker_count) {
  if (configured_accept_queue_limit > 0) {
    return configured_accept_queue_limit;
  }
  return worker_count * accept_queue_factor;
}

inline server_runtime_config resolve_server_runtime_config(
    unsigned int configured_worker_count,
    size_t configured_accept_queue_limit,
    int socket_timeout_ms,
    size_t max_body_size = default_max_body_size,
    real_ip_config real_ip = {}) {
  auto worker_count = resolve_worker_count(configured_worker_count);
  return server_runtime_config{
    .worker_count = worker_count,
    .accept_queue_limit = resolve_accept_queue_limit(
        configured_accept_queue_limit,
        worker_count),
    .socket_timeout_ms = socket_timeout_ms,
    .max_body_size = max_body_size,
    .real_ip = std::move(real_ip),
  };
}

inline void complete_connection(
    server_runtime_state& runtime,
    connection_state conn,
    bool keep_alive) {
  bool notify;
  {
    std::lock_guard<std::mutex> lk(runtime.completed_queue_mu);
    notify = runtime.completed_queue.empty();
    runtime.completed_queue.push_back(completed_connection{
      .conn = std::move(conn),
      .keep_alive = keep_alive,
    });
  }
  if (notify) runtime.wakeup.notify();
}

template <typename HandleConnectionFn>
inline std::vector<std::thread> start_worker_pool(
    unsigned int worker_count,
    server_runtime_state& runtime,
    HandleConnectionFn&& handle_connection) {
  std::vector<std::thread> workers;
  workers.reserve(worker_count);
  for (unsigned int n = 0; n < worker_count; n++) {
    workers.emplace_back([&runtime, &handle_connection]() {
      while (true) {
        connection_state conn;
        {
          std::unique_lock<std::mutex> lk(runtime.ready_queue_mu);
          ++runtime.waiting_workers;
          runtime.ready_queue_cv.wait(lk, [&]() {
            return runtime.stop || !runtime.ready_queue.empty();
          });
          --runtime.waiting_workers;
          if (runtime.stop && runtime.ready_queue.empty()) {
            return;
          }
          conn = std::move(runtime.ready_queue.front());
          runtime.ready_queue.pop_front();
        }
        auto keep_alive = handle_connection(conn.fd, conn.remote);
        complete_connection(runtime, std::move(conn), keep_alive);
      }
    });
  }
  return workers;
}

template <typename HandleConnectionFn>
inline void run_server_event_loop(
    int server_fd,
    unsigned int worker_count,
    size_t accept_queue_limit,
    server_runtime_state& runtime,
    HandleConnectionFn&& handle_connection,
    int socket_timeout_ms = keep_alive_timeout_ms) {
  runtime.wakeup.open();
  auto workers = start_worker_pool(
      worker_count,
      runtime,
      std::forward<HandleConnectionFn>(handle_connection));
  struct worker_guard {
    server_runtime_state& runtime;
    std::vector<std::thread>& workers;
    ~worker_guard() {
      {
        std::lock_guard<std::mutex> lk(runtime.ready_queue_mu);
        runtime.stop = true;
      }
      runtime.ready_queue_cv.notify_all();
      for (auto& w : workers) {
        if (w.joinable()) w.join();
      }
    }
  } guard{runtime, workers};

  while (true) {
    drain_completed_connections(runtime);
    expire_idle_connections(runtime, socket_timeout_ms);
    auto wait_result = wait_socket_events(server_fd, runtime.idle_connections, 100, runtime.wakeup.fd());
    // Clear the notification before draining its queue so a concurrent
    // completion is either consumed now or leaves a notification for next time.
    if (wait_result.worker_completed) runtime.wakeup.drain();
    drain_completed_connections(runtime);
    if (!wait_result.server_readable && wait_result.events.empty()) {
      continue;
    }

    if (wait_result.server_readable) {
      accept_ready_connection(server_fd, accept_queue_limit, runtime, socket_timeout_ms);
    }

    requeue_readable_idle_connections(wait_result.events, runtime);
  }
}

inline void enqueue_ready_connection(
    server_runtime_state& runtime,
    connection_state conn) {
  bool notify;
  {
    std::lock_guard<std::mutex> lk(runtime.ready_queue_mu);
    runtime.ready_queue.emplace_back(std::move(conn));
    notify = runtime.waiting_workers > 0;
  }
  if (notify) runtime.ready_queue_cv.notify_one();
}

inline void drain_completed_connections(
    server_runtime_state& runtime) {
  std::unique_lock<std::mutex> lk(runtime.completed_queue_mu);
  if (runtime.completed_queue.empty()) return;
  std::deque<completed_connection> drained;
  drained.swap(runtime.completed_queue);
  lk.unlock();
  const auto now = std::chrono::steady_clock::now();
  for (auto& conn : drained) {
    if (conn.keep_alive) {
#ifdef _WIN32
      // select() on Windows cannot watch more than FD_SETSIZE descriptors.
      if (runtime.idle_connections.size() + 2 >= FD_SETSIZE) {
        closesocket(conn.conn.fd);
        runtime.tracked_connections--;
        continue;
      }
#endif
      conn.conn.idle_since = now;
      runtime.idle_connections.emplace(conn.conn.fd, std::move(conn.conn));
    } else {
      runtime.tracked_connections--;
    }
  }
}

inline void expire_idle_connections(
    server_runtime_state& runtime,
    int idle_timeout_ms,
    std::chrono::steady_clock::time_point now) {
  if (idle_timeout_ms <= 0 || runtime.idle_connections.empty()) {
    return;
  }
  const auto limit = std::chrono::milliseconds(idle_timeout_ms);
  for (auto it = runtime.idle_connections.begin(); it != runtime.idle_connections.end(); ) {
    if (now - it->second.idle_since >= limit) {
      closesocket(it->first);
      runtime.tracked_connections--;
      it = runtime.idle_connections.erase(it);
    } else {
      ++it;
    }
  }
}

inline void accept_ready_connection(
    int server_fd,
    size_t accept_queue_limit,
    server_runtime_state& runtime,
    int socket_timeout_ms) {
  if (runtime.tracked_connections.load() >= accept_queue_limit) {
    connection_state conn{};
    if (accept_connection(server_fd, conn)) {
      set_socket_timeout(conn.fd, SO_SNDTIMEO, 500);
      send_service_unavailable_response(conn.fd);
      closesocket(conn.fd);
    }
    return;
  }

  connection_state conn{};
  if (!accept_connection(server_fd, conn)) {
    socket_perror("accept");
    return;
  }
  if (!set_socket_timeout(conn.fd, SO_RCVTIMEO, socket_timeout_ms)
      || !set_socket_timeout(conn.fd, SO_SNDTIMEO, socket_timeout_ms)) {
    closesocket(conn.fd);
    return;
  }
  runtime.tracked_connections++;
  enqueue_ready_connection(runtime, std::move(conn));
}

inline void requeue_readable_idle_connections(
    const std::vector<socket_wait_event>& events,
    server_runtime_state& runtime) {
  std::vector<connection_state> ready;
  ready.reserve(events.size());
  for (const auto& event : events) {
    auto it = runtime.idle_connections.find(event.fd);
    if (it == runtime.idle_connections.end()) {
      continue;
    }
    if (event.closed) {
      closesocket(it->first);
      runtime.tracked_connections--;
      runtime.idle_connections.erase(it);
      continue;
    }
    if (event.readable) {
      ready.emplace_back(std::move(it->second));
      runtime.idle_connections.erase(it);
    }
  }
  if (ready.empty()) return;
  size_t notify_count;
  {
    std::lock_guard<std::mutex> lk(runtime.ready_queue_mu);
    for (auto& conn : ready) runtime.ready_queue.emplace_back(std::move(conn));
    notify_count = std::min(ready.size(), runtime.waiting_workers);
  }
  while (notify_count-- > 0) runtime.ready_queue_cv.notify_one();
}

inline bool send_text_response(
    int s,
    int code,
    const std::string& reason,
    const std::string& body,
    bool keep_alive,
    bool head_only = false) {
  std::ostringstream os;
  os << "HTTP/1.1 " << code << " " << reason
     << "\r\nContent-Type: text/plain\r\nConnection: "
     << (keep_alive ? "Keep-Alive" : "Close")
     << "\r\nContent-Length: " << body.size()
     << "\r\n\r\n";
  if (!head_only) {
    os << body;
  }
  const auto output = os.str();
  return send_all(s, output.data(), output.size());
}

typedef enum class _log_level {ERR, WARN, INFO, DEBUG} log_level;

class logger {
protected:
  std::ostringstream os;
  log_level lv;
  bool enabled;

private:
  logger(const logger&) = delete;
  logger& operator =(const logger&) = delete;

public:
  static log_level default_level;
  logger() : lv(clask::log_level::INFO), enabled(false) {};
  logger(logger&&) = default;
  logger& operator =(logger&&) = default;
  virtual ~logger();
  std::ostringstream& get(log_level level = log_level::INFO);
  static log_level& level();
};

inline bool safe_localtime(std::time_t t, std::tm& out) {
#ifdef _WIN32
  return localtime_s(&out, &t) == 0;
#else
  return localtime_r(&t, &out) != nullptr;
#endif
}

inline bool safe_gmtime(std::time_t t, std::tm& out) {
#ifdef _WIN32
  return gmtime_s(&out, &t) == 0;
#else
  return gmtime_r(&t, &out) != nullptr;
#endif
}

inline std::time_t safe_timegm(std::tm& tm) {
#ifdef _WIN32
  return _mkgmtime(&tm);
#else
  return timegm(&tm);
#endif
}

inline std::mutex& log_mutex() {
  static std::mutex mu;
  return mu;
}

inline std::ostringstream& logger::get(log_level level) {
  lv = level;
  enabled = (lv >= logger::level());
  if (enabled) {
    auto t = std::time(nullptr);
    std::tm tm{};
    if (safe_localtime(t, tm)) {
      os << std::put_time(&tm, "%Y/%m/%d %H:%M:%S ");
    }
    switch (level) {
      case log_level::ERR: os << "ERR: "; break;
      case log_level::WARN: os << "WARN: "; break;
      case log_level::INFO: os << "INFO: "; break;
      case log_level::DEBUG: os << "DEBUG: "; break;
      default: break;
    }
  }
  return os;
}

inline logger::~logger() {
  if (enabled) {
    os << "\n";
    std::lock_guard<std::mutex> lk(log_mutex());
    std::cerr << os.str();
  }
}

#define CLASK_LOG(lvl) \
  if (lvl < clask::logger::level()) ; \
  else clask::logger().get(lvl)

template <typename TP>
std::time_t to_time_t(TP tp) {
  using namespace std::chrono;
  auto sctp = time_point_cast<system_clock::duration>(tp - TP::clock::now() + system_clock::now());
  return system_clock::to_time_t(sctp);
}

inline std::wstring to_wstring(const std::string& input) {
  std::wstring result;
  result.reserve(input.length());
  size_t i = 0;
  const size_t n = input.length();
  while (i < n) {
    unsigned char c = static_cast<unsigned char>(input[i]);
    if (c < 0x80) {
      result.push_back(static_cast<wchar_t>(c));
      i++;
    } else if (c >= 0xC2 && c <= 0xDF && i + 1 < n
        && (static_cast<unsigned char>(input[i + 1]) & 0xC0) == 0x80) {
      wchar_t wc = static_cast<wchar_t>(
          ((c & 0x1F) << 6) | (static_cast<unsigned char>(input[i + 1]) & 0x3F));
      result.push_back(wc);
      i += 2;
    } else if (c >= 0xE0 && c <= 0xEF && i + 2 < n) {
      unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
      unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80
          && !(c == 0xE0 && c1 < 0xA0)
          && !(c == 0xED && c1 >= 0xA0)) {
        wchar_t wc = static_cast<wchar_t>(
            ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F));
        result.push_back(wc);
        i += 3;
      } else {
        result.push_back(static_cast<wchar_t>(0xFFFD));
        i++;
      }
    } else if (c >= 0xF0 && c <= 0xF4 && i + 3 < n) {
      unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
      unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
      unsigned char c3 = static_cast<unsigned char>(input[i + 3]);
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80
          && !(c == 0xF0 && c1 < 0x90)
          && !(c == 0xF4 && c1 >= 0x90)) {
        char32_t cp = (static_cast<char32_t>(c & 0x07) << 18)
            | (static_cast<char32_t>(c1 & 0x3F) << 12)
            | (static_cast<char32_t>(c2 & 0x3F) << 6)
            | static_cast<char32_t>(c3 & 0x3F);
        if constexpr (sizeof(wchar_t) >= 4) {
          result.push_back(static_cast<wchar_t>(cp));
        } else {
          cp -= 0x10000;
          result.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
          result.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
        }
        i += 4;
      } else {
        result.push_back(static_cast<wchar_t>(0xFFFD));
        i++;
      }
    } else {
      result.push_back(static_cast<wchar_t>(0xFFFD));
      i++;
    }
  }
  return result;
}

inline std::string camelize(std::string& s) {
  auto n = s.length();
  for (size_t i = 0; i < n; i++) {
    auto uc = static_cast<unsigned char>(s[i]);
    if (i == 0 || s[i - 1] == ' ' || s[i - 1] == '-') {
      s[i] = (char) std::toupper(uc);
    } else {
      s[i] = (char) std::tolower(uc);
    }
  }
  return s.substr(0, n);
}

inline void trim_string(std::string& s, const std::string& cutsel = " \t\v\r\n") {
  auto left = s.find_first_not_of(cutsel);
  if (left == std::string::npos) {
    s.clear();
    return;
  }
  auto right = s.find_last_not_of(cutsel);
  s = s.substr(left, right - left + 1);
}

inline std::vector<std::string> split_string(const std::string& s, char delim, size_t max_elems = -1) {
  std::vector<std::string> elems;
  std::stringstream ss(s);
  std::string item;
  while (getline(ss, item, delim)) {
    if (!item.empty() && elems.size() < max_elems) {
      elems.push_back(item);
    }
  }
  return elems;
}

inline std::string html_encode(const std::string& value) {
  std::string buf;
  buf.reserve(value.size());
  for (const char & c : value) {
    switch (c) {
      case '&':  buf.append("&amp;");  break;
      case '\"': buf.append("&quot;"); break;
      case '\'': buf.append("&apos;"); break;
      case '<':  buf.append("&lt;");   break;
      case '>':  buf.append("&gt;");   break;
      default:   buf.append(&c, 1); break;
    }
  }
  return buf;
}

inline std::string url_encode(const std::string &value, bool escape_slash = true) {
  std::ostringstream os;
  os.fill('0');
  os << std::hex;
  for (char c : value) {
    auto uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) || c == '-' || c == '_' || c == '.' || c == '~') {
      os << c;
      continue;
    }
    if (!escape_slash && c == '/') {
      os << c;
      continue;
    }
    os << std::uppercase;
    os << '%' << std::setw(2) << int((unsigned char) c);
    os << std::nouppercase;
  }
  return os.str();
}

inline std::string url_decode(const std::string &s) {
  std::string ret;
  ret.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && s.size() - i >= 3
        && std::isxdigit(static_cast<unsigned char>(s[i + 1]))
        && std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      const int hi = s[i + 1] - (s[i + 1] <= '9' ? '0' : (s[i + 1] <= 'F' ? 'A' : 'a') - 10);
      const int lo = s[i + 2] - (s[i + 2] <= '9' ? '0' : (s[i + 2] <= 'F' ? 'A' : 'a') - 10);
      ret += static_cast<char>(16 * hi + lo);
      i += 2;
      continue;
    }
    ret += s[i];
  }
  return ret;
}

typedef std::pair<std::string, std::string> header;

typedef struct _part {
  std::vector<header> headers;
  std::string body;
  std::string header_value(const std::string&);
  std::string filename();
  std::string name();
} part;

inline std::string part::name() {
  auto cd = header_value("content-disposition");
  while (!cd.empty()) {
    auto pos = cd.find(';');
    if (pos == std::string::npos) {
      pos = cd.size();
    }
    auto sub = cd.substr(0, pos);
    trim_string(sub, " \t");
    if (sub.size() >= 5 && sub.substr(0, 5) == "name=") {
      sub = sub.substr(5);
      trim_string(sub, "\"");
      return sub;
    }
    if (pos >= cd.size()) {
      break;
    }
    cd = cd.substr(pos + 1);
  }
  return "";
}

inline std::string part::filename() {
  auto cd = header_value("content-disposition");
  while (!cd.empty()) {
    auto pos = cd.find(';');
    if (pos == std::string::npos) {
      pos = cd.size();
    }
    auto sub = cd.substr(0, pos);
    trim_string(sub, " \t");
    if (sub.size() >= 9 && sub.substr(0, 9) == "filename=") {
      sub = sub.substr(9);
      trim_string(sub, "\"");
      return sub;
    }
    if (sub.size() >= 10 && sub.substr(0, 10) == "filename*=") {
      sub = sub.substr(10);
      auto prefix = sub.substr(0, 7);
      for (auto& c : prefix) c = (char) std::tolower(static_cast<unsigned char>(c));
      if (prefix == "utf-8''") {
        sub = url_decode(sub.substr(7));
        trim_string(sub, "\"");
        return sub;
      }
      return sub;
    }
    if (pos >= cd.size()) {
      break;
    }
    cd = cd.substr(pos + 1);
  }
  return "";
}

inline std::string part::header_value(const std::string& name) {
  std::string key = name;
  camelize(key);
  for (auto& h : headers) {
    if (h.first == key) return h.second;
  }
  return "";
}

inline static_path_resolution resolve_static_path(
    const std::string& request_uri,
    const std::string& mount_path,
    const std::string& directory) {
  if (contains_nul(request_uri) || contains_parent_reference(request_uri)) {
    return static_path_resolution{
      .matched = true,
      .forbidden = true,
      .path = "",
    };
  }

  if (request_uri.size() < mount_path.size()
      || request_uri.compare(0, mount_path.size(), mount_path) != 0) {
    return static_path_resolution{
      .matched = false,
      .forbidden = false,
      .path = "",
    };
  }

  auto relative_path = url_decode(request_uri.substr(mount_path.size()));
  if (contains_nul(relative_path)
      || !is_valid_utf8(relative_path)
      || relative_path.find('\\') != std::string::npos
      || contains_parent_reference(relative_path)) {
    return static_path_resolution{
      .matched = true,
      .forbidden = true,
      .path = "",
    };
  }

  return static_path_resolution{
    .matched = true,
    .forbidden = false,
    .path = directory + "/" + relative_path,
  };
}

static std::unordered_map<int, std::string> status_codes = {
  { 100, "Continue" },
  { 101, "Switching Protocols" },
  { 102, "Processing" },
  { 200, "OK" },
  { 201, "Created" },
  { 202, "Accepted" },
  { 203, "Non-Authoritative Information" },
  { 204, "No Content" },
  { 205, "Reset Content" },
  { 206, "Partial Content" },
  { 207, "Multi-Status" },
  { 208, "Already Reported" },
  { 300, "Multiple Choices" },
  { 301, "Moved Permanently" },
  { 302, "Found" },
  { 303, "See Other" },
  { 304, "Not Modified" },
  { 305, "Use Proxy" },
  { 307, "Temporary Redirect" },
  { 400, "Bad Request" },
  { 401, "Unauthorized" },
  { 402, "Payment Required" },
  { 403, "Forbidden" },
  { 404, "Not Found" },
  { 405, "Method Not Allowed" },
  { 406, "Not Acceptable" },
  { 407, "Proxy Authentication Required" },
  { 408, "Request Timeout" },
  { 409, "Conflict" },
  { 410, "Gone" },
  { 411, "Length Required" },
  { 412, "Precondition Failed" },
  { 413, "Request Entity Too Large" },
  { 414, "Request-URI Too Large" },
  { 415, "Unsupported Media Type" },
  { 416, "Request Range Not Satisfiable" },
  { 417, "Expectation Failed" },
  { 418, "I'm a teapot" },
  { 422, "Unprocessable Entity" },
  { 423, "Locked" },
  { 424, "Failed Dependency" },
  { 425, "No code" },
  { 426, "Upgrade Required" },
  { 428, "Precondition Required" },
  { 429, "Too Many Requests" },
  { 431, "Request Header Fields Too Large" },
  { 449, "Retry with" },
  { 500, "Internal Server Error" },
  { 501, "Not Implemented" },
  { 502, "Bad Gateway" },
  { 503, "Service Unavailable" },
  { 504, "Gateway Timeout" },
  { 505, "HTTP Version Not Supported" },
  { 506, "Variant Also Negotiates" },
  { 507, "Insufficient Storage" },
  { 509, "Bandwidth Limit Exceeded" },
  { 510, "Not Extended" },
  { 511, "Network Authentication Required" },
};

// Unlike status_codes[code], this never inserts into the shared table, so it
// is safe to call from worker threads with arbitrary codes.
inline std::string status_text(int code) {
  auto it = status_codes.find(code);
  return it == status_codes.end() ? std::string("Unknown") : it->second;
}

inline bool send_status_text_response(
    int s,
    int code,
    bool keep_alive,
    bool head_only = false) {
  return send_text_response(s, code, status_text(code), status_text(code), keep_alive, head_only);
}

static std::unordered_map<std::string, std::string> content_types = {
  { ".txt",  "text/plain; charset=utf-8" },
  { ".html", "text/html; charset=utf-8" },
  { ".js",   "text/javascript" },
  { ".json", "application/json" },
  { ".csv",  "text/csv; charset=utf-8" },
  { ".tsv",  "text/tab-separated-values; charset=utf-8" },
  { ".png",  "image/png" },
  { ".jpg",  "image/jpeg" },
  { ".jpeg", "image/jpeg" },
  { ".gif",  "image/gif" },
  { ".css",  "text/css" },
  { ".svg",  "image/svg+xml" },
  { ".ico",  "image/x-icon" },
  { ".webp", "image/webp" },
  { ".woff2", "font/woff2" },
};


inline bool is_valid_header_name(const std::string& name) {
  if (name.empty()) return false;
  for (unsigned char c : name) {
    if (c <= 0x20 || c >= 0x7f || c == ':') return false;
  }
  return true;
}

inline bool is_valid_header_value(const std::string& val) {
  for (unsigned char c : val) {
    if (c == '\r' || c == '\n' || c == '\0') return false;
  }
  return true;
}

class response_writer {
private:
  std::vector<header> headers;
  int s;
  bool header_out;
  bool failed = false;
public:
  response_writer(int s, int code) : s(s), header_out(false), code(code) { }
  int code;
  // HEAD requests send the same headers as GET but no body.
  bool head_only = false;
  void set_header(std::string, const std::string&);
  void add_header(std::string, const std::string&);
  void clear_header();
  virtual void write(const std::string&);
  virtual void write(char*, size_t);
  virtual void write_headers();
  virtual void end();
  bool good() const { return !failed; }
  bool headers_sent() const { return header_out; }
};

class server_sent_event_writer {
private:
  response_writer w;
public:
  server_sent_event_writer(response_writer& w) : w(w) {
  };
  void write(const std::string& event, const std::string& data) {
    if (!event.empty()) {
      std::string safe_event;
      safe_event.reserve(event.size());
      for (char c : event) {
        if (c != '\r' && c != '\n' && c != '\0') safe_event.push_back(c);
      }
      w.write("event: " + safe_event + "\r\n");
    }
    size_t start = 0;
    while (start <= data.size()) {
      auto nl = data.find_first_of("\r\n", start);
      if (nl == std::string::npos) {
        w.write("data: " + data.substr(start) + "\r\n");
        break;
      }
      w.write("data: " + data.substr(start, nl - start) + "\r\n");
      if (data[nl] == '\r' && nl + 1 < data.size() && data[nl + 1] == '\n') {
        start = nl + 2;
      } else {
        start = nl + 1;
      }
    }
    w.write("\r\n");
  }
  void end() {
    w.end();
  }
};
class chunked_writer {
private:
  response_writer w;
public:
  chunked_writer(response_writer& w) : w(w) {
    this->w.set_header("Transfer-Encoding", "chunked");
  };
  void write(const std::string& s) {
    if (s.empty()) return;
    std::stringstream shex;
    shex << std::hex << s.size();
    w.write(shex.str() + "\r\n");
    w.write(s + "\r\n");
  }
  void write(char* ptr, size_t len) {
    if (len == 0) return;
    std::stringstream shex;
    shex << std::hex << len;
    w.write(shex.str() + "\r\n");
    w.write(ptr, len);
    w.write("\r\n");
  }
  void end() {
    w.write("0\r\n\r\n");
    w.end();
  }
};

inline void write_plain_text_response(
    response_writer& resp,
    int code,
    const std::string& body,
    const std::vector<header>& extra_headers = {}) {
  resp.clear_header();
  resp.code = code;
  resp.set_header("content-type", "text/plain");
  for (const auto& h : extra_headers) {
    resp.set_header(h.first, h.second);
  }
  resp.write(body);
}

inline void write_status_text_response(
    response_writer& resp,
    int code,
    const std::vector<header>& extra_headers = {}) {
  write_plain_text_response(resp, code, status_text(code), extra_headers);
}

inline std::string form_url_decode(std::string s) {
  std::replace(s.begin(), s.end(), '+', ' ');
  return url_decode(s);
}

inline std::unordered_map<std::string, std::string> params(const std::string& s) {
  std::unordered_map<std::string, std::string> ret;
  std::istringstream iss(s);
  std::string keyval;
  while(std::getline(iss, keyval, '&')) {
    auto separator = keyval.find('=');
    if (separator != std::string::npos) {
      ret[form_url_decode(keyval.substr(0, separator))] =
          form_url_decode(keyval.substr(separator + 1));
    }
  }
  return ret;
}

inline void response_writer::clear_header() {
  headers.clear();
}

inline void response_writer::set_header(std::string key, const std::string& val) {
  if (!is_valid_header_name(key) || !is_valid_header_value(val)) {
    throw std::invalid_argument("invalid response header");
  }
  auto h = camelize(key);
  for (auto& hh : headers) {
    if (hh.first == h) {
      hh.second = val;
      return;
    }
  }
  headers.emplace_back(h, val);
}

inline void response_writer::add_header(std::string key, const std::string& val) {
  if (!is_valid_header_name(key) || !is_valid_header_value(val)) {
    throw std::invalid_argument("invalid response header");
  }
  headers.emplace_back(camelize(key), val);
}

inline void response_writer::write(char* buf, size_t n) {
  if (!header_out) {
    write_headers();
  }
  if (head_only || failed) {
    return;
  }
  failed = !send_all(s, buf, n);
}

inline void response_writer::write_headers() {
  if (failed) return;
  header_out = true;
  std::string buf;
  buf.reserve(256);
  buf += "HTTP/1.1 ";
  buf += std::to_string(code);
  buf += " ";
  buf += status_text(code);
  buf += "\r\n";
  for (auto& h : headers) {
    buf += h.first;
    buf += ": ";
    buf += h.second;
    buf += "\r\n";
  }
  buf += "\r\n";
  failed = !send_all(s, buf.data(), buf.size());
}

inline void response_writer::write(const std::string& content) {
  if (!header_out) {
    write_headers();
  }
  if (head_only || failed) {
    return;
  }
  failed = !send_all(s, content.data(), content.size());
}

inline void response_writer::end() {
  if (!header_out) {
    write_headers();
  }
  // The connection handler owns the socket and closes it exactly once
  // after the request handler returns; closing here as well could close
  // an unrelated connection that reused the same descriptor.
  shutdown(s, SHUT_WR);
}

struct response {
  int code;
  std::string content;
  std::vector<header> headers;
};

struct request {
  std::string method;
  std::string raw_uri;
  std::string uri;
  std::unordered_map<std::string, std::string> uri_params;
  std::vector<header> headers;
  std::string body;
  std::vector<std::string> args;
  std::string remote_addr;

  request(
      std::string method, std::string raw_uri, std::string uri,
      std::unordered_map<std::string, std::string> uri_params,
      std::vector<header> headers, std::string body)
    : method(std::move(method)), raw_uri(std::move(raw_uri)),
      uri(std::move(uri)), uri_params(std::move(uri_params)),
      headers(std::move(headers)), body(std::move(body)) { }

  bool parse_multipart(std::vector<part>& parts);
  std::string header_value(const std::string&);
  std::string cookie_value(const std::string&);
};

inline bool request::parse_multipart(std::vector<part>& parts) {
  parts.clear();

  auto ct = header_value("content-type");
  std::string boundary;
  while (!ct.empty()) {
    auto pos = ct.find(';');
    if (pos == std::string::npos) {
      pos = ct.size();
    }
    auto sub = ct.substr(0, pos);
    trim_string(sub, " \t");
    if (sub.size() >= 9 && sub.substr(0, 9) == "boundary=") {
      sub = sub.substr(9);
      trim_string(sub, "\"");
      boundary = sub;
      break;
    }
    if (pos >= ct.size()) {
      break;
    }
    ct = ct.substr(pos + 1);
  }
  if (boundary.empty()) {
    return false;
  }
  const auto delimiter = "--" + boundary;

  size_t pos = body.find(delimiter);
  if (pos == std::string::npos) {
    return false;
  }
  while (pos != std::string::npos) {
    auto part_start = pos + delimiter.size();
    if (body.compare(part_start, 2, "--") == 0) {
      break;
    }
    if (body.compare(part_start, 2, "\r\n") != 0) {
      return false;
    }
    part_start += 2;

    auto next = body.find("\r\n" + delimiter, part_start);
    if (next == std::string::npos) {
      return false;
    }

    auto data = body.substr(part_start, next - part_start);

    auto eos = data.find("\r\n\r\n");
    if (eos == std::string::npos) {
      return false;
    }
    auto lines = data.substr(0, eos + 4);

    struct phr_header hdrs[100];
    size_t prevbuflen = 0, num_headers;

    num_headers = sizeof(hdrs) / sizeof(hdrs[0]);
    prevbuflen = 0;
    auto pret = phr_parse_headers(
        lines.data(), lines.size(), hdrs, &num_headers, prevbuflen);
    if (pret <= 0) {
      return false;
    }

    std::vector<header> req_headers;

    for (size_t n = 0; n < num_headers; n++) {
      if (hdrs[n].name == nullptr || hdrs[n].name_len == 0) {
        return false;
      }
      auto key = std::string(hdrs[n].name, hdrs[n].name_len);
      auto val = std::string(hdrs[n].value, hdrs[n].value_len);
      camelize(key);
      req_headers.emplace_back(std::move(key), std::move(val));
    }

    part p = {
      .headers = std::move(req_headers),
      .body = data = data.substr(eos + 4)
    };
    parts.emplace_back(std::move(p));
    pos = next + 2;
  }
  return true;
}

inline std::string request::header_value(const std::string& name) {
  std::string key = name;
  camelize(key);
  for (auto&& h : headers) {
    if (h.first == key) return h.second;
  }
  return "";
}

inline std::string request::cookie_value(const std::string& name) {
  for (auto&& header : headers) {
    if (header.first == "Cookie") {
      std::string value, path;
      auto elems = split_string(header.second, ';');
      auto found = false;
      for (auto&& elem : elems) {
        auto v = elem;
        trim_string(v);
        auto eq = v.find('=');
        if (eq == std::string::npos) {
          continue;
        }
        auto key = v.substr(0, eq);
        auto val = v.substr(eq + 1);
        if (key == name) {
          value = val;
          found = true;
        }
        if (key == "path") {
          path = val;
        }
      }
      if (found) {
        if (path.empty() || uri.compare(0, path.size(), path) == 0) {
          return value;
        }
      }
    }
  }
  return "";
}

struct request_read_result {
  bool ok;
  bool keep_alive;
  int error_code;
  const char* error_reason;
  const char* error_body;
  std::optional<request> req;
};

inline request_read_result make_request_read_error(
    int error_code,
    const char* error_reason,
    const char* error_body) {
  return request_read_result{
    .ok = false,
    .keep_alive = false,
    .error_code = error_code,
    .error_reason = error_reason,
    .error_body = error_body,
    .req = std::nullopt,
  };
}

inline request_read_result make_request_read_success(
    bool keep_alive,
    request req) {
  return request_read_result{
    .ok = true,
    .keep_alive = keep_alive,
    .error_code = 0,
    .error_reason = "",
    .error_body = "",
    .req = std::move(req),
  };
}

inline std::optional<size_t> parse_content_length(const std::string& value) {
  if (value.empty() || !std::isdigit(static_cast<unsigned char>(value[0]))) {
    return std::nullopt;
  }
  try {
    size_t parsed_len = 0;
    auto parsed = std::stoull(value, &parsed_len, 10);
    if (parsed_len != value.size()) {
      return std::nullopt;
    }
    // On 32bit targets size_t is narrower than unsigned long long. Truncating
    // here would let a request declare one length and be framed with another.
    if (parsed > static_cast<unsigned long long>(std::numeric_limits<size_t>::max())) {
      return std::nullopt;
    }
    return static_cast<size_t>(parsed);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

inline bool socket_recv_timed_out() {
#ifdef _WIN32
  return WSAGetLastError() == WSAETIMEDOUT;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

inline request_read_result read_request_from_socket(
    int s,
    size_t max_body_size = default_max_body_size,
    int timeout_ms = keep_alive_timeout_ms) {
  char buf[16384];
  const char *method, *path;
  int pret, minor_version;
  struct phr_header headers[100];
  size_t buflen = 0, prevbuflen = 0, method_len, path_len, num_headers;
  ssize_t rret;
  const auto deadline = timeout_ms > 0
      ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
      : std::chrono::steady_clock::time_point{};
  bool timeout_tightened = false;
  auto apply_remaining_timeout = [&]() -> bool {
    if (timeout_ms <= 0) return true;
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) return false;
    set_socket_timeout(s, SO_RCVTIMEO, static_cast<int>(remaining));
    timeout_tightened = true;
    return true;
  };

  while (true) {
    if (buflen > 0 && !apply_remaining_timeout()) {
      return make_request_read_error(408, "Request Timeout", "Request Timeout");
    }
    // Peek so bytes belonging to a following request stay in the socket.
    // The event loop can then observe them without per-connection buffering.
    while ((rret = recv(s, buf + buflen, (int) (sizeof(buf) - buflen), MSG_PEEK)) == -1 && errno == EINTR);
    if (rret <= 0) {
      if (rret < 0 && buflen > 0 && socket_recv_timed_out()) {
        return make_request_read_error(408, "Request Timeout", "Request Timeout");
      }
      return make_request_read_error(0, "", "");
    }

    prevbuflen = buflen;
    buflen += rret;
    num_headers = sizeof(headers) / sizeof(headers[0]);
    pret = phr_parse_request(
        buf, buflen, &method, &method_len, &path, &path_len,
        &minor_version, headers, &num_headers, prevbuflen);
    if (pret == -1) {
      return make_request_read_error(400, "Bad Request", "Invalid Request");
    }
    auto consume_until = pret > 0 ? (size_t) pret : buflen;
    auto consumed = prevbuflen;
    while (consumed < consume_until) {
      while ((rret = recv(s, buf + consumed, (int) (consume_until - consumed), MSG_NOSIGNAL)) == -1 && errno == EINTR);
      if (rret <= 0) {
        return make_request_read_error(0, "", "");
      }
      consumed += (size_t) rret;
    }
    if (pret > 0) {
      buflen = (size_t) pret;
      break;
    }
    if (buflen == sizeof(buf)) {
      return make_request_read_error(413, "Payload Too Large", "Request Too Large");
    }
  }

  const std::string req_method(method, method_len);
  std::string req_path(path, path_len);
  if (req_path.empty() || req_path[0] != '/' || contains_nul(req_path)) {
    return make_request_read_error(400, "Bad Request", "Invalid Request");
  }
  std::string req_body(buf + pret, buflen - pret);
  const std::string req_raw_path = req_path;
  std::unordered_map<std::string, std::string> req_uri_params;
  std::vector<header> req_headers;

  auto pos = req_path.find('?');
  if (pos != std::string::npos) {
    req_path.resize(pos);
    req_uri_params = params(req_raw_path.substr(pos + 1));
  }

  bool keep_alive = minor_version == 1;
  bool connection_close = false;
  bool has_content_length = false;
  bool has_transfer_encoding = false;
  size_t host_count = 0;
  size_t content_length = 0;
  for (size_t n = 0; n < num_headers; n++) {
    // Reject obsolete line folding (obs-fold, RFC 9112 Section 5.2).
    if (headers[n].name == nullptr || headers[n].name_len == 0) {
      return make_request_read_error(400, "Bad Request", "Invalid Header");
    }
    auto key = std::string(headers[n].name, headers[n].name_len);
    auto val = std::string(headers[n].value, headers[n].value_len);
    camelize(key);
    if (key == "Host") {
      ++host_count;
    } else if (key == "Content-Length") {
      auto parsed_content_length = parse_content_length(val);
      if (!parsed_content_length.has_value()
          || (has_content_length && *parsed_content_length != content_length)) {
        return make_request_read_error(400, "Bad Request", "Invalid Content-Length");
      }
      content_length = *parsed_content_length;
      has_content_length = true;
    } else if (key == "Transfer-Encoding") {
      has_transfer_encoding = true;
    } else if (key == "Connection") {
      for (auto& c : val) c = (char) std::tolower(static_cast<unsigned char>(c));
      for (auto token : split_string(val, ',')) {
        trim_string(token, " \t");
        if (token == "keep-alive")
          keep_alive = true;
        else if (token == "close")
          connection_close = true;
      }
    }
    req_headers.emplace_back(std::move(key), std::move(val));
  }

  if (minor_version == 1 && host_count != 1) {
    return make_request_read_error(400, "Bad Request", "Invalid Host");
  }

  if (has_transfer_encoding) {
    if (has_content_length) {
      return make_request_read_error(400, "Bad Request", "Ambiguous Request Framing");
    }
    return make_request_read_error(501, "Not Implemented", "Unsupported Transfer-Encoding");
  }

  if (connection_close) {
    keep_alive = false;
  }

  // Reject before reading so the body is never buffered in memory.
  if (has_content_length && max_body_size > 0 && content_length > max_body_size) {
    return make_request_read_error(413, "Payload Too Large", "Request Too Large");
  }

  if (has_content_length && buflen - pret < content_length) {
    auto rest = content_length - (buflen - pret);
    buflen = 0;
    size_t body_reads = 0;
    while (rest > 0) {
      if ((body_reads > 0 || timeout_tightened) && !apply_remaining_timeout()) {
        return make_request_read_error(408, "Request Timeout", "Request Timeout");
      }
      if (timeout_ms > 0 && std::chrono::steady_clock::now() >= deadline) {
        return make_request_read_error(408, "Request Timeout", "Request Timeout");
      }
      auto chunk_size = std::min(rest, sizeof(buf));
      while ((rret = recv(s, buf + buflen, (int) chunk_size, MSG_NOSIGNAL)) == -1 && errno == EINTR);
      if (rret <= 0) {
        if (rret < 0 && socket_recv_timed_out()) {
          return make_request_read_error(408, "Request Timeout", "Request Timeout");
        }
        return make_request_read_error(0, "", "");
      }
      req_body.append(buf, rret);
      rest -= (size_t) rret;
      ++body_reads;
    }
  }
  if (has_content_length && req_body.size() > content_length) {
    req_body.resize(content_length);
  }
  if (timeout_tightened && keep_alive && timeout_ms > 0) {
    set_socket_timeout(s, SO_RCVTIMEO, timeout_ms);
  }

  return make_request_read_success(
      keep_alive,
      request(
        req_method,
        req_raw_path,
        req_path,
        std::move(req_uri_params),
        std::move(req_headers),
        std::move(req_body)));
}

typedef std::function<void(response_writer&, request&)> functor_writer;
typedef std::function<std::string(request&)> functor_string;
typedef std::function<response(request&)> functor_response;

typedef struct _func_t {
  functor_writer f_writer;
  functor_string f_string;
  functor_response f_response;
  bool prefix_match;
  int handle(int, request&, bool&, bool* = nullptr) const;
} func_t;

inline int func_t::handle(int s, request& req, bool& keep_alive, bool* headers_sent) const {
  int code = 200;
  const auto head_only = req.method == "HEAD";
  if (f_string != nullptr) {
    auto res = f_string(req);
    std::string hdr;
    hdr.reserve(128 + res.size());
    hdr += "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=UTF-8\r\nConnection: ";
    hdr += keep_alive ? "Keep-Alive" : "Close";
    hdr += "\r\nContent-Length: ";
    hdr += std::to_string(res.size());
    hdr += "\r\n\r\n";
    if (!head_only) {
      hdr += res;
    }
    if (headers_sent != nullptr) *headers_sent = true;
    if (!send_all(s, hdr.data(), hdr.size())) keep_alive = false;
  } else if (f_writer != nullptr) {
    response_writer writer(s, 200);
    writer.head_only = head_only;
    writer.set_header("Connection", "Close");
    keep_alive = false;
    try {
      f_writer(writer, req);
    } catch (...) {
      if (headers_sent != nullptr) *headers_sent = writer.headers_sent();
      throw;
    }
    if (headers_sent != nullptr) *headers_sent = writer.headers_sent();
    code = writer.code;
  } else if (f_response != nullptr) {
    auto res = f_response(req);
    for (auto& h : res.headers) {
      if (!is_valid_header_name(h.first) || !is_valid_header_value(h.second)) {
        throw std::invalid_argument("invalid response header");
      }
      if (camelize(h.first) != "Connection") continue;
      auto value = h.second;
      for (auto& c : value) c = (char) std::tolower(static_cast<unsigned char>(c));
      for (auto token : split_string(value, ',')) {
        trim_string(token, " \t");
        if (token == "close") keep_alive = false;
      }
    }
    auto has_connection = false;
    std::string hdr;
    hdr.reserve(256 + res.content.size());
    hdr += "HTTP/1.1 ";
    hdr += std::to_string(res.code);
    hdr += " ";
    hdr += status_text(res.code);
    hdr += "\r\n";
    for (auto& h : res.headers) {
      auto key = camelize(h.first);
      if (key == "Content-Length")
        continue;
      if (key == "Connection")
        has_connection = true;
      hdr += key;
      hdr += ": ";
      hdr += key == "Connection" && !keep_alive ? "Close" : h.second;
      hdr += "\r\n";
    }
    if (!has_connection) {
      hdr += "Connection: ";
      hdr += keep_alive ? "Keep-Alive" : "Close";
      hdr += "\r\n";
    }
    hdr += "Content-Length: ";
    hdr += std::to_string(res.content.size());
    hdr += "\r\n\r\n";
    if (!head_only) {
      hdr += res.content;
    }
    if (headers_sent != nullptr) *headers_sent = true;
    if (!send_all(s, hdr.data(), hdr.size())) keep_alive = false;
    code = res.code;
  }
  return code;
}

inline bool parse_ip_address(const std::string& s, int& family, unsigned char (&out)[16]) {
  std::memset(out, 0, sizeof(out));
  if (inet_pton(AF_INET, s.c_str(), out) == 1) {
    family = AF_INET;
    return true;
  }
  if (inet_pton(AF_INET6, s.c_str(), out) == 1) {
    family = AF_INET6;
    return true;
  }
  return false;
}

// Parses "10.0.0.0/8", "fd00::/8" or a bare address (a single host).
inline std::optional<ip_network> parse_ip_network(const std::string& spec) {
  auto slash = spec.find('/');
  ip_network net{};
  if (!parse_ip_address(spec.substr(0, slash), net.family, net.addr)) {
    return std::nullopt;
  }
  const int max_prefix = net.family == AF_INET ? 32 : 128;
  net.prefix = max_prefix;
  if (slash != std::string::npos) {
    auto bits = spec.substr(slash + 1);
    if (bits.empty() || bits.size() > 3
        || bits.find_first_not_of("0123456789") != std::string::npos) {
      return std::nullopt;
    }
    net.prefix = std::stoi(bits);
    if (net.prefix > max_prefix) {
      return std::nullopt;
    }
  }
  return net;
}

inline bool ip_in_network(int family, const unsigned char (&addr)[16], const ip_network& net) {
  if (family != net.family) return false;
  int bits = net.prefix;
  for (int i = 0; bits > 0; i++, bits -= 8) {
    unsigned char mask = bits >= 8 ? 0xFF : (unsigned char) (0xFF << (8 - bits));
    if ((addr[i] & mask) != (net.addr[i] & mask)) return false;
  }
  return true;
}

inline bool is_trusted_proxy(const std::string& ip, const std::vector<ip_network>& trusted) {
  int family;
  unsigned char addr[16];
  if (!parse_ip_address(ip, family, addr)) return false;
  for (const auto& net : trusted) {
    if (ip_in_network(family, addr, net)) return true;
  }
  return false;
}

// Returns the client address for a request received from peer. When peer is
// a trusted proxy, the configured header is read from right to left, skipping
// trusted proxies, and the first other address is used. Anything malformed
// falls back to the last address that was verified.
inline std::string resolve_client_address(
    const std::string& peer,
    const std::vector<header>& headers,
    const real_ip_config& config) {
  if (config.header.empty() || config.trusted_proxies.empty()
      || !is_trusted_proxy(peer, config.trusted_proxies)) {
    return peer;
  }
  std::vector<std::string> hops;
  for (const auto& h : headers) {
    if (h.first != config.header) continue;
    for (auto entry : split_string(h.second, ',')) {
      trim_string(entry, " \t");
      // Empty list elements are allowed in HTTP and carry no address.
      if (!entry.empty()) hops.push_back(std::move(entry));
    }
  }
  auto client = peer;
  for (auto it = hops.rbegin(); it != hops.rend(); ++it) {
    int family;
    unsigned char addr[16];
    if (!parse_ip_address(*it, family, addr)) break;
    client = *it;
    if (!is_trusted_proxy(client, config.trusted_proxies)) break;
  }
  return client;
}

template <typename MatchFn>
inline bool dispatch_request(
    MatchFn&& match_fn,
    int s,
    const std::string& peer,
    request& req,
    bool& keep_alive,
    const real_ip_config* real_ip = nullptr) {
  const auto remote = real_ip != nullptr
      ? resolve_client_address(peer, req.headers, *real_ip)
      : peer;
  if (!match_fn(req.method, req.uri, [&](const func_t& fn, const std::vector<std::string>& args) {
    req.args = args;
    req.remote_addr = remote;
    int code = 500;
    bool headers_sent = false;
    try {
      code = fn.handle(s, req, keep_alive, &headers_sent);
#ifndef CLASK_DISABLE_LOGS
      CLASK_LOG(clask::log_level::INFO) << remote << " " << code << " " << req.method << " " << req.uri;
#endif
    } catch (std::exception&) {
#ifndef CLASK_DISABLE_LOGS
      CLASK_LOG(clask::log_level::WARN) << remote << " " << code << " " << req.method << " " << req.uri;
#endif
      keep_alive = false;
      if (!headers_sent) {
        send_status_text_response(s, 500, keep_alive, req.method == "HEAD");
      }
    } catch (...) {
#ifndef CLASK_DISABLE_LOGS
      CLASK_LOG(clask::log_level::WARN) << remote << " " << code << " " << req.method << " " << req.uri;
#endif
      keep_alive = false;
      if (!headers_sent) {
        send_status_text_response(s, 500, keep_alive, req.method == "HEAD");
      }
    }
  })) {
#ifndef CLASK_DISABLE_LOGS
    CLASK_LOG(clask::log_level::WARN) << remote << " " << 404 << " " << req.method << " " << req.uri;
#endif
    if (!send_status_text_response(s, 404, keep_alive, req.method == "HEAD")) {
      keep_alive = false;
    }
  }
  return keep_alive;
}

template <typename MatchFn>
inline bool handle_connection_request(
    int s,
    const std::string& remote,
    int socket_timeout_ms,
    MatchFn&& match_fn,
    bool configure_timeout = true,
    size_t max_body_size = default_max_body_size,
    const real_ip_config* real_ip = nullptr) {
  if (configure_timeout && (!set_socket_timeout(s, SO_RCVTIMEO, socket_timeout_ms)
      || !set_socket_timeout(s, SO_SNDTIMEO, socket_timeout_ms))) {
    closesocket(s);
    return false;
  }

  auto read_result = read_request_from_socket(s, max_body_size, socket_timeout_ms);
  if (!read_result.ok) {
#ifndef CLASK_DISABLE_LOGS
    if (read_result.error_code == 400) {
      CLASK_LOG(clask::log_level::ERR) << "invalid request";
    } else if (read_result.error_code == 413) {
      CLASK_LOG(clask::log_level::ERR) << "request is too long";
    }
#endif
    if (read_result.error_code != 0) {
      send_text_response(
          s,
          read_result.error_code,
          read_result.error_reason,
          read_result.error_body,
          false);
      // The body of the rejected request is still queued on the socket.
      lingering_close(s, socket_timeout_ms);
      return false;
    }
    closesocket(s);
    return false;
  }

  auto req = std::move(*read_result.req);
  auto keep_alive = read_result.keep_alive;
  dispatch_request(
      std::forward<MatchFn>(match_fn),
      s,
      remote,
      req,
      keep_alive,
      real_ip);
  if (!keep_alive) {
    closesocket(s);
  }
  return keep_alive;
}

typedef struct _node {
  std::vector<struct _node> children;
  std::string name;
  func_t fn;
  bool placeholder;
} node;

class server_t {
private:
  node get_routes_;
  node post_routes_;
  node query_routes_;
  unsigned int worker_count_;
  size_t accept_queue_limit_;
  int socket_timeout_ms_;
  size_t max_body_size_;
  std::vector<ip_network> trusted_proxies_;
  std::string real_ip_header_;
  node& route_tree(route_method);
  const node& route_tree(route_method) const;
  template <typename Functor>
  void register_route(route_method, const std::string&, Functor&&);
  void parse_tree(node&, const std::string&, const func_t&);
  bool match(route_method, const std::string&, const std::function<void(const func_t& fn, const std::vector<std::string>&)>&) const;
  bool handle_connection_socket(int, const std::string&, const server_runtime_config&) const;
  void _run(const std::string&, int);

public:
#define CLASK_DEFINE_REQUEST(name) \
void GET(const std::string&, const functor_ ## name); \
void POST(const std::string&, const functor_ ## name); \
void QUERY(const std::string&, const functor_ ## name);
  CLASK_DEFINE_REQUEST(writer)
  CLASK_DEFINE_REQUEST(string)
  CLASK_DEFINE_REQUEST(response)
#undef CLASK_DEFINE_REQUEST
  void static_dir(
      const std::string&,
      const std::string&,
      bool listing = false,
      const std::vector<header>& extra_headers = {});
  void reverse_proxy(
      const std::string&,
      const std::string&,
      int timeout_ms = 30000);
  server_t& worker_count(unsigned int) &;
  server_t&& worker_count(unsigned int) &&;
  server_t& accept_queue_limit(size_t) &;
  server_t&& accept_queue_limit(size_t) &&;
  server_t& socket_timeout(int) &;
  server_t&& socket_timeout(int) &&;
  server_t& max_body_size(size_t) &;
  server_t&& max_body_size(size_t) &&;
  server_t& trusted_proxies(const std::vector<std::string>&) &;
  server_t&& trusted_proxies(const std::vector<std::string>&) &&;
  server_t& real_ip_header(const std::string&) &;
  server_t&& real_ip_header(const std::string&) &&;
  void run(const std::string&);
  void run(int);
  logger log;
  server_t() : get_routes_{}, post_routes_{}, query_routes_{}, worker_count_{0}, accept_queue_limit_{0}, socket_timeout_ms_{keep_alive_timeout_ms}, max_body_size_{default_max_body_size}, trusted_proxies_{}, real_ip_header_{"X-Forwarded-For"} {}
#ifdef CLASK_TEST
  bool test_match(const std::string&, const std::string&, const std::function<void(const func_t& fn, const std::vector<std::string>&)>&) const;
#endif
};

inline server_t& server_t::worker_count(unsigned int v) & {
  worker_count_ = v;
  return *this;
}

inline server_t&& server_t::worker_count(unsigned int v) && {
  worker_count_ = v;
  return std::move(*this);
}

inline server_t& server_t::accept_queue_limit(size_t v) & {
  accept_queue_limit_ = v;
  return *this;
}

inline server_t&& server_t::accept_queue_limit(size_t v) && {
  accept_queue_limit_ = v;
  return std::move(*this);
}

inline server_t& server_t::socket_timeout(int v) & {
  socket_timeout_ms_ = v;
  return *this;
}

inline server_t&& server_t::socket_timeout(int v) && {
  socket_timeout_ms_ = v;
  return std::move(*this);
}

inline node& server_t::route_tree(route_method method) {
  if (method == route_method::get) {
    return get_routes_;
  }
  if (method == route_method::query) {
    return query_routes_;
  }
  return post_routes_;
}

inline const node& server_t::route_tree(route_method method) const {
  if (method == route_method::get) {
    return get_routes_;
  }
  if (method == route_method::query) {
    return query_routes_;
  }
  return post_routes_;
}

inline void server_t::parse_tree(node& n, const std::string& s, const func_t& fn) {
  auto segment = parse_path_segment(s, 0);
  if (!segment.has_more) {
    bool found = false;
    for (auto& vv : n.children) {
      if (vv.name == segment.value) {
        vv.fn = fn;
        found = true;
        break;
      }
    }
    if (!found) {
      node nn =  {
        .children = {},
        .name = std::move(segment.value),
        .fn = fn,
        .placeholder = segment.placeholder,
      };
      n.children.emplace_back(nn);
    }
    return;
  }
  bool found = false;
  for (auto& vv : n.children) {
    if (vv.name == segment.value) {
      found = true;
      parse_tree(vv, s.substr(segment.next_offset), fn);
      break;
    }
  }
  if (!found) {
    node nn = {
      .children = {},
      .name = std::move(segment.value),
      .fn = {},
      .placeholder = segment.placeholder,
    };
    parse_tree(nn, s.substr(segment.next_offset), fn);
    n.children.emplace_back(std::move(nn));
  }
}

inline bool server_t::match(route_method method, const std::string& s, const std::function<void(const func_t& fn, const std::vector<std::string>&)>& fn) const {
  const node* n = &route_tree(method);
  std::vector<std::string> args;
  const func_t* prefix_fn = nullptr;
  std::vector<std::string> prefix_args;
  size_t offset = 0;
  while (offset < s.size()) {
    for (const auto& vv : n->children) {
      if (vv.name.empty() && vv.fn.prefix_match) {
        prefix_fn = &vv.fn;
        prefix_args = args;
        break;
      }
    }
    auto segment = parse_path_segment(s, offset);
    bool found = false;
    for (const auto& vv : n->children) {
      if (!vv.placeholder
          && (vv.name == segment.value || (vv.name.empty() && segment.value.empty()))) {
        n = &vv;
        found = true;
        break;
      }
    }
    if (!found) {
      for (const auto& vv : n->children) {
        if (vv.placeholder) {
          args.emplace_back(url_decode(segment.value));
          n = &vv;
          found = true;
          break;
        }
      }
    }
    if (!found)
      break;
    offset = segment.next_offset;
    if (n->fn.prefix_match) {
      prefix_fn = &n->fn;
      prefix_args = args;
    }
    if (offset >= s.size()) {
      if (n->fn.f_writer || n->fn.f_string || n->fn.f_response) {
        fn(n->fn, args);
        return true;
      }
      break;
    }
  }
  if (prefix_fn != nullptr) {
    fn(*prefix_fn, prefix_args);
    return true;
  }
  return false;
}

inline bool server_t::handle_connection_socket(
    int s,
    const std::string& remote,
    const server_runtime_config& config) const {
  return handle_connection_request(
      s,
      remote,
      config.socket_timeout_ms,
      [&](const std::string& method, const std::string& path, const auto& fn) {
        auto parsed_method = parse_route_method(method);
        if (!parsed_method) {
          return false;
        }
        return match(*parsed_method, path, fn);
      }, false, config.max_body_size, &config.real_ip);
}

#ifdef CLASK_TEST
bool server_t::test_match(const std::string& method, const std::string& s, const std::function<void(const func_t& fn, const std::vector<std::string>&)>& fn) const {
  auto parsed_method = parse_route_method(method);
  if (!parsed_method) {
    return false;
  }
  return server_t::match(*parsed_method, s, fn);
}
#endif

inline void sort_handlers(node& n) {
  std::sort(
    n.children.begin(),
    n.children.end(),
    [](const node& x, const node& y){ return x.name > y.name; }
  );
  for (auto& v : n.children) {
    sort_handlers(v);
  }
}

inline void prepare_handler_trees(node& get_routes, node& post_routes, node& query_routes) {
  sort_handlers(get_routes);
  sort_handlers(post_routes);
  sort_handlers(query_routes);
}

template <typename Functor>
inline void server_t::register_route(
    route_method method,
    const std::string& path,
    Functor&& assign_functor) {
  func_t func{};
  assign_functor(func);
  parse_tree(route_tree(method), path, func);
}

#define CLASK_DEFINE_REQUEST(name) \
inline void server_t::GET(const std::string& path, functor_ ## name fn) { \
  register_route(route_method::get, path, [&](func_t& func) { \
    func.f_ ## name = std::move(fn); \
  }); \
} \
inline void server_t::POST(const std::string& path, functor_ ## name fn) { \
  register_route(route_method::post, path, [&](func_t& func) { \
    func.f_ ## name = std::move(fn); \
  }); \
} \
inline void server_t::QUERY(const std::string& path, functor_ ## name fn) { \
  register_route(route_method::query, path, [&](func_t& func) { \
    func.f_ ## name = std::move(fn); \
  }); \
}

CLASK_DEFINE_REQUEST(writer)
CLASK_DEFINE_REQUEST(string)
CLASK_DEFINE_REQUEST(response)

#undef CLASK_DEFINE_REQUEST

inline void serve_dir(
    response_writer& resp,
    request& req,
    const std::string& path,
    const std::vector<header>& extra_headers = {}) {
  auto wpath = to_wstring(path);
  std::error_code ec;
  std::filesystem::directory_iterator dir_it(std::filesystem::path(wpath), ec);
  if (ec) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }

  resp.code = 200;
  resp.set_header("content-type", "text/html; charset=utf-8");
  resp.set_header("x-content-type-options", "nosniff");
  for (const auto& h : extra_headers) {
    resp.set_header(h.first, h.second);
  }
  std::ostringstream os;
  os << "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"UTF-8\">\n<title>";
  os << html_encode(req.uri);
  os << "</title>\n</head>\n<body>\n";
  resp.write(os.str());
  os.str("");
  os.clear(std::stringstream::goodbit);

  for (const auto& e : dir_it) {
    if (!resp.good()) break;
    auto fn = e.path().filename().string();
    std::error_code entry_ec;
    if (e.is_directory(entry_ec)) fn += "/";
    os << "<a href=\"" << url_encode(fn, false) << "\">" << html_encode(fn) << "</a><br>\n";
    resp.write(os.str());
    os.str("");
    os.clear(std::stringstream::goodbit);
  }
  resp.write("</body>\n</html>\n");
}

inline void serve_file(
    response_writer& resp,
    request& req,
    const std::string& path,
    const std::vector<header>& extra_headers = {}) {
  auto wpath = to_wstring(path);
  std::filesystem::path fspath(wpath);

  std::ifstream is(fspath, std::ios::in | std::ios::binary);
  if (is.fail()) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }

  std::error_code ec;
  std::uintmax_t size = std::filesystem::file_size(fspath, ec);
  if (ec) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }
  std::filesystem::file_time_type file_time = std::filesystem::last_write_time(fspath, ec);
  if (ec) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }

  auto it = content_types.find(fspath.extension().string());
  if (it != content_types.end()) {
    resp.set_header("content-type", it->second);
  } else {
    resp.set_header("content-type", "application/octet-stream");
  }
  resp.set_header("x-content-type-options", "nosniff");
  for (const auto& h : extra_headers) {
    resp.set_header(h.first, h.second);
  }

  resp.set_header("content-length", std::to_string(size));

  std::time_t tt = to_time_t(file_time);
  std::tm gmt{};
  if (safe_gmtime(tt, gmt)) {
    std::tm gmt_copy = gmt;
    auto file_epoch = safe_timegm(gmt_copy);
    for (auto& h : req.headers) {
      if (h.first == "If-Modified-Since") {
        std::tm file_gmt{};
        std::istringstream ss(h.second);
        ss >> std::get_time(&file_gmt, "%a, %d %b %Y %H:%M:%S");
        if (!ss.fail() && file_epoch <= safe_timegm(file_gmt)) {
          resp.clear_header();
          for (const auto& eh : extra_headers) {
            resp.set_header(eh.first, eh.second);
          }
          resp.code = 304;
          resp.write_headers();
          return;
        }
        break;
      }
    }

    std::stringstream date;
    date << std::put_time(&gmt, "%a, %d %b %Y %H:%M:%S GMT");
    resp.set_header("last-modified", date.str());
  }

  char buf[BUFSIZ];
  while (resp.good()) {
    is.read(buf, sizeof(buf));
    auto n = is.gcount();
    if (n > 0) {
      resp.write(buf, static_cast<size_t>(n));
    }
    if (!is) break;
  }
}

inline void serve_not_found(
    response_writer& resp,
    const std::string& dir,
    const std::vector<header>& extra_headers = {}) {
  auto page = dir + "/404.html";
  std::filesystem::path base_path(to_wstring(dir));
  std::filesystem::path fspath(to_wstring(page));
  std::error_code ec;
  if (!is_path_within_dir(fspath, base_path)
      || !std::filesystem::is_regular_file(fspath, ec)) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }
  std::ifstream is(fspath, std::ios::in | std::ios::binary);
  if (is.fail()) {
    write_status_text_response(resp, 404, extra_headers);
    return;
  }
  resp.code = 404;
  resp.set_header("content-type", "text/html; charset=utf-8");
  resp.set_header("x-content-type-options", "nosniff");
  for (const auto& h : extra_headers) {
    resp.set_header(h.first, h.second);
  }
  auto size = std::filesystem::file_size(fspath, ec);
  if (!ec) {
    resp.set_header("content-length", std::to_string(size));
  }
  char buf[BUFSIZ];
  while (resp.good()) {
    is.read(buf, sizeof(buf));
    auto n = is.gcount();
    if (n > 0) {
      resp.write(buf, static_cast<size_t>(n));
    }
    if (!is) break;
  }
}

inline void server_t::static_dir(
    const std::string& path,
    const std::string& dir,
    bool listing,
    const std::vector<header>& extra_headers) {
  register_route(route_method::get, path, [&](func_t& func) {
    func.prefix_match = true;
    func.f_writer = [path, dir, listing, extra_headers](response_writer& resp, request& req) {
      auto resolved = resolve_static_path(req.uri, path, dir);
      if (resolved.forbidden) {
        write_status_text_response(resp, 403, extra_headers);
        return;
      }
      if (!resolved.matched) {
        write_status_text_response(resp, 404, extra_headers);
        return;
      }

      auto req_path = std::move(resolved.path);
      std::error_code ec;
      std::filesystem::path base_path(to_wstring(dir));
      std::filesystem::path fs_path(to_wstring(req_path));
      if (!is_path_within_dir(fs_path, base_path)) {
        write_status_text_response(resp, 403, extra_headers);
        return;
      }

      if (!req_path.empty() && req_path[req_path.size() - 1] == '/') {
        if (listing) {
          if (!std::filesystem::is_directory(fs_path, ec)) {
            serve_not_found(resp, dir, extra_headers);
            return;
          }
          serve_dir(resp, req, req_path, extra_headers);
          return;
        }
        req_path += "index.html";
        fs_path = std::filesystem::path(to_wstring(req_path));
        if (!is_path_within_dir(fs_path, base_path)) {
          write_status_text_response(resp, 403, extra_headers);
          return;
        }
      }

      if (!std::filesystem::is_regular_file(fs_path, ec)) {
        serve_not_found(resp, dir, extra_headers);
        return;
      }
      serve_file(resp, req, req_path, extra_headers);
    };
  });
}

struct proxy_upstream {
  std::string host;
  std::string port;
  std::string host_header;
  std::string base_path;
};

inline proxy_upstream parse_proxy_upstream(const std::string& url) {
  const std::string scheme = "http://";
  if (url.compare(0, scheme.size(), scheme) != 0) {
    throw std::invalid_argument("reverse_proxy: only http:// upstreams are supported: " + url);
  }
  auto rest = url.substr(scheme.size());
  auto slash = rest.find('/');
  auto authority = rest.substr(0, slash);
  proxy_upstream upstream{
    .host = "",
    .port = "80",
    .host_header = authority,
    .base_path = slash == std::string::npos ? "/" : rest.substr(slash),
  };
  std::string port;
  if (!authority.empty() && authority[0] == '[') {
    auto close = authority.find(']');
    if (close == std::string::npos) {
      throw std::invalid_argument("reverse_proxy: invalid upstream: " + url);
    }
    upstream.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size()) {
      if (authority[close + 1] != ':') {
        throw std::invalid_argument("reverse_proxy: invalid upstream: " + url);
      }
      port = authority.substr(close + 2);
    }
  } else {
    auto colon = authority.rfind(':');
    upstream.host = authority.substr(0, colon);
    if (colon != std::string::npos) {
      port = authority.substr(colon + 1);
    }
  }
  if (upstream.host.empty()
      || upstream.base_path.find_first_of("?#") != std::string::npos) {
    throw std::invalid_argument("reverse_proxy: invalid upstream: " + url);
  }
  if (!port.empty()) {
    if (port.find_first_not_of("0123456789") != std::string::npos) {
      throw std::invalid_argument("reverse_proxy: invalid upstream port: " + url);
    }
    upstream.port = port;
  }
  return upstream;
}

// Maps a raw request URI under mount_path to the upstream request target.
// Returns nullopt when the URI is outside the mount or escapes it with "..".
inline std::optional<std::string> proxy_target_path(
    const std::string& raw_uri,
    const std::string& mount_path,
    const std::string& base_path) {
  auto query_pos = raw_uri.find('?');
  auto raw_path = raw_uri.substr(0, query_pos);
  std::string rest;
  if (raw_path.compare(0, mount_path.size(), mount_path) == 0) {
    rest = raw_path.substr(mount_path.size());
  } else if (!mount_path.empty() && mount_path.back() == '/'
      && raw_path == mount_path.substr(0, mount_path.size() - 1)) {
    rest = "";
  } else {
    return std::nullopt;
  }
  auto decoded_rest = url_decode(rest);
  if (contains_nul(rest)
      || contains_nul(decoded_rest)
      || !is_valid_utf8(decoded_rest)
      || decoded_rest.find('\\') != std::string::npos) {
    return std::nullopt;
  }
  for (const auto& segment : split_string(decoded_rest, '/')) {
    auto param_pos = segment.find(';');
    auto base_seg = param_pos == std::string::npos ? segment : segment.substr(0, param_pos);
    if (segment == ".." || base_seg == "..") {
      return std::nullopt;
    }
  }

  auto target = base_path.empty() ? std::string("/") : base_path;
  if (target.back() == '/' && !rest.empty() && rest[0] == '/') {
    target += rest.substr(1);
  } else if (target.back() != '/' && !rest.empty() && rest[0] != '/') {
    target += "/" + rest;
  } else {
    target += rest;
  }
  if (query_pos != std::string::npos) {
    target += raw_uri.substr(query_pos);
  }
  return target;
}

inline std::vector<std::string> proxy_connection_tokens(const std::vector<header>& headers) {
  std::vector<std::string> tokens;
  for (const auto& h : headers) {
    auto key = h.first;
    if (camelize(key) != "Connection") continue;
    for (auto token : split_string(h.second, ',')) {
      trim_string(token, " \t");
      if (!token.empty()) tokens.push_back(camelize(token));
    }
  }
  return tokens;
}

inline bool is_hop_by_hop_header(
    const std::string& key,
    const std::vector<std::string>& connection_tokens) {
  static const char* hop_by_hop[] = {
    "Connection", "Keep-Alive", "Proxy-Connection", "Proxy-Authenticate",
    "Proxy-Authorization", "Te", "Trailer", "Transfer-Encoding", "Upgrade",
  };
  for (auto name : hop_by_hop) {
    if (key == name) return true;
  }
  return std::find(connection_tokens.begin(), connection_tokens.end(), key)
      != connection_tokens.end();
}

inline std::string build_proxy_request(
    const request& req,
    const proxy_upstream& upstream,
    const std::string& target) {
  auto tokens = proxy_connection_tokens(req.headers);
  std::string forwarded_for, original_host;
  std::string out;
  out.reserve(512 + req.body.size());
  out += req.method + " " + target + " HTTP/1.1\r\n";
  out += "Host: " + upstream.host_header + "\r\n";
  for (const auto& h : req.headers) {
    auto key = h.first;
    camelize(key);
    if (key == "Host") {
      original_host = h.second;
      continue;
    }
    // Earlier X-Forwarded-For entries come from the client and may be forged;
    // only the last one, appended below, is observed by this proxy.
    if (key == "X-Forwarded-For") {
      forwarded_for += (forwarded_for.empty() ? "" : ", ") + h.second;
      continue;
    }
    // Client supplied values cannot be trusted, so these are always set below.
    if (key == "X-Forwarded-Host" || key == "X-Forwarded-Proto") {
      continue;
    }
    // The body has already been read, so the upstream must not wait for 100-continue.
    if (key == "Content-Length" || key == "Expect" || is_hop_by_hop_header(key, tokens)) {
      continue;
    }
    out += key + ": " + h.second + "\r\n";
  }
  if (!req.remote_addr.empty()) {
    forwarded_for += (forwarded_for.empty() ? "" : ", ") + req.remote_addr;
  }
  if (!forwarded_for.empty()) {
    out += "X-Forwarded-For: " + forwarded_for + "\r\n";
  }
  if (!original_host.empty()) {
    out += "X-Forwarded-Host: " + original_host + "\r\n";
  }
  out += "X-Forwarded-Proto: http\r\n";
  if (!req.body.empty() || req.method == "POST" || req.method == "QUERY") {
    out += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
  }
  out += "Connection: close\r\n\r\n";
  out += req.body;
  return out;
}

inline int connect_proxy_upstream(const proxy_upstream& upstream, int timeout_ms) {
  struct addrinfo hints{}, *result = nullptr;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(upstream.host.c_str(), upstream.port.c_str(), &hints, &result) != 0) {
    return -1;
  }
  int s = -1;
  for (auto ai = result; ai != nullptr; ai = ai->ai_next) {
    s = (int) socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s < 0) continue;
    if (set_socket_timeout(s, SO_RCVTIMEO, timeout_ms)
        && set_socket_timeout(s, SO_SNDTIMEO, timeout_ms)
        && connect(s, ai->ai_addr, (socklen_t) ai->ai_addrlen) == 0) {
      break;
    }
    closesocket(s);
    s = -1;
  }
  freeaddrinfo(result);
  return s;
}

inline bool proxy_recv_timed_out() {
  return socket_recv_timed_out();
}

inline void proxy_request(
    response_writer& resp,
    request& req,
    const proxy_upstream& upstream,
    const std::string& mount_path,
    int timeout_ms) {
  auto target = proxy_target_path(req.raw_uri, mount_path, upstream.base_path);
  if (!target) {
    write_status_text_response(resp, 404);
    return;
  }

  auto s = connect_proxy_upstream(upstream, timeout_ms);
  if (s < 0) {
    write_status_text_response(resp, 502);
    return;
  }
  auto wire = build_proxy_request(req, upstream, *target);
  if (!send_all(s, wire.data(), wire.size())) {
    closesocket(s);
    write_status_text_response(resp, 502);
    return;
  }

  char buf[16384];
  size_t buflen = 0, prevbuflen = 0, num_headers = 0, msg_len;
  int minor_version, status = 0, pret = 0;
  const char* msg;
  struct phr_header headers[100];
  auto need_read = true;
  int interim_count = 0;
  constexpr int max_interim_responses = 8;
  const auto header_deadline = timeout_ms > 0
      ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
      : std::chrono::steady_clock::time_point{};
  while (true) {
    prevbuflen = need_read ? buflen : 0;
    if (need_read) {
      if (timeout_ms > 0) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            header_deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
          closesocket(s);
          write_status_text_response(resp, 504);
          return;
        }
        set_socket_timeout(s, SO_RCVTIMEO, static_cast<int>(remaining));
      }
      ssize_t rret;
      while ((rret = recv(s, buf + buflen, (int) (sizeof(buf) - buflen), 0)) == -1 && errno == EINTR);
      if (rret <= 0) {
        auto timed_out = rret < 0 && proxy_recv_timed_out();
        closesocket(s);
        write_status_text_response(resp, timed_out ? 504 : 502);
        return;
      }
      buflen += (size_t) rret;
    }
    need_read = true;
    num_headers = sizeof(headers) / sizeof(headers[0]);
    pret = phr_parse_response(
        buf, buflen, &minor_version, &status, &msg, &msg_len,
        headers, &num_headers, prevbuflen);
    if (pret > 0 && status >= 100 && status < 200) {
      if (status == 101 || ++interim_count > max_interim_responses) {
        closesocket(s);
        write_status_text_response(resp, 502);
        return;
      }
      // Skip interim responses such as 100 Continue.
      std::memmove(buf, buf + pret, buflen - (size_t) pret);
      buflen -= (size_t) pret;
      // The final response may already be buffered.
      need_read = buflen == 0;
      continue;
    }
    if (pret > 0) break;
    if (pret == -1 || buflen == sizeof(buf)) {
      closesocket(s);
      write_status_text_response(resp, 502);
      return;
    }
  }
  if (timeout_ms > 0) {
    set_socket_timeout(s, SO_RCVTIMEO, timeout_ms);
  }
  std::vector<header> upstream_headers;
  bool has_content_length = false;
  bool has_transfer_encoding = false;
  for (size_t n = 0; n < num_headers; n++) {
    if (headers[n].name == nullptr || headers[n].name_len == 0) {
      closesocket(s);
      write_status_text_response(resp, 502);
      return;
    }
    auto key = std::string(headers[n].name, headers[n].name_len);
    auto val = std::string(headers[n].value, headers[n].value_len);
    if (!is_valid_header_name(key) || !is_valid_header_value(val)) {
      closesocket(s);
      write_status_text_response(resp, 502);
      return;
    }
    auto camel = key;
    camelize(camel);
    if (camel == "Content-Length") has_content_length = true;
    if (camel == "Transfer-Encoding") has_transfer_encoding = true;
    upstream_headers.emplace_back(std::move(key), std::move(val));
  }
  if (has_content_length && has_transfer_encoding) {
    closesocket(s);
    write_status_text_response(resp, 502);
    return;
  }
  auto tokens = proxy_connection_tokens(upstream_headers);
  resp.clear_header();
  resp.code = status;
  for (auto& h : upstream_headers) {
    auto key = h.first;
    camelize(key);
    // The body is relayed verbatim until the upstream closes, so framing
    // headers such as Transfer-Encoding and Trailer stay as they are.
    if (key != "Transfer-Encoding" && key != "Trailer" && is_hop_by_hop_header(key, tokens)) {
      continue;
    }
    resp.add_header(key, h.second);
  }
  resp.add_header("Connection", "Close");
  resp.write_headers();

  if (buflen > (size_t) pret) {
    resp.write(buf + pret, buflen - (size_t) pret);
  }
  while (resp.good() && !resp.head_only) {
    ssize_t rret;
    while ((rret = recv(s, buf, (int) sizeof(buf), 0)) == -1 && errno == EINTR);
    if (rret <= 0) break;
    resp.write(buf, (size_t) rret);
  }
  closesocket(s);
}

inline void server_t::reverse_proxy(
    const std::string& path,
    const std::string& upstream_url,
    int timeout_ms) {
  auto upstream = parse_proxy_upstream(upstream_url);
  functor_writer handler = [path, upstream, timeout_ms](response_writer& resp, request& req) {
    proxy_request(resp, req, upstream, path, timeout_ms);
  };
  for (auto method : {route_method::get, route_method::post, route_method::query}) {
    register_route(method, path, [&](func_t& func) {
      func.prefix_match = true;
      func.f_writer = handler;
    });
  }
}

inline server_t& server_t::max_body_size(size_t v) & {
  max_body_size_ = v;
  return *this;
}

inline server_t&& server_t::max_body_size(size_t v) && {
  max_body_size_ = v;
  return std::move(*this);
}

inline server_t& server_t::trusted_proxies(const std::vector<std::string>& specs) & {
  std::vector<ip_network> nets;
  for (const auto& spec : specs) {
    auto net = parse_ip_network(spec);
    if (!net) {
      throw std::invalid_argument("trusted_proxies: invalid address: " + spec);
    }
    nets.push_back(*net);
  }
  trusted_proxies_ = std::move(nets);
  return *this;
}

inline server_t&& server_t::trusted_proxies(const std::vector<std::string>& specs) && {
  trusted_proxies(specs);
  return std::move(*this);
}

inline server_t& server_t::real_ip_header(const std::string& name) & {
  auto key = name;
  camelize(key);
  real_ip_header_ = std::move(key);
  return *this;
}

inline server_t&& server_t::real_ip_header(const std::string& name) && {
  real_ip_header(name);
  return std::move(*this);
}

inline void server_t::_run(const std::string& host, int port = 8080) {
  initialize_network_runtime();
  prepare_handler_trees(get_routes_, post_routes_, query_routes_);

  auto server_fd = create_listening_socket(host, port);
  auto config = resolve_server_runtime_config(
      worker_count_,
      accept_queue_limit_,
      socket_timeout_ms_,
      max_body_size_,
      real_ip_config{
        .trusted_proxies = trusted_proxies_,
        .header = real_ip_header_,
      });
  server_runtime_state runtime;

  run_server_event_loop(
      server_fd,
      config.worker_count,
      config.accept_queue_limit,
      runtime,
      [&](int s, const std::string& remote) {
        return handle_connection_socket(s, remote, config);
      }, config.socket_timeout_ms);
}

inline void server_t::run(const std::string& addr) {
  auto listen_addr = parse_listen_address(addr);
  _run(listen_addr.host, listen_addr.port);
}

inline void server_t::run(int port = 8080) {
  auto listen_addr = make_listen_address(port);
  _run(listen_addr.host, listen_addr.port);
}

inline server_t server() { return server_t{}; }

log_level logger::default_level = log_level::INFO;

inline log_level& logger::level() {
  return default_level;
}

}

#endif  // INCLUDE_CLASK_HPP_
