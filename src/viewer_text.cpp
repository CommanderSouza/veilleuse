#include "viewer.h"

#include "clipboard.h"
#include "core/input/key_modifiers.h"
#include "cursor-shape-v1-client-protocol.h"
#include "pdf_worker.h"
#include "ui/builders.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <format>
#include <functional>
#include <gio/gio.h>
#include <linux/input-event-codes.h>

namespace veilleuse {
namespace {
// Highlights are translucent overlays on top of the page.
constexpr float matchOpacity = 0.35F;
constexpr float currentMatchOpacity = 0.55F;
constexpr float selectionOpacity = 0.35F;
constexpr int maxCopiedPages = 2000;
constexpr int backgroundCopyPages = 20;
} // namespace

void Viewer::setFindBar(bool open) {
  if (open && m_layout.pages.empty()) {
    return;
  }
  m_findBar->setVisible(open);
  if (open) {
    m_input.setFocus(m_findInput->inputArea());
    m_findInput->selectAll();
  } else {
    m_searchTimer.stop();
    ++*m_searchGeneration;
    m_matches.clear();
    m_match.reset();
    m_input.setFocus(nullptr);
  }
  updateMatchLabel();
  syncControls();
  m_surface.requestLayout();
}

void Viewer::startSearch() {
  m_searchTimer.stop();
  const auto generation = ++*m_searchGeneration;
  const int count = static_cast<int>(m_layout.pages.size());
  m_matches.assign(static_cast<std::size_t>(count), {});
  m_searchedPages = 0;
  m_match.reset();
  m_revealFirstMatch = true;
  if (m_query.empty() || count == 0) {
    updateMatchLabel();
    m_surface.requestLayout();
    return;
  }
  if (!m_searchWorker) {
    m_searchWorker = std::make_unique<PdfWorker>([path = m_path, password = m_password]() -> std::optional<PdfDocument> {
      auto document = PdfDocument::open(path, password);
      return document ? std::optional(std::move(*document)) : std::nullopt;
    });
  }
  const std::weak_ptr<int> lifetime = m_lifetime;
  m_searchWorker->post([this, lifetime, generation, counter = m_searchGeneration, start = m_currentPage, count,
                        query = m_query, matchCase = m_matchCase, document = m_generation](const PdfDocument& pdf) {
    for (int i = 0; i < count; ++i) {
      if (counter->load() != generation) {
        return;
      }
      const int page = (start + i) % count;
      auto found = pdf.find(page, query, matchCase);
      runOnMain([this, lifetime, generation, document, page, found = std::move(found)]() mutable {
        if (lifetime.expired() || *m_searchGeneration != generation || document != m_generation
            || page >= static_cast<int>(m_matches.size())) {
          return;
        }
        m_matches[static_cast<std::size_t>(page)] = std::move(found);
        ++m_searchedPages;
        if (m_revealFirstMatch && !m_matches[static_cast<std::size_t>(page)].empty()) {
          m_revealFirstMatch = false;
          m_match = MatchRef{page, 0};
          revealMatch(*m_match);
        }
        updateMatchLabel();
        m_surface.requestLayout();
      });
    }
  });
  updateMatchLabel();
}

void Viewer::stepMatch(int direction) {
  const int count = static_cast<int>(m_matches.size());
  if (count == 0) {
    if (!m_query.empty()) {
      startSearch();
    }
    return;
  }
  const auto pageMatches = [this](int page) -> const std::vector<TextMatch>& {
    return m_matches[static_cast<std::size_t>(page)];
  };
  std::optional<MatchRef> next;
  if (m_match) {
    const auto& [page, index] = *m_match;
    if (direction > 0 && index + 1 < pageMatches(page).size()) {
      next = MatchRef{page, index + 1};
    } else if (direction < 0 && index > 0) {
      next = MatchRef{page, index - 1};
    }
  }
  const int origin = m_match ? m_match->page : m_currentPage;
  for (int i = m_match ? 1 : 0; !next && i <= count; ++i) {
    const int page = ((origin + direction * i) % count + count) % count;
    if (!pageMatches(page).empty()) {
      next = MatchRef{page, direction > 0 ? 0 : pageMatches(page).size() - 1};
    }
  }
  if (next) {
    m_revealFirstMatch = false;
    m_match = next;
    revealMatch(*next);
    updateMatchLabel();
  }
}

void Viewer::revealMatch(const MatchRef& match) {
  const auto& rects = m_matches[static_cast<std::size_t>(match.page)][match.index];
  if (rects.empty() || m_geometryDirty || m_geometry.empty()) {
    goToPage(match.page);
    return;
  }
  float left = 0.0F;
  float top = 0.0F;
  float right = 0.0F;
  float bottom = 0.0F;
  bool first = true;
  for (const auto& rect : rects) {
    for (const auto& [x, y] : {toView(match.page, rect.x1, rect.y1), toView(match.page, rect.x2, rect.y2)}) {
      left = first ? x : std::min(left, x);
      right = first ? x : std::max(right, x);
      top = first ? y : std::min(top, y);
      bottom = first ? y : std::max(bottom, y);
      first = false;
    }
  }
  const float margin = Style::spaceLg * 2;
  if (top < margin || bottom > m_viewHeight - margin) {
    m_scrollY += (top + bottom) / 2 - m_viewHeight / 2;
  }
  if (left < 0.0F || right > m_viewWidth) {
    m_scrollX += (left + right) / 2 - m_viewWidth / 2;
  }
  m_surface.requestLayout();
}

void Viewer::updateMatchLabel() {
  std::string text;
  if (!m_query.empty() && !m_matches.empty()) {
    std::size_t total = 0;
    std::size_t before = 0;
    for (std::size_t page = 0; page < m_matches.size(); ++page) {
      if (m_match && static_cast<int>(page) < m_match->page) {
        before += m_matches[page].size();
      }
      total += m_matches[page].size();
    }
    const bool searching = m_searchedPages < m_matches.size();
    if (total == 0) {
      text = searching ? "Searching…" : "No results";
    } else if (m_match) {
      text = std::format("{} of {}{}", before + m_match->index + 1, total, searching ? "+" : "");
    } else {
      text = std::format("{}{} found", total, searching ? "+" : "");
    }
  }
  m_findCount->setText(text);
  m_findInput->setInvalid(text == "No results");
  m_surface.requestLayout();
}

void Viewer::layoutMarks(int first, int last) {
  auto& renderer = m_surface.renderTarget().renderer();
  m_marksUsed = 0;
  const auto mark = [&](int page, const PageRect& rect, const ColorSpec& color) {
    if (m_marksUsed == m_marks.size()) {
      Box* box = nullptr;
      m_markLayer->addChild(ui::box({.out = &box, .styleRadius = 2.0F}));
      m_marks.push_back(box);
    }
    auto* box = m_marks[m_marksUsed++];
    const auto [x1, y1] = toView(page, rect.x1, rect.y1);
    const auto [x2, y2] = toView(page, rect.x2, rect.y2);
    box->setFill(color);
    box->setVisible(true);
    box->arrange(renderer, {std::min(x1, x2), std::min(y1, y2), std::abs(x2 - x1), std::abs(y2 - y1)});
  };
  for (int page = first; page <= last; ++page) {
    if (m_findBar->visible() && page < static_cast<int>(m_matches.size())) {
      const auto& matches = m_matches[static_cast<std::size_t>(page)];
      for (std::size_t index = 0; index < matches.size(); ++index) {
        const bool current = m_match && m_match->page == page && m_match->index == index;
        const auto color = current ? colorSpecFromRole(ColorRole::Primary, currentMatchOpacity)
                                   : colorSpecFromRole(ColorRole::Tertiary, matchOpacity);
        for (const auto& rect : matches[index]) {
          mark(page, rect, color);
        }
      }
    }
    if (m_selection) {
      for (const auto& rect : selectionRects(page)) {
        mark(page, rect, colorSpecFromRole(ColorRole::Primary, selectionOpacity));
      }
    }
  }
  for (std::size_t i = m_marksUsed; i < m_marks.size(); ++i) {
    m_marks[i]->setVisible(false);
  }
}

void Viewer::canvasPress(const InputArea::PointerData& event) {
  m_input.setFocus(nullptr);
  m_pressX = event.localX;
  m_pressY = event.localY;
  if (event.button == BTN_MIDDLE) {
    m_panning = true;
    m_connection.setCursorShape(event.serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);
    return;
  }
  m_selecting = false;
  const auto point = pageHit(event.localX, event.localY, false);
  m_pressPoint = point.page >= 0 ? std::optional(point) : std::nullopt;
  if (m_selection) {
    setSelection(std::nullopt);
  }
}

void Viewer::canvasMotion(const InputArea::PointerData& event) {
  if (m_panning) {
    scrollBy(m_pressX - event.localX, m_pressY - event.localY);
    m_pressX = event.localX;
    m_pressY = event.localY;
    return;
  }
  if (m_pressPoint) {
    const float distance = std::abs(event.localX - m_pressX) + std::abs(event.localY - m_pressY);
    if (m_selecting || distance >= Style::dragStartThreshold) {
      m_selecting = true;
      setSelection(Selection{*m_pressPoint, pageHit(event.localX, event.localY, true)});
      m_connection.setCursorShape(event.serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
      // Drag past an edge to keep selecting.
      if (event.localY < 0.0F || event.localY > m_viewHeight) {
        scrollBy(0.0F, event.localY < 0.0F ? event.localY : event.localY - m_viewHeight);
      }
    }
    return;
  }
  const auto point = pageHit(event.localX, event.localY, false);
  const bool overLink = point.page >= 0 && (linkAt(point) != nullptr || signatureAt(point) != nullptr);
  m_connection.setCursorShape(event.serial, overLink ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                                                     : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}

void Viewer::canvasRelease(const InputArea::PointerData& event) {
  if (m_panning) {
    m_panning = false;
    m_connection.setCursorShape(event.serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    return;
  }
  if (m_pressPoint && !m_selecting) {
    if (const auto* link = linkAt(*m_pressPoint)) {
      const auto target = link->target;
      followLink(target);
    } else if (signatureAt(*m_pressPoint)) {
      showSignatures();
    }
  }
  m_pressPoint.reset();
  m_selecting = false;
}

const std::vector<PageLink>& Viewer::pageLinks(int page) {
  auto it = m_links.find(page);
  if (it == m_links.end()) {
    it = m_links.emplace(page, m_document ? m_document->links(page) : std::vector<PageLink>{}).first;
  }
  return it->second;
}

const PageLink* Viewer::linkAt(const PagePoint& point) {
  for (const auto& link : pageLinks(point.page)) {
    if (link.area.contains(point.x, point.y)) {
      return &link;
    }
  }
  return nullptr;
}

void Viewer::followLink(const LinkTarget& target) {
  if (!target.uri.empty()) {
    openUri(target.uri);
  } else if (target.page >= 0) {
    goToPage(target.page, target.top, true);
  }
}

void Viewer::setSelection(std::optional<Selection> selection) {
  if (selection && selection->start.page > selection->end.page) {
    std::swap(selection->start, selection->end);
  }
  m_selection = selection;
  m_selectionRects.clear();
  m_surface.requestLayout();
}

const std::vector<PageRect>& Viewer::selectionRects(int page) {
  static const std::vector<PageRect> none;
  if (!m_selection || !m_document || page < m_selection->start.page || page > m_selection->end.page) {
    return none;
  }
  auto it = m_selectionRects.find(page);
  if (it == m_selectionRects.end()) {
    const auto& [start, end] = *m_selection;
    const auto& size = m_layout.pages[static_cast<std::size_t>(page)];
    PageRect area{0.0, 0.0, size.width, size.height};
    if (start.page == end.page) {
      area = {start.x, start.y, end.x, end.y};
    } else if (page == start.page) {
      area = {start.x, start.y, size.width, size.height};
    } else if (page == end.page) {
      area = {0.0, 0.0, end.x, end.y};
    }
    it = m_selectionRects.emplace(page, m_document->selectionRegion(page, area)).first;
  }
  return it->second;
}

void Viewer::selectAll() {
  if (m_layout.pages.empty()) {
    return;
  }
  const int last = static_cast<int>(m_layout.pages.size()) - 1;
  const auto& size = m_layout.pages.back();
  setSelection(Selection{{.page = 0}, {.page = last, .x = size.width, .y = size.height}});
}

void Viewer::copySelection() {
  if (!m_selection || !m_document) {
    return;
  }
  const auto& [start, end] = *m_selection;
  if (end.page - start.page >= maxCopiedPages) {
    showNotice(std::format("Select at most {} pages to copy.", maxCopiedPages), true);
    return;
  }
  // Text of a long selection is read on a worker thread so the window stays responsive.
  const auto collect = [start, end, pages = m_layout.pages](const PdfDocument& document) {
    std::string text;
    for (int page = start.page; page <= end.page; ++page) {
      const auto& size = pages[static_cast<std::size_t>(page)];
      PageRect area{0.0, 0.0, size.width, size.height};
      if (start.page == end.page) {
        area = {start.x, start.y, end.x, end.y};
      } else if (page == start.page) {
        area = {start.x, start.y, size.width, size.height};
      } else if (page == end.page) {
        area = {0.0, 0.0, end.x, end.y};
      }
      auto part = document.selectedText(page, area);
      if (!text.empty() && !part.empty()) {
        text += '\n';
      }
      text += part;
    }
    return text;
  };
  const auto deliver = [this](std::string text) {
    if (text.empty()) {
      showNotice("The selection has no text.");
      return;
    }
    m_clipboard.setClipboardText(std::move(text));
    showNotice("Copied to clipboard.");
  };
  if (end.page - start.page < backgroundCopyPages) {
    deliver(collect(*m_document));
    return;
  }
  showNotice("Copying…");
  struct Job {
    std::filesystem::path path;
    std::string password;
    std::function<std::string(const PdfDocument&)> collect;
    std::string text;
  };
  auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    if (callback->lifetime.expired() || callback->generation != callback->viewer->m_generation) {
      return;
    }
    auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
    auto& viewer = *callback->viewer;
    if (job.text.empty()) {
      viewer.showNotice("The selection has no text.");
      return;
    }
    viewer.m_clipboard.setClipboardText(std::move(job.text));
    viewer.showNotice("Copied to clipboard.");
  }, new Callback{this, m_lifetime, m_generation});
  g_task_set_task_data(task, new Job{m_path, m_password, collect, {}},
                       +[](gpointer data) { delete static_cast<Job*>(data); });
  g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
    auto& job = *static_cast<Job*>(data);
    if (auto document = PdfDocument::open(job.path, job.password)) {
      job.text = job.collect(*document);
    }
    g_task_return_boolean(task, true);
  });
  g_object_unref(task);
}

} // namespace veilleuse
