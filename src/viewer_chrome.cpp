#include "viewer.h"

#include "core/input/key_modifiers.h"
#include "manual_layout.h"

#include "cursor-shape-v1-client-protocol.h"
#include "core/deferred_call.h"
#include "panel_widgets.h"
#include "ui/builders.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/image.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/scrollbar.h"
#include "ui/controls/segmented.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <gio/gio.h>
#include <linux/input-event-codes.h>

namespace veilleuse {
using namespace widgets;

namespace {
constexpr float menuWidth = 268.0F;
constexpr float pageInputWidth = 58.0F;
constexpr float dialogWidth = 400.0F;
constexpr float fullscreenHeaderOpacity = 0.85F;
constexpr float dialogScrimOpacity = 0.56F;

std::unique_ptr<ScrollView> sidePanel(ScrollView** out) {
  auto panel = std::make_unique<ScrollView>();
  *out = panel.get();
  panel->setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
  panel->setRadius(0);
  panel->setViewportPaddingH(Style::spaceMd);
  panel->setViewportPaddingV(Style::spaceMd);
  panel->content()->setAlign(FlexAlign::Stretch);
  panel->content()->setGap(Style::spaceMd);
  panel->setVisible(false);
  return panel;
}

std::string paperName(double widthMm, double heightMm) {
  struct Paper {
    const char* name;
    double width;
    double height;
  };
  static constexpr Paper papers[] = {{"A3", 297, 420}, {"A4", 210, 297}, {"A5", 148, 210},  {"B5", 176, 250},
                                     {"Letter", 215.9, 279.4}, {"Legal", 215.9, 355.6}, {"Tabloid", 279.4, 431.8}};
  const double shortSide = std::min(widthMm, heightMm);
  const double longSide = std::max(widthMm, heightMm);
  const char* orientation = widthMm > heightMm ? "Landscape" : "Portrait";
  for (const auto& paper : papers) {
    if (std::abs(shortSide - paper.width) < 2.0 && std::abs(longSide - paper.height) < 2.0) {
      return std::format("{}, {} ({:.0f} × {:.0f} mm)", paper.name, orientation, widthMm, heightMm);
    }
  }
  return std::format("{:.0f} × {:.0f} mm", widthMm, heightMm);
}

// Compares page labels the way people type them: "IV" finds "iv".
bool sameText(const std::string& a, const std::string& b) {
  const std::unique_ptr<char, decltype(&g_free)> left(g_utf8_casefold(a.c_str(), -1), g_free);
  const std::unique_ptr<char, decltype(&g_free)> right(g_utf8_casefold(b.c_str(), -1), g_free);
  return std::string_view(left.get()) == right.get();
}

void place(Renderer& renderer, Node& node, float x, float y, float width, float height) {
  node.arrange(renderer, {x, y, width, height});
}
} // namespace

void Viewer::buildScene() {
  m_root = std::make_unique<ManualBox>();
  m_root->setFill(colorSpecFromRole(ColorRole::Surface));
  m_root->setAnimationManager(&m_animations);
  buildCanvas();
  buildSidebar();
  buildPanels();
  buildFindBar();
  buildSignatureBar();
  buildHeader();
  buildMenu();
  buildDialog();
  buildDiscardDialog();
  syncControls();
}

void Viewer::buildHeader() {
  auto header = ui::box({.out = &m_header, .fill = colorSpecFromRole(ColorRole::SurfaceContainer)});
  header->addChild(ui::row(
      {.out = &m_headerLeft, .align = FlexAlign::Center, .gap = Style::spaceXs},
      iconButton("layout-sidebar", "Sidebar (F9)", [this] { setSidebar(!m_preferences.sidebar); }, &m_sidebarButton),
      iconButton("folder-open", "Open (Ctrl+O)", [this] { chooseFile(); })));
  header->addChild(ui::row(
      {.out = &m_headerRight, .align = FlexAlign::Center, .gap = Style::spaceXs},
      iconButton("search", "Find (Ctrl+F)", [this] { setFindBar(!m_findBar->visible()); }, &m_findButton),
      iconButton("info-circle", "Properties (Alt+Enter)",
                 [this] { setPanel(m_panel == Panel::Properties ? Panel::None : Panel::Properties); }, &m_infoButton),
      iconButton("dots-vertical", "Main menu (F10)", [this] { setMenu(!m_menuFrame->visible()); }, &m_menuButton)));
  header->addChild(ui::label({.out = &m_title, .text = "", .fontSize = Style::fontSizeBody,
                             .fontWeight = FontWeight::SemiBold, .color = colorSpecFromRole(ColorRole::OnSurface),
                             .maxLines = 1, .textAlign = TextAlign::Center, .ellipsize = TextEllipsize::Middle}));
  m_root->addChild(std::move(header));
}

void Viewer::buildCanvas() {
  auto canvas = std::make_unique<Node>();
  m_canvas = canvas.get();
  canvas->setClipChildren(true);
  for (auto** layer : {&m_pageLayer, &m_tileLayer, &m_markLayer}) {
    auto node = std::make_unique<Node>();
    *layer = node.get();
    node->setHitTestVisible(false);
    canvas->addChild(std::move(node));
  }
  canvas->addChild(ui::inputArea({
      .out = &m_canvasArea, .acceptedButtons = InputArea::buttonMask(BTN_LEFT) | InputArea::buttonMask(BTN_MIDDLE),
      .enabled = false,
      .onMotion = [this](const InputArea::PointerData& event) { canvasMotion(event); },
      .onPress = [this](const InputArea::PointerData& event) {
        if (event.pressed) {
          canvasPress(event);
        } else {
          canvasRelease(event);
        }
      },
      .onAxisHandler = [this](const InputArea::PointerData& event) {
        const float delta = event.scrollDelta(Style::scrollWheelStep);
        if (m_connection.keyboardModifiers() & KeyMod::Ctrl) {
          if (event.axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            zoomBy(std::exp(-static_cast<double>(delta) * 0.004), std::pair{event.localX, event.localY});
          }
        } else if (event.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL
                   || (m_connection.keyboardModifiers() & KeyMod::Shift)) {
          scrollBy(delta, 0.0F);
        } else {
          scrollBy(0.0F, delta);
        }
        return true;
      },
  }));
  auto vertical = std::make_unique<Scrollbar>();
  m_vScroll = vertical.get();
  vertical->setOnScrollChanged([this](float offset) {
    m_scrollY = offset;
    m_surface.requestLayout();
  });
  canvas->addChild(std::move(vertical));
  auto horizontal = std::make_unique<Scrollbar>();
  m_hScroll = horizontal.get();
  horizontal->setOrientation(ScrollOrientation::Horizontal);
  horizontal->setOnScrollChanged([this](float offset) {
    m_scrollX = offset;
    m_surface.requestLayout();
  });
  canvas->addChild(std::move(horizontal));
  canvas->addChild(ui::glyph({.out = &m_loadingGlyph, .glyph = "hourglass-empty", .glyphSize = 48.0F,
                             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .visible = false}));
  canvas->addChild(ui::label({.out = &m_status, .text = "Open a PDF document (Ctrl+O).",
                             .fontSize = Style::fontSizeBody, .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                             .maxLines = 4, .textAlign = TextAlign::Center}));
  m_root->addChild(std::move(canvas));
  buildFloating();
}

void Viewer::buildFloating() {
  const auto floating = colorSpecFromRole(ColorRole::SurfaceContainerHigh);
  m_canvas->addChild(ui::row(
      {.out = &m_pageControls, .align = FlexAlign::Center, .gap = Style::spaceXs, .padding = Style::spaceXs,
       .fill = floating, .styleRadius = Style::radiusLg, .visible = false},
      iconButton("chevron-up", "Previous page", [this] { stepPage(-1); }, &m_previousPage),
      ui::input({.out = &m_pageInput, .fontSize = Style::fontSizeCaption, .controlHeight = Style::controlHeightSm,
                 .textAlign = TextAlign::Center, .width = pageInputWidth,
                 .onSubmit = [this](const std::string& text) {
                   int page = 0;
                   const auto* end = text.data() + text.size();
                   const auto [stop, error] = std::from_chars(text.data(), end, page);
                   if (error == std::errc{} && stop == end && page >= 1) {
                     goToPage(std::min(page, static_cast<int>(m_layout.pages.size())) - 1, std::nullopt, true);
                   } else if (const auto label = std::ranges::find_if(m_layout.labels, [&text](const std::string& l) {
                                return !l.empty() && sameText(l, text);
                              });
                              label != m_layout.labels.end()) {
                     // Front matter is often numbered i, ii, iii; its labels work too.
                     goToPage(static_cast<int>(label - m_layout.labels.begin()), std::nullopt, true);
                   } else if (!text.empty()) {
                     showNotice(std::format("There is no page “{}”.", text), true);
                   }
                   m_input.setFocus(nullptr);
                   updatePageIndicator();
                 }}),
      ui::label({.out = &m_pageTotal, .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}),
      iconButton("chevron-down", "Next page", [this] { stepPage(1); }, &m_nextPage)));
  m_canvas->addChild(ui::row(
      {.out = &m_zoomControls, .align = FlexAlign::Center, .gap = Style::spaceXs, .padding = Style::spaceXs,
       .fill = floating, .styleRadius = Style::radiusLg, .visible = false},
      iconButton("zoom-out", "Zoom out (Ctrl+−)", [this] { zoomBy(1.0 / 1.2); }),
      ui::label({.out = &m_zoomLabel, .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .minWidth = 44.0F,
                 .textAlign = TextAlign::Center}),
      iconButton("zoom-in", "Zoom in (Ctrl++)", [this] { zoomBy(1.2); }),
      iconButton("arrow-autofit-width", "Fit width (W)", [this] { setZoom(ZoomMode::FitWidth, 1.0); },
                 &m_fitWidthButton),
      iconButton("arrow-autofit-height", "Fit page (F)", [this] { setZoom(ZoomMode::FitPage, 1.0); },
                 &m_fitPageButton)));
  m_canvas->addChild(ui::row(
      {.out = &m_notice, .align = FlexAlign::Center, .padding = Style::spaceMd, .fill = floating,
       .styleRadius = Style::radiusLg, .visible = false},
      ui::label({.out = &m_noticeText, .fontSize = Style::fontSizeBody, .maxLines = 3,
                 .textAlign = TextAlign::Center})));
}

void Viewer::buildFindBar() {
  auto bar = ui::box({.out = &m_findBar, .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow), .visible = false});
  bar->addChild(ui::row(
      {.out = &m_findRow, .align = FlexAlign::Center, .gap = Style::spaceXs},
      ui::input({.out = &m_findInput, .placeholder = "Find in document", .controlHeight = Style::controlHeightSm,
                 .clearButtonEnabled = true, .flexGrow = 1.0F,
                 .onChange = [this](const std::string& text) {
                   m_query = text;
                   m_searchTimer.start(std::chrono::milliseconds(250), [this] { startSearch(); });
                 },
                 .onSubmit = [this](const std::string&) {
                   if (m_searchTimer.active()) {
                     m_searchTimer.stop();
                     startSearch();
                   } else {
                     stepMatch(1);
                   }
                 }}),
      ui::label({.out = &m_findCount, .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .minWidth = 72.0F,
                 .textAlign = TextAlign::Center}),
      iconButton("chevron-up", "Previous match (Shift+Enter)", [this] { stepMatch(-1); }),
      iconButton("chevron-down", "Next match (Enter)", [this] { stepMatch(1); }),
      iconButton("letter-case", "Match case", [this] {
        m_matchCase = !m_matchCase;
        m_caseButton->setSelected(m_matchCase);
        startSearch();
      }, &m_caseButton),
      iconButton("x", "Close (Esc)", [this] { setFindBar(false); })));
  m_root->addChild(std::move(bar));
}

