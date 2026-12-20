#include "viewer.h"

#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "pdf_worker.h"
#include "render/render_context.h"
#include "ui/controls/box.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/flex.h"
#include "ui/controls/glyph.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "veilleuse_config.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <gio/gio.h>
#include <libportal/portal.h>
#include <linux/input-event-codes.h>
#include <stdexcept>
#include <xkbcommon/xkbcommon.h>

namespace veilleuse {
namespace {
constexpr float lineStep = 48.0F;
constexpr double actualSize = 96.0 / 72.0;
} // namespace

Viewer::Viewer(WaylandConnection& connection, RenderContext& renderer, TextInputService& textInput,
               Clipboard& clipboard, std::filesystem::path path)
    : m_connection(connection), m_renderer(renderer), m_clipboard(clipboard), m_surface(connection) {
  m_history.load();
  m_preferences = m_history.preferences();
  buildScene();
  m_surface.setDebugName("veilleuse");
  m_surface.setRenderContext(&renderer);
  m_surface.setAnimationManager(&m_animations);
  m_surface.setSceneRoot(m_root.get());
  m_surface.setPrepareFrameCallback([this](bool, bool) { prepareFrame(); });
  m_surface.setClosedCallback([this] { closeRequested(); });
  m_surface.setConfigureCallback([this](std::uint32_t, std::uint32_t) { m_surface.requestLayout(); });
  if (!m_surface.initialize(nullptr, {.width = 980, .height = 760, .minWidth = 460, .minHeight = 320,
                                      .title = "Veilleuse", .appId = VEILLEUSE_APP_ID})) {
    throw std::runtime_error("could not create the Wayland window");
  }
  m_input.setSceneRoot(m_root.get());
  m_input.setTextInputContext(m_surface.wlSurface(), &textInput);
  m_input.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
    m_connection.setCursorShape(serial, shape);
  });
  connection.setPointerEventCallback([this](const PointerEvent& event) { pointer(event); });
  connection.setKeyboardEventCallback([this](const KeyboardEvent& event) { key(event); });
  connection.setKeyboardFocusCallback([this](wl_surface*, bool entered) {
    if (!entered) {
      m_input.setFocus(nullptr);
    }
  });
  if (!path.empty()) {
    openDocument(std::move(path));
  }
}

Viewer::~Viewer() {
  rememberState();
  m_history.setPreferences(m_preferences);
  writeHistoryFile(m_history.file(), m_history.serialize(), ++m_historySequence);
  m_lifetime.reset();
  for (auto* cancel : {m_loadCancel, m_portalCancel}) {
    if (cancel) {
      g_cancellable_cancel(cancel);
      g_object_unref(cancel);
    }
  }
  if (m_monitor) {
    g_file_monitor_cancel(m_monitor);
    g_clear_object(&m_monitor);
  }
  m_renderWorker.reset();
  m_searchWorker.reset();
  g_clear_object(&m_portal);
  m_connection.setPointerEventCallback({});
  m_connection.setKeyboardEventCallback({});
  m_connection.setKeyboardFocusCallback({});
  m_input.setSceneRoot(nullptr);
  m_input.setTextInputContext(nullptr, nullptr);
  clearTextures();
  m_surface.setSceneRoot(nullptr);
}

void Viewer::prepareFrame() {
  auto& renderer = m_surface.renderTarget().renderer();
  uploadReady();
  const auto width = static_cast<float>(m_surface.width());
  const auto height = static_cast<float>(m_surface.height());
  m_root->arrange(renderer, {0, 0, width, height});
  const float top = layoutChrome(width, height);
  const float panelTop = std::max(top, m_surface.fullscreen() ? headerHeight : 0.0F);
  const float sidebarWidth = m_preferences.sidebar ? std::clamp(width * 0.22F, 176.0F, 232.0F) : 0.0F;
  const float panelWidth = m_panel != Panel::None ? std::clamp(width * 0.3F, 240.0F, 300.0F) : 0.0F;
  if (m_preferences.sidebar) {
    m_sidebar->arrange(renderer, {0, panelTop, sidebarWidth, height - panelTop});
    layoutThumbnails(sidebarWidth, height - panelTop);
  }
  layoutPanels(width, height, panelTop);
  const float canvasWidth = std::max(1.0F, width - sidebarWidth - panelWidth);
  const float canvasHeight = std::max(1.0F, height - top);
  m_canvas->arrange(renderer, {sidebarWidth, top, canvasWidth, canvasHeight});
  layoutPages();
  layoutFloating(canvasWidth, canvasHeight);
}

