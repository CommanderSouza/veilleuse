#include "viewer.h"

#include "pdf_worker.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/glyph.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/scroll_view.h"

#include <algorithm>
#include <format>
#include <gio/gio.h>
#include <libportal/portal.h>
#include <cstdlib>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace veilleuse {

PdfPlan Viewer::pagePlan(std::string action) const {
  PdfPlan plan;
  plan.sources.push_back({m_path, m_password});
  if (action == "insert") plan.sources.push_back({m_insertSource, {}});
  const int insertionAfter = m_selectedPages.empty() ? -1 : *std::ranges::find_if(
      m_pageOrder.rbegin(), m_pageOrder.rend(), [this](int page) { return m_selectedPages.contains(page); });
  for (int page : m_pageOrder) {
    const bool chosen = m_selectedPages.contains(page);
    if (action == "extract" && !chosen) continue;
    if (action == "delete" && chosen) continue;
    plan.pages.push_back({0, page + 1, action == "rotate" && chosen ? 90 : 0});
    // Page 0 of the inserted PDF stands for all of its pages; organize() counts them on its
    // worker thread, because opening a large PDF here would block the window.
    if (action == "insert" && chosen && page == insertionAfter) {
      plan.pages.push_back({1, 0});
    }
  }
  if (action == "insert" && m_selectedPages.empty()) {
    plan.pages.push_back({1, 0});
  }
  return plan;
}

void Viewer::chooseOrganizedOutput(std::string action, std::function<void()> after) {
  if (m_path.empty() || m_portalCancel || !ensurePortal()) return;
  if ((action == "extract" || action == "delete" || action == "rotate" || action == "split")
      && m_selectedPages.empty()) {
    showNotice("Select pages in the thumbnails first (Ctrl+click or Shift+click).", true);
    return;
  }
  if (action == "delete" && m_selectedPages.size() == m_pageOrder.size()) {
    showNotice("A PDF must keep at least one page.", true);
    return;
  }
  if (m_layout.signatureCount > 0) {
    showNotice("Warning: saving edited pages invalidates digital signatures.", true);
  }
  const auto name = std::format("{} ({}).pdf", m_path.stem().string(), action);
  struct Request {
    Viewer* viewer;
    std::weak_ptr<int> lifetime;
    std::string action;
    std::function<void()> after;
  };
  m_portalCancel = g_cancellable_new();
  xdp_portal_save_file(m_portal, nullptr, "Save Organized PDF", name.c_str(), m_path.parent_path().c_str(),
      nullptr, nullptr, nullptr, nullptr, XDP_SAVE_FILE_FLAG_NONE, m_portalCancel,
      +[](GObject* portal, GAsyncResult* result, gpointer data) {
        const std::unique_ptr<Request> request(static_cast<Request*>(data));
        GError* error = nullptr;
        const std::unique_ptr<GVariant, decltype(&g_variant_unref)> response(
            xdp_portal_save_file_finish(XDP_PORTAL(portal), result, &error), g_variant_unref);
        if (request->lifetime.expired()) { g_clear_error(&error); return; }
        auto& viewer = *request->viewer;
        g_clear_object(&viewer.m_portalCancel);
        if (response) {
          const char** uris = nullptr;
          if (g_variant_lookup(response.get(), "uris", "^a&s", &uris) && uris && uris[0]) {
            const std::unique_ptr<char, decltype(&g_free)> path(g_filename_from_uri(uris[0], nullptr, nullptr), g_free);
            if (path) viewer.organize(request->action, path.get(), std::move(request->after));
            else viewer.showNotice("Choose a local output file.", true);
          }
          g_free(static_cast<gpointer>(uris));
        } else if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
          viewer.showNotice(error->message, true);
        }
        g_clear_error(&error);
      }, new Request{this, m_lifetime, std::move(action), std::move(after)});
}

