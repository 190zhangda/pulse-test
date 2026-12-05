#include "network_drive_login.h"
#include "app_messages.h"
#include "ftp_registry.h"
#include "session.h"

#include "../common/json_utils.h"
#include "../common/utf8_file.h"
#include "../common/runtime_log.h"
#include "../common/async_file_writer.h"
#include "../fs/ftp_url.h"

#include <wincred.h>
#include <winnetwk.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace pulse::app {
namespace {

constexpr wchar_t kCredTargetPrefix[] = L"Pulse:NetworkDrive:";

std::wstring Folded(std::wstring_view text) {
    std::wstring out(text);
    if (!out.empty()) CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

std::wstring Trimmed(std::wstring_view text) {
    size_t first = 0, last = text.size();
    auto space = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (first < last && space(text[first])) ++first;
    while (last > first && space(text[last - 1])) --last;
    return std::wstring(text.substr(first, last - first));
}

// "\\host\share" exactly; the caller normalizes what the user typed first.
std::wstring NormalizeUnc(std::wstring_view raw) {
    std::wstring path = Trimmed(raw);
    for (auto& c : path) if (c == L'/') c = L'\\';
    while (path.size() > 2 && path.back() == L'\\') path.pop_back();
    if (path.size() < 5 || path.compare(0, 2, L"\\\\") != 0) return {};
    const size_t slash = path.find(L'\\', 2);
    if (slash == std::wstring::npos || slash + 1 >= path.size()) return {};
    return path;
}

// "scheme://" in any case, the scheme written back lower-case.
bool SplitScheme(std::wstring_view text, std::wstring& scheme, std::wstring& rest) {
    const size_t at = text.find(L"://");
    if (at == std::wstring_view::npos || at == 0) return false;
    scheme = Folded(text.substr(0, at));
    rest = std::wstring(text.substr(at + 3));
    return true;
}

// http(s) and ftp(s) keep their scheme; the text after it is left alone so the
// server's own spelling survives.
bool IsWebOrFtpScheme(std::wstring_view scheme) {
    return scheme == L"http" || scheme == L"https" || scheme == L"ftp" || scheme == L"ftps";
}

// An ftp:// address without credentials (the password never goes into the
// stored text) in the form ftp_url.h parses.
std::wstring CanonicalFtpText(std::wstring_view scheme, std::wstring_view rest) {
    fs::FtpUrl url;
    if (!fs::ParseFtpUrl(std::wstring(scheme) + L"://" + std::wstring(rest), url)) return {};
    url.user.clear();
    url.password.clear();
    url.port = scheme == L"ftps" ? 990 : 21;
    std::wstring text = fs::FtpCanonicalText(url);
    if (scheme == L"ftps" && text.compare(0, 6, L"ftp://") == 0) text = L"ftps" + text.substr(3);
    return text;
}

std::wstring CanonicalHttpText(std::wstring_view scheme, std::wstring_view rest) {
    std::wstring host_path(rest);
    // user:password@ goes: the credentials live in the credential vault.
    const size_t slash = host_path.find_first_of(L"/\\");
    const std::wstring authority = host_path.substr(0, slash);
    const size_t at = authority.rfind(L'@');
    if (at != std::wstring::npos) host_path.erase(0, at + 1);
    for (auto& c : host_path) if (c == L'\\') c = L'/';
    while (host_path.size() > 1 && host_path.back() == L'/') host_path.pop_back();
    if (host_path.empty()) return {};
    return std::wstring(scheme) + L"://" + host_path;
}

// The user name typed into an address ("ftp://me@host/x"), if any.
std::wstring UserFromAddress(std::wstring_view address) {
    const size_t scheme = address.find(L"://");
    const size_t start = scheme == std::wstring_view::npos ? 0 : scheme + 3;
    const size_t slash = address.find_first_of(L"/\\", start);
    const std::wstring_view authority = address.substr(start, slash == std::wstring_view::npos
                                                                  ? std::wstring_view::npos
                                                                  : slash - start);
    const size_t at = authority.rfind(L'@');
    return at == std::wstring_view::npos ? std::wstring() : std::wstring(authority.substr(0, at));
}

std::wstring CredTarget(const std::wstring& address) { return kCredTargetPrefix + Folded(address); }

bool WriteCredential(const std::wstring& address, const std::wstring& user, const std::wstring& password) {
    const std::wstring target = CredTarget(address);
    if (password.empty()) {
        CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0);
        return true;
    }
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<wchar_t*>(target.c_str());
    cred.UserName = const_cast<wchar_t*>(user.c_str());
    cred.CredentialBlobSize = static_cast<DWORD>(password.size() * sizeof(wchar_t));
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(password.c_str()));
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;  // survives a reboot
    return CredWriteW(&cred, 0) != FALSE;
}

