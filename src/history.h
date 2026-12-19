#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace veilleuse {

enum class ZoomMode : std::uint8_t { FitWidth, FitPage, Free };

struct DocumentState {
  int page = 0;
  double offset = 0.0; // fraction of the page height above the top of the view
  ZoomMode zoom = ZoomMode::FitWidth;
  double scale = 1.0;  // points to logical pixels, used by ZoomMode::Free
  bool dual = false;
  int quarterTurns = 0;

  bool operator==(const DocumentState&) const = default;
};

struct Preferences {
  bool night = false;
  bool sidebar = false;
  bool outline = false; // sidebar shows the outline instead of thumbnails

  bool operator==(const Preferences&) const = default;
};

// Viewing positions for recent documents and window preferences, most recent first.
class HistoryStore {
public:
  static constexpr std::size_t maxEntries = 500;

  explicit HistoryStore(std::filesystem::path file);
  void load();
  std::string serialize() const;
  const std::filesystem::path& file() const noexcept { return m_file; }

  std::optional<DocumentState> find(const std::string& key) const;
  void remember(const std::string& key, const DocumentState& state);
  const Preferences& preferences() const noexcept { return m_preferences; }
  void setPreferences(const Preferences& preferences) { m_preferences = preferences; }

private:
  std::filesystem::path m_file;
  std::vector<std::pair<std::string, DocumentState>> m_entries;
  Preferences m_preferences;
};

std::filesystem::path defaultHistoryFile();

// Writes the history atomically. Saves carry an increasing sequence number; a save that
// finishes after a newer one has been written is dropped. Sequence 0 always writes.
bool writeHistoryFile(const std::filesystem::path& file, const std::string& content, std::uint64_t sequence);

} // namespace veilleuse