void Viewer::chooseInsert() {
  if (m_path.empty() || m_portalCancel || !ensurePortal()) return;
  m_portalCancel = g_cancellable_new();
  xdp_portal_open_file(m_portal, nullptr, "Insert PDF", nullptr, nullptr, nullptr, XDP_OPEN_FILE_FLAG_NONE,
      m_portalCancel, +[](GObject* portal, GAsyncResult* result, gpointer data) {
        const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
        GError* error = nullptr;
        const std::unique_ptr<GVariant, decltype(&g_variant_unref)> response(
            xdp_portal_open_file_finish(XDP_PORTAL(portal), result, &error), g_variant_unref);
        if (!callback->lifetime.expired()) {
          auto& viewer = *callback->viewer;
          g_clear_object(&viewer.m_portalCancel);
          const char** uris = nullptr;
          if (response && g_variant_lookup(response.get(), "uris", "^a&s", &uris) && uris && uris[0]) {
            const std::unique_ptr<char, decltype(&g_free)> path(g_filename_from_uri(uris[0], nullptr, nullptr), g_free);
            if (path) {
              viewer.m_insertSource = path.get();
              viewer.chooseOrganizedOutput("insert");
            }
          } else if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            viewer.showNotice(error->message, true);
          }
          g_free(static_cast<gpointer>(uris));
        }
        g_clear_error(&error);
      }, new Callback{this, m_lifetime});
}

void Viewer::organize(std::string action, fs::path target, std::function<void()> after) {
  PdfPlan plan;
  try {
    plan = pagePlan(action);
  } catch (const std::exception& error) {
    showNotice(error.what(), true);
    return;
  }
  struct Job {
    PdfPlan plan;
    fs::path target;
    std::string action;
    std::vector<int> boundaries;
    std::function<void()> after;
    bool signedInput = false;
    std::string error;
  };
  std::vector<int> boundaries;
  if (action == "split") {
    for (int page : m_pageOrder) if (m_selectedPages.contains(page)) boundaries.push_back(page);
  }
  if (action == "split") {
    int parts = 1;
    for (int boundary : boundaries) if (boundary != m_pageOrder.back()) ++parts;
    for (int part = 1; part <= parts; ++part) {
      const auto path = target.parent_path() / std::format("{}-part-{}.pdf", target.stem().string(), part);
      if (fs::exists(path) || path == m_path) {
        showNotice("A split output already exists; choose another name.", true);
        return;
      }
    }
  }
  auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    if (callback->lifetime.expired()) return;
    auto& viewer = *callback->viewer;
    const auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
    if (!job.error.empty()) viewer.showNotice(job.error, true);
    else {
      viewer.showNotice(job.signedInput ? "Saved. Warning: digital signatures are invalidated."
                                        : "Saved organized PDF.");
      if (job.after) job.after();
      else viewer.openDocument(job.target);
    }
  }, new Callback{this, m_lifetime});
  g_task_set_task_data(task, new Job{std::move(plan), std::move(target), std::move(action), std::move(boundaries),
                                     std::move(after)},
                       +[](gpointer data) { delete static_cast<Job*>(data); });
  g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
    auto& job = *static_cast<Job*>(data);
    try {
      if (const auto all = std::ranges::find(job.plan.pages, PdfPage{1, 0}); all != job.plan.pages.end()) {
        std::vector<PdfPage> inserted;
        for (int n = 1, total = pdfPageCount(job.plan.sources[1]); n <= total; ++n) inserted.push_back({1, n});
        const auto at = job.plan.pages.erase(all);
        job.plan.pages.insert(at, inserted.begin(), inserted.end());
      }
      if (job.action == "split") {
        // The last selected page closes a part; the remaining pages form the last part.
        auto original = job.plan.pages;
        int start = 0;
        int part = 1;
        for (int end : job.boundaries) {
          const auto it = std::ranges::find_if(original.begin() + start, original.end(),
              [end](const PdfPage& page) { return page.number == end + 1; });
          if (it == original.end() || it + 1 == original.end()) continue;
          const int stop = static_cast<int>(it - original.begin()) + 1;
          job.plan.pages.assign(original.begin() + start, original.begin() + stop);
          auto path = job.target.parent_path() / std::format("{}-part-{}.pdf", job.target.stem().string(), part++);
          job.signedInput |= writePdf(job.plan, path);
          start = stop;
        }
        job.plan.pages.assign(original.begin() + start, original.end());
        auto path = job.target.parent_path() / std::format("{}-part-{}.pdf", job.target.stem().string(), part);
        job.signedInput |= writePdf(job.plan, path);
        job.target = path;
      } else job.signedInput = writePdf(job.plan, job.target);
    } catch (const std::exception& error) { job.error = error.what(); }
    g_task_return_boolean(task, true);
  });
  g_object_unref(task);
}