std::wstring ReadCredentialPassword(const std::wstring& address) {
    const std::wstring target = CredTarget(address);
    PCREDENTIALW cred = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &cred) || !cred) return {};
    std::wstring password;
    if (cred->CredentialBlobSize >= sizeof(wchar_t))
        password.assign(reinterpret_cast<const wchar_t*>(cred->CredentialBlob),
                        cred->CredentialBlobSize / sizeof(wchar_t));
    CredFree(cred);
    return password;
}

// Windows may remember this share's own credentials under the server's name;
// those go too when an entry goes, so the drive does not silently come back.
void ForgetServerCredential(const std::wstring& address, const std::wstring& user) {
    std::wstring host;
    if (address.compare(0, 2, L"\\\\") == 0) {
        const size_t slash = address.find(L'\\', 2);
        if (slash != std::wstring::npos) host = address.substr(2, slash - 2);
    } else {
        const size_t scheme = address.find(L"://");
        if (scheme != std::wstring::npos) {
            const size_t start = scheme + 3;
            const size_t slash = address.find(L'/', start);
            host = address.substr(start, slash == std::wstring::npos ? std::wstring::npos : slash - start);
            const size_t at = host.rfind(L'@');
            if (at != std::wstring::npos) host.erase(0, at + 1);
        }
    }
    if (host.empty()) return;
    for (const DWORD type : {CRED_TYPE_DOMAIN_PASSWORD, CRED_TYPE_GENERIC}) {
        if (!user.empty()) {
            const std::wstring target = host + L"\\" + user;
            CredDeleteW(target.c_str(), type, 0);
        }
        CredDeleteW(host.c_str(), type, 0);
    }
}

const wchar_t* KindName(NetworkDriveKind kind) {
    switch (kind) {
    case NetworkDriveKind::Ftp: return L"ftp";
    case NetworkDriveKind::Http: return L"http";
    default: return L"smb";
    }
}

NetworkDriveKind KindFromName(const std::wstring& name) {
    if (name == L"ftp") return NetworkDriveKind::Ftp;
    if (name == L"http") return NetworkDriveKind::Http;
    return NetworkDriveKind::Smb;
}

std::wstring SerializeAll(const std::vector<NetworkDriveEntry>& entries) {
    std::wstring out = L"{\n  \"version\": 2,\n  \"drives\": [";
    bool first = true;
    for (const auto& entry : entries) {
        out += first ? L"\n    {" : L",\n    {";
        first = false;
        out += L"\n      \"address\": \"";
        json::Escape(entry.address, out);
        out += L"\",\n      \"kind\": \"";
        out += KindName(entry.kind);
        out += L"\",\n      \"user\": \"";
        json::Escape(entry.user, out);
        out += L"\",\n      \"letter\": \"";
        if (entry.letter) out += entry.letter;
        out += entry.auto_connect ? L"\",\n      \"auto\": true\n    }" : L"\",\n      \"auto\": false\n    }";
    }
    out += first ? L"]\n}\n" : L"\n  ]\n}\n";
    return out;
}

}  // namespace

