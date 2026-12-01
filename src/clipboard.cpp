#include "clipboard.h"

#include "wayland/wayland_connection.h"

#include <array>
#include <chrono>
#include <fcntl.h>
#include <gio/gio.h>
#include <memory>
#include <poll.h>
#include <unistd.h>

namespace veilleuse {
namespace {
constexpr std::array mimeTypes{"text/plain", "UTF8_STRING", "text/plain;charset=utf-8"};
using Clock = std::chrono::steady_clock;
constexpr std::size_t maxPasteBytes = 16U * 1024U * 1024U;
using PasteCallback = std::function<void(std::optional<std::string>)>;

struct Transfer {
  int fd;
  std::string text;
  ~Transfer() { close(fd); }
};

bool waitFor(int fd, short event, Clock::time_point deadline) {
  while (Clock::now() < deadline) {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    pollfd pollEvent{fd, event, 0};
    const int ready = poll(&pollEvent, 1, static_cast<int>(remaining.count()));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    return ready > 0 && (pollEvent.revents & (event | POLLHUP));
  }
  return false;
}

void readSelection(GTask* task, gpointer, gpointer data, GCancellable*) {
  auto& transfer = *static_cast<Transfer*>(data);
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  std::array<char, 4096> buffer;
  while (waitFor(transfer.fd, POLLIN, deadline)) {
    const auto count = read(transfer.fd, buffer.data(), buffer.size());
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    }
    if (count < 0 || transfer.text.size() + static_cast<std::size_t>(count) > maxPasteBytes) {
      break;
    }
    if (count == 0) {
      g_task_return_boolean(task, g_utf8_validate(transfer.text.data(), transfer.text.size(), nullptr));
      return;
    }
    transfer.text.append(buffer.data(), static_cast<std::size_t>(count));
  }
  g_task_return_boolean(task, false);
}

void writeSelection(GTask* task, gpointer, gpointer data, GCancellable*) {
  auto& transfer = *static_cast<Transfer*>(data);
  std::string_view bytes = transfer.text;
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  while (!bytes.empty() && waitFor(transfer.fd, POLLOUT, deadline)) {
    const auto count = write(transfer.fd, bytes.data(), bytes.size());
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    bytes.remove_prefix(static_cast<std::size_t>(count));
  }
  g_task_return_boolean(task, bytes.empty());
}
} // namespace

void Clipboard::onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t) {
  if (interface == wl_data_device_manager_interface.name && !m_manager) {
    m_manager = static_cast<wl_data_device_manager*>(wl_registry_bind(registry, name, &wl_data_device_manager_interface, 1));
  }
}

void Clipboard::start() {
  if (!m_manager || !m_connection.seat()) {
    return;
  }
  static constexpr wl_data_offer_listener offerListener{
    .offer = +[](void* data, wl_data_offer* offer, const char* mime) {
      auto& rank = static_cast<Clipboard*>(data)->m_offers.at(offer);
      for (std::size_t i = 0; i < mimeTypes.size(); ++i) {
        if (std::string_view(mime) == mimeTypes[i]) {
          rank = std::max(rank, static_cast<int>(i));
        }
      }
    },
    .source_actions = nullptr,
    .action = nullptr,
  };
  static constexpr wl_data_device_listener deviceListener{
    .data_offer = +[](void* data, wl_data_device*, wl_data_offer* offer) {
      auto* self = static_cast<Clipboard*>(data);
      self->m_offers.emplace(offer, -1);
      wl_data_offer_add_listener(offer, &offerListener, self);
    },
    .enter = +[](void* data, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
      static_cast<Clipboard*>(data)->forgetOffer(offer);
    },
    .leave = +[](void*, wl_data_device*) {},
    .motion = +[](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) {},
    .drop = +[](void*, wl_data_device*) {},
    .selection = +[](void* data, wl_data_device*, wl_data_offer* offer) {
      auto* self = static_cast<Clipboard*>(data);
      self->forgetOffer(self->m_selection);
      self->m_selection = offer;
    },
  };
  m_device = wl_data_device_manager_get_data_device(m_manager, m_connection.seat());
  wl_data_device_add_listener(m_device, &deviceListener, this);
}

