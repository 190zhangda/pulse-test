// network_drive_login.h - 网络驱动器: mapped shares that come back after a reboot.
//
// Windows forgets a mapped drive when the sign-in session ends unless its
// credentials are saved, so a share that needs a user name and password has to
// be signed in again every time (Explorer asks once per session). This store
// keeps the list the user entered - \\host\share, the user name, an optional
// drive letter - and puts the password in Windows Credential Manager, never in
// its own json file. At every start Pulse signs each enabled share in again
// with those credentials and asks Windows to keep the mapping in the profile
// (CONNECT_UPDATE_PROFILE), so Explorer and the rest of Windows see the drive
// for the whole session.
//
// Stored in <Pulse data dir>\network_drives.json; passwords only in the
// credential vault, under Pulse:NetworkDrive:<lower-case unc>.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace pulse::app {

struct NetworkDriveEntry {
    std::wstring unc;          // \\host\share (any case, kept as typed)
    std::wstring user;         // empty: the Windows sign-in name
    wchar_t letter = 0;        // 0: the first free letter
    bool auto_connect = true;  // sign in again at the next start
    // Filled in by the last attempt; not stored.
    DWORD last_error = 0;
    bool connected = false;
};

// A sign-in attempt's outcome for one entry.
struct NetworkDriveResult {
    std::wstring unc;
    wchar_t letter = 0;
    DWORD error = 0;
};

class NetworkDriveStore {
public:
    static NetworkDriveStore& Instance();

    // Reads `file` (missing: an empty list). Called once at start.
    void Load(const std::wstring& file);

    // The master switch: sign the entries in at every start.
    bool Enabled() const;
    void SetEnabled(bool on);

    std::vector<NetworkDriveEntry> Entries() const;
    // Adds (index == SIZE_MAX) or replaces one entry and its password. An empty
    // password clears the saved credential. False when the address is not a
    // share path or the list is full, so the caller can say why instead of
    // closing silently.
    bool Upsert(size_t index, const NetworkDriveEntry& entry, const std::wstring& password);
    void Remove(size_t index);
    // The saved password for `unc`, empty when there is none.
    std::wstring PasswordFor(const std::wstring& unc) const;
    uint64_t Revision() const;

    // Records what the last attempt did, so the settings rows can say so.
    void NoteResults(const std::vector<NetworkDriveResult>& results);

    // Writes the list; the password never goes in the file.
    void Save();
};

// "\\host\share" from what the user typed: a bare host becomes \\host, a
// "Z:\x" or "smb://host/share" style text is reduced to the share path, and
// slashes are accepted. Empty when nothing usable is left.
std::wstring NormalizeShareAddress(std::wstring_view raw);
// The full list is capped; the settings page says so when it is reached.
size_t MaxNetworkDrives();

private:
    NetworkDriveStore() = default;

    mutable std::mutex mu_;
    std::wstring file_;
    std::vector<NetworkDriveEntry> entries_;
    std::atomic<bool> enabled_{true};
    std::atomic<uint64_t> revision_{1};
};

// Signs every enabled entry in, on a worker thread, then posts
// WM_NETWORK_DRIVES_DONE with a std::vector<NetworkDriveResult>* in lParam
// (the window owns it). Nothing happens while the master switch is off or in
// an isolated test instance.
void StartNetworkDriveConnect(HWND owner);
// The blocking half, also used by 立即连接 in Settings. `progress` may be null.
std::vector<NetworkDriveResult> ConnectNetworkDrives();

// The first free drive letter (Z down to D), 0 when none is left.
wchar_t FirstFreeDriveLetter();

} // namespace pulse::app