std::wstring NormalizeShareAddress(std::wstring_view raw, NetworkDriveKind* kind) {
    std::wstring text = Trimmed(raw);
    if (text.empty()) return {};
    auto assign_kind = [kind](NetworkDriveKind value) {
        if (kind) *kind = value;
    };

    // A mapped drive letter ("Z:\", "Z:") names a share we cannot read back
    // without asking the network; take what Windows already mapped for it.
    if (text.size() >= 2 && text[1] == L':') {
        const std::wstring local = text.substr(0, 2);
        wchar_t remote[520]{};
        DWORD size = 520;
        if (WNetGetConnectionW(local.c_str(), remote, &size) == NO_ERROR) {
            const std::wstring unc = NormalizeUnc(remote);
            if (!unc.empty()) {
                assign_kind(NetworkDriveKind::Smb);
                return unc;
            }
        }
        return {};
    }

    std::wstring scheme, rest;
    if (SplitScheme(text, scheme, rest)) {
        if (scheme == L"smb" || scheme == L"cifs") {
            text = rest;
        } else if (IsWebOrFtpScheme(scheme)) {
            // "ftp://me:secret@host/x" would put the password in the saved text.
            const size_t slash = rest.find_first_of(L"/\\");
            const std::wstring authority = rest.substr(0, slash);
            if (authority.find(L':') != std::wstring::npos &&
                authority.find(L']') == std::wstring::npos &&
                authority.find(L'@') != std::wstring::npos) {
                const size_t at = authority.rfind(L'@');
                const std::wstring host = authority.substr(at + 1);
                rest = host + (slash == std::wstring::npos ? std::wstring() : rest.substr(slash));
            }
            if (scheme == L"ftp" || scheme == L"ftps") {
                const std::wstring canonical = CanonicalFtpText(scheme, rest);
                if (canonical.empty()) return {};
                assign_kind(NetworkDriveKind::Ftp);
                return canonical;
            }
            const std::wstring canonical = CanonicalHttpText(scheme, rest);
            if (canonical.empty()) return {};
            assign_kind(NetworkDriveKind::Http);
            return canonical;
        } else if (scheme == L"file") {
            text = rest;
        } else {
            return {};  // an address we cannot sign in (ssh, sftp, ...)
        }
    }

    if (text.size() > 8 && text.compare(0, 8, L"\\\\?\\UNC\\") == 0) text = L"\\\\" + text.substr(8);
    else if (text.size() > 4 && text.compare(0, 4, L"\\\\?\\") == 0) text = text.substr(4);
    for (auto& c : text) if (c == L'/') c = L'\\';
    while (!text.empty() && text.front() == L'\\') text.erase(text.begin());
    // "host\share" typed without the leading backslashes is the common case.
    const std::wstring unc = NormalizeUnc(L"\\\\" + text);
    if (unc.empty()) return {};
    assign_kind(NetworkDriveKind::Smb);
    return unc;
}

size_t MaxNetworkDrives() { return 32; }

wchar_t FirstFreeDriveLetter() {
    const DWORD mask = GetLogicalDrives();
    for (int letter = 'Z'; letter >= 'D'; --letter) {
        if ((mask & (1u << (letter - 'A'))) == 0) return static_cast<wchar_t>(letter);
    }
    return 0;
}

NetworkDriveStore& NetworkDriveStore::Instance() {
    static NetworkDriveStore store;
    return store;
}

void NetworkDriveStore::Load(const std::wstring& file) {
    std::vector<NetworkDriveEntry> loaded;
    bool enabled = true;
    std::wstring text;
    if (ReadUtf8File(file, text)) {
        enabled = json::ExtractBool(text, L"enabled", true);
        const std::wstring array = json::ExtractArray(text, L"drives");
        size_t pos = 0;
        while (pos < array.size() && loaded.size() < MaxNetworkDrives()) {
            const size_t open = array.find(L'{', pos);
            if (open == std::wstring::npos) break;
            size_t depth = 0, end = open;
            bool quoted = false;
            for (; end < array.size(); ++end) {
                const wchar_t c = array[end];
                if (c == L'"' && (end == 0 || array[end - 1] != L'\\')) quoted = !quoted;
                if (quoted) continue;
                if (c == L'{') {
                    ++depth;
                } else if (c == L'}') {
                    if (--depth == 0) { ++end; break; }
                }
            }
            const std::wstring object = array.substr(open, end - open);
            NetworkDriveEntry entry;
            // version 1 wrote "unc"; version 2 writes "address" and "kind".
            const std::wstring stored_kind = json::ExtractString(object, L"kind");
            NetworkDriveKind kind = NetworkDriveKind::Smb;
            const std::wstring raw_address = json::ExtractString(object, L"address").empty()
                ? json::ExtractString(object, L"unc")
                : json::ExtractString(object, L"address");
            entry.address = NormalizeShareAddress(raw_address, &kind);
            entry.kind = stored_kind.empty() ? kind : KindFromName(stored_kind);
            entry.user = Trimmed(json::ExtractString(object, L"user"));
            if (entry.user.empty()) entry.user = UserFromAddress(entry.address);
            entry.auto_connect = json::ExtractBool(object, L"auto", true);
            const std::wstring letter = Trimmed(json::ExtractString(object, L"letter"));
            if (!letter.empty()) {
                const wchar_t c = static_cast<wchar_t>(towupper(letter[0]));
                if (c >= L'D' && c <= L'Z') entry.letter = c;
            }
            if (!entry.address.empty()) loaded.push_back(std::move(entry));
            pos = end;
        }
    }
    std::lock_guard<std::mutex> lock(mu_);
    file_ = file;
    entries_ = std::move(loaded);
    enabled_.store(enabled, std::memory_order_relaxed);
    revision_.fetch_add(1, std::memory_order_relaxed);
}