struct LoadedDocument {
  fs::path path;
  std::string password;
  std::optional<PdfDocument> document;
  DocumentLayout layout;
  std::optional<OpenFailure> failure;
};

namespace {
constexpr auto reloadDelay = std::chrono::milliseconds(600);
constexpr float restoreMargin = Style::spaceLg;

void loadDocument(GTask* task, gpointer, gpointer data, GCancellable*) {
  auto& loaded = *static_cast<LoadedDocument*>(data);
  auto document = PdfDocument::open(loaded.path, loaded.password);
  if (!document) {
    loaded.failure = std::move(document.error());
  } else {
    loaded.layout = document->describe();
    if (loaded.layout.pages.empty()) {
      loaded.failure = OpenFailure{.message = "The document has no pages."};
    } else {
      loaded.document = std::move(*document);
    }
  }
  g_task_return_boolean(task, true);
}

std::string displayName(const fs::path& path) {
  const std::unique_ptr<char, decltype(&g_free)> name(g_filename_display_basename(path.c_str()), g_free);
  return name.get();
}

PdfWorker::Opener opener(fs::path path, std::string password) {
  return [path = std::move(path), password = std::move(password)]() -> std::optional<PdfDocument> {
    auto document = PdfDocument::open(path, password);
    return document ? std::optional(std::move(*document)) : std::nullopt;
  };
}

// Joins a worker away from the UI thread; its pending results are ignored by generation.
void retire(std::unique_ptr<PdfWorker> worker) {
  if (worker) {
    std::thread([worker = std::move(worker)]() mutable { worker.reset(); }).detach();
  }
}
} // namespace

std::string Viewer::documentKey() const {
  return m_path.string();
}

void Viewer::openDocument(fs::path path, std::string password, bool keepPosition) {
  std::error_code error;
  path = fs::absolute(path, error);
  if (error || path.filename().empty()) {
    showNotice("Choose a local PDF document.", true);
    return;
  }
  if (m_loadCancel) {
    g_cancellable_cancel(m_loadCancel);
    g_clear_object(&m_loadCancel);
  }
  if (!keepPosition) {
    rememberState();
  }
  m_loading = true;
  const auto generation = ++m_generation;
  if (m_layout.pages.empty()) {
    m_status->setVisible(false);
    m_loadingGlyph->setVisible(true);
    m_title->setText(displayName(path));
  }
  m_loadCancel = g_cancellable_new();
  auto* task = g_task_new(nullptr, m_loadCancel, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    if (callback->lifetime.expired() || g_cancellable_is_cancelled(g_task_get_cancellable(G_TASK(result)))) {
      return;
    }
    auto& viewer = *callback->viewer;
    if (callback->generation != viewer.m_generation) {
      return;
    }
    g_clear_object(&viewer.m_loadCancel);
    auto* loaded = static_cast<LoadedDocument*>(g_task_get_task_data(G_TASK(result)));
    viewer.finishLoad(std::make_unique<LoadedDocument>(std::move(*loaded)));
  }, new Callback{this, m_lifetime, generation});
  g_task_set_task_data(task, new LoadedDocument{.path = path, .password = std::move(password)},
                       +[](gpointer data) { delete static_cast<LoadedDocument*>(data); });
  g_task_run_in_thread(task, loadDocument);
  g_object_unref(task);
  m_reloadKeepsPosition = keepPosition;
  m_surface.requestLayout();
}

