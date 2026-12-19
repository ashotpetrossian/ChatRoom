#pragma once

#include <cstdint>
#include <string>

namespace chat::gui {

// Spawns a detached sibling chat_client_gui window pre-configured to connect to host:port.
// Returns true on launch success, or false with error_out populated.
bool launch_client_window(
    const std::string& host,
    std::uint16_t port,
    const std::string& suggested_name,
    int cascade_index,
    std::string& error_out);

} // namespace chat::gui