bool NetworkDriveStore::Enabled() const { return enabled_.load(std::memory_order_relaxed); }

void NetworkDriveStore::SetEnabled(bool on) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (enabled_.load(std::memory_order_relaxed) == on) return;
        enabled_.store(on, std::memory_order_relaxed);
        revision_.fetch_add(1, std::memory_order_relaxed);
    }
    Save();
}

std::vector<NetworkDriveEntry> NetworkDriveStore::Entries() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_;
}

bool NetworkDriveStore::Upsert(size_t index, const NetworkDriveEntry& entry_in,
                               const std::wstring& password) {
    NetworkDriveEntry entry = entry_in;
    NetworkDriveKind kind = entry.kind;
    entry.address = NormalizeShareAddress(entry.address, &kind);
    if (entry.address.empty()) return false;
    entry.kind = kind;
    entry.user = Trimmed(entry.user);
    if (entry.user.empty()) entry.user = UserFromAddress(entry.address);
    std::wstring removed_address, removed_user;
    bool replaced = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // The same address twice would sign in twice; treat it as an edit.
        size_t target = index;
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (Folded(entries_[i].address) == Folded(entry.address)) { target = i; break; }
        }
        if (target < entries_.size()) {
            removed_address = entries_[target].address;
            removed_user = entries_[target].user;
            replaced = true;
            entries_[target] = entry;
        } else {
            if (entries_.size() >= MaxNetworkDrives()) return false;
            entries_.push_back(entry);
        }
        revision_.fetch_add(1, std::memory_order_relaxed);
    }
    if (replaced && Folded(removed_address) != Folded(entry.address)) {
        WriteCredential(removed_address, removed_user, L"");
        ForgetServerCredential(removed_address, removed_user);
    }
    if (!WriteCredential(entry.address, entry.user, password)) {
        diagnostics::runtime::Event("network_drive_credential_failed",
                                    {{"error", static_cast<uint64_t>(GetLastError())}});
    }
    Save();
    return true;
}

void NetworkDriveStore::Remove(size_t index) {
    std::wstring address, user;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (index >= entries_.size()) return;
        address = entries_[index].address;
        user = entries_[index].user;
        entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(index));
        revision_.fetch_add(1, std::memory_order_relaxed);
    }
    WriteCredential(address, user, L"");
    ForgetServerCredential(address, user);
    Save();
}

std::wstring NetworkDriveStore::PasswordFor(const std::wstring& address) const {
    for (const auto& entry : Entries()) {
        if (Folded(entry.address) == Folded(address)) return ReadCredentialPassword(entry.address);
    }
    return {};
}

uint64_t NetworkDriveStore::Revision() const { return revision_.load(std::memory_order_relaxed); }

void NetworkDriveStore::NoteResults(const std::vector<NetworkDriveResult>& results) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& entry : entries_) {
        for (const auto& result : results) {
            if (Folded(result.address) != Folded(entry.address)) continue;
            entry.last_error = result.error;
            entry.connected = result.connected;
            if (result.letter) entry.letter = result.letter;
            break;
        }
    }
    revision_.fetch_add(1, std::memory_order_relaxed);
}

void NetworkDriveStore::Save() {
    std::wstring file, json;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (file_.empty()) return;
        file = file_;
        json = SerializeAll(entries_);
    }
    GlobalAsyncFileWriter().Flush();
    if (!WriteUtf8FileAtomic(file, json))
        diagnostics::runtime::Event("network_drive_save_failed",
                                    {{"error", static_cast<uint64_t>(GetLastError())}});
}

