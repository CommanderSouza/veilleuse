#include "history.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <glib.h>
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

DocumentState stateFromJson(const Json& value) {
  DocumentState state;
  state.page = std::max(0, value.value("page", 0));
  const double offset = value.value("offset", 0.0);
  state.offset = std::isfinite(offset) ? std::clamp(offset, 0.0, 1.0) : 0.0;
  state.zoom = zoomFromName(value.value("zoom", std::string("width")));
  const double scale = value.value("scale", 1.0);
  state.scale = std::isfinite(scale) ? std::clamp(scale, minScale, maxScale) : 1.0;
  state.dual = value.value("dual", false);
  state.quarterTurns = ((value.value("rotation", 0) % 4) + 4) % 4;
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
    m_preferences.night = prefs->value("night", false);
    m_preferences.sidebar = prefs->value("sidebar", false);
    m_preferences.outline = prefs->value("outline", false);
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

std::filesystem::path defaultHistoryFile() {
  return std::filesystem::path(g_get_user_state_dir()) / "veilleuse" / "history.json";
}

} // namespace veilleuse