void Viewer::finishLoad(std::unique_ptr<LoadedDocument> loaded) {
  const bool keepPosition = m_reloadKeepsPosition && !m_layout.pages.empty();
  m_loading = false;
  if (loaded->failure) {
    const auto& failure = *loaded->failure;
    if (failure.kind == OpenError::NeedsPassword || failure.kind == OpenError::WrongPassword) {
      if (!keepPosition) {
        closeDocument();
        m_path = loaded->path;
      }
      askPassword(failure.kind == OpenError::WrongPassword);
    } else if (keepPosition) {
      showNotice(std::format("Could not reload: {}", failure.message), true);
    } else {
      closeDocument();
      m_path = loaded->path;
      m_title->setText(displayName(m_path));
      setStatus(std::format("Could not open this document.\n{}", failure.message), true);
      g_printerr("veilleuse: %s: %s\n", m_path.c_str(), failure.message.c_str());
    }
    syncControls();
    m_surface.requestLayout();
    return;
  }

  if (keepPosition) {
    rememberState();
  }
  const auto state = m_state;
  const auto query = m_query;
  closeDocument();
  m_path = std::move(loaded->path);
  m_password = std::move(loaded->password);
  m_document = std::move(loaded->document);
  m_layout = std::move(loaded->layout);
  m_pageOrder.clear();
  for (int page = 0; page < static_cast<int>(m_layout.pages.size()); ++page) m_pageOrder.push_back(page);
  m_renderWorker = std::make_unique<PdfWorker>(opener(m_path, m_password));
  if (keepPosition) {
    m_state = state;
  } else {
    m_state = m_history.find(documentKey()).value_or(DocumentState{});
    m_back.clear();
    m_forward.clear();
    m_signatureBarDismissed = false;
    m_propertiesTab = PropertiesTab::Document;
  }
  m_state.page = std::clamp(m_state.page, 0, static_cast<int>(m_layout.pages.size()) - 1);
  m_pendingRestore = m_state;
  m_currentPage = m_state.page;
  m_geometryDirty = true;

  const auto name = displayName(m_path);
  m_title->setText(name);
  m_surface.setTitle(name + " — Veilleuse");
  m_loadingGlyph->setVisible(false);
  m_status->setVisible(false);
  buildOutline();
  m_outline->setScrollOffset(0.0F);
  startSignatureCheck();
  if (m_panel == Panel::Properties) {
    updateProperties();
  }
  if (m_findBar->visible() && !query.empty()) {
    m_query = query;
    startSearch();
  }
  watchFile();
  syncControls();
  m_surface.requestLayout();
}

void Viewer::closeDocument() {
  clearTextures();
  retire(std::move(m_renderWorker));
  retire(std::move(m_searchWorker));
  ++*m_searchGeneration;
  if (m_monitor) {
    g_file_monitor_cancel(m_monitor);
    g_clear_object(&m_monitor);
  }
  m_reloadTimer.stop();
  m_document.reset();
  m_layout = {};
  m_geometry.clear();
  m_docWidth = m_docHeight = 0.0F;
  m_scrollX = m_scrollY = 0.0F;
  m_matches.clear();
  m_match.reset();
  m_links.clear();
  m_selection.reset();
  m_selectionRects.clear();
  m_pressPoint.reset();
  m_thumbY.clear();
  m_pageOrder.clear();
  m_selectedPages.clear();
  m_selectionAnchor = -1;
  m_dragPage = -1;
  m_thumbScroll = 0.0F;
  m_thumbFollowPage = -1;
  m_currentPage = 0;
  m_password.clear();
  m_signatures.clear();
  m_checkingSignatures = false;
  syncSignatureBar();
}

void Viewer::askPassword(bool retry) {
  m_loadingGlyph->setVisible(false);
  m_title->setText(displayName(m_path));
  m_dialogMessage->setText(retry ? std::string("The password is incorrect. Try again.")
                                 : std::format("“{}” is protected. Enter its password to open it.",
                                               displayName(m_path)));
  m_passwordInput->setValue("");
  m_dialogShade->setVisible(true);
  setMenu(false);
  m_input.setFocus(m_passwordInput->inputArea());
  m_surface.requestLayout();
}

