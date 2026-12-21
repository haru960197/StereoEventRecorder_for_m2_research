#pragma once

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace stereo_net {

inline void ignore_sigpipe()
{
  std::signal(SIGPIPE, SIG_IGN);
}

inline std::vector<std::string> split_tab(const std::string &line)
{
  std::vector<std::string> parts;
  size_t start = 0;
  while (true)
  {
    const size_t pos = line.find('\t', start);
    if (pos == std::string::npos)
    {
      parts.push_back(line.substr(start));
      break;
    }
    parts.push_back(line.substr(start, pos - start));
    start = pos + 1;
  }
  return parts;
}

inline std::string join_tab(const std::vector<std::string> &parts)
{
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i)
  {
    if (i > 0)
    {
      out.push_back('\t');
    }
    out += parts[i];
  }
  return out;
}

class TcpSocket
{
public:
  TcpSocket() = default;
  explicit TcpSocket(int fd) : fd_(fd)
  {
    if (fd_ >= 0)
    {
      configure_socket();
    }
  }

  ~TcpSocket()
  {
    close_socket();
  }

  TcpSocket(const TcpSocket &) = delete;
  TcpSocket &operator=(const TcpSocket &) = delete;

  TcpSocket(TcpSocket &&other) noexcept
      : fd_(other.fd_), read_buf_(std::move(other.read_buf_))
  {
    other.fd_ = -1;
  }

  TcpSocket &operator=(TcpSocket &&other) noexcept
  {
    if (this != &other)
    {
      close_socket();
      fd_ = other.fd_;
      read_buf_ = std::move(other.read_buf_);
      other.fd_ = -1;
    }
    return *this;
  }

  bool is_open() const { return fd_ >= 0; }
  int fd() const { return fd_; }

  void close_socket()
  {
    if (fd_ >= 0)
    {
      ::close(fd_);
      fd_ = -1;
    }
    read_buf_.clear();
  }

  bool send_line(const std::string &line, int timeout_ms = 5000)
  {
    if (fd_ < 0)
    {
      return false;
    }

    const std::string payload = line + "\n";
    size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (sent < payload.size())
    {
      const auto now = std::chrono::steady_clock::now();
      if (timeout_ms >= 0 && now >= deadline)
      {
        return false;
      }

      int remaining_ms = -1;
      if (timeout_ms >= 0)
      {
        remaining_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        remaining_ms = std::max(1, remaining_ms);
      }

      struct pollfd pfd{};
      pfd.fd = fd_;
      pfd.events = POLLOUT;
      const int pret = ::poll(&pfd, 1, remaining_ms);
      if (pret < 0)
      {
        if (errno == EINTR)
        {
          continue;
        }
        return false;
      }
      if (pret == 0)
      {
        return false;
      }
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
      {
        return false;
      }

      const ssize_t n = ::send(fd_, payload.data() + sent, payload.size() - sent, MSG_NOSIGNAL);
      if (n < 0)
      {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
          continue;
        }
        return false;
      }
      if (n == 0)
      {
        return false;
      }
      sent += static_cast<size_t>(n);
    }

