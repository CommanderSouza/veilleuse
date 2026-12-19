#include "viewer.h"

#include "pdf_worker.h"
#include "render/core/texture_manager.h"
#include "render/render_context.h"
#include "ui/builders.h"
#include "ui/controls/image.h"
#include "ui/controls/scrollbar.h"
#include "ui/controls/segmented.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace veilleuse {
namespace {
constexpr int tileSize = 512;
constexpr float pageGap = Style::spaceMd;
constexpr float pageMargin = Style::spaceLg;
constexpr float thumbWidth = 120.0F;
constexpr float thumbLabelHeight = 20.0F;
constexpr float thumbSpacing = Style::spaceMd;
constexpr int keepThumbs = 80;
constexpr double minScale = 0.05;
constexpr double maxScale = 64.0;
// One hundred percent shows a point at its physical size on a 96 DPI screen.
constexpr double actualSize = 96.0 / 72.0;
const Color paperColor = rgba(1.0F, 1.0F, 1.0F);
const Color nightPaperColor = rgba(0.0F, 0.0F, 0.0F);

float snap(float value, float scale) {
  return std::round(value * scale) / scale;
}
} // namespace

PageSize Viewer::displaySize(int page) const {
  const auto& size = m_layout.pages[static_cast<std::size_t>(page)];
  return quarterTurns() % 2 ? PageSize{size.height, size.width} : size;
}

void Viewer::rebuildGeometry() {
  const int count = static_cast<int>(m_layout.pages.size());
  const int perRow = m_state.dual ? 2 : 1;
  m_geometry.assign(static_cast<std::size_t>(count), {});
  std::vector<std::pair<int, float>> rows;
  float y = pageMargin;
  float widest = 0.0F;
  for (int first = 0; first < count; first += perRow) {
    const int last = std::min(count, first + perRow);
    float rowWidth = 0.0F;
    float rowHeight = 0.0F;
    for (int page = first; page < last; ++page) {
      const auto size = displaySize(page);
      rowWidth += static_cast<float>(size.width) * m_scale;
      rowHeight = std::max(rowHeight, static_cast<float>(size.height) * m_scale);
    }
    rowWidth += pageGap * static_cast<float>(last - first - 1);
    float x = 0.0F;
    for (int page = first; page < last; ++page) {
      const auto size = displaySize(page);
      const float width = static_cast<float>(size.width) * m_scale;
      const float height = static_cast<float>(size.height) * m_scale;
      m_geometry[static_cast<std::size_t>(page)] = {x, y + (rowHeight - height) / 2, width, height};
      x += width + pageGap;
    }
    rows.emplace_back(first, rowWidth);
    widest = std::max(widest, rowWidth);
    y += rowHeight + pageGap;
  }
  for (std::size_t row = 0; row < rows.size(); ++row) {
    const auto [first, width] = rows[row];
    const int last = std::min(count, first + perRow);
    for (int page = first; page < last; ++page) {
      m_geometry[static_cast<std::size_t>(page)].x += pageMargin + (widest - width) / 2;
    }
  }
  m_docWidth = widest + 2 * pageMargin;
  m_docHeight = count > 0 ? y - pageGap + pageMargin : 0.0F;
  m_geometryDirty = false;
  m_links.clear();
}

float Viewer::fitScale(ZoomMode mode) const {
  const int count = static_cast<int>(m_layout.pages.size());
  const int perRow = m_state.dual ? 2 : 1;
  double scale = maxScale;
  for (int first = 0; first < count; first += perRow) {
    const int last = std::min(count, first + perRow);
    double rowPoints = 0.0;
    for (int page = first; page < last; ++page) {
      const auto size = displaySize(page);
      rowPoints += size.width;
      if (mode == ZoomMode::FitPage && size.height > 0.0) {
        scale = std::min(scale, (m_viewHeight - 2.0 * pageMargin) / size.height);
      }
    }
    const double room = m_viewWidth - 2.0 * pageMargin - pageGap * (last - first - 1);
    if (rowPoints > 0.0) {
      scale = std::min(scale, room / rowPoints);
    }
  }
  return static_cast<float>(std::clamp(scale, minScale, maxScale));
}

void Viewer::setZoom(ZoomMode mode, double scale, std::optional<std::pair<float, float>> focus) {
  if (m_layout.pages.empty()) {
    return;
  }
  m_state.zoom = mode;
  m_state.scale = std::clamp(scale, minScale, maxScale);
  const auto point = focus.value_or(std::pair{m_viewWidth / 2, m_viewHeight / 2});
  m_zoomAnchor = std::pair{pageHit(point.first, point.second, true), point};
  m_geometryDirty = true;
  syncControls();
  m_historyTimer.start(std::chrono::seconds(2), [this] { saveHistory(); });
  m_surface.requestLayout();
}