void Viewer::buildSidebar() {
  auto sidebar = std::make_unique<ManualBox>();
  m_sidebar = sidebar.get();
  sidebar->setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
  sidebar->setVisible(false);
  sidebar->setClipChildren(true);
  sidebar->addChild(ui::segmented({.out = &m_sidebarTabs,
                                   .options = std::vector<ui::SegmentedOption>{
                                       {.label = "Thumbnails", .glyph = "photo"},
                                       {.label = "Outline", .glyph = "list-tree"}},
                                   .selectedIndex = m_preferences.outline ? 1U : 0U, .compact = true,
                                   .equalSegmentWidths = true,
                                   .onChange = [this](std::size_t index) {
                                     m_preferences.outline = index == 1;
                                     m_historyTimer.start(std::chrono::seconds(1), [this] { saveHistory(); });
                                     m_surface.requestLayout();
                                   }}));
  sidebar->addChild(ui::row({.out = &m_organizerActions, .align = FlexAlign::Center,
                             .justify = FlexJustify::Center, .wrap = true, .gap = Style::spaceXs},
       iconButton("file-plus", "Insert PDF pages", [this] { chooseInsert(); }),
       iconButton("rotate-clockwise-2", "Rotate selected pages", [this] { chooseOrganizedOutput("rotate"); }),
       iconButton("trash", "Delete selected pages", [this] { chooseOrganizedOutput("delete"); }),
       iconButton("file-export", "Extract selected pages", [this] { chooseOrganizedOutput("extract"); }),
       iconButton("cut", "Split at selected pages", [this] { chooseOrganizedOutput("split"); }),
       iconButton("device-floppy", "Save page order", [this] { chooseOrganizedOutput("reorder"); })));
  auto thumbs = std::make_unique<Node>();
  m_thumbLayer = thumbs.get();
  thumbs->setClipChildren(true);
  thumbs->addChild(ui::inputArea({
      .out = &m_thumbArea, .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
      .cursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
      .onMotion = [this](const InputArea::PointerData& event) {
        if (m_dragPage < 0) {
          return;
        }
        m_dragCurrentY = event.localY;
        if (std::abs(event.localY - m_dragY) > Style::dragStartThreshold) {
          m_draggingPages = true;
          m_collapseOnRelease = false;
        }
        if (m_draggingPages) {
          m_surface.requestLayout();
        }
      },
      .onPress = [this](const InputArea::PointerData& event) {
        if (m_thumbY.empty()) {
          return;
        }
        if (!event.pressed) {
          if (m_draggingPages && m_dragPage >= 0) {
            const int slot = thumbDropSlot(event.localY);
            std::vector<int> moving;
            for (int page : m_pageOrder) if (m_selectedPages.contains(page)) moving.push_back(page);
            const int removedBefore = static_cast<int>(std::ranges::count_if(
                m_pageOrder.begin(), m_pageOrder.begin() + slot,
                [this](int page) { return m_selectedPages.contains(page); }));
            const auto previous = m_pageOrder;
            std::erase_if(m_pageOrder, [this](int page) { return m_selectedPages.contains(page); });
            const int before = std::clamp(slot - removedBefore, 0, static_cast<int>(m_pageOrder.size()));
            m_pageOrder.insert(m_pageOrder.begin() + before, moving.begin(), moving.end());
            if (m_pageOrder != previous) {
              showNotice("Pages moved. Save the new order with the Save page order button.");
            }
          } else if (m_collapseOnRelease && m_dragPage >= 0) {
            // A plain click on a page of a larger selection keeps the selection for a drag; without
            // a drag it selects just that page, as in a file manager.
            m_selectedPages = {m_dragPage};
          }
          m_dragPage = -1;
          m_draggingPages = false;
          m_collapseOnRelease = false;
          m_surface.requestLayout();
          return;
        }
        const float y = event.localY + m_thumbScroll;
        const auto it = std::ranges::upper_bound(m_thumbY, y);
        const int index = static_cast<int>(it - m_thumbY.begin()) - 1;
        if (index >= 0 && index < static_cast<int>(m_pageOrder.size())) {
          const int page = m_pageOrder[static_cast<std::size_t>(index)];
          const auto modifiers = m_connection.keyboardModifiers();
          m_collapseOnRelease = false;
          if (modifiers & KeyMod::Shift && m_selectionAnchor >= 0) {
            const auto anchor = std::ranges::find(m_pageOrder, m_selectionAnchor) - m_pageOrder.begin();
            for (int i = std::min(index, static_cast<int>(anchor)); i <= std::max(index, static_cast<int>(anchor)); ++i)
              m_selectedPages.insert(m_pageOrder[static_cast<std::size_t>(i)]);
          } else if (modifiers & KeyMod::Ctrl) {
            if (!m_selectedPages.erase(page)) m_selectedPages.insert(page);
          } else if (!m_selectedPages.contains(page)) {
            m_selectedPages = {page};
          } else {
            m_collapseOnRelease = m_selectedPages.size() > 1;
          }
          m_selectionAnchor = page;
          m_dragPage = page;
          m_dragY = event.localY;
          m_dragCurrentY = event.localY;
          m_thumbFollowPage = page;
          goToPage(page, std::nullopt, true);
          m_surface.requestLayout();
        }
      },
      .onAxisHandler = [this](const InputArea::PointerData& event) {
        if (event.axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
          m_thumbScroll += event.scrollDelta(Style::scrollWheelStep);
          m_surface.requestLayout();
        }
        return true;
      },
  }));
  thumbs->addChild(ui::box({.out = &m_dropMarker, .fill = colorSpecFromRole(ColorRole::Primary),
                            .styleRadius = 1.5F, .visible = false}));
  m_dropMarker->setHitTestVisible(false);
  auto bar = std::make_unique<Scrollbar>();
  m_thumbScrollbar = bar.get();
  bar->setOnScrollChanged([this](float offset) {
    m_thumbScroll = offset;
    m_surface.requestLayout();
  });
  thumbs->addChild(std::move(bar));
  sidebar->addChild(std::move(thumbs));
  auto outline = sidePanel(&m_outline);
  outline->setViewportPaddingH(Style::spaceSm);
  outline->setViewportPaddingV(Style::spaceXs);
  outline->content()->setGap(0.0F);
  sidebar->addChild(std::move(outline));
  m_root->addChild(std::move(sidebar));
}