    return true;
  }

  // Returns: 1 = line read, 0 = timeout or interrupted, -1 = disconnect/error.
  int recv_line(std::string &out,
                int timeout_ms,
                volatile std::sig_atomic_t *interrupted = nullptr)
  {
    if (fd_ < 0)
    {
      return -1;
    }

    auto extract_from_buffer = [&]() -> bool {
      const size_t nl = read_buf_.find('\n');
      if (nl == std::string::npos)
      {
        return false;
      }
      out = read_buf_.substr(0, nl);
      if (!out.empty() && out.back() == '\r')
      {
        out.pop_back();
      }
      read_buf_.erase(0, nl + 1);
      return true;
    };

    if (extract_from_buffer())
    {
      return 1;
    }

    const bool has_timeout = (timeout_ms >= 0);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(has_timeout ? timeout_ms : 0);

    while (true)
    {
      if (interrupted && *interrupted)
      {
        return 0;
      }

      int slice_ms = 100;
      if (has_timeout)
      {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
          return 0;
        }
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        slice_ms = std::min(slice_ms, std::max(1, rem));
      }

      struct pollfd pfd{};
      pfd.fd = fd_;
      pfd.events = POLLIN;
      const int pret = ::poll(&pfd, 1, slice_ms);
      if (pret < 0)
      {
        if (errno == EINTR)
        {
          if (interrupted && *interrupted)
          {
            return 0;
          }
          continue;
        }
        return -1;
      }
      if (pret == 0)
      {
        continue;
      }

      if (pfd.revents & (POLLERR | POLLNVAL))
      {
        return -1;
      }

      char tmp[4096];
      const ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
      if (n < 0)
      {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
          continue;
        }
        return -1;
      }
      if (n == 0)
      {
        // Peer closed connection
        return -1;
      }

      read_buf_.append(tmp, static_cast<size_t>(n));
      if (extract_from_buffer())
      {
        return 1;
      }
    }
  }

  static TcpSocket connect_to_host(const std::string &host,
                                   uint16_t port,
                                   int timeout_ms,
                                   volatile std::sig_atomic_t *interrupted = nullptr)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const std::string port_str = std::to_string(port);

    while (true)
    {
      if (interrupted && *interrupted)
      {
        return TcpSocket{};
      }

      struct addrinfo hints{};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;

      struct addrinfo *res = nullptr;
      const int gai_ret = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
      if (gai_ret == 0 && res != nullptr)
      {
        for (struct addrinfo *p = res; p != nullptr; p = p->ai_next)
        {
          if (interrupted && *interrupted)
          {
            break;
          }

          const int sock = ::socket(p->ai_family, p->ai_socktype | SOCK_NONBLOCK, p->ai_protocol);
          if (sock < 0)
          {
            continue;
          }

          const int cret = ::connect(sock, p->ai_addr, p->ai_addrlen);
          if (cret == 0)
          {
            ::freeaddrinfo(res);
            return TcpSocket(sock);
          }

          if (errno == EINPROGRESS)
          {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
              ::close(sock);
              continue;
            }
            const int rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            const int wait_ms = std::min(1000, std::max(1, rem_ms));

            struct pollfd pfd{};
            pfd.fd = sock;
            pfd.events = POLLOUT;
            const int pret = ::poll(&pfd, 1, wait_ms);
            if (pret > 0)
            {
              int so_err = 0;
              socklen_t len = sizeof(so_err);
              if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0)
              {
                ::freeaddrinfo(res);
                return TcpSocket(sock);
              }
            }
          }

          ::close(sock);
        }
        ::freeaddrinfo(res);
      }

      if (std::chrono::steady_clock::now() >= deadline)
      {
        return TcpSocket{};
      }
      if (interrupted && *interrupted)
      {
        return TcpSocket{};
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  }

private:
  void configure_socket()
  {
    int flag = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
    ::setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag));
  }

  int fd_{-1};
  std::string read_buf_;
};

class TcpServer
{
public:
  TcpServer() = default;
  ~TcpServer() { close_server(); }

  TcpServer(const TcpServer &) = delete;
  TcpServer &operator=(const TcpServer &) = delete;

  bool bind_and_listen(const std::string &bind_addr, uint16_t port, std::string &error_msg)
  {
    close_server();

    struct addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    const char *node = bind_addr.empty() ? nullptr : bind_addr.c_str();
    const std::string port_str = std::to_string(port);

    struct addrinfo *res = nullptr;
    const int gai_ret = ::getaddrinfo(node, port_str.c_str(), &hints, &res);
    if (gai_ret != 0 || res == nullptr)
    {
      error_msg = std::string("getaddrinfo failed: ") + ::gai_strerror(gai_ret);
      return false;
    }

    int last_errno = 0;
    for (struct addrinfo *p = res; p != nullptr; p = p->ai_next)
    {
      const int sock = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
      if (sock < 0)
      {
        last_errno = errno;
        continue;
      }

      int reuse = 1;
      ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

      if (::bind(sock, p->ai_addr, p->ai_addrlen) == 0 && ::listen(sock, 4) == 0)
      {
        listen_fd_ = sock;
        ::freeaddrinfo(res);
        return true;
      }

      last_errno = errno;
      ::close(sock);
    }

    ::freeaddrinfo(res);
    error_msg = std::string("Failed to bind/listen on ") + bind_addr + ":" + port_str +
                " (" + std::strerror(last_errno) + ")";
    return false;
  }

