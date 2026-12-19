#include "history.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <glib.h>
#include <mutex>
#include <type_traits>
#include <nlohmann/json.hpp>

namespace veilleuse {
namespace {
using Json = nlohmann::json;

constexpr double minScale = 0.05;
constexpr double maxScale = 64.0;

std::string zoomName(ZoomMode mode) {
  switch (mode) {
  case ZoomMode::FitPage: return "page";
  case ZoomMode::Free: return "free";
  default: return "width";
  }
}

ZoomMode zoomFromName(const std::string& name) {
  if (name == "page") {
    return ZoomMode::FitPage;
  }
  return name == "free" ? ZoomMode::Free : ZoomMode::FitWidth;
}

// Reads one field, falling back when it is missing or has another type: a hand-edited or
// damaged history file must never keep the viewer from starting.
template <typename T>
T field(const Json& object, const char* key, T fallback) {
  const auto it = object.find(key);
  if (it == object.end()) {
    return fallback;
  }
  if constexpr (std::is_same_v<T, bool>) {
    return it->is_boolean() ? it->template get<bool>() : fallback;
  } else if constexpr (std::is_same_v<T, std::string>) {
    return it->is_string() ? it->template get<std::string>() : fallback;
  } else if constexpr (std::is_integral_v<T>) {
    if (!it->is_number()) {
      return fallback;
    }
    const double number = it->template get<double>();
    return std::isfinite(number) && std::abs(number) < 1e9 ? static_cast<T>(number) : fallback;
  } else {
    return it->is_number() ? it->template get<T>() : fallback;
  }
}

DocumentState stateFromJson(const Json& value) {
  DocumentState state;
  state.page = std::max(0, field(value, "page", 0));
  const double offset = field(value, "offset", 0.0);
  state.offset = std::isfinite(offset) ? std::clamp(offset, 0.0, 1.0) : 0.0;
  state.zoom = zoomFromName(field(value, "zoom", std::string("width")));
  const double scale = field(value, "scale", 1.0);
  state.scale = std::isfinite(scale) ? std::clamp(scale, minScale, maxScale) : 1.0;
  state.dual = field(value, "dual", false);
  state.quarterTurns = ((field(value, "rotation", 0) % 4) + 4) % 4;
  return state;
}
} // namespace

HistoryStore::HistoryStore(std::filesystem::path file) : m_file(std::move(file)) {}

void HistoryStore::load() {
  std::ifstream input(m_file);
  if (!input) {
    return;
  }
  const auto root = Json::parse(input, nullptr, false);
  if (!root.is_object()) {
    g_printerr("veilleuse: ignoring unreadable %s\n", m_file.c_str());
    return;
  }
  if (const auto prefs = root.find("preferences"); prefs != root.end() && prefs->is_object()) {
    m_preferences.night = field(*prefs, "night", false);
    m_preferences.sidebar = field(*prefs, "sidebar", false);
    m_preferences.outline = field(*prefs, "outline", false);
  }
  m_entries.clear();
  if (const auto documents = root.find("documents"); documents != root.end() && documents->is_array()) {
    for (const auto& entry : *documents) {
      if (m_entries.size() >= maxEntries) {
        break;
      }
      if (entry.is_object() && entry.contains("path") && entry["path"].is_string()) {
        m_entries.emplace_back(entry["path"].get<std::string>(), stateFromJson(entry));
      }
    }
  }
}

std::string HistoryStore::serialize() const {
  Json documents = Json::array();
  for (const auto& [path, state] : m_entries) {
    documents.push_back({{"path", path}, {"page", state.page}, {"offset", state.offset},
                         {"zoom", zoomName(state.zoom)}, {"scale", state.scale}, {"dual", state.dual},
                         {"rotation", state.quarterTurns}});
  }
  const Json root = {
      {"preferences",
       {{"night", m_preferences.night}, {"sidebar", m_preferences.sidebar}, {"outline", m_preferences.outline}}},
      {"documents", std::move(documents)},
  };
  // Invalid UTF-8 in a file name is replaced instead of failing the whole save.
  return root.dump(1, ' ', false, Json::error_handler_t::replace) + "\n";
}

std::optional<DocumentState> HistoryStore::find(const std::string& key) const {
  const auto it = std::ranges::find(m_entries, key, &std::pair<std::string, DocumentState>::first);
  return it == m_entries.end() ? std::nullopt : std::optional(it->second);
}

void HistoryStore::remember(const std::string& key, const DocumentState& state) {
  std::erase_if(m_entries, [&key](const auto& entry) { return entry.first == key; });
  m_entries.insert(m_entries.begin(), {key, state});
  if (m_entries.size() > maxEntries) {
    m_entries.resize(maxEntries);
  }
}

bool writeHistoryFile(const std::filesystem::path& file, const std::string& content, std::uint64_t sequence) {
  // Saves can run on several threads; a slower, older save must not replace a newer one.
  static std::mutex mutex;
  static std::uint64_t written = 0;
  const std::scoped_lock lock(mutex);
  if (sequence != 0 && sequence <= written) {
    return true;
  }
  g_mkdir_with_parents(file.parent_path().c_str(), 0700);
  GError* error = nullptr;
  if (!g_file_set_contents_full(file.c_str(), content.data(), static_cast<gssize>(content.size()),
                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error)) {
    g_printerr("veilleuse: could not save %s: %s\n", file.c_str(), error->message);
    g_clear_error(&error);
    return false;
  }
  written = std::max(written, sequence);
  return true;
}

std::filesystem::path defaultHistoryFile() {
  return std::filesystem::path(g_get_user_state_dir()) / "veilleuse" / "history.json";
}

} // namespace veilleuse
