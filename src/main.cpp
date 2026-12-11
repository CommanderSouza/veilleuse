#include "app/main_loop.h"
#include "noctalia_corners.h"
#include "app/palette_watcher.h"
#include "clipboard.h"
#include "pdf_cli.h"
#include "core/application_identity.h"
#include "core/files/resource_paths.h"
#include "core/input/key_symbols.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "event_loop/deferred_call_poll_source.h"
#include "event_loop/glib_poll_source.h"
#include "event_loop/timer_poll_source.h"
#include "render/gl_shared_context.h"
#include "render/render_context.h"
#include "render/text/system_font.h"
#include "ui/controls/input.h"
#include "ui/palette_file.h"
#include "ui/style.h"
#include "veilleuse_config.h"
#include "viewer.h"
#include "wayland/key_repeat_poll_source.h"
#include "wayland/text_input_service.h"
#include "wayland/wayland_connection.h"

#include <clocale>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <print>
#include <stdexcept>
#include <string_view>

namespace fs = std::filesystem;

int main(int argc, char* argv[]) {
  const std::string_view first = argc > 1 ? argv[1] : "";
  if (argc == 2 && first == "--help") {
    std::println("Usage: veilleuse [--] [FILE]\nView a PDF document on Wayland.");
    return EXIT_SUCCESS;
  }
  if (argc == 2 && first == "--version") {
    std::println("Veilleuse {}", VEILLEUSE_VERSION);
    return EXIT_SUCCESS;
  }
  if (first == "pdf") {
    return runPdfCli(argc, argv);
  }
  const bool endOfOptions = first == "--";
  const int firstPath = endOfOptions ? 2 : 1;
  if (argc > firstPath + 1 || (!endOfOptions && first.starts_with('-'))) {
    std::println(stderr, "Usage: veilleuse [--] [FILE]");
    return EXIT_FAILURE;
  }

  try {
    std::setlocale(LC_CTYPE, "");
    std::setlocale(LC_TIME, "");
    std::signal(SIGPIPE, SIG_IGN);
    g_set_prgname(VEILLEUSE_APP_ID);
    g_set_application_name("Veilleuse");
    setApplicationIdentity({.name = "veilleuse", .envPrefix = "VEILLEUSE"});
    initLogLevelFromEnvironment();

    const auto bin = fs::read_symlink("/proc/self/exe").parent_path();
    auto assets = fs::path(VEILLEUSE_INSTALL_ASSETS_DIR);
    for (const auto& candidate : {bin / "assets", bin.parent_path() / "share/veilleuse/assets"}) {
      if (fs::is_regular_file(candidate / "fonts/noctalia-tabler.ttf")
          && fs::is_regular_file(candidate / "fonts/tabler.json")) {
        assets = candidate;
        break;
      }
    }
    paths::setAssetRoots({.application = assets, .library = assets});
    KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && KeySymbol::isEnterOrSpace(sym);
    });
    KeybindMatcher::setMatcher(KeybindAction::Cancel, [](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && sym == XKB_KEY_Escape;
    });
    Input::setValidateKeyMatcher([](std::uint32_t sym, std::uint32_t modifiers) {
      return modifiers == 0 && KeySymbol::isEnter(sym);
    });

    GlibPollSource glib;
    noctalia::CornerWatcher corners;
    setPalette(luciole::defaultPalette(luciole::ColorScheme::Dark));
    luciole::PaletteWatcher palette(luciole::ColorScheme::Auto);

    TextInputService textInput;
    WaylandConnection connection;
    auto& clipboard = connection.extension<veilleuse::Clipboard>();
    if (!connection.connect()) {
      throw std::runtime_error("could not connect to Wayland: " + connection.describeDisplayError());
    }
    connection.setTextInputService(&textInput);
    clipboard.start();
    Input::setTextClipboard(&clipboard);
    struct ClipboardBinding {
      ~ClipboardBinding() { Input::setTextClipboard(nullptr); }
    } clipboardBinding;

    GlSharedContext graphics;
    graphics.initialize(connection.display());
    RenderContext renderer;
    renderer.initialize(graphics);
    text::refreshSystemFont();
    renderer.setTextFontFamily(text::resolveFontFamily(""));
    renderer.setTextScale(text::currentSystemFont().textScale(Style::fontSizeBody));

    const auto path = argc > firstPath ? fs::path(argv[firstPath]) : fs::path{};
    veilleuse::Viewer viewer(connection, renderer, textInput, clipboard, path);
    TimerPollSource timers;
    DeferredCallPollSource deferred;
    KeyRepeatPollSource repeat(connection);
    MainLoop loop(connection, {&glib, &timers, &deferred, &repeat}, [&viewer] { return viewer.running(); });
    loop.run();
  } catch (const std::exception& error) {
    std::println(stderr, "veilleuse: {}", error.what());
    return EXIT_FAILURE;
  }
}