  uint16_t bound_port() const
  {
    if (listen_fd_ < 0)
    {
      return 0;
    }
    struct sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr *>(&addr), &len) == 0)
    {
      return ntohs(addr.sin_port);
    }
    return 0;
  }

  TcpSocket accept_client(int timeout_ms,
                          std::string *peer_ip = nullptr,
                          volatile std::sig_atomic_t *interrupted = nullptr)
  {
    if (listen_fd_ < 0)
    {
      return TcpSocket{};
    }

    const bool has_timeout = (timeout_ms >= 0);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(has_timeout ? timeout_ms : 0);

    while (true)
    {
      if (interrupted && *interrupted)
      {
        return TcpSocket{};
      }

      int slice_ms = 100;
      if (has_timeout)
      {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
          return TcpSocket{};
        }
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        slice_ms = std::min(slice_ms, std::max(1, rem));
      }

      struct pollfd pfd{};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      const int pret = ::poll(&pfd, 1, slice_ms);
      if (pret < 0)
      {
        if (errno == EINTR)
        {
          continue;
        }
        return TcpSocket{};
      }
      if (pret == 0)
      {
        continue;
      }

      struct sockaddr_storage addr{};
      socklen_t len = sizeof(addr);
      const int client_fd = ::accept(listen_fd_, reinterpret_cast<struct sockaddr *>(&addr), &len);
      if (client_fd < 0)
      {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
          continue;
        }
        return TcpSocket{};
      }

      if (peer_ip)
      {
        char hostbuf[NI_MAXHOST] = {0};
        if (::getnameinfo(reinterpret_cast<struct sockaddr *>(&addr), len,
                          hostbuf, sizeof(hostbuf), nullptr, 0, NI_NUMERICHOST) == 0)
        {
          *peer_ip = hostbuf;
        }
      }

      return TcpSocket(client_fd);
    }
  }

  void close_server()
  {
    if (listen_fd_ >= 0)
    {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

private:
  int listen_fd_{-1};
};

enum class IdleEvent
{
  StdinReady,
  SocketActivity,
  Interrupted,
  Timeout,
  Error
};

inline IdleEvent wait_stdin_or_socket(int sock_fd,
                                      int timeout_ms = -1,
                                      volatile std::sig_atomic_t *interrupted = nullptr)
{
  const bool has_timeout = (timeout_ms >= 0);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(has_timeout ? timeout_ms : 0);

  while (true)
  {
    if (interrupted && *interrupted)
    {
      return IdleEvent::Interrupted;
    }

    int slice_ms = 200;
    if (has_timeout)
    {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline)
      {
        return IdleEvent::Timeout;
      }
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
      slice_ms = std::min(slice_ms, std::max(1, rem));
    }

    struct pollfd pfds[2]{};
    pfds[0].fd = STDIN_FILENO;
    pfds[0].events = POLLIN;
    nfds_t nfds = 1;

    if (sock_fd >= 0)
    {
      pfds[1].fd = sock_fd;
      pfds[1].events = POLLIN;
      nfds = 2;
    }

    const int pret = ::poll(pfds, nfds, slice_ms);
    if (pret < 0)
    {
      if (errno == EINTR)
      {
        if (interrupted && *interrupted)
        {
          return IdleEvent::Interrupted;
        }
        continue;
      }
      return IdleEvent::Error;
    }
    if (pret == 0)
    {
      continue;
    }

    if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)))
    {
      return IdleEvent::SocketActivity;
    }
    if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))
    {
      return IdleEvent::StdinReady;
    }
  }
}

} // namespace stereo_net
