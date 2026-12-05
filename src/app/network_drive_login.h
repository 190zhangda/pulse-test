// network_drive_login.h - 网络驱动器: remote places that come back after a reboot.
//
// Windows forgets a mapped drive when the sign-in session ends unless its
// credentials are saved, so a share that needs a user name and password has to
// be signed in again every time (Explorer asks once per session). This store
// keeps the list the user entered - the address, the user name, an optional
// drive letter - and puts the password in Windows Credential Manager, never in
// its own json file.
//
// Three kinds of address are accepted:
//   \\host\share            an SMB share; signed in with WNetAddConnection2 and
//                           kept in the profile, so Explorer sees the drive.
//   ftp://[user@]host/path  the built-in FTP client (ftp_registry.h): the sign-in
//                           is handed to it, so the tab lists the server at once.
//   http(s)://host/path     WebDAV/HTTP: mapped with WNetAddConnection2 through
//                           the WebClient redirector, which is what Explorer does.
//
// Stored in <Pulse data dir>\network_drives.json; passwords only in the
// credential vault, under Pulse:NetworkDrive:<lower-case address>.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace pulse::app {

enum class NetworkDriveKind : uint8_t { Smb = 0, Ftp = 1, Http = 2 };

struct NetworkDriveEntry {
    std::wstring address;      // as normalized: \\host\share, ftp://host/path, https://host/path
    NetworkDriveKind kind = NetworkDriveKind::Smb;
    std::wstring user;         // empty: the Windows sign-in name (or anonymous FTP)
    wchar_t letter = 0;        // 0: the first free letter (SMB/HTTP only)
    bool auto_connect = true;  // sign in again at the next start
    // Filled in by the last attempt; not stored.
    DWORD last_error = 0;
    bool connected = false;
};

// A sign-in attempt's outcome for one entry.
struct NetworkDriveResult {
    std::wstring address;
    wchar_t letter = 0;
    DWORD error = 0;
    bool connected = false;  // true: the address is usable now (a drive letter or a live FTP sign-in)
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
    // password clears the saved credential. False when the address is not
    // something this store can sign in or the list is full, so the caller can
    // say why instead of closing silently.
    bool Upsert(size_t index, const NetworkDriveEntry& entry, const std::wstring& password);
    void Remove(size_t index);
    // The saved password for `address`, empty when there is none.
    std::wstring PasswordFor(const std::wstring& address) const;
    uint64_t Revision() const;

    // Records what the last attempt did, so the settings rows can say so.
    void NoteResults(const std::vector<NetworkDriveResult>& results);

    // Writes the list; the password never goes in the file.
    void Save();

private:
    NetworkDriveStore() = default;

    mutable std::mutex mu_;
    std::wstring file_;
    std::vector<NetworkDriveEntry> entries_;
    std::atomic<bool> enabled_{true};
    std::atomic<uint64_t> revision_{1};
};

// The normalized form of what the user typed, or empty when nothing usable is
// left. Accepts \\host\share, host\share, smb://, ftp://, ftps://, http://,
// https://, file://, \\?\UNC\, forward slashes and a mapped Z: letter. `kind`
// receives which of the three it is.
std::wstring NormalizeShareAddress(std::wstring_view raw, NetworkDriveKind* kind = nullptr);
// The full list is capped; the settings page says so when it is reached.
size_t MaxNetworkDrives();

// Signs every enabled entry in, on a worker thread, then posts
// WM_NETWORK_DRIVES_DONE with a std::vector<NetworkDriveResult>* in lParam
// (the window owns it). Nothing happens while the master switch is off or in
// an isolated test instance.
void StartNetworkDriveConnect(HWND owner);
// The blocking half, also used by 立即连接 in Settings.
std::vector<NetworkDriveResult> ConnectNetworkDrives();

// The first free drive letter (Z down to D), 0 when none is left.
wchar_t FirstFreeDriveLetter();

} // namespace pulse::app