void Viewer::watchFile() {
  auto* file = g_file_new_for_path(m_path.c_str());
  m_monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr);
  g_object_unref(file);
  if (!m_monitor) {
    return;
  }
  g_signal_connect(m_monitor, "changed", G_CALLBACK(+[](GFileMonitor*, GFile*, GFile*, GFileMonitorEvent event,
                                                         gpointer data) {
    auto& viewer = *static_cast<Viewer*>(data);
    switch (event) {
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_RENAMED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
      viewer.m_reloadTimer.start(reloadDelay, [&viewer] {
        std::error_code error;
        if (fs::is_regular_file(viewer.m_path, error)) {
          viewer.reload();
        }
      });
      break;
    default: break;
    }
  }), this);
}

void Viewer::reload() {
  if (!m_path.empty() && !m_loading) {
    confirmDiscard([this] { openDocument(m_path, m_password, true); });
  }
}

void Viewer::confirmDiscard(std::function<void()> proceed) {
  if (!pageOrderChanged(m_pageOrder)) {
    proceed();
    return;
  }
  if (m_discardShade->visible()) {
    return;
  }
  m_afterDiscard = std::move(proceed);
  m_discardMessage->setText(std::format("The new page order of “{}” has not been saved. Save it as a new PDF, "
                                        "or discard it and lose the changes.", displayName(m_path)));
  m_discardShade->setVisible(true);
  setMenu(false);
  m_input.setFocus(m_discardSave->inputArea());
  m_surface.requestLayout();
}

void Viewer::closeRequested() {
  if (m_closeApproved || !pageOrderChanged(m_pageOrder)) {
    return;
  }
  m_surface.keepOpen();
  confirmDiscard([this] {
    m_closeApproved = true;
    m_surface.close();
  });
}

void Viewer::rememberState() {
  if (m_layout.pages.empty() || m_geometry.empty() || m_path.empty()) {
    return;
  }
  const int page = std::clamp(m_currentPage, 0, static_cast<int>(m_geometry.size()) - 1);
  const auto& g = m_geometry[static_cast<std::size_t>(page)];
  m_state.page = page;
  m_state.offset = g.height > 0.0F
      ? std::clamp(static_cast<double>((m_scrollY - g.y + restoreMargin) / g.height), 0.0, 1.0) : 0.0;
  if (m_state.zoom == ZoomMode::Free) {
    m_state.scale = m_scale;
  }
  m_history.remember(documentKey(), m_state);
}

void Viewer::saveHistory() {
  m_historyTimer.stop();
  rememberState();
  m_history.setPreferences(m_preferences);
  struct Save {
    fs::path file;
    std::string content;
    std::uint64_t sequence;
  };
  auto* task = g_task_new(nullptr, nullptr, nullptr, nullptr);
  g_task_set_task_data(task, new Save{m_history.file(), m_history.serialize(), ++m_historySequence},
                       +[](gpointer data) { delete static_cast<Save*>(data); });
  g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
    const auto& save = *static_cast<Save*>(data);
    writeHistoryFile(save.file, save.content, save.sequence);
    g_task_return_boolean(task, true);
  });
  g_object_unref(task);
}

bool Viewer::ensurePortal() {
  if (!m_portal) {
    GError* error = nullptr;
    m_portal = xdp_portal_initable_new(&error);
    if (!m_portal) {
      showNotice(error ? error->message : "The desktop portal is unavailable.", true);
      g_clear_error(&error);
    }
  }
  return m_portal != nullptr;
}