void Viewer::zoomBy(double factor, std::optional<std::pair<float, float>> focus) {
  setZoom(ZoomMode::Free, static_cast<double>(m_scale) * factor, focus);
}

float Viewer::pageOriginX(int page) const {
  const float content = m_docWidth < m_viewWidth ? (m_viewWidth - m_docWidth) / 2 : 0.0F;
  return snap(content + m_geometry[static_cast<std::size_t>(page)].x - m_scrollX, m_bufferScale);
}

float Viewer::pageOriginY(int page) const {
  return snap(m_geometry[static_cast<std::size_t>(page)].y - m_scrollY, m_bufferScale);
}

std::pair<float, float> Viewer::toView(int page, double x, double y) const {
  const auto& size = m_layout.pages[static_cast<std::size_t>(page)];
  double rx = x;
  double ry = y;
  switch (quarterTurns()) {
  case 1: rx = size.height - y; ry = x; break;
  case 2: rx = size.width - x; ry = size.height - y; break;
  case 3: rx = y; ry = size.width - x; break;
  default: break;
  }
  return {pageOriginX(page) + static_cast<float>(rx) * m_scale, pageOriginY(page) + static_cast<float>(ry) * m_scale};
}

Viewer::PagePoint Viewer::pageHit(float x, float y, bool clampToPage) const {
  if (m_geometry.empty()) {
    return {};
  }
  int best = -1;
  float bestDistance = 0.0F;
  for (int page = pageAt(y + m_scrollY - pageGap), count = static_cast<int>(m_geometry.size()); page < count; ++page) {
    const float left = pageOriginX(page);
    const float top = pageOriginY(page);
    const auto& g = m_geometry[static_cast<std::size_t>(page)];
    if (top > y + pageGap + g.height) {
      break;
    }
    const float dx = std::max({0.0F, left - x, x - (left + g.width)});
    const float dy = std::max({0.0F, top - y, y - (top + g.height)});
    const float distance = dx + dy;
    if (best < 0 || distance < bestDistance) {
      best = page;
      bestDistance = distance;
    }
  }
  if (best < 0 || (!clampToPage && bestDistance > 0.0F)) {
    return {};
  }
  const auto& size = m_layout.pages[static_cast<std::size_t>(best)];
  double rx = (x - pageOriginX(best)) / m_scale;
  double ry = (y - pageOriginY(best)) / m_scale;
  const auto shown = displaySize(best);
  rx = std::clamp(rx, 0.0, shown.width);
  ry = std::clamp(ry, 0.0, shown.height);
  PagePoint point{.page = best};
  switch (quarterTurns()) {
  case 1: point.x = ry; point.y = size.height - rx; break;
  case 2: point.x = size.width - rx; point.y = size.height - ry; break;
  case 3: point.x = size.width - ry; point.y = rx; break;
  default: point.x = rx; point.y = ry; break;
  }
  return point;
}

int Viewer::pageAt(float docY) const {
  const auto it = std::ranges::partition_point(m_geometry, [docY](const PageGeometry& g) {
    return g.y + g.height < docY;
  });
  const auto index = static_cast<int>(it - m_geometry.begin());
  return std::clamp(m_state.dual ? index - index % 2 : index, 0, std::max(0, static_cast<int>(m_geometry.size()) - 1));
}