void Clipboard::forgetOffer(wl_data_offer* offer) {
  if (offer && m_offers.erase(offer)) {
    wl_data_offer_destroy(offer);
  }
}

void Clipboard::releaseGlobals() {
  while (!m_offers.empty()) {
    forgetOffer(m_offers.begin()->first);
  }
  m_selection = nullptr;
  if (m_source) {
    wl_data_source_destroy(m_source);
    m_source = nullptr;
  }
  if (m_device) {
    wl_data_device_destroy(m_device);
    m_device = nullptr;
  }
  if (m_manager) {
    wl_data_device_manager_destroy(m_manager);
    m_manager = nullptr;
  }
}

std::optional<std::string> Clipboard::clipboardText() {
  return m_source ? std::optional(m_text) : std::nullopt;
}

void Clipboard::setClipboardText(std::string text) {
  const auto serial = m_connection.lastInputSerial();
  if (!m_device || !serial || !m_connection.lastKeyboardSurface()) {
    return;
  }
  static constexpr wl_data_source_listener listener{
    .target = +[](void*, wl_data_source*, const char*) {},
    .send = +[](void* data, wl_data_source*, const char*, int fd) {
      if (const int flags = fcntl(fd, F_GETFL); flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return;
      }
      auto* task = g_task_new(nullptr, nullptr, nullptr, nullptr);
      g_task_set_task_data(task, new Transfer{fd, static_cast<Clipboard*>(data)->m_text},
                           +[](gpointer ptr) { delete static_cast<Transfer*>(ptr); });
      g_task_run_in_thread(task, writeSelection);
      g_object_unref(task);
    },
    .cancelled = +[](void* data, wl_data_source* source) {
      auto* self = static_cast<Clipboard*>(data);
      if (self->m_source == source) {
        self->m_source = nullptr;
        self->m_text.clear();
      }
      wl_data_source_destroy(source);
    },
    .dnd_drop_performed = nullptr,
    .dnd_finished = nullptr,
    .action = nullptr,
  };
  if (m_source) {
    wl_data_source_destroy(m_source);
  }
  m_source = wl_data_device_manager_create_data_source(m_manager);
  m_text = std::move(text);
  wl_data_source_add_listener(m_source, &listener, this);
  for (const char* mime : mimeTypes) {
    wl_data_source_offer(m_source, mime);
  }
  wl_data_device_set_selection(m_device, m_source, serial);
}

void Clipboard::requestClipboardText(PasteCallback callback) {
  if (m_source) {
    callback(m_text);
    return;
  }
  const auto offer = m_offers.find(m_selection);
  int pipeFds[2];
  if (offer == m_offers.end() || offer->second < 0 || pipe2(pipeFds, O_CLOEXEC) < 0) {
    callback(std::nullopt);
    return;
  }
  const int flags = fcntl(pipeFds[0], F_GETFL);
  if (flags < 0 || fcntl(pipeFds[0], F_SETFL, flags | O_NONBLOCK) < 0) {
    close(pipeFds[0]);
    close(pipeFds[1]);
    callback(std::nullopt);
    return;
  }
  wl_data_offer_receive(m_selection, mimeTypes[offer->second], pipeFds[1]);
  close(pipeFds[1]);
  auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<PasteCallback> callback(static_cast<PasteCallback*>(data));
    auto* task = G_TASK(result);
    auto& transfer = *static_cast<Transfer*>(g_task_get_task_data(task));
    (*callback)(g_task_propagate_boolean(task, nullptr) ? std::optional(std::move(transfer.text)) : std::nullopt);
  }, new PasteCallback(std::move(callback)));
  g_task_set_task_data(task, new Transfer{pipeFds[0], {}},
                       +[](gpointer ptr) { delete static_cast<Transfer*>(ptr); });
  g_task_run_in_thread(task, readSelection);
  g_object_unref(task);
}

} // namespace veilleuse
