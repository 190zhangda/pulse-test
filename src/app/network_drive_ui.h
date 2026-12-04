// network_drive_ui.h - 设置 › 网络驱动器: the add/edit dialog behind the list rows
// (network_drive_login.h owns the data and the start-up sign-in).
#pragma once
#include <cstddef>
#include <windows.h>

namespace pulse {
struct AppState;

// index == SIZE_MAX adds a drive; otherwise edits that row (address, user name,
// password, whether it signs in at start). The password box is empty on edit:
// leaving it empty keeps the saved one.
void ShowNetworkDriveEditor(AppState& s, size_t index);
} // namespace pulse
