#pragma once
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <SDL3/SDL.h>
#include <wayland-client.h>

/* A .qdemo double-clicked while this client runs. launch.py (open_demo) sends "path\0activation token" here
   and quits. The socket is named after the profile's host.lock, so it needs no file of its own. The thread
   sleeps in poll(); the main loop only reads one atomic. */
namespace DemoOpen {
class Inbox {
  int listener_ = -1, stop_ = -1;
  std::thread thread_;
  std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::string path_, token_;

  void Receive(int peer) {
    ucred who{};
    socklen_t size = sizeof who;
    if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &who, &size) || who.uid != getuid()) return;
    const timeval limit{1, 0};
    setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    char data[8192];
    const ssize_t got = recv(peer, data, sizeof data, MSG_TRUNC);
    if (got <= 0 || got > static_cast<ssize_t>(sizeof data)) return;
    const std::string message(data, static_cast<std::size_t>(got));
    const auto split = message.find('\0');
    if (split == std::string::npos || message[0] != '/') return;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      path_ = message.substr(0, split);
      token_ = message.substr(split + 1);
      ready_ = true;
    }
    (void)send(peer, "ok", 2, MSG_NOSIGNAL);
  }

 public:
  ~Inbox() { Stop(); }
  bool Start(const std::filesystem::path& profile) {
    struct stat lock{};
    if (lstat((profile / "host.lock").c_str(), &lock)) return false;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const int length = std::snprintf(address.sun_path + 1, sizeof address.sun_path - 1, "qrazy-demo-%llu-%llu-%llu",
        static_cast<unsigned long long>(getuid()), static_cast<unsigned long long>(lock.st_dev), static_cast<unsigned long long>(lock.st_ino));
    listener_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    stop_ = eventfd(0, EFD_CLOEXEC);
    if (listener_ < 0 || stop_ < 0 ||
        bind(listener_, reinterpret_cast<sockaddr*>(&address), static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + length)) ||
        listen(listener_, 4)) { Stop(); return false; }
    thread_ = std::thread([this] {
      pollfd waits[2] = {{listener_, POLLIN, 0}, {stop_, POLLIN, 0}};
      for (;;) {
        if (poll(waits, 2, -1) < 0) { if (errno == EINTR) continue; return; }
        if (waits[1].revents || (waits[0].revents & (POLLERR | POLLHUP | POLLNVAL))) return;
        const int peer = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (peer >= 0) { Receive(peer); close(peer); }
      }
    });
    return true;
  }
  void Stop() {
    if (thread_.joinable()) {
      const uint64_t one = 1;
      (void)!write(stop_, &one, sizeof one);
      thread_.join();
    }
    if (listener_ >= 0) close(listener_);
    if (stop_ >= 0) close(stop_);
    listener_ = stop_ = -1;
  }
  bool Ready() const { return ready_.load(std::memory_order_relaxed); }
  std::pair<std::string, std::string> Take() {
    std::lock_guard<std::mutex> guard(mutex_);
    ready_ = false;
    return {std::move(path_), std::move(token_)};
  }
};

/* Wayland lets a window come to the front only with the token the file manager gave the launcher.
   SDL uses such a token only when it first shows a window, so the one request is made here. */
inline bool Activate(wl_display* display, wl_surface* surface, const std::string& token) {
  static const wl_interface* types[] = {nullptr, &wl_surface_interface};
  static const wl_message requests[] = {{"destroy", "", types}, {"get_activation_token", "n", types}, {"activate", "so", types}};
  static const wl_interface activation = {"xdg_activation_v1", 1, 3, requests, 0, nullptr};
  if (!display || !surface || token.empty()) return false;
  wl_event_queue* queue = wl_display_create_queue(display);
  if (!queue) return false;
  auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
  if (!wrapper) { wl_event_queue_destroy(queue); return false; }
  wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
  wl_registry* registry = wl_display_get_registry(wrapper);
  wl_proxy_wrapper_destroy(wrapper);
  uint32_t name = 0;
  static const wl_registry_listener listener = {
      [](void* found, wl_registry*, uint32_t id, const char* interface, uint32_t) {
        if (!std::strcmp(interface, "xdg_activation_v1")) *static_cast<uint32_t*>(found) = id;
      },
      [](void*, wl_registry*, uint32_t) {}};
  wl_registry_add_listener(registry, &listener, &name);
  bool sent = false;
  if (wl_display_roundtrip_queue(display, queue) >= 0 && name) {
    auto* proxy = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &activation, 1));
    if (proxy) {
      wl_proxy_marshal(proxy, 2, token.c_str(), surface);
      wl_proxy_marshal(proxy, 0);
      wl_proxy_destroy(proxy);
      sent = wl_display_flush(display) >= 0;
    }
  }
  wl_registry_destroy(registry);
  wl_event_queue_destroy(queue);
  return sent;
}
inline void Raise(SDL_Window* window, const std::string& token) {
  const SDL_PropertiesID props = SDL_GetWindowProperties(window);
  if (!Activate(static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)),
                static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr)), token))
    SDL_RaiseWindow(window);
}
}