void Viewer::chooseFile() {
  if (m_portalCancel || !ensurePortal()) {
    return;
  }
  m_portalCancel = g_cancellable_new();
  GVariantBuilder filters;
  GVariantBuilder rules;
  g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
  g_variant_builder_init(&rules, G_VARIANT_TYPE("a(us)"));
  g_variant_builder_add(&rules, "(us)", 1, "application/pdf");
  g_variant_builder_add(&filters, "(s@a(us))", "PDF documents", g_variant_builder_end(&rules));
  auto* filterList = g_variant_ref_sink(g_variant_builder_end(&filters));
  xdp_portal_open_file(m_portal, nullptr, "Open Document", filterList, nullptr, nullptr, XDP_OPEN_FILE_FLAG_NONE,
                       m_portalCancel, +[](GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    GError* error = nullptr;
    const std::unique_ptr<GVariant, decltype(&g_variant_unref)> selection(
        xdp_portal_open_file_finish(XDP_PORTAL(source), result, &error), g_variant_unref);
    if (callback->lifetime.expired()) {
      g_clear_error(&error);
      return;
    }
    auto& viewer = *callback->viewer;
    g_clear_object(&viewer.m_portalCancel);
    if (!selection) {
      if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        viewer.showNotice(error->message, true);
      }
      g_clear_error(&error);
      return;
    }
    const char** uris = nullptr;
    if (g_variant_lookup(selection.get(), "uris", "^a&s", &uris) && uris && uris[0]) {
      const std::unique_ptr<char, decltype(&g_free)> path(g_filename_from_uri(uris[0], nullptr, nullptr), g_free);
      if (path) {
        viewer.confirmDiscard([&viewer, file = fs::path(path.get())] { viewer.openDocument(file); });
      } else {
        viewer.showNotice("Choose a file on this computer.", true);
      }
    }
    g_free(static_cast<gpointer>(uris));
  }, new Callback{this, m_lifetime});
  g_variant_unref(filterList);
}

void Viewer::openWith() {
  if (m_portalCancel || m_path.empty() || !ensurePortal()) {
    return;
  }
  m_portalCancel = g_cancellable_new();
  auto* file = g_file_new_for_path(m_path.c_str());
  const std::unique_ptr<char, decltype(&g_free)> uri(g_file_get_uri(file), g_free);
  g_object_unref(file);
  xdp_portal_open_uri(m_portal, nullptr, uri.get(), XDP_OPEN_URI_FLAG_ASK, m_portalCancel,
                      +[](GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    GError* error = nullptr;
    xdp_portal_open_uri_finish(XDP_PORTAL(source), result, &error);
    if (!callback->lifetime.expired()) {
      auto& viewer = *callback->viewer;
      g_clear_object(&viewer.m_portalCancel);
      if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        viewer.showNotice(error->message, true);
      }
    }
    g_clear_error(&error);
  }, new Callback{this, m_lifetime});
}

namespace {
// One print request, handed from the print dialog to the PDF writer and on to the print service.
struct PrintJob {
  Viewer* viewer;
  std::weak_ptr<int> lifetime;
  std::uint32_t token = 0;
  std::string title;
  PdfPlan plan;
  bool copy = false;
  fs::path folder;
  fs::path file;
  std::string error;
  PrintJob(const PrintJob&) = delete;
  PrintJob& operator=(const PrintJob&) = delete;
  PrintJob(Viewer* owner, std::weak_ptr<int> life) : viewer(owner), lifetime(std::move(life)) {}
  ~PrintJob() {
    if (!folder.empty()) {
      std::error_code ignored;
      fs::remove_all(folder, ignored);
    }
  }
};
} // namespace

