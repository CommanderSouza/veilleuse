#pragma once

#include "core/text_clipboard.h"
#include "wayland/wayland_extension.h"

#include <map>
#include <wayland-client.h>

class WaylandConnection;

namespace veilleuse {

class Clipboard final : public WaylandExtension, public TextClipboard {
public:
  explicit Clipboard(WaylandConnection& connection) : m_connection(connection) {}
  void start();
  void onGlobal(wl_registry*, std::uint32_t name, std::string_view interface, std::uint32_t) override;
  void releaseGlobals() override;

  std::optional<std::string> clipboardText() override;
  void setClipboardText(std::string text) override;
  void requestClipboardText(std::function<void(std::optional<std::string>)> callback) override;

private:
  void forgetOffer(wl_data_offer* offer);
  WaylandConnection& m_connection;
  wl_data_device_manager* m_manager = nullptr;
  wl_data_device* m_device = nullptr;
  wl_data_source* m_source = nullptr;
  wl_data_offer* m_selection = nullptr;
  std::map<wl_data_offer*, int> m_offers;
  std::string m_text;
};

} // namespace veilleuse