void Viewer::buildOutline() {
  auto& content = *m_outline->content();
  while (!content.children().empty()) {
    content.removeChild(content.children().back().get());
  }
  if (m_layout.outline.empty()) {
    content.addChild(caption(m_layout.pages.empty() ? "No document is open." : "This document has no outline."));
    return;
  }
  for (const auto& item : m_layout.outline) {
    const auto target = item.target;
    const float indent = Style::spaceSm + static_cast<float>(std::min(item.depth, 6)) * Style::spaceMd;
    content.addChild(ui::button({
        .text = item.title.empty() ? std::string("Untitled") : item.title, .fontSize = Style::fontSizeCaption,
        .controlHeight = Style::controlHeightSm, .contentAlign = ButtonContentAlign::Start,
        .variant = ButtonVariant::Ghost, .tooltip = item.title, .paddingLeft = indent,
        .onClick = [this, target] { followLink(target); },
    }));
  }
}

void Viewer::buildPanels() {
  m_root->addChild(sidePanel(&m_properties));
  m_root->addChild(sidePanel(&m_shortcuts));
  auto& shortcuts = *m_shortcuts->content();
  shortcuts.addChild(heading("Keyboard Shortcuts"));
  const auto group = [&shortcuts](std::string title,
                                  std::initializer_list<std::pair<const char*, const char*>> rows) {
    auto box = card();
    box->addChild(heading(std::move(title)));
    for (const auto& [label, keys] : rows) {
      addFact(*box, label, keys);
    }
    shortcuts.addChild(std::move(box));
  };
  group("Navigation", {{"Scroll", "↑ / ↓, J / K, wheel, middle-drag"},
                       {"Scroll by a screen", "Page Up / Page Down, Space / Shift+Space, Backspace"},
                       {"Previous / next page", "P / N, ← / → (H / L)"},
                       {"First / last page", "Home / End"},
                       {"Go to page", "Ctrl+L or Ctrl+G"},
                       {"Back / forward after a link", "Alt+← / Alt+→"}});
  group("View", {{"Zoom in / out", "Ctrl++ / Ctrl+−, Ctrl+wheel"},
                 {"Actual size", "Ctrl+0"},
                 {"Fit width / fit page", "W / F"},
                 {"Dual pages", "D"},
                 {"Rotate left / right", "Ctrl+← / Ctrl+→"},
                 {"Night mode", "Ctrl+I"},
                 {"Sidebar", "F9"},
                 {"Fullscreen", "F11"}});
  group("Document", {{"Open / open with", "Ctrl+O / Ctrl+Shift+O"},
                     {"Print", "Ctrl+P"},
                     {"Find / next / previous", "Ctrl+F / F3 or Enter / Shift+F3 or Shift+Enter"},
                     {"Copy / select all", "Ctrl+C / Ctrl+A"},
                     {"Reload", "Ctrl+R"},
                     {"Save a copy", "Ctrl+Shift+S"},
                     {"Properties", "Alt+Enter"},
                     {"Main menu / shortcuts", "F10 / F1"},
                     {"Close a panel or leave fullscreen", "Esc"},
                     {"Close window", "Ctrl+W or Ctrl+Q"}});
  group("Thumbnails", {{"Select a page / add or remove one", "Click / Ctrl+click"},
                       {"Select a range", "Shift+click"},
                       {"Move selected pages", "Drag"}});
}