void Viewer::layoutPages() {
  auto& renderer = m_surface.renderTarget().renderer();
  m_viewWidth = std::max(1.0F, m_canvas->width());
  m_viewHeight = std::max(1.0F, m_canvas->height());
  for (auto* layer : {m_pageLayer, m_tileLayer, m_markLayer, static_cast<Node*>(m_canvasArea)}) {
    layer->arrange(renderer, {0, 0, m_viewWidth, m_viewHeight});
  }
  if (const float scale = m_surface.effectiveBufferScale(); scale != m_bufferScale) {
    m_bufferScale = scale;
    bumpRenderKey();
  }
  const bool loaded = !m_layout.pages.empty();
  m_pageLayer->setVisible(loaded);
  m_tileLayer->setVisible(loaded);
  m_markLayer->setVisible(loaded);
  if (!loaded) {
    m_vScroll->update(m_viewHeight, 0.0F, 0.0F);
    m_hScroll->update(m_viewWidth, 0.0F, 0.0F);
    auto* message = m_loadingGlyph->visible() ? static_cast<Node*>(m_loadingGlyph) : m_status;
    m_status->setMaxWidth(std::max(1.0F, m_viewWidth - 2 * Style::spaceLg));
    const auto size = message->measure(renderer, {});
    message->arrange(renderer, {(m_viewWidth - size.width) / 2, (m_viewHeight - size.height) / 2, size.width,
                                size.height});
    return;
  }

  const float target = m_state.zoom == ZoomMode::Free ? static_cast<float>(m_state.scale) : fitScale(m_state.zoom);
  if (m_geometryDirty || std::abs(target - m_scale) > 1e-4F) {
    auto anchor = m_zoomAnchor;
    if (!anchor && !m_geometry.empty() && !m_pendingRestore) {
      anchor = std::pair{pageHit(m_viewWidth / 2, 0.0F, true), std::pair{m_viewWidth / 2, 0.0F}};
    }
    m_zoomAnchor.reset();
    if (std::abs(target - m_scale) > 1e-4F) {
      m_scale = target;
      bumpRenderKey();
    }
    rebuildGeometry();
    if (m_pendingRestore) {
      const auto& restore = *m_pendingRestore;
      const int page = std::clamp(restore.page, 0, static_cast<int>(m_geometry.size()) - 1);
      const auto& g = m_geometry[static_cast<std::size_t>(page)];
      m_scrollY = g.y - pageMargin + static_cast<float>(restore.offset) * g.height;
      m_scrollX = (m_docWidth - m_viewWidth) / 2;
      m_pendingRestore.reset();
    } else if (anchor && anchor->first.page >= 0) {
      const auto [x, y] = toView(anchor->first.page, anchor->first.x, anchor->first.y);
      m_scrollX += x - anchor->second.first;
      m_scrollY += y - anchor->second.second;
    }
  }
  m_scrollX = std::clamp(m_scrollX, 0.0F, std::max(0.0F, m_docWidth - m_viewWidth));
  m_scrollY = std::clamp(m_scrollY, 0.0F, std::max(0.0F, m_docHeight - m_viewHeight));

  const int count = static_cast<int>(m_geometry.size());
  const int first = pageAt(m_scrollY);
  int last = first;
  int current = first;
  float bestVisible = -1.0F;
  for (int page = first; page < count; ++page) {
    const auto& g = m_geometry[static_cast<std::size_t>(page)];
    if (g.y > m_scrollY + m_viewHeight) {
      break;
    }
    last = page;
    const float visible = std::min(g.y + g.height, m_scrollY + m_viewHeight) - std::max(g.y, m_scrollY);
    if (visible > bestVisible + 1.0F) {
      bestVisible = visible;
      current = page;
    }
  }
  if (current != m_currentPage) {
    m_currentPage = current;
    m_historyTimer.start(std::chrono::seconds(2), [this] { saveHistory(); });
  }
  updatePageIndicator();

  while (m_pageViews.size() < static_cast<std::size_t>(last - first + 1)) {
    PageView view;
    auto paper = ui::box({.out = &view.paper, .border = colorSpecFromRole(ColorRole::OutlineVariant),
                          .borderWidth = 1.0F});
    paper->addChild(ui::image({.out = &view.preview, .fit = ImageFit::Stretch}));
    m_pageLayer->addChild(std::move(paper));
    m_pageViews.push_back(view);
  }
  for (std::size_t i = 0; i < m_pageViews.size(); ++i) {
    auto& view = m_pageViews[i];
    const int page = first + static_cast<int>(i);
    view.paper->setVisible(page <= last);
    if (page > last) {
      continue;
    }
    const auto& g = m_geometry[static_cast<std::size_t>(page)];
    view.paper->setFill(m_preferences.night ? nightPaperColor : paperColor);
    view.paper->arrange(renderer, {pageOriginX(page), pageOriginY(page), g.width, g.height});
    const auto thumb = m_thumbs.find(page);
    view.preview->setVisible(thumb != m_thumbs.end());
    if (thumb != m_thumbs.end()) {
      if (view.preview->textureId() != thumb->second.id) {
        view.preview->setExternalTexture(renderer, thumb->second);
      }
      view.preview->arrange(renderer, {0, 0, g.width, g.height});
    }
  }
  layoutTiles(first, last);
  layoutMarks(first, last);
  scheduleRenders(first, last);
  evictTextures(first, last);

  m_vScroll->update(m_viewHeight, m_docHeight, m_scrollY);
  m_vScroll->setPosition(m_viewWidth - Style::scrollbarWidth - 2.0F, 0.0F);
  m_hScroll->update(m_viewWidth, m_docWidth, m_scrollX);
  m_hScroll->setPosition(0.0F, m_viewHeight - Style::scrollbarWidth - 2.0F);
}

