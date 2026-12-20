#pragma once

#include "core/timer_manager.h"
#include "history.h"
#include "pdf_document.h"
#include "pdf_organizer.h"
#include "render/animation/animation_manager.h"
#include "render/core/texture_handle.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/input_area.h"
#include "wayland/toplevel_surface.h"

#include <atomic>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

class Box;
class Button;
class ContextMenuControl;
class Flex;
class Glyph;
class Image;
class Input;
class Label;
class Node;
class Scrollbar;
class ScrollView;
class Segmented;
class TextInputService;
struct KeyboardEvent;
struct PointerEvent;
struct _XdpPortal;
struct _GFileMonitor;
struct _GCancellable;

namespace veilleuse {

class Clipboard;
class PdfWorker;
struct LoadedDocument;

// Lets the window stay open when the compositor asks to close it (xdg_toplevel.close).
class Window : public ToplevelSurface {
public:
  using ToplevelSurface::ToplevelSurface;
  void keepOpen() { setRunning(true); }
};

class Viewer {
public:
  Viewer(WaylandConnection& connection, RenderContext& renderer, TextInputService& textInput, Clipboard& clipboard,
         std::filesystem::path path);
  ~Viewer();
  Viewer(const Viewer&) = delete;
  Viewer& operator=(const Viewer&) = delete;

  bool running() const noexcept { return m_surface.isRunning(); }

private:
  static constexpr float headerHeight = 46.0F;

  enum class Panel : std::uint8_t { None, Properties, Shortcuts };
  enum class PropertiesTab : std::uint8_t { Document, Signatures };
  enum class MenuAction : std::uint8_t {
    Open, OpenWith, Folder, Reload, Print, SaveCopy, Unlock, Dual, Night, RotateLeft, RotateRight, Properties, Shortcuts
  };

  // Document space: logical pixels at the current zoom, before scrolling.
  struct PageGeometry {
    float x = 0.0F;
    float y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
  };
  struct TileKey {
    int page = 0;
    int column = 0;
    int row = 0;
    auto operator<=>(const TileKey&) const = default;
  };
  struct Tile {
    TextureHandle texture;
    Image* node = nullptr;
  };
  struct PageView {
    Box* paper = nullptr;
    Image* preview = nullptr;
  };
  struct ThumbView {
    Box* frame = nullptr;
    Image* image = nullptr;
    Label* label = nullptr;
  };
  struct ReadyTile {
    TileKey key;
    std::uint64_t renderKey = 0;
    RenderedPixels pixels;
  };
  struct ReadyThumb {
    int page = 0;
    std::uint64_t thumbKey = 0;
    RenderedPixels pixels;
  };
  struct PagePoint {
    int page = -1;
    double x = 0.0;
    double y = 0.0;
  };
  struct Selection {
    PagePoint start;
    PagePoint end;
  };
  struct MatchRef {
    int page = -1;
    std::size_t index = 0;
  };
  struct Callback {
    Viewer* viewer;
    std::weak_ptr<int> lifetime;
    std::uint64_t generation = 0;
  };

  // viewer.cpp
  void prepareFrame();
  void pointer(const PointerEvent& event);
  void key(const KeyboardEvent& event);
  bool viewKey(const KeyboardEvent& event);
  void toggleFullscreen();
  void showNotice(std::string text, bool error = false);
  void setStatus(std::string text, bool error);

  // viewer_chrome.cpp
  void buildScene();
  void buildHeader();
  void buildCanvas();
  void buildFloating();
  void buildFindBar();
  void buildSidebar();
  void buildPanels();
  void buildMenu();
  void buildDialog();
  void buildDiscardDialog();
  float layoutChrome(float width, float height);
  void layoutFloating(float width, float height);
  void layoutPanels(float width, float height, float top);
  void syncControls();
  void setMenu(bool open);
  void runMenuAction(MenuAction action);
  void setPanel(Panel panel);
  void updateProperties();
  void setSidebar(bool open);
  void buildOutline();

  // viewer_pages.cpp
  void rebuildGeometry();
  float fitScale(ZoomMode mode) const;
  void setZoom(ZoomMode mode, double scale, std::optional<std::pair<float, float>> focus = std::nullopt);
  void zoomBy(double factor, std::optional<std::pair<float, float>> focus = std::nullopt);
  void layoutPages();
  void layoutTiles(int first, int last);
  void scheduleRenders(int first, int last);
  void uploadReady();
  void evictTextures(int first, int last);
  void clearTextures();
  void bumpRenderKey();
  void layoutThumbnails(float width, float height);
  void scrollThumbnailsTo(int page);
  int thumbDropSlot(float localY) const;
  void scrollBy(float dx, float dy);
  void goToPage(int page, std::optional<double> top = std::nullopt, bool remember = false);
  void stepPage(int delta);
  void goBack(int direction);
  int pageAt(float docY) const;
  float pageOriginX(int page) const;
  float pageOriginY(int page) const;
  PagePoint pageHit(float x, float y, bool clampToPage) const;
  std::pair<float, float> toView(int page, double x, double y) const;
  void rotate(int delta);
  void setDual(bool dual);
  void setNight(bool night);
  void updatePageIndicator();
  int quarterTurns() const noexcept { return m_state.quarterTurns; }
  PageSize displaySize(int page) const;