void Viewer::buildMenu() {
  auto dismiss = ui::inputArea({.out = &m_menuDismiss, .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
                                .visible = false, .onPress = [this](const InputArea::PointerData& event) {
                                  if (event.pressed) {
                                    setMenu(false);
                                  }
                                }});
  dismiss->setZIndex(10);
  m_root->addChild(std::move(dismiss));
  auto frame = ui::box({.out = &m_menuFrame, .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
                        .styleRadius = Style::radiusLg, .visible = false});
  frame->setZIndex(11);
  auto menu = std::make_unique<ContextMenuControl>();
  m_menu = menu.get();
  menu->setCompact(true);
  menu->setMenuWidth(menuWidth);
  menu->setOnActivate([this](const ContextMenuControlEntry& entry) {
    setMenu(false);
    runMenuAction(static_cast<MenuAction>(entry.id));
  });
  frame->addChild(std::move(menu));
  m_root->addChild(std::move(frame));
}

void Viewer::buildDialog() {
  auto shade = ui::box({.out = &m_dialogShade, .fill = colorSpecFromRole(ColorRole::Scrim, dialogScrimOpacity),
                        .visible = false});
  shade->setZIndex(20);
  shade->addChild(std::make_unique<InputArea>());
  shade->addChild(ui::column(
      {.out = &m_dialog, .align = FlexAlign::Stretch, .gap = Style::spaceMd, .padding = Style::spaceLg,
       .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh), .styleRadius = Style::radiusLg},
      ui::label({.text = "Password Required", .fontSize = Style::fontSizeBody, .fontWeight = FontWeight::SemiBold}),
      ui::label({.out = &m_dialogMessage, .fontSize = Style::fontSizeBody,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .maxLines = 0}),
      ui::input({.out = &m_passwordInput, .placeholder = "Password", .controlHeight = Style::controlHeightSm,
                 .passwordMode = true,
                 .onSubmit = [this](const std::string& password) {
                   m_dialogShade->setVisible(false);
                   openDocument(m_path, password);
                 }}),
      ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
              ui::button({.text = "Cancel", .controlHeight = Style::controlHeightSm, .variant = ButtonVariant::Ghost,
                          .onClick = [this] {
                            m_dialogShade->setVisible(false);
                            m_input.setFocus(nullptr);
                            setStatus("This document is locked.", false);
                          }}),
              ui::button({.text = "Unlock", .controlHeight = Style::controlHeightSm,
                          .variant = ButtonVariant::Primary, .onClick = [this] {
                            m_dialogShade->setVisible(false);
                            openDocument(m_path, m_passwordInput->value());
                          }}))));
  m_root->addChild(std::move(shade));
}