void Viewer::layoutTiles(int first, int last) {
  auto& renderer = m_surface.renderTarget().renderer();
  for (auto& [key, tile] : m_tiles) {
    const bool shown = key.page >= first && key.page <= last;
    tile.node->setVisible(shown);
    if (shown) {
      tile.node->arrange(renderer, {pageOriginX(key.page) + static_cast<float>(key.column * tileSize) / m_bufferScale,
                                    pageOriginY(key.page) + static_cast<float>(key.row * tileSize) / m_bufferScale,
                                    static_cast<float>(tile.texture.width) / m_bufferScale,
                                    static_cast<float>(tile.texture.height) / m_bufferScale});
    }
  }
}

void Viewer::scheduleRenders(int first, int last) {
  if (!m_renderWorker) {
    return;
  }
  const double deviceScale = static_cast<double>(m_scale) * m_bufferScale;
  std::vector<TileKey> tiles;
  std::vector<int> thumbs;
  const auto wantThumb = [&](int page) {
    if (page >= 0 && page < static_cast<int>(m_geometry.size()) && !m_thumbs.contains(page)
        && std::ranges::find(thumbs, page) == thumbs.end()) {
      thumbs.push_back(page);
    }
  };
  for (int page = first; page <= last; ++page) {
    wantThumb(page);
  }
  // Visible tiles first, then the same distance again above and below the view.
  for (const float reach : {0.0F, m_viewHeight * 0.75F}) {
    for (int page = std::max(0, first - 2); page <= std::min(last + 2, static_cast<int>(m_geometry.size()) - 1);
         ++page) {
      const auto size = displaySize(page);
      const int deviceWidth = std::max(1, static_cast<int>(std::lround(size.width * deviceScale)));
      const int deviceHeight = std::max(1, static_cast<int>(std::lround(size.height * deviceScale)));
      const float left = std::max(0.0F, -pageOriginX(page)) * m_bufferScale;
      const float top = std::max(0.0F, -reach - pageOriginY(page)) * m_bufferScale;
      const float right = std::min(static_cast<float>(deviceWidth), (m_viewWidth - pageOriginX(page)) * m_bufferScale);
      const float bottom = std::min(static_cast<float>(deviceHeight),
                                    (m_viewHeight + reach - pageOriginY(page)) * m_bufferScale);
      if (right <= left || bottom <= top) {
        continue;
      }
      for (int row = static_cast<int>(top) / tileSize; row <= (static_cast<int>(std::ceil(bottom)) - 1) / tileSize;
           ++row) {
        for (int column = static_cast<int>(left) / tileSize;
             column <= (static_cast<int>(std::ceil(right)) - 1) / tileSize; ++column) {
          const TileKey key{page, column, row};
          if (!m_tiles.contains(key) && std::ranges::find(tiles, key) == tiles.end()) {
            tiles.push_back(key);
          }
        }
      }
    }
  }
  if (m_preferences.sidebar && !m_preferences.outline && !m_thumbY.empty()) {
    const float bottom = m_thumbScroll + m_thumbLayer->height();
    for (int page = std::max(0, static_cast<int>(std::ranges::upper_bound(m_thumbY, m_thumbScroll) - m_thumbY.begin()) - 1);
         page < static_cast<int>(m_thumbY.size()) && m_thumbY[static_cast<std::size_t>(page)] < bottom; ++page) {
      wantThumb(m_pageOrder[static_cast<std::size_t>(page)]);
    }
  }
  const bool fresh = std::ranges::any_of(tiles, [this](const TileKey& key) { return !m_requestedTiles.contains(key); })
      || std::ranges::any_of(thumbs, [this](int page) { return !m_requestedThumbs.contains(page); });
  if (!fresh) {
    return;
  }
  m_requestedTiles = {tiles.begin(), tiles.end()};
  m_requestedThumbs = {thumbs.begin(), thumbs.end()};

  std::vector<PdfWorker::Job> jobs;
  const std::weak_ptr<int> lifetime = m_lifetime;
  const auto generation = m_generation;
  const int turns = quarterTurns();
  const bool night = m_preferences.night;
  const auto thumbJob = [&](int page) {
    const auto size = displaySize(page);
    const double scale = std::round(thumbWidth * m_bufferScale) / size.width;
    const RenderRequest request{.page = page, .scale = scale, .quarterTurns = turns,
                                .width = static_cast<int>(std::lround(size.width * scale)),
                                .height = static_cast<int>(std::lround(size.height * scale)), .night = night};
    jobs.emplace_back([this, lifetime, generation, request, key = m_thumbKey](const PdfDocument& document) {
      auto pixels = document.render(request);
      runOnMain([this, lifetime, generation, key, page = request.page, pixels = std::move(pixels)]() mutable {
        if (!lifetime.expired() && generation == m_generation) {
          m_readyThumbs.push_back({page, key, std::move(pixels)});
          m_surface.requestLayout();
        }
      });
    });
  };
  const auto visibleThumbs = std::min(thumbs.size(), static_cast<std::size_t>(last - first + 1));
  for (std::size_t i = 0; i < visibleThumbs; ++i) {
    thumbJob(thumbs[i]);
  }
  for (const auto& key : tiles) {
    const auto size = displaySize(key.page);
    const int deviceWidth = std::max(1, static_cast<int>(std::lround(size.width * deviceScale)));
    const int deviceHeight = std::max(1, static_cast<int>(std::lround(size.height * deviceScale)));
    const RenderRequest request{.page = key.page, .scale = deviceScale, .quarterTurns = turns,
                                .x = key.column * tileSize, .y = key.row * tileSize,
                                .width = std::min(tileSize, deviceWidth - key.column * tileSize),
                                .height = std::min(tileSize, deviceHeight - key.row * tileSize), .night = night};
    jobs.emplace_back([this, lifetime, generation, request, key, renderKey = m_renderKey](const PdfDocument& document) {
      auto pixels = document.render(request);
      runOnMain([this, lifetime, generation, key, renderKey, pixels = std::move(pixels)]() mutable {
        if (!lifetime.expired() && generation == m_generation) {
          m_readyTiles.push_back({key, renderKey, std::move(pixels)});
          m_surface.requestLayout();
        }
      });
    });
  }
  for (std::size_t i = visibleThumbs; i < thumbs.size(); ++i) {
    thumbJob(thumbs[i]);
  }
  m_renderWorker->replace(std::move(jobs));
}