// Prints what the window shows: the file itself, or a temporary copy in the current page order
// (and without a password, which the print service could not enter).
void Viewer::print() {
  if (m_layout.pages.empty() || m_portalCancel || !ensurePortal()) {
    return;
  }
  m_portalCancel = g_cancellable_new();
  auto* job = new PrintJob(this, m_lifetime);
  job->title = displayName(m_path);
  job->file = m_path;
  job->copy = pageOrderChanged(m_pageOrder) || !m_password.empty();
  if (job->copy) {
    job->plan = pagePlan("reorder");
  }
  xdp_portal_prepare_print(m_portal, nullptr, std::format("Print {}", job->title).c_str(), nullptr, nullptr,
      XDP_PRINT_FLAG_NONE, m_portalCancel, +[](GObject* portal, GAsyncResult* result, gpointer data) {
    std::unique_ptr<PrintJob> job(static_cast<PrintJob*>(data));
    GError* error = nullptr;
    const std::unique_ptr<GVariant, decltype(&g_variant_unref)> settings(
        xdp_portal_prepare_print_finish(XDP_PORTAL(portal), result, &error), g_variant_unref);
    if (job->lifetime.expired()) {
      g_clear_error(&error);
      return;
    }
    auto& viewer = *job->viewer;
    if (!settings || !g_variant_lookup(settings.get(), "token", "u", &job->token)) {
      g_clear_object(&viewer.m_portalCancel);
      if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        viewer.showNotice(error->message, true);
      }
      g_clear_error(&error);
      return;
    }
    const auto submit = +[](GObject*, GAsyncResult*, gpointer data) {
      std::unique_ptr<PrintJob> job(static_cast<PrintJob*>(data));
      if (job->lifetime.expired()) return;
      auto& viewer = *job->viewer;
      if (!job->error.empty()) {
        g_clear_object(&viewer.m_portalCancel);
        viewer.showNotice(std::format("Could not prepare the pages: {}", job->error), true);
        return;
      }
      auto* raw = job.release();
      xdp_portal_print_file(raw->viewer->m_portal, nullptr, raw->title.c_str(), raw->token, raw->file.c_str(),
          XDP_PRINT_FLAG_NONE, raw->viewer->m_portalCancel, +[](GObject* portal, GAsyncResult* result, gpointer data) {
        const std::unique_ptr<PrintJob> job(static_cast<PrintJob*>(data));
        GError* error = nullptr;
        xdp_portal_print_file_finish(XDP_PORTAL(portal), result, &error);
        if (!job->lifetime.expired()) {
          auto& viewer = *job->viewer;
          g_clear_object(&viewer.m_portalCancel);
          if (!error) viewer.showNotice(std::format("Sent “{}” to the printer.", job->title));
          else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) viewer.showNotice(error->message, true);
        }
        g_clear_error(&error);
      }, raw);
    };
    if (!job->copy) {
      submit(nullptr, nullptr, job.release());
      return;
    }
    auto* task = g_task_new(nullptr, nullptr, submit, job.get());
    g_task_set_task_data(task, job.release(), nullptr);
    g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
      auto& job = *static_cast<PrintJob*>(data);
      try {
        auto folder = (fs::path(g_get_user_cache_dir()) / "veilleuse");
        fs::create_directories(folder);
        auto pattern = (folder / "print-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::system_error(errno, std::generic_category(), "No cache folder");
        job.folder = pattern;
        job.file = job.folder / (fs::path(job.title).stem().string() + ".pdf");
        writePdf(job.plan, job.file, true);
      } catch (const std::exception& error) {
        job.error = error.what();
      }
      g_task_return_boolean(task, true);
    });
    g_object_unref(task);
  }, job);
}

void Viewer::openFolder() {
  if (m_path.empty()) {
    return;
  }
  auto* folder = g_file_new_for_path(m_path.parent_path().c_str());
  const std::unique_ptr<char, decltype(&g_free)> uri(g_file_get_uri(folder), g_free);
  g_object_unref(folder);
  openUri(uri.get(), true);
}

void Viewer::openUri(const std::string& uri, bool trusted) {
  const std::unique_ptr<char, decltype(&g_free)> scheme(g_uri_parse_scheme(uri.c_str()), g_free);
  const std::string_view kind = scheme ? scheme.get() : "";
  // Links inside a document may only reach the web or mail; local files open through the app's own actions.
  if (!trusted && kind != "http" && kind != "https" && kind != "mailto" && kind != "ftp") {
    showNotice(std::format("This link type is not supported: {}", uri), true);
    return;
  }
  g_app_info_launch_default_for_uri_async(uri.c_str(), nullptr, nullptr,
                                          +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    GError* error = nullptr;
    if (!g_app_info_launch_default_for_uri_finish(result, &error) && !callback->lifetime.expired()) {
      callback->viewer->showNotice(std::format("Could not open link: {}", error->message), true);
    }
    g_clear_error(&error);
  }, new Callback{this, m_lifetime});
}

} // namespace veilleuse