void Viewer::buildDiscardDialog() {
  const auto cancel = [this] {
    m_discardShade->setVisible(false);
    m_afterDiscard = nullptr;
    m_input.setFocus(nullptr);
  };
  auto shade = ui::box({.out = &m_discardShade, .fill = colorSpecFromRole(ColorRole::Scrim, dialogScrimOpacity),
                        .visible = false});
  shade->setZIndex(21);
  shade->addChild(std::make_unique<InputArea>());
  shade->addChild(ui::column(
      {.out = &m_discardDialog, .align = FlexAlign::Stretch, .gap = Style::spaceMd, .padding = Style::spaceLg,
       .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh), .styleRadius = Style::radiusLg},
      ui::label({.text = "Unsaved Page Order", .fontSize = Style::fontSizeBody, .fontWeight = FontWeight::SemiBold}),
      ui::label({.out = &m_discardMessage, .fontSize = Style::fontSizeBody,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .maxLines = 0}),
      ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
              ui::button({.text = "Cancel", .controlHeight = Style::controlHeightSm, .variant = ButtonVariant::Ghost,
                          .onClick = cancel}),
              ui::button({.text = "Discard", .controlHeight = Style::controlHeightSm,
                          .variant = ButtonVariant::Destructive, .onClick = [this] {
                            m_discardShade->setVisible(false);
                            m_input.setFocus(nullptr);
                            if (auto proceed = std::exchange(m_afterDiscard, nullptr)) proceed();
                          }}),
              ui::button({.out = &m_discardSave, .text = "Save…", .controlHeight = Style::controlHeightSm,
                          .variant = ButtonVariant::Primary, .onClick = [this] {
                            if (m_portalCancel) return; // another chooser is open
                            m_discardShade->setVisible(false);
                            m_input.setFocus(nullptr);
                            chooseOrganizedOutput("reorder", std::exchange(m_afterDiscard, nullptr));
                          }}))));
  m_root->addChild(std::move(shade));
}