void Viewer::uploadReady() {
  if (m_readyTiles.empty() && m_readyThumbs.empty()) {
    return;
  }
  auto tiles = std::move(m_readyTiles);
  auto thumbs = std::move(m_readyThumbs);
  m_readyTiles.clear();
  m_readyThumbs.clear();
  if (!m_renderer.makeCurrent(m_surface.renderTarget())) {
    return;
  }
  auto& textures = m_renderer.textureManager();
  auto& renderer = m_surface.renderTarget().renderer();
  for (auto& ready : tiles) {
    m_requestedTiles.erase(ready.key);
    if (ready.renderKey != m_renderKey || m_tiles.contains(ready.key)) {
      continue;
    }
    const auto& pixels = ready.pixels;
    auto texture = textures.loadFromRaw(pixels.bytes.data(), pixels.bytes.size(), pixels.width, pixels.height,
                                        pixels.stride(), PixmapFormat::BGRA);
    if (!texture.valid()) {
      continue;
    }
    auto image = ui::image({.fit = ImageFit::Stretch});
    image->setExternalTexture(renderer, texture);
    auto* node = static_cast<Image*>(m_tileLayer->addChild(std::move(image)));
    m_tiles.emplace(ready.key, Tile{texture, node});
  }
  for (auto& ready : thumbs) {
    m_requestedThumbs.erase(ready.page);
    if (ready.thumbKey != m_thumbKey || m_thumbs.contains(ready.page)) {
      continue;
    }
    const auto& pixels = ready.pixels;
    auto texture = textures.loadFromRaw(pixels.bytes.data(), pixels.bytes.size(), pixels.width, pixels.height,
                                        pixels.stride(), PixmapFormat::BGRA);
    if (texture.valid()) {
      m_thumbs.emplace(ready.page, texture);
    }
  }
}