void Viewer::pointer(const PointerEvent& event) {
  if (event.surface && event.surface != m_surface.wlSurface()) {
    return;
  }
  const auto x = static_cast<float>(event.sx);
  const auto y = static_cast<float>(event.sy);
  switch (event.type) {
  case PointerEvent::Type::Enter: m_input.pointerEnter(x, y, event.serial); break;
  case PointerEvent::Type::Leave: m_input.pointerLeave(); break;
  case PointerEvent::Type::Motion: m_input.pointerMotion(x, y, event.serial); break;
  case PointerEvent::Type::Button:
    if (!m_input.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, event.touch)
        && event.button == BTN_LEFT && event.pressed && y < headerHeight && !m_dialogShade->visible()
        && !m_discardShade->visible()) {
      m_surface.beginMove(event.serial);
    }
    break;
  case PointerEvent::Type::Axis:
    m_input.pointerAxis(x, y, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120,
                        event.axisLines, event.axisGestureSerial);
    break;
  }
}

void Viewer::key(const KeyboardEvent& event) {
  if (!event.pressed) {
    return;
  }
  if (m_dialogShade->visible()) {
    if (event.sym == XKB_KEY_Escape) {
      m_dialogShade->setVisible(false);
      m_input.setFocus(nullptr);
      setStatus("This document is locked.", false);
    } else if (event.sym == XKB_KEY_Tab || event.sym == XKB_KEY_ISO_Left_Tab) {
      m_input.cycleTabFocusInSubtree(m_dialog, event.modifiers & KeyMod::Shift);
    } else {
      m_input.keyEvent(event.sym, event.utf32, event.modifiers, true, event.preedit);
    }
    return;
  }
  if (m_discardShade->visible()) {
    if (event.sym == XKB_KEY_Escape) {
      m_discardShade->setVisible(false);
      m_afterDiscard = nullptr;
      m_input.setFocus(nullptr);
    } else if (event.sym == XKB_KEY_Tab || event.sym == XKB_KEY_ISO_Left_Tab) {
      m_input.cycleTabFocusInSubtree(m_discardDialog, event.modifiers & KeyMod::Shift);
    } else {
      m_input.keyEvent(event.sym, event.utf32, event.modifiers, true, event.preedit);
    }
    return;
  }
  if (m_menuFrame->visible()) {
    if (event.sym == XKB_KEY_Escape || event.sym == XKB_KEY_F10) {
      setMenu(false);
    } else if (event.sym == XKB_KEY_Up || event.sym == XKB_KEY_Down) {
      m_menu->moveHighlight(event.sym == XKB_KEY_Up ? -1 : 1);
    } else if (KeySymbol::isEnterOrSpace(event.sym) && !event.repeat) {
      m_menu->activateHighlighted();
    }
    return;
  }
  const auto sym = xkb_keysym_to_lower(event.sym);
  const auto modifiers = event.modifiers;
  const bool ctrl = (modifiers & KeyMod::Ctrl) != 0;
  const bool shift = (modifiers & KeyMod::Shift) != 0;
  const auto* focused = m_input.focusedArea();
  const bool typing = focused && (focused == m_findInput->inputArea() || focused == m_pageInput->inputArea());
  if (!event.repeat && !event.preedit) {
    if (ctrl && !(modifiers & KeyMod::Alt)) {
      switch (sym) {
      case XKB_KEY_o: shift ? openWith() : chooseFile(); return;
      case XKB_KEY_w:
      case XKB_KEY_q: m_surface.close(); return;
      case XKB_KEY_f: setFindBar(true); return;
      case XKB_KEY_r: reload(); return;
      case XKB_KEY_p: print(); return;
      case XKB_KEY_s:
        if (shift) {
          saveCopy(false);
          return;
        }
        break;
      case XKB_KEY_i: setNight(!m_preferences.night); return;
      case XKB_KEY_l:
      case XKB_KEY_g:
        if (!m_layout.pages.empty()) {
          m_input.setFocus(m_pageInput->inputArea());
          m_pageInput->selectAll();
        }
        return;
      case XKB_KEY_0:
      case XKB_KEY_KP_0: setZoom(ZoomMode::Free, actualSize); return;
      case XKB_KEY_Left: rotate(-1); return;
      case XKB_KEY_Right: rotate(1); return;
      case XKB_KEY_Home: goToPage(0, std::nullopt, true); return;
      case XKB_KEY_End: goToPage(static_cast<int>(m_layout.pages.size()) - 1, std::nullopt, true); return;
      default: break;
      }
      if (!typing && sym == XKB_KEY_c) {
        copySelection();
        return;
      }
      if (!typing && sym == XKB_KEY_a) {
        selectAll();
        return;
      }
    }
    if ((modifiers & KeyMod::Alt) && !ctrl) {
      if (event.sym == XKB_KEY_Left || event.sym == XKB_KEY_Right) {
        goBack(event.sym == XKB_KEY_Left ? -1 : 1);
        return;
      }
      if (KeySymbol::isEnter(event.sym)) {
        setPanel(m_panel == Panel::Properties ? Panel::None : Panel::Properties);
        return;
      }
    }
    switch (event.sym) {
    case XKB_KEY_F1: setPanel(m_panel == Panel::Shortcuts ? Panel::None : Panel::Shortcuts); return;
    case XKB_KEY_F3: stepMatch(shift ? -1 : 1); return;
    case XKB_KEY_F9: setSidebar(!m_preferences.sidebar); return;
    case XKB_KEY_F10: setMenu(true); return;
    case XKB_KEY_F11: toggleFullscreen(); return;
    default: break;
    }
    if (event.sym == XKB_KEY_Escape) {
      if (typing) {
        if (focused == m_findInput->inputArea()) {
          setFindBar(false);
        } else {
          m_input.setFocus(nullptr);
          updatePageIndicator();
        }
      } else if (m_selection) {
        setSelection(std::nullopt);
      } else if (m_findBar->visible()) {
        setFindBar(false);
      } else if (m_panel != Panel::None) {
        setPanel(Panel::None);
      } else if (m_surface.fullscreen()) {
        toggleFullscreen();
      }
      return;
    }
    if (typing && KeySymbol::isEnter(event.sym) && shift && focused == m_findInput->inputArea()) {
      stepMatch(-1);
      return;
    }
  }
  // Zoom shortcuts may arrive with Shift (Ctrl+Shift+= types a plus sign), and they repeat.
  if (ctrl && !(modifiers & KeyMod::Alt)) {
    if (sym == XKB_KEY_plus || sym == XKB_KEY_equal || sym == XKB_KEY_KP_Add) {
      zoomBy(1.2);
      return;
    }
    if (sym == XKB_KEY_minus || sym == XKB_KEY_KP_Subtract) {
      zoomBy(1.0 / 1.2);
      return;
    }
  }
  if (!typing && !event.preedit && viewKey(event)) {
    return;
  }
  if (!typing && (event.sym == XKB_KEY_Tab || event.sym == XKB_KEY_ISO_Left_Tab)) {
    m_input.cycleTabFocus(shift);
    return;
  }
  m_input.keyEvent(event.sym, event.utf32, event.modifiers, true, event.preedit);
}