float Viewer::layoutChrome(float width, float height) {
  auto& renderer = m_surface.renderTarget().renderer();
  const bool overlay = m_surface.fullscreen();
  m_header->setFill(colorSpecFromRole(ColorRole::SurfaceContainer, overlay ? fullscreenHeaderOpacity : 1.0F));
  place(renderer, *m_header, 0, 0, width, headerHeight);
  const float pad = Style::spaceSm;
  const float left = m_headerLeft->measure(renderer, {}).width;
  const float right = m_headerRight->measure(renderer, {}).width;
  place(renderer, *m_headerLeft, pad, 0, left, headerHeight);
  place(renderer, *m_headerRight, width - pad - right, 0, right, headerHeight);
  const float reserve = pad * 2 + std::max(left, right);
  m_title->setMaxWidth(std::max(1.0F, width - 2 * reserve));
  m_title->measure(renderer);
  place(renderer, *m_title, reserve, (headerHeight - m_title->height()) / 2, m_title->maxWidth(), m_title->height());

  float top = headerHeight;
  if (m_findBar->visible()) {
    const float barHeight = Style::controlHeightSm + 2 * Style::spaceXs;
    place(renderer, *m_findBar, 0, top, width, barHeight);
    const float rowWidth = std::min(width - 2 * pad, 640.0F);
    place(renderer, *m_findRow, (width - rowWidth) / 2, Style::spaceXs, rowWidth, Style::controlHeightSm);
    top += barHeight;
  }
  if (m_signatureBar->visible()) {
    const float barHeight = Style::controlHeightSm + 2 * Style::spaceXs;
    place(renderer, *m_signatureBar, 0, top, width, barHeight);
    const float rowWidth = std::min(width - 2 * pad, 720.0F);
    place(renderer, *m_signatureRow, (width - rowWidth) / 2, Style::spaceXs, rowWidth, Style::controlHeightSm);
    top += barHeight;
  }
  if (m_menuFrame->visible()) {
    float buttonX = 0.0F;
    float buttonY = 0.0F;
    Node::absolutePosition(m_menuButton, buttonX, buttonY);
    const float menuX = std::max(0.0F, buttonX + m_menuButton->width() - menuWidth);
    const float menuHeight = m_menu->preferredHeight();
    place(renderer, *m_menuDismiss, 0, 0, width, height);
    place(renderer, *m_menuFrame, menuX, buttonY + m_menuButton->height(), menuWidth, menuHeight);
    place(renderer, *m_menu, 0, 0, menuWidth, menuHeight);
  }
  if (m_dialogShade->visible()) {
    const float dialog = std::min(width - 2 * Style::spaceMd, dialogWidth);
    place(renderer, *m_dialogShade, 0, 0, width, height);
    place(renderer, *m_dialogShade->children().front(), 0, 0, width, height);
    m_dialogMessage->setMaxWidth(std::max(1.0F, dialog - 2 * Style::spaceLg));
    const float dialogHeight = m_dialog->measure(renderer, {.minWidth = dialog, .maxWidth = dialog}).height;
    place(renderer, *m_dialog, (width - dialog) / 2, (height - dialogHeight) / 2, dialog, dialogHeight);
  }
  if (m_discardShade->visible()) {
    const float dialog = std::min(width - 2 * Style::spaceMd, dialogWidth);
    place(renderer, *m_discardShade, 0, 0, width, height);
    place(renderer, *m_discardShade->children().front(), 0, 0, width, height);
    m_discardMessage->setMaxWidth(std::max(1.0F, dialog - 2 * Style::spaceLg));
    const float dialogHeight = m_discardDialog->measure(renderer, {.minWidth = dialog, .maxWidth = dialog}).height;
    place(renderer, *m_discardDialog, (width - dialog) / 2, (height - dialogHeight) / 2, dialog, dialogHeight);
  }
  return overlay && !m_findBar->visible() && !m_signatureBar->visible() ? 0.0F : top;
}

void Viewer::layoutPanels(float width, float height, float top) {
  auto& renderer = m_surface.renderTarget().renderer();
  const float panelWidth = std::clamp(width * 0.3F, 240.0F, 300.0F);
  for (const auto& [panel, kind] : {std::pair{m_properties, Panel::Properties}, {m_shortcuts, Panel::Shortcuts}}) {
    panel->setVisible(m_panel == kind);
    if (m_panel == kind) {
      place(renderer, *panel, width - panelWidth, top, panelWidth, height - top);
    }
  }
}