  // viewer_text.cpp
  void setFindBar(bool open);
  void startSearch();
  void stepMatch(int direction);
  void revealMatch(const MatchRef& match);
  void updateMatchLabel();
  void layoutMarks(int first, int last);
  void canvasPress(const InputArea::PointerData& event);
  void canvasMotion(const InputArea::PointerData& event);
  void canvasRelease(const InputArea::PointerData& event);
  const std::vector<PageLink>& pageLinks(int page);
  const PageLink* linkAt(const PagePoint& point);
  void followLink(const LinkTarget& target);
  void setSelection(std::optional<Selection> selection);
  const std::vector<PageRect>& selectionRects(int page);
  void selectAll();
  void copySelection();

  // viewer_signatures.cpp
  void buildSignatureBar();
  void startSignatureCheck();
  void syncSignatureBar();
  void buildSignatureSections(Flex& content);
  void showSignatures();
  const SignatureDetails* signatureAt(const PagePoint& point) const;

  // viewer_files.cpp
  void openDocument(std::filesystem::path path, std::string password = {}, bool keepPosition = false);
  void finishLoad(std::unique_ptr<LoadedDocument> loaded);
  void closeDocument();
  void askPassword(bool retry);
  void watchFile();
  void reload();
  // Runs proceed now, or once the user has decided about an unsaved page order.
  void confirmDiscard(std::function<void()> proceed);
  void closeRequested();
  void print();
  void rememberState();
  void saveHistory();
  bool ensurePortal();
  void chooseFile();
  void openWith();
  // Both ask where to save. Unlock writes a copy without password or restrictions, with qpdf.
  void saveCopy(bool unlock);
  void writeCopy(const std::string& target, bool unlock);
  // After saves a "reorder" (the Save choice of the unsaved-order prompt), then carries on with the user's action.
  void chooseOrganizedOutput(std::string action, std::function<void()> after = {});
  void chooseInsert();
  void organize(std::string action, std::filesystem::path target, std::function<void()> after = {});
  PdfPlan pagePlan(std::string action) const;
  void openFolder();
  void openUri(const std::string& uri, bool trusted = false);
  std::string documentKey() const;

  WaylandConnection& m_connection;
  RenderContext& m_renderer;
  Clipboard& m_clipboard;
  AnimationManager m_animations;
  std::unique_ptr<Box> m_root;
  Window m_surface;
  InputDispatcher m_input;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  HistoryStore m_history{defaultHistoryFile()};
  Timer m_historyTimer;
  std::uint64_t m_historySequence = 0;

  // Document
  std::filesystem::path m_path;
  std::string m_password;
  std::optional<PdfDocument> m_document;
  std::unique_ptr<PdfWorker> m_renderWorker;
  std::unique_ptr<PdfWorker> m_searchWorker;
  DocumentLayout m_layout;
  std::uint64_t m_generation = 0;
  bool m_loading = false;
  bool m_reloadKeepsPosition = false;
  _GCancellable* m_loadCancel = nullptr;
  _GFileMonitor* m_monitor = nullptr;
  Timer m_reloadTimer;

  // View state
  DocumentState m_state;
  Preferences m_preferences;
  float m_scale = 1.0F; // logical pixels per point
  std::vector<PageGeometry> m_geometry;
  float m_docWidth = 0.0F;
  float m_docHeight = 0.0F;
  float m_viewWidth = 1.0F;
  float m_viewHeight = 1.0F;
  float m_scrollX = 0.0F;
  float m_scrollY = 0.0F;
  bool m_geometryDirty = true;
  std::optional<DocumentState> m_pendingRestore;
  std::optional<std::pair<PagePoint, std::pair<float, float>>> m_zoomAnchor;
  int m_currentPage = 0;
  std::vector<DocumentState> m_back;
  std::vector<DocumentState> m_forward;

  // Textures
  float m_bufferScale = 1.0F;
  std::uint64_t m_renderKey = 1;
  std::uint64_t m_thumbKey = 1;
  std::map<TileKey, Tile> m_tiles;
  std::map<int, TextureHandle> m_thumbs;
  std::vector<ReadyTile> m_readyTiles;
  std::vector<ReadyThumb> m_readyThumbs;
  std::set<TileKey> m_requestedTiles;
  std::set<int> m_requestedThumbs;
  std::vector<PageView> m_pageViews;
  std::vector<ThumbView> m_thumbViews;
  std::vector<Box*> m_marks;
  std::size_t m_marksUsed = 0;