void Viewer::evictTextures(int first, int last) {
  const bool anyTile = std::ranges::any_of(m_tiles, [&](const auto& entry) {
    return entry.first.page < first - 2 || entry.first.page > last + 2;
  });
  const int sidebarPage = m_preferences.sidebar && !m_thumbY.empty()
      ? static_cast<int>(std::ranges::upper_bound(m_thumbY, m_thumbScroll) - m_thumbY.begin()) : m_currentPage;
  const auto keepThumb = [&](int page) {
    return std::abs(page - m_currentPage) <= keepThumbs || std::abs(page - sidebarPage) <= keepThumbs;
  };
  const bool anyThumb = std::ranges::any_of(m_thumbs, [&](const auto& entry) { return !keepThumb(entry.first); });
  if ((!anyTile && !anyThumb) || !m_renderer.makeCurrent(m_surface.renderTarget())) {
    return;
  }
  auto& textures = m_renderer.textureManager();
  std::erase_if(m_tiles, [&](auto& entry) {
    if (entry.first.page >= first - 2 && entry.first.page <= last + 2) {
      return false;
    }
    m_tileLayer->removeChild(entry.second.node);
    textures.unload(entry.second.texture);
    return true;
  });
  if (anyThumb) {
    auto& renderer = m_surface.renderTarget().renderer();
    std::erase_if(m_thumbs, [&](auto& entry) {
      if (keepThumb(entry.first)) {
        return false;
      }
      for (auto& view : m_pageViews) {
        if (view.preview->textureId() == entry.second.id) {
          view.preview->clear(renderer);
        }
      }
      for (auto& view : m_thumbViews) {
        if (view.image->textureId() == entry.second.id) {
          view.image->clear(renderer);
        }
      }
      textures.unload(entry.second);
      return true;
    });
  }
}

void Viewer::bumpRenderKey() {
  ++m_renderKey;
  m_requestedTiles.clear();
  if (m_tiles.empty()) {
    return;
  }
  const bool current = m_renderer.makeCurrent(m_surface.renderTarget());
  for (auto& [key, tile] : m_tiles) {
    m_tileLayer->removeChild(tile.node);
    if (current) {
      m_renderer.textureManager().unload(tile.texture);
    }
  }
  m_tiles.clear();
}

void Viewer::clearTextures() {
  bumpRenderKey();
  ++m_thumbKey;
  m_requestedThumbs.clear();
  m_readyTiles.clear();
  m_readyThumbs.clear();
  if (m_thumbs.empty()) {
    return;
  }
  auto& renderer = m_surface.renderTarget().renderer();
  for (auto& view : m_pageViews) {
    view.preview->clear(renderer);
  }
  for (auto& view : m_thumbViews) {
    view.image->clear(renderer);
  }
  const bool current = m_renderer.makeCurrent(m_surface.renderTarget());
  for (auto& [page, texture] : m_thumbs) {
    if (current) {
      m_renderer.textureManager().unload(texture);
    }
  }
  m_thumbs.clear();
}