void Viewer::layoutFloating(float width, float height) {
  auto& renderer = m_surface.renderTarget().renderer();
  const float inset = Style::spaceMd;
  const float scrollbarGap = Style::scrollbarHoverWidth;
  float leftWidth = 0.0F;
  float leftHeight = 0.0F;
  for (auto* group : {m_pageControls, m_zoomControls, m_notice}) {
    if (!group->visible()) {
      continue;
    }
    LayoutConstraints constraints;
    constraints.maxWidth = std::max(1.0F, width - inset * 2);
    const auto size = group->measure(renderer, constraints);
    if (group == m_notice) {
      place(renderer, *group, (width - size.width) / 2, inset, size.width, size.height);
    } else if (group == m_pageControls) {
      leftWidth = size.width + inset * 2;
      leftHeight = size.height + Style::spaceXs;
      place(renderer, *group, inset, height - size.height - inset - scrollbarGap, size.width, size.height);
    } else {
      const float groupX = width - size.width - inset - scrollbarGap;
      const float lift = groupX < leftWidth ? leftHeight : 0.0F;
      place(renderer, *group, groupX, height - size.height - inset - lift - scrollbarGap, size.width, size.height);
    }
  }
}

void Viewer::setMenu(bool open) {
  if (open) {
    const bool loaded = !m_layout.pages.empty();
    m_menu->setEntries({
        {.id = static_cast<int>(MenuAction::Open), .label = "Open…", .glyph = "folder-open", .shortcut = "Ctrl+O"},
        {.id = static_cast<int>(MenuAction::OpenWith), .label = "Open With…", .enabled = !m_path.empty(),
         .glyph = "external-link", .shortcut = "Ctrl+Shift+O"},
        {.id = static_cast<int>(MenuAction::Folder), .label = "Open Containing Folder", .enabled = !m_path.empty(),
         .glyph = "folder"},
        {.id = static_cast<int>(MenuAction::Reload), .label = "Reload", .enabled = !m_path.empty(),
         .glyph = "refresh", .shortcut = "Ctrl+R"},
        {.id = static_cast<int>(MenuAction::Print), .label = "Print…", .enabled = loaded, .glyph = "printer",
         .shortcut = "Ctrl+P"},
        {.id = static_cast<int>(MenuAction::SaveCopy), .label = "Save a Copy…", .enabled = !m_path.empty(),
         .glyph = "device-floppy", .shortcut = "Ctrl+Shift+S"},
        {.id = static_cast<int>(MenuAction::Unlock), .label = "Save Unlocked Copy…", .enabled = loaded,
         .glyph = "lock-open"},
        {.label = "", .separator = true},
         {.id = static_cast<int>(MenuAction::Dual), .label = "Dual Pages", .enabled = loaded,
          .glyph = m_state.dual ? "columns-2" : "columns-1", .shortcut = "D"},
         {.id = static_cast<int>(MenuAction::Night), .label = "Night Mode",
          .glyph = m_preferences.night ? "moon" : "moon-off", .shortcut = "Ctrl+I"},
        {.id = static_cast<int>(MenuAction::RotateLeft), .label = "Rotate Left", .enabled = loaded,
         .glyph = "rotate-2", .shortcut = "Ctrl+←"},
        {.id = static_cast<int>(MenuAction::RotateRight), .label = "Rotate Right", .enabled = loaded,
         .glyph = "rotate-clockwise-2", .shortcut = "Ctrl+→"},
        {.label = "", .separator = true},
        {.id = static_cast<int>(MenuAction::Properties), .label = "Properties", .enabled = loaded,
         .glyph = "info-circle", .shortcut = "Alt+Enter"},
        {.id = static_cast<int>(MenuAction::Shortcuts), .label = "Keyboard Shortcuts", .glyph = "keyboard",
         .shortcut = "F1"},
    });
    m_input.setFocus(nullptr);
    m_menu->setHighlightedIndex(0);
  }
  m_menuDismiss->setVisible(open);
  m_menuFrame->setVisible(open);
  m_surface.requestLayout();
}

void Viewer::runMenuAction(MenuAction action) {
  switch (action) {
  case MenuAction::Open: chooseFile(); break;
  case MenuAction::OpenWith: openWith(); break;
  case MenuAction::Folder: openFolder(); break;
  case MenuAction::Reload: reload(); break;
  case MenuAction::Print: print(); break;
  case MenuAction::SaveCopy: saveCopy(false); break;
  case MenuAction::Unlock: saveCopy(true); break;
  case MenuAction::Dual: setDual(!m_state.dual); break;
  case MenuAction::Night: setNight(!m_preferences.night); break;
  case MenuAction::RotateLeft: rotate(-1); break;
  case MenuAction::RotateRight: rotate(1); break;
  case MenuAction::Properties: setPanel(Panel::Properties); break;
  case MenuAction::Shortcuts: setPanel(Panel::Shortcuts); break;
  }
}

