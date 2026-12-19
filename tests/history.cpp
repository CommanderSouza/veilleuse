#include "history.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <print>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using namespace veilleuse;

namespace {
void require(bool condition, std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

void write(const fs::path& path, const std::string& content) {
  std::ofstream file(path, std::ios::binary);
  file << content;
}
} // namespace

int main() {
  try {
    char* folder = g_dir_make_tmp("veilleuse-history-XXXXXX", nullptr);
    require(folder != nullptr, "temporary folder");
    const fs::path root(folder);
    g_free(folder);
    const auto file = root / "history.json";

    HistoryStore store(file);
    store.load();
    require(!store.find("/a.pdf"), "missing file starts empty");
    const DocumentState a{.page = 7, .offset = 0.25, .zoom = ZoomMode::Free, .scale = 2.5, .dual = true,
                          .quarterTurns = 3};
    store.remember("/a.pdf", a);
    store.remember("/b.pdf", {.page = 1});
    store.remember("/a.pdf", a);
    store.setPreferences({.night = true, .sidebar = true, .outline = true});
    write(file, store.serialize());

    HistoryStore loaded(file);
    loaded.load();
    require(loaded.find("/a.pdf") == a, "state round-trips");
    require(loaded.find("/b.pdf")->zoom == ZoomMode::FitWidth, "default zoom round-trips");
    require((loaded.preferences() == Preferences{.night = true, .sidebar = true, .outline = true}), "preferences");
    require(loaded.serialize().find("\"/a.pdf\"") < loaded.serialize().find("\"/b.pdf\""), "most recent first");

    for (std::size_t i = 0; i < HistoryStore::maxEntries + 20; ++i) {
      loaded.remember("/doc" + std::to_string(i) + ".pdf", {});
    }
    require(!loaded.find("/a.pdf"), "oldest entries are dropped");
    require(loaded.find("/doc519.pdf").has_value(), "newest entry kept");

    write(file, R"({"documents":[{"path":"/x.pdf","page":-4,"offset":9,"scale":1e9,"rotation":-1,"zoom":"odd"}]})");
    HistoryStore clamped(file);
    clamped.load();
    const auto x = clamped.find("/x.pdf");
    require(x && x->page == 0 && x->offset == 1.0 && x->scale == 64.0, "values are clamped");
    require(x->quarterTurns == 3 && x->zoom == ZoomMode::FitWidth, "rotation wraps, unknown zoom falls back");

    write(file, R"({"preferences":{"night":"yes","sidebar":1},"documents":[)"
                R"({"path":"/t.pdf","page":"3","offset":null,"zoom":5,"scale":"x","dual":"no","rotation":1.5e300},)"
                R"({"path":7},{"path":"/u.pdf","page":2}]})");
    HistoryStore typed(file);
    typed.load();
    require(typed.find("/t.pdf") == DocumentState{}, "values of the wrong type fall back to defaults");
    require(typed.find("/u.pdf")->page == 2 && !typed.preferences().night, "other entries still load");

    require(writeHistoryFile(file, "newer\n", 5), "sequenced save writes");
    require(writeHistoryFile(file, "older\n", 4), "an older save is skipped quietly");
    std::ifstream saved(file);
    std::string line;
    std::getline(saved, line);
    require(line == "newer", "an older save does not replace a newer one");

    write(file, "not json");
    HistoryStore broken(file);
    broken.load();
    require(!broken.find("/x.pdf") && !broken.preferences().night, "unreadable file is ignored");
    fs::remove_all(root);
  } catch (const std::exception& error) {
    std::println(stderr, "history-test: {}", error.what());
    return EXIT_FAILURE;
  }
}