  // Text
  std::map<int, std::vector<PageLink>> m_links;
  std::optional<Selection> m_selection;
  std::map<int, std::vector<PageRect>> m_selectionRects;
  bool m_selecting = false;
  bool m_panning = false;
  std::optional<PagePoint> m_pressPoint;
  float m_pressX = 0.0F;
  float m_pressY = 0.0F;
  std::string m_query;
  bool m_matchCase = false;
  std::vector<std::vector<TextMatch>> m_matches;
  std::size_t m_searchedPages = 0;
  std::shared_ptr<std::atomic<std::uint64_t>> m_searchGeneration = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::optional<MatchRef> m_match;
  bool m_revealFirstMatch = false;
  Timer m_searchTimer;

  // Thumbnails sidebar
  std::vector<float> m_thumbY;
  float m_thumbHeight = 0.0F;
  float m_thumbScroll = 0.0F;
  int m_thumbFollowPage = -1;
  std::vector<int> m_pageOrder;
  std::set<int> m_selectedPages;
  int m_selectionAnchor = -1;
  int m_dragPage = -1;
  float m_dragY = 0.0F;
  bool m_draggingPages = false;
  float m_dragCurrentY = 0.0F;
  bool m_collapseOnRelease = false;
  Box* m_dropMarker = nullptr;
  std::filesystem::path m_insertSource;
  Flex* m_organizerActions = nullptr;

  // Chrome
  Box* m_header = nullptr;
  Flex* m_headerLeft = nullptr;
  Flex* m_headerRight = nullptr;
  Label* m_title = nullptr;
  Button* m_sidebarButton = nullptr;
  Button* m_findButton = nullptr;
  Button* m_infoButton = nullptr;
  Button* m_menuButton = nullptr;
  Node* m_canvas = nullptr;
  Node* m_pageLayer = nullptr;
  Node* m_tileLayer = nullptr;
  Node* m_markLayer = nullptr;
  InputArea* m_canvasArea = nullptr;
  Scrollbar* m_vScroll = nullptr;
  Scrollbar* m_hScroll = nullptr;
  Glyph* m_loadingGlyph = nullptr;
  Label* m_status = nullptr;
  Flex* m_pageControls = nullptr;
  Input* m_pageInput = nullptr;
  Label* m_pageTotal = nullptr;
  Button* m_previousPage = nullptr;
  Button* m_nextPage = nullptr;
  Flex* m_zoomControls = nullptr;
  Label* m_zoomLabel = nullptr;
  Button* m_fitWidthButton = nullptr;
  Button* m_fitPageButton = nullptr;
  Flex* m_notice = nullptr;
  Label* m_noticeText = nullptr;
  Timer m_noticeExpiry;

  Box* m_findBar = nullptr;
  Flex* m_findRow = nullptr;
  Input* m_findInput = nullptr;
  Label* m_findCount = nullptr;
  Button* m_caseButton = nullptr;

  Box* m_sidebar = nullptr;
  Segmented* m_sidebarTabs = nullptr;
  Node* m_thumbLayer = nullptr;
  InputArea* m_thumbArea = nullptr;
  Scrollbar* m_thumbScrollbar = nullptr;
  ScrollView* m_outline = nullptr;

  Panel m_panel = Panel::None;
  ScrollView* m_properties = nullptr;
  ScrollView* m_shortcuts = nullptr;

  InputArea* m_menuDismiss = nullptr;
  Box* m_menuFrame = nullptr;
  ContextMenuControl* m_menu = nullptr;

  Box* m_dialogShade = nullptr;
  Flex* m_dialog = nullptr;
  Label* m_dialogMessage = nullptr;
  Input* m_passwordInput = nullptr;

  Box* m_discardShade = nullptr;
  Flex* m_discardDialog = nullptr;
  Label* m_discardMessage = nullptr;
  Button* m_discardSave = nullptr;
  std::function<void()> m_afterDiscard;
  bool m_closeApproved = false;

  std::vector<SignatureDetails> m_signatures;
  bool m_checkingSignatures = false;
  bool m_signatureBarDismissed = false;
  PropertiesTab m_propertiesTab = PropertiesTab::Document;
  Box* m_signatureBar = nullptr;
  Flex* m_signatureRow = nullptr;
  Glyph* m_signatureGlyph = nullptr;
  Label* m_signatureText = nullptr;
  Button* m_signatureButton = nullptr;

  _XdpPortal* m_portal = nullptr;
  _GCancellable* m_portalCancel = nullptr;
};

} // namespace veilleuse
