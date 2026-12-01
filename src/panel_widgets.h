#pragma once

#include "ui/builders.h"

#include <cstdint>
#include <functional>
#include <gio/gio.h>
#include <memory>
#include <string>

// Small builders shared by the side panels, matching Lueur's panels.
namespace veilleuse::widgets {

inline std::unique_ptr<Button> iconButton(std::string glyph, std::string tooltip, std::function<void()> action,
                                          Button** out = nullptr) {
  return ui::button({.out = out, .glyph = std::move(glyph), .glyphSize = Style::baseGlyphSize,
                     .controlHeight = Style::controlHeightSm, .variant = ButtonVariant::Ghost,
                     .tooltip = std::move(tooltip), .minWidth = Style::controlHeightSm,
                     .onClick = std::move(action)});
}

inline std::unique_ptr<Label> caption(std::string text) {
  return ui::label({.text = std::move(text), .fontSize = Style::fontSizeCaption,
                    .color = colorSpecFromRole(ColorRole::OnSurfaceVariant), .maxLines = 3});
}

inline std::unique_ptr<Label> heading(std::string text) {
  return ui::label({.text = std::move(text), .fontSize = Style::fontSizeBody, .fontWeight = FontWeight::SemiBold,
                    .color = colorSpecFromRole(ColorRole::OnSurface), .maxLines = 2,
                    .ellipsize = TextEllipsize::End});
}

inline std::unique_ptr<Flex> card() {
  return ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm, .padding = Style::spaceMd,
                     .fill = colorSpecFromRole(ColorRole::SurfaceContainer), .styleRadius = Style::radiusLg});
}

inline std::unique_ptr<Flex> fact(std::string label, std::string value) {
  return ui::column({.align = FlexAlign::Stretch, .gap = 2.0F}, caption(std::move(label)),
                    ui::label({.text = std::move(value), .fontSize = Style::fontSizeBody,
                               .color = colorSpecFromRole(ColorRole::OnSurface), .maxLines = 4}));
}

inline void addFact(Flex& card, std::string label, std::string value) {
  if (!value.empty()) {
    card.addChild(fact(std::move(label), std::move(value)));
  }
}

inline std::string dateText(std::int64_t stamp, const char* format = "%x  %H:%M") {
  if (stamp <= 0) {
    return {};
  }
  std::string text;
  if (auto* time = g_date_time_new_from_unix_local(stamp)) {
    if (auto* formatted = g_date_time_format(time, format)) {
      text = formatted;
      g_free(formatted);
    }
    g_date_time_unref(time);
  }
  return text;
}

} // namespace veilleuse::widgets