namespace {

// The drive letter to use: the entry's own when it is still free or already
// this address, else the first free one.
wchar_t LetterFor(const NetworkDriveEntry& entry) {
    if (entry.letter) {
        const std::wstring local = std::wstring(1, entry.letter) + L":";
        wchar_t existing[520]{};
        DWORD size = 520;
        if (WNetGetConnectionW(local.c_str(), existing, &size) != NO_ERROR ||
            _wcsicmp(existing, entry.address.c_str()) == 0)
            return entry.letter;
    }
    return FirstFreeDriveLetter();
}

// WNetAddConnection2 for an SMB share or an http(s) WebDAV folder.
DWORD ConnectThroughNetwork(const NetworkDriveEntry& entry, wchar_t letter, std::wstring& out_letter) {
    const std::wstring local = std::wstring(1, letter) + L":";
    NETRESOURCEW resource{};
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpLocalName = const_cast<wchar_t*>(local.c_str());
    resource.lpRemoteName = const_cast<wchar_t*>(entry.address.c_str());
    const std::wstring password = ReadCredentialPassword(entry.address);
    DWORD error = WNetAddConnection2W(&resource,
                                      password.empty() ? nullptr : password.c_str(),
                                      entry.user.empty() ? nullptr : entry.user.c_str(),
                                      CONNECT_UPDATE_PROFILE);
    // ERROR_ALREADY_ASSIGNED with the same remote name means it is up.
    if (error == ERROR_ALREADY_ASSIGNED) {
        wchar_t existing[520]{};
        DWORD size = 520;
        if (WNetGetConnectionW(local.c_str(), existing, &size) == NO_ERROR &&
            _wcsicmp(existing, entry.address.c_str()) == 0)
            error = NO_ERROR;
    }
    if (error == NO_ERROR) out_letter = local;
    return error;
}

// FTP has no drive letter: the built-in client (ftp_registry.h) is told the
// credentials, so a tab on that server lists without asking again.
DWORD ConnectThroughFtp(const NetworkDriveEntry& entry) {
    fs::FtpUrl url;
    if (!fs::ParseFtpUrl(entry.address, url)) return ERROR_INVALID_NAME;
    url.user = entry.user;
    url.password = ReadCredentialPassword(entry.address);
    FtpRegistry::Instance().Remember(url);
    // Listing the root proves the sign-in works, which is what the row shows.
    std::vector<fs::DirEntry> entries;
    const FtpError error = FtpRegistry::Instance().ListFolder(
        entry.address, entries, [] { return false; });
    switch (error) {
    case FtpError::None: return NO_ERROR;
    case FtpError::Auth: return ERROR_LOGON_FAILURE;
    case FtpError::Denied: return ERROR_ACCESS_DENIED;
    case FtpError::NotFound: return ERROR_PATH_NOT_FOUND;
    case FtpError::BadUrl: return ERROR_INVALID_NAME;
    case FtpError::Timeout: return ERROR_TIMEOUT;
    case FtpError::Cancelled: return ERROR_CANCELLED;
    case FtpError::Network: return ERROR_NETWORK_UNREACHABLE;
    }
    return ERROR_NOT_SUPPORTED;
}

}  // namespace

std::vector<NetworkDriveResult> ConnectNetworkDrives() {
    std::vector<NetworkDriveResult> results;
    auto& store = NetworkDriveStore::Instance();
    if (!store.Enabled()) return results;
    for (const auto& entry : store.Entries()) {
        if (!entry.auto_connect) continue;
        NetworkDriveResult result;
        result.address = entry.address;
        if (entry.kind == NetworkDriveKind::Ftp) {
            // No drive letter: the FTP client holds the sign-in for this session.
            result.error = ConnectThroughFtp(entry);
            result.connected = result.error == NO_ERROR;
            results.push_back(std::move(result));
            continue;
        }
        const wchar_t letter = LetterFor(entry);
        if (!letter) {
            result.error = ERROR_NO_MORE_ITEMS;
            results.push_back(std::move(result));
            continue;
        }
        std::wstring local;
        result.error = ConnectThroughNetwork(entry, letter, local);
        result.connected = result.error == NO_ERROR;
        result.letter = result.connected ? letter : 0;
        results.push_back(std::move(result));
    }
    store.NoteResults(results);
    return results;
}

void StartNetworkDriveConnect(HWND owner) {
    auto& store = NetworkDriveStore::Instance();
    if (!owner || !store.Enabled() || store.Entries().empty()) return;
    std::thread([owner] {
        auto* results = new std::vector<NetworkDriveResult>(ConnectNetworkDrives());
        if (!PostMessageW(owner, WM_NETWORK_DRIVES_DONE, 0, reinterpret_cast<LPARAM>(results)))
            delete results;
    }).detach();
}

}  // namespace pulse::app