void Viewer::layoutThumbnails(float width, float height) {
  auto& renderer = m_surface.renderTarget().renderer();
  const float pad = Style::spaceSm;
  const float contentWidth = width - 2 * pad;
  const auto occupiedHeight = [](const Node& control) {
    float bottom = control.height();
    for (const auto& child : control.children()) {
      if (child->visible() && child->participatesInLayout())
        bottom = std::max(bottom, child->y() + child->height());
    }
    return bottom;
  };
  const auto fitSection = [&](Flex& section, float y) {
    const auto measured = section.measure(renderer, {.minWidth = contentWidth, .maxWidth = contentWidth});
    section.arrange(renderer, {pad, y, contentWidth, measured.height});
    // A wrapped row can extend below its measured box; keep its hit area and the list below every child.
    const float occupied = occupiedHeight(section);
    if (occupied > section.height()) section.arrange(renderer, {pad, y, contentWidth, occupied});
    return occupied;
  };
  const float top = pad + fitSection(*m_sidebarTabs, pad) + pad;
  m_organizerActions->setVisible(!m_preferences.outline && !m_pageOrder.empty());
  float listTop = top;
  if (m_organizerActions->visible()) {
    listTop += fitSection(*m_organizerActions, top) + pad;
  }
  const float listHeight = std::max(1.0F, height - listTop);
  m_sidebarTabs->setSelectedIndex(m_preferences.outline ? 1 : 0);
  m_outline->setVisible(m_preferences.outline);
  m_thumbLayer->setVisible(!m_preferences.outline);
  if (m_preferences.outline) {
    m_outline->arrange(renderer, {0, listTop, width, listHeight});
    return;
  }
  m_thumbLayer->arrange(renderer, {0, listTop, width, listHeight});
  m_thumbArea->arrange(renderer, {0, 0, width, listHeight});

  const int count = static_cast<int>(m_layout.pages.size());
  m_thumbY.resize(static_cast<std::size_t>(count));
  float y = Style::spaceXs;
  for (int page = 0; page < count; ++page) {
    const auto size = displaySize(m_pageOrder[static_cast<std::size_t>(page)]);
    m_thumbY[static_cast<std::size_t>(page)] = y;
    y += static_cast<float>(size.height / size.width) * thumbWidth + thumbLabelHeight + thumbSpacing;
  }
  m_thumbHeight = y;
  if (m_thumbFollowPage != m_currentPage && count > 0) {
    m_thumbFollowPage = m_currentPage;
    const auto it = std::ranges::find(m_pageOrder, m_currentPage);
    if (it != m_pageOrder.end()) scrollThumbnailsTo(static_cast<int>(it - m_pageOrder.begin()));
  }
  m_thumbScroll = std::clamp(m_thumbScroll, 0.0F, std::max(0.0F, m_thumbHeight - listHeight));

  const int first = std::max(0, static_cast<int>(std::ranges::upper_bound(m_thumbY, m_thumbScroll) - m_thumbY.begin()) - 1);
  int last = first - 1;
  while (last + 1 < count && m_thumbY[static_cast<std::size_t>(last + 1)] < m_thumbScroll + listHeight) {
    ++last;
  }
  while (m_thumbViews.size() < static_cast<std::size_t>(std::max(0, last - first + 1))) {
    ThumbView view;
    auto frame = ui::box({.out = &view.frame, .styleRadius = Style::radiusSm});
    frame->addChild(ui::image({.out = &view.image, .fit = ImageFit::Stretch}));
    m_thumbLayer->insertChildAt(0, std::move(frame));
    m_thumbLayer->addChild(ui::label({.out = &view.label, .fontSize = Style::fontSizeCaption,
                                      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .maxLines = 1,
                                      .textAlign = TextAlign::Center, .ellipsize = TextEllipsize::End}));
    m_thumbViews.push_back(view);
  }
  const float x = (width - thumbWidth) / 2;
  for (std::size_t i = 0; i < m_thumbViews.size(); ++i) {
    auto& view = m_thumbViews[i];
    const int page = first + static_cast<int>(i);
    const bool shown = page <= last;
    view.frame->setVisible(shown);
    view.label->setVisible(shown);
    if (!shown) {
      continue;
    }
    const int sourcePage = m_pageOrder[static_cast<std::size_t>(page)];
    const auto size = displaySize(sourcePage);
    const float imageHeight = static_cast<float>(size.height / size.width) * thumbWidth;
    const float itemY = m_thumbY[static_cast<std::size_t>(page)] - m_thumbScroll;
    const bool selected = m_selectedPages.contains(sourcePage);
    view.frame->setFill(selected ? colorSpecFromRole(ColorRole::SecondaryContainer)
                                 : colorSpecFromRole(ColorRole::SurfaceContainer));
    view.frame->setBorder(colorSpecFromRole(selected ? ColorRole::OnSecondaryContainer : ColorRole::OutlineVariant),
                          selected ? 3.0F : 1.0F);
    view.frame->arrange(renderer, {x, itemY, thumbWidth, imageHeight});
    const auto thumb = m_thumbs.find(sourcePage);
    view.image->setVisible(thumb != m_thumbs.end());
    if (thumb != m_thumbs.end()) {
      if (view.image->textureId() != thumb->second.id) {
        view.image->setExternalTexture(renderer, thumb->second);
      }
      view.image->arrange(renderer, {0, 0, thumbWidth, imageHeight});
    }
    const auto& label = m_layout.labels[static_cast<std::size_t>(sourcePage)];
    view.label->setText(label.empty() || label == std::to_string(sourcePage + 1) ? std::to_string(sourcePage + 1)
                                                                            : std::format("{} ({})", label, sourcePage + 1));
    view.label->setColor(colorSpecFromRole(selected ? ColorRole::OnSecondaryContainer : ColorRole::OnSurfaceVariant));
    view.label->setMaxWidth(width - 2 * pad);
    view.label->measure(renderer);
    view.label->arrange(renderer, {pad, itemY + imageHeight + 2.0F, width - 2 * pad, view.label->height()});
  }
  m_dropMarker->setVisible(m_draggingPages);
  if (m_draggingPages) {
    // Show where the dragged pages land: in the gap above the slot's thumbnail.
    const int slot = thumbDropSlot(m_dragCurrentY);
    const float slotY = slot < count ? m_thumbY[static_cast<std::size_t>(slot)] : m_thumbHeight;
    const float lineY = std::max(0.0F, slotY - m_thumbScroll - thumbSpacing / 2 - 3.0F);
    m_dropMarker->arrange(renderer, {x - Style::spaceXs, lineY, thumbWidth + 2 * Style::spaceXs, 3.0F});
  }
  m_thumbScrollbar->update(listHeight, m_thumbHeight, m_thumbScroll);
  m_thumbScrollbar->setPosition(width - Style::scrollbarWidth - 2.0F, 0.0F);
}