bool Viewer::viewKey(const KeyboardEvent& event) {
  if (m_layout.pages.empty() || (event.modifiers & (KeyMod::Ctrl | KeyMod::Alt))) {
    return false;
  }
  const bool shift = (event.modifiers & KeyMod::Shift) != 0;
  const float screen = std::max(lineStep, m_viewHeight - lineStep);
  const bool wide = m_docWidth > m_viewWidth;
  switch (event.sym) {
  case XKB_KEY_Up:
  case XKB_KEY_k: scrollBy(0.0F, -lineStep); return true;
  case XKB_KEY_Down:
  case XKB_KEY_j: scrollBy(0.0F, lineStep); return true;
  case XKB_KEY_Left:
  case XKB_KEY_h:
    wide ? scrollBy(-lineStep, 0.0F) : stepPage(-1);
    return true;
  case XKB_KEY_Right:
  case XKB_KEY_l:
    wide ? scrollBy(lineStep, 0.0F) : stepPage(1);
    return true;
  case XKB_KEY_Page_Up: scrollBy(0.0F, -screen); return true;
  case XKB_KEY_Page_Down: scrollBy(0.0F, screen); return true;
  case XKB_KEY_space: scrollBy(0.0F, shift ? -screen : screen); return true;
  case XKB_KEY_BackSpace: scrollBy(0.0F, -screen); return true;
  case XKB_KEY_Home: goToPage(0, std::nullopt, true); return true;
  case XKB_KEY_End: goToPage(static_cast<int>(m_layout.pages.size()) - 1, std::nullopt, true); return true;
  case XKB_KEY_plus:
  case XKB_KEY_equal:
  case XKB_KEY_KP_Add: zoomBy(1.2); return true;
  case XKB_KEY_minus:
  case XKB_KEY_KP_Subtract: zoomBy(1.0 / 1.2); return true;
  default: break;
  }
  if (event.repeat) {
    return false;
  }
  switch (xkb_keysym_to_lower(event.sym)) {
  case XKB_KEY_n: stepPage(1); return true;
  case XKB_KEY_p: stepPage(-1); return true;
  case XKB_KEY_w: setZoom(ZoomMode::FitWidth, 1.0); return true;
  case XKB_KEY_f: setZoom(ZoomMode::FitPage, 1.0); return true;
  case XKB_KEY_d: setDual(!m_state.dual); return true;
  default: return false;
  }
}

void Viewer::toggleFullscreen() {
  setMenu(false);
  m_input.setFocus(nullptr);
  m_surface.toggleFullscreen();
}

void Viewer::showNotice(std::string text, bool error) {
  m_noticeText->setText(text);
  m_noticeText->setColor(colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurface));
  m_notice->setVisible(true);
  m_noticeExpiry.start(std::chrono::seconds(error ? 6 : 3), [this] {
    m_notice->setVisible(false);
    m_surface.requestLayout();
  });
  m_surface.requestLayout();
}

void Viewer::setStatus(std::string text, bool error) {
  m_loadingGlyph->setVisible(false);
  m_status->setText(std::move(text));
  m_status->setColor(colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurfaceVariant));
  m_status->setVisible(true);
  m_surface.requestLayout();
}

} // namespace veilleuse
