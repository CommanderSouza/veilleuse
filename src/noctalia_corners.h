#pragma once

#include "fs/gio_ptr.h"
#include "ui/style.h"

#include <gio/gio.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>

namespace noctalia {

// The shell's Settings UI writes this file. Watch the path so atomic saves
// are picked up as well as edits to the existing file.
class CornerWatcher {
public:
  CornerWatcher() : m_path(settingsPath()) {
    watch();
    reload();
  }

  ~CornerWatcher() {
    stopWatching();
    if (m_reloadId) {
      g_source_remove(m_reloadId);
    }
  }

  CornerWatcher(const CornerWatcher&) = delete;
  CornerWatcher& operator=(const CornerWatcher&) = delete;

private:
  static std::filesystem::path settingsPath() {
    const char* stateHome = g_getenv("NOCTALIA_STATE_HOME");
    return std::filesystem::path(stateHome && *stateHome ? stateHome : g_get_user_state_dir())
        / "noctalia/settings.toml";
  }

  void watch() {
    // GIO can't watch for creation of a file inside a missing directory.
    // Start at the nearest existing ancestor, then follow directory creation.
    auto entry = m_path;
    auto directory = entry.parent_path();
    std::error_code error;
    while (!std::filesystem::is_directory(directory, error) && directory != directory.parent_path()) {
      entry = directory;
      directory = directory.parent_path();
    }
    if (m_monitor && m_watchedEntry == entry) {
      return;
    }
    stopWatching();
    m_watchedEntry = entry;
    m_entry.reset(g_file_new_for_path(entry.c_str()));
    m_directory.reset(g_file_new_for_path(directory.c_str()));
    m_monitor.reset(g_file_monitor_directory(m_directory.get(), G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr));
    if (m_monitor) {
      g_signal_connect(m_monitor.get(), "changed", G_CALLBACK(+[](
          GFileMonitor*, GFile* file, GFile* other, GFileMonitorEvent, gpointer data) {
        auto& self = *static_cast<CornerWatcher*>(data);
        if (g_file_equal(file, self.m_entry.get()) || (other && g_file_equal(other, self.m_entry.get())) ||
            g_file_equal(file, self.m_directory.get())) {
          self.scheduleReload();
        }
      }), this);
    }
  }

  void stopWatching() {
    if (m_monitor) {
      g_signal_handlers_disconnect_by_data(m_monitor.get(), this);
      g_file_monitor_cancel(m_monitor.get());
      m_monitor.reset();
    }
  }

  void scheduleReload() {
    if (m_reloadId) {
      g_source_remove(m_reloadId);
    }
    m_reloadId = g_timeout_add(100, +[](gpointer data) -> gboolean {
      auto& self = *static_cast<CornerWatcher*>(data);
      self.m_reloadId = 0;
      self.watch();
      self.reload();
      return G_SOURCE_REMOVE;
    }, this);
  }

  void reload() const {
    try {
      const auto settings = toml::parse_file(m_path.string());
      const auto radius = settings["shell"]["corner_radius_scale"];
      const auto scale = radius ? radius.value<double>() : std::optional{1.0};
      if (scale && std::isfinite(*scale)) {
        Style::setCornerRadiusScale(static_cast<float>(std::clamp(*scale, 0.0, 2.0)));
      }
    } catch (const toml::parse_error&) {
      // Keep the current appearance through an incomplete write.
      std::error_code error;
      if (!std::filesystem::exists(m_path, error) && !error) {
        Style::setCornerRadiusScale(1.0F);
      }
    }
  }

  std::filesystem::path m_path;
  std::filesystem::path m_watchedEntry;
  luciole::GioPtr<GFile> m_entry;
  luciole::GioPtr<GFile> m_directory;
  luciole::GioPtr<GFileMonitor> m_monitor;
  guint m_reloadId = 0;
};

} // namespace noctalia