void Viewer::setPanel(Panel panel) {
  if (panel == Panel::Properties && m_layout.pages.empty()) {
    return;
  }
  m_panel = panel;
  if (panel == Panel::Properties) {
    updateProperties();
  }
  m_input.setFocus(nullptr);
  m_geometryDirty = true;
  syncControls();
  m_surface.requestLayout();
}

void Viewer::setSidebar(bool open) {
  m_preferences.sidebar = open;
  m_thumbFollowPage = -1;
  m_geometryDirty = true;
  m_historyTimer.start(std::chrono::seconds(1), [this] { saveHistory(); });
  syncControls();
  m_surface.requestLayout();
}

void Viewer::updateProperties() {
  auto& content = *m_properties->content();
  while (!content.children().empty()) {
    content.removeChild(content.children().back().get());
  }
  content.addChild(heading("Properties"));
  if (m_path.empty()) {
    content.addChild(caption("No document is open."));
    return;
  }
  if (m_layout.signatureCount > 0) {
    content.addChild(ui::segmented({
        .options = std::vector<ui::SegmentedOption>{{.label = "Document", .glyph = "file-text"},
                                                    {.label = "Signatures", .glyph = "signature"}},
        .selectedIndex = m_propertiesTab == PropertiesTab::Signatures ? 1U : 0U, .compact = true,
        .equalSegmentWidths = true,
        .onChange = [this](std::size_t index) {
          m_propertiesTab = index == 1 ? PropertiesTab::Signatures : PropertiesTab::Document;
          // Rebuild after the segmented control finishes handling its own click.
          DeferredCall::callLater([this, lifetime = std::weak_ptr<int>(m_lifetime)] {
            if (!lifetime.expired()) {
              updateProperties();
              m_surface.requestLayout();
            }
          });
        }}));
    if (m_propertiesTab == PropertiesTab::Signatures) {
      buildSignatureSections(content);
      m_properties->setScrollOffset(0.0F);
      return;
    }
  }
  auto file = card();
  const std::unique_ptr<char, decltype(&g_free)> name(g_filename_display_basename(m_path.c_str()), g_free);
  const std::unique_ptr<char, decltype(&g_free)> folder(g_filename_display_name(m_path.parent_path().c_str()), g_free);
  addFact(*file, "File", name.get());
  file->addChild(ui::row({.align = FlexAlign::Center, .gap = Style::spaceXs},
                         ui::column({.align = FlexAlign::Stretch, .gap = 2.0F, .flexGrow = 1.0F}, caption("Folder"),
                                    ui::label({.text = folder.get(), .fontSize = Style::fontSizeBody,
                                               .color = colorSpecFromRole(ColorRole::OnSurface), .maxLines = 3})),
                         iconButton("folder-open", "Open containing folder", [this] { openFolder(); })));
  std::error_code error;
  if (const auto bytes = std::filesystem::file_size(m_path, error); !error) {
    const std::unique_ptr<char, decltype(&g_free)> size(g_format_size(bytes), g_free);
    addFact(*file, "Size", size.get());
  }
  content.addChild(std::move(file));

  const auto& info = m_layout.info;
  auto document = card();
  addFact(*document, "Title", info.title);
  addFact(*document, "Author", info.author);
  addFact(*document, "Subject", info.subject);
  addFact(*document, "Keywords", info.keywords);
  addFact(*document, "Pages", std::to_string(m_layout.pages.size()));
  if (!m_layout.pages.empty()) {
    const auto& page = m_layout.pages.front();
    addFact(*document, "Paper Size", paperName(page.width * 25.4 / 72.0, page.height * 25.4 / 72.0));
  }
  content.addChild(std::move(document));
  auto origin = card();
  addFact(*origin, "Created", dateText(info.created));
  addFact(*origin, "Modified", dateText(info.modified));
  addFact(*origin, "Creator", info.creator);
  addFact(*origin, "Producer", info.producer);
  addFact(*origin, "Format", info.version);
  addFact(*origin, "Optimized for Web", info.linearized ? "Yes" : "No");
  addFact(*origin, "Security", m_password.empty() ? "None" : "Password protected");
  content.addChild(std::move(origin));
  m_properties->setScrollOffset(0.0F);
}

void Viewer::syncControls() {
  const bool loaded = !m_layout.pages.empty();
  m_sidebarButton->setSelected(m_preferences.sidebar);
  m_findButton->setEnabled(loaded);
  m_findButton->setSelected(m_findBar->visible());
  m_infoButton->setEnabled(loaded);
  m_infoButton->setSelected(m_panel == Panel::Properties);
  m_pageControls->setVisible(loaded);
  m_zoomControls->setVisible(loaded);
  m_canvasArea->setEnabled(loaded);
  m_fitWidthButton->setSelected(m_state.zoom == ZoomMode::FitWidth);
  m_fitPageButton->setSelected(m_state.zoom == ZoomMode::FitPage);
  m_caseButton->setSelected(m_matchCase);
  m_sidebar->setVisible(m_preferences.sidebar);
  m_pageTotal->setText(std::format("of {}", m_layout.pages.size()));
  updatePageIndicator();
}

} // namespace veilleuse