int Viewer::thumbDropSlot(float localY) const {
  // A drop lands before the first thumbnail whose middle is below the pointer.
  const float y = localY + m_thumbScroll;
  const int count = static_cast<int>(m_thumbY.size());
  int slot = 0;
  while (slot < count) {
    const float top = m_thumbY[static_cast<std::size_t>(slot)];
    const float bottom = slot + 1 < count ? m_thumbY[static_cast<std::size_t>(slot) + 1] : m_thumbHeight;
    if (y < (top + bottom) / 2) {
      break;
    }
    ++slot;
  }
  return slot;
}

void Viewer::scrollThumbnailsTo(int page) {
  if (page < 0 || page >= static_cast<int>(m_thumbY.size())) {
    return;
  }
  const float listHeight = m_thumbLayer->height();
  const float top = m_thumbY[static_cast<std::size_t>(page)];
  const float bottom = page + 1 < static_cast<int>(m_thumbY.size()) ? m_thumbY[static_cast<std::size_t>(page) + 1]
                                                                    : m_thumbHeight;
  if (top < m_thumbScroll || bottom > m_thumbScroll + listHeight) {
    m_thumbScroll = top - (listHeight - (bottom - top)) / 2;
  }
}

void Viewer::scrollBy(float dx, float dy) {
  m_scrollX += dx;
  m_scrollY += dy;
  m_surface.requestLayout();
}

void Viewer::goToPage(int page, std::optional<double> top, bool remember) {
  if (m_layout.pages.empty()) {
    return;
  }
  page = std::clamp(page, 0, static_cast<int>(m_layout.pages.size()) - 1);
  if (remember) {
    rememberState();
    m_back.push_back(m_state);
    m_forward.clear();
  }
  if (m_geometryDirty || m_geometry.empty()) {
    m_pendingRestore = DocumentState{.page = page};
    m_surface.requestLayout();
    return;
  }
  const auto& g = m_geometry[static_cast<std::size_t>(page)];
  float y = g.y - pageMargin;
  if (top) {
    const float viewY = toView(page, 0.0, *top).second;
    y = viewY - pageOriginY(page) + g.y - pageGap;
  }
  m_scrollY = y;
  if (m_docWidth > m_viewWidth && (pageOriginX(page) < 0.0F || pageOriginX(page) + g.width > m_viewWidth)) {
    m_scrollX = g.x - pageMargin;
  }
  m_surface.requestLayout();
}

void Viewer::stepPage(int delta) {
  const int step = m_state.dual ? 2 : 1;
  goToPage(m_currentPage + delta * step);
}

void Viewer::goBack(int direction) {
  auto& from = direction < 0 ? m_back : m_forward;
  auto& to = direction < 0 ? m_forward : m_back;
  if (from.empty()) {
    return;
  }
  rememberState();
  to.push_back(m_state);
  const auto state = from.back();
  from.pop_back();
  m_pendingRestore = state;
  m_geometryDirty = true;
  m_surface.requestLayout();
}

void Viewer::rotate(int delta) {
  if (m_layout.pages.empty()) {
    return;
  }
  rememberState();
  m_pendingRestore = m_state;
  m_pendingRestore->offset = 0.0;
  m_state.quarterTurns = (m_state.quarterTurns + delta + 4) % 4;
  clearTextures();
  m_geometryDirty = true;
  m_historyTimer.start(std::chrono::seconds(2), [this] { saveHistory(); });
  m_surface.requestLayout();
}

void Viewer::setDual(bool dual) {
  if (m_layout.pages.empty() || dual == m_state.dual) {
    return;
  }
  rememberState();
  m_pendingRestore = m_state;
  m_state.dual = dual;
  m_geometryDirty = true;
  m_historyTimer.start(std::chrono::seconds(2), [this] { saveHistory(); });
  m_surface.requestLayout();
}

void Viewer::setNight(bool night) {
  m_preferences.night = night;
  clearTextures();
  m_historyTimer.start(std::chrono::seconds(1), [this] { saveHistory(); });
  m_surface.requestLayout();
}

void Viewer::updatePageIndicator() {
  const auto count = m_layout.pages.size();
  m_previousPage->setEnabled(count > 0 && m_currentPage > 0);
  m_nextPage->setEnabled(count > 0 && m_currentPage + (m_state.dual ? 2 : 1) < static_cast<int>(count));
  m_zoomLabel->setText(std::format("{}%", std::lround(m_scale / actualSize * 100.0)));
  if (m_input.focusedArea() != m_pageInput->inputArea()) {
    const auto text = count > 0 ? std::to_string(m_currentPage + 1) : std::string();
    if (m_pageInput->value() != text) {
      m_pageInput->setValue(text);
    }
  }
}

} // namespace veilleuse