namespace veilleuse {

void Viewer::saveCopy(bool unlock) {
  if (m_path.empty() || m_portalCancel) {
    return;
  }
  if (!ensurePortal()) {
    return;
  }
  // Suggest a name beside the original: "Bill (copy).pdf" or "Bill (unlocked).pdf".
  const fs::path source(m_path);
  const auto name = std::format("{} ({}){}", source.stem().string(), unlock ? "unlocked" : "copy",
                                source.extension().string());
  struct Request {
    Viewer* viewer;
    std::weak_ptr<int> lifetime;
    bool unlock;
  };
  m_portalCancel = g_cancellable_new();
  xdp_portal_save_file(
      m_portal, nullptr, unlock ? "Save Unlocked Copy" : "Save a Copy", name.c_str(), source.parent_path().c_str(),
      nullptr, nullptr, nullptr, nullptr, XDP_SAVE_FILE_FLAG_NONE, m_portalCancel,
      +[](GObject* portal, GAsyncResult* result, gpointer data) {
        const std::unique_ptr<Request> request(static_cast<Request*>(data));
        GError* error = nullptr;
        const std::unique_ptr<GVariant, decltype(&g_variant_unref)> response(
            xdp_portal_save_file_finish(XDP_PORTAL(portal), result, &error), g_variant_unref);
        if (request->lifetime.expired()) {
          g_clear_error(&error);
          return;
        }
        auto& viewer = *request->viewer;
        g_clear_object(&viewer.m_portalCancel);
        if (!response) {
          if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            viewer.showNotice(error->message, true);
          }
          g_clear_error(&error);
          return;
        }
        const char** uris = nullptr;
        if (g_variant_lookup(response.get(), "uris", "^a&s", &uris) && uris && uris[0]) {
          const std::unique_ptr<char, decltype(&g_free)> path(g_filename_from_uri(uris[0], nullptr, nullptr), g_free);
          if (path) {
            viewer.writeCopy(path.get(), request->unlock);
          } else {
            viewer.showNotice("Choose a place on this computer.", true);
          }
        }
        g_free(static_cast<gpointer>(uris));
      },
      new Request{this, m_lifetime, unlock});
}

void Viewer::writeCopy(const std::string& target, bool unlock) {
  if (target == m_path) {
    showNotice("Choose a different name: the open document cannot be replaced by its own copy.", true);
    return;
  }
  if (!unlock) {
    // A byte-for-byte copy, signatures and all.
    GFile* from = g_file_new_for_path(m_path.c_str());
    GFile* to = g_file_new_for_path(target.c_str());
    GError* error = nullptr;
    if (g_file_copy(from, to, G_FILE_COPY_OVERWRITE, nullptr, nullptr, nullptr, &error)) {
      showNotice(std::format("Saved a copy as “{}”.", fs::path(target).filename().string()));
    } else {
      showNotice(std::format("The copy could not be saved: {}", error ? error->message : "unknown error"), true);
      g_clear_error(&error);
    }
    g_object_unref(from);
    g_object_unref(to);
    return;
  }
  // qpdf rewrites the file without encryption, away from the UI thread.
  struct Job {
    PdfSource source;
    fs::path target;
    bool encrypted = false;
    std::string error;
  };
  auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    if (callback->lifetime.expired()) {
      return;
    }
    auto& viewer = *callback->viewer;
    const auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
    if (!job.error.empty()) {
      viewer.showNotice(std::format("The PDF could not be unlocked: {}", job.error), true);
      return;
    }
    const auto name = job.target.filename().string();
    viewer.showNotice(job.encrypted
        ? std::format("Saved an unlocked copy as “{}”.", name)
        : std::format("This PDF has no password or restrictions; saved a plain copy as “{}”.", name));
    viewer.confirmDiscard([&viewer, target = job.target] { viewer.openDocument(target); });
  }, new Callback{this, m_lifetime});
  g_task_set_task_data(task, new Job{.source = {m_path, m_password}, .target = target},
                       +[](gpointer data) { delete static_cast<Job*>(data); });
  g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
    auto& job = *static_cast<Job*>(data);
    try {
      job.encrypted = writeUnlocked(job.source, job.target);
    } catch (const std::exception& error) {
      job.error = error.what();
    }
    g_task_return_boolean(task, true);
  });
  g_object_unref(task);
}

} // namespace veilleuse
