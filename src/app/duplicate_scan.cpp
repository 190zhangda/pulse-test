#include "duplicate_scan.h"
#include "../ops/ops_manager.h"
#include "../common/path_utils.h"
#include "../fs/ftp_url.h"
#include "../common/runtime_log.h"

#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

namespace pulse::app {
namespace {

bool SamePath(const std::wstring& left, const std::wstring& right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

// A path as deletion compares it: no \\?\ prefix, backslashes only,
// no trailing separator, upper-cased the way CompareStringOrdinal ignores case.
std::wstring DeletedPathKey(const std::wstring& path) {
    std::wstring key = path::StripExtendedPathPrefix(path);
    std::replace(key.begin(), key.end(), L'/', L'\\');
    while (!key.empty() && key.back() == L'\\') key.pop_back();
    if (key.empty()) return key;
    std::wstring upper(key.size(), L'\0');
    const int length = static_cast<int>(key.size());
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, key.c_str(), length,
                      upper.data(), length, nullptr, nullptr, 0) == length)
        key.swap(upper);
    return key;
}

// Every deleted path at once: a file is covered when it or one of its
// folders is in the set (a case-insensitive ordinal match). Checking
// thousands of files against thousands of deleted paths pair by pair
// stalled the window.
class DeletedPaths {
public:
    explicit DeletedPaths(const std::vector<std::wstring>& paths) {
        keys_.reserve(paths.size());
        for (const auto& path : paths) {
            std::wstring key = DeletedPathKey(path);
            if (!key.empty()) keys_.insert(std::move(key));
        }
    }
    bool Covers(const std::wstring& file) const {
        if (keys_.empty() || file.empty()) return false;
        const std::wstring key = DeletedPathKey(file);
        if (keys_.contains(key)) return true;
        for (size_t i = key.size(); i-- > 1;)
            if (key[i] == L'\\' && keys_.contains(key.substr(0, i))) return true;
        return false;
    }

private:
    std::unordered_set<std::wstring> keys_;
};

// A name Windows made for a copy: "file (2).md", "file（3）.md",
// "file - Copy.md", "file 副本.md". A group that keeps one row keeps the
// original name when there is one, so a cleaned folder stays readable.
bool CopyName(const std::wstring& name) {
    // A short parenthesised number anywhere in the name: Explorer inserts it
    // before ".tar.gz" too. Four digits are usually a year, not a copy number.
    for (size_t i = 0; i < name.size(); ++i) {
        const wchar_t open = name[i];
        if (open != L'(' && open != L'（') continue;
        const wchar_t close = open == L'(' ? L')' : L'）';
        size_t end = i + 1;
        while (end < name.size() && std::iswdigit(name[end])) ++end;
        if (end > i + 1 && end - (i + 1) <= 3 && end < name.size() && name[end] == close)
            return true;
    }
    const size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
    while (!stem.empty() && std::iswspace(stem.back())) stem.pop_back();
    for (wchar_t& c : stem) c = static_cast<wchar_t>(std::towlower(c));
    static constexpr const wchar_t* kMarks[] = {L"副本", L"拷贝", L"复制",
                                                L" - copy", L"- copy", L"_copy", L" copy"};
    for (const wchar_t* mark : kMarks)
        if (stem.find(mark) != std::wstring::npos) return true;
    return false;
}

// The row a group keeps unless the user picks another: the original name
// first, then the newest, then the shorter path (stable for hard links, whose
// timestamps are identical).
bool BetterKeep(const DuplicateFile& left, const DuplicateFile& right) {
    const bool left_copy = CopyName(left.name);
    const bool right_copy = CopyName(right.name);
    if (left_copy != right_copy) return !left_copy;
    if (left.modified != right.modified) return left.modified > right.modified;
    if (left.path.size() != right.path.size()) return left.path.size() < right.path.size();
    return CompareStringOrdinal(left.path.c_str(), -1, right.path.c_str(), -1, TRUE) == CSTR_LESS_THAN;
}

} // namespace

uint64_t DuplicateScanSession::DefaultMinimumBytes(DuplicateScanScope scope) noexcept {
    return scope == DuplicateScanScope::Folder ? 1024ull : 1024ull * 1024ull;
}

std::wstring DuplicateScanSession::NormalizeDriveRoot(std::wstring root) {
    if (root.size() >= 2 && root[1] == L':') {
        wchar_t letter = root[0];
        if (letter >= L'a' && letter <= L'z')
            letter = static_cast<wchar_t>(letter - L'a' + L'A');
        root.assign(1, letter);
        root += L":\\";
    }
    return root;
}

std::vector<std::wstring> DuplicateScanSession::ResolveRoots(
    DuplicateScanScope scope, const std::wstring& folder, const std::wstring& drive,
    const std::vector<index::VolumeInfo>& volumes) {
    std::vector<std::wstring> roots;
    if (scope == DuplicateScanScope::Folder) {
        if (!folder.empty()) roots.push_back(folder);
        return roots;
    }
    if (scope == DuplicateScanScope::Drive) {
        const std::wstring root = NormalizeDriveRoot(drive);
        if (!root.empty()) roots.push_back(root);
        return roots;
    }
    for (const auto& volume : volumes) {
        if (volume.kind != index::VolumeKind::Fixed || volume.mount_point.empty()) continue;
        roots.push_back(NormalizeDriveRoot(volume.mount_point));
    }
    return roots;
}

void DuplicateScanSession::ResetResults() {
    ++result_epoch;
    scanning = false;
    completed = false;
    truncated = false;
    error = ERROR_SUCCESS;
    phase = index::ContentSearchPhase::Enumerating;
    scanned_files = 0;
    total_files = 0;
    scanned_bytes = 0;
    current_root.clear();
    files_per_second = 0;
    megabytes_per_second = 0;
    groups.clear();
    pending_groups_.clear();
    group_indices_.clear();
    invalidated_groups_.clear();
    speed_tick_ = {};
    speed_files_ = 0;
    speed_bytes_ = 0;
}

void DuplicateScanSession::SetFtpMapping(std::wstring source_root,
                                         std::wstring credentials,
                                         std::wstring local_root) {
    ftp_source_root = std::move(source_root);
    ftp_credentials = std::move(credentials);
    ftp_local_root = std::move(local_root);
}

void DuplicateScanSession::ClearFtpMapping() {
    ftp_source_root.clear();
    ftp_credentials.clear();
    ftp_local_root.clear();
}

std::wstring DuplicateScanSession::MapLocalToFtp(const std::wstring& raw) const {
    if (!IsFtpScan() || raw.empty()) return raw;
    // The local mirror is rooted at ftp_local_root; a hit below it maps to the
    // same subtree on the server. The scanner reports plain paths, but strip
    // the extended prefix anyway so a hit is never left looking local. Compare
    // case-insensitively (Windows paths) and keep the original
    // ftp_source_root, which carries the user name as it was typed.
    const std::wstring path = path::StripExtendedPathPrefix(raw);
    if (path.size() <= ftp_local_root.size()) return raw;
    if (CompareStringOrdinal(path.c_str(), static_cast<int>(ftp_local_root.size()),
                             ftp_local_root.c_str(), static_cast<int>(ftp_local_root.size()),
                             TRUE) != CSTR_EQUAL)
        return raw;
    const wchar_t separator = path[ftp_local_root.size()];
    if (separator != L'\\' && separator != L'/') return raw;
    std::wstring relative = path.substr(ftp_local_root.size() + 1);
    std::replace(relative.begin(), relative.end(), L'\\', L'/');
    fs::FtpUrl base;
    if (!fs::ParseFtpUrl(ftp_source_root, base)) return raw;
    base.path = fs::FtpJoinPath(base.path, relative);
    return fs::FtpCanonicalText(base);
}

void DuplicateScanSession::UpdateSpeed(const index::ContentSearchProgress& progress) {
    const auto now = std::chrono::steady_clock::now();
    if (speed_tick_.time_since_epoch().count() == 0 || phase != progress.phase) {
        speed_tick_ = now;
        speed_files_ = progress.scanned_files;
        speed_bytes_ = progress.scanned_bytes;
        if (phase != progress.phase) {
            files_per_second = 0;
            megabytes_per_second = 0;
        }
        return;
    }
    const double elapsed = std::chrono::duration<double>(now - speed_tick_).count();
    if (elapsed < 0.35) return;
    const double files = static_cast<double>(progress.scanned_files - speed_files_) / elapsed;
    const double megabytes =
        static_cast<double>(progress.scanned_bytes - speed_bytes_) / elapsed / (1024.0 * 1024.0);
    const double alpha = (std::min)(1.0, elapsed);
    files_per_second = files_per_second * (1.0 - 0.55 * alpha) + files * (0.55 * alpha);
    megabytes_per_second =
        megabytes_per_second * (1.0 - 0.55 * alpha) + megabytes * (0.55 * alpha);
    speed_tick_ = now;
    speed_files_ = progress.scanned_files;
    speed_bytes_ = progress.scanned_bytes;
}

void DuplicateScanSession::RebuildGroupIndex() {
    group_indices_.clear();
    group_indices_.reserve(groups.size());
    for (size_t index = 0; index < groups.size(); ++index)
        group_indices_[groups[index].id] = index;
}

void DuplicateScanSession::SortGroups() {
    std::sort(groups.begin(), groups.end(),
              [](const DuplicateGroup& left, const DuplicateGroup& right) {
                  if (left.size != right.size) return left.size > right.size;
                  return left.files.size() > right.files.size();
              });
    RebuildGroupIndex();
}

void DuplicateScanSession::AppendHits(const std::vector<index::ContentHit>& hits) {
    bool changed = false;
    for (const auto& hit : hits) {
        if (hit.group == 0 || invalidated_groups_.contains(hit.group)) continue;
        std::wstring display_path = MapLocalToFtp(hit.path);
        if (display_path != hit.path) {
            // Proves the mirror's local path made it back to the server's own spelling.
            diagnostics::runtime::TextEvent("ftp_scan_hit", {{"local", hit.path}},
                                            {{"mapped", 1}});
        }
        std::wstring display_name = hit.name.empty() ? display_path : hit.name;
        DuplicateFile file{std::move(display_path), std::move(display_name),
                           hit.size, hit.modified};
        const auto visible = group_indices_.find(hit.group);
        if (visible == group_indices_.end()) {
            const auto pending = pending_groups_.find(hit.group);
            if (pending == pending_groups_.end()) {
                pending_groups_.emplace(hit.group, std::move(file));
                continue;
            }
            DuplicateGroup group;
            group.id = hit.group;
            group.size = hit.size;
            group.files.push_back(std::move(pending->second));
            group.files.push_back(std::move(file));
            pending_groups_.erase(pending);
            std::sort(group.files.begin(), group.files.end(), BetterKeep);
            group_indices_[group.id] = groups.size();
            groups.push_back(std::move(group));
            changed = true;
            continue;
        }

        DuplicateGroup& group = groups[visible->second];
        group.files.push_back(std::move(file));
        std::sort(group.files.begin(), group.files.end(), BetterKeep);
        // The best row leads until the user picks one after the scan; keep
        // buttons are disabled while hits are still arriving.
        group.keep_index = 0;
        changed = true;
    }
    if (changed) ++result_epoch;
}

void DuplicateScanSession::ApplyUpdate(const index::ContentSearchProgress& progress,
                                       const std::vector<index::ContentHit>& hits) {
    if (progress.generation != generation) return;
    UpdateSpeed(progress);
    phase = progress.phase;
    scanned_files = progress.scanned_files;
    total_files = progress.total_files;
    scanned_bytes = progress.scanned_bytes;
    current_root = progress.current_root;
    truncated = progress.truncated;
    error = progress.error;
    if (!hits.empty()) {
        AppendHits(hits);
    }
    if (progress.done) {
        scanning = false;
        completed = true;
        SortGroups();
        ++result_epoch;
    }
}

void DuplicateScanSession::SetKeep(size_t group, size_t file) {
    if (group >= groups.size() || file >= groups[group].files.size()) return;
    if (groups[group].keep_index == file) return;
    groups[group].keep_index = file;
    ++result_epoch;
}

std::vector<std::wstring> DuplicateScanSession::FilesToDelete(size_t group) const {
    std::vector<std::wstring> paths;
    if (group >= groups.size()) return paths;
    const auto& item = groups[group];
    paths.reserve(item.files.size());
    for (size_t i = 0; i < item.files.size(); ++i) {
        if (i == item.keep_index) continue;
        paths.push_back(item.files[i].path);
    }
    return paths;
}

std::vector<std::wstring> DuplicateScanSession::AllFilesToDelete() const {
    std::vector<std::wstring> paths;
    for (size_t i = 0; i < groups.size(); ++i) {
        auto extra = FilesToDelete(i);
        paths.insert(paths.end(), extra.begin(), extra.end());
    }
    return paths;
}

// In an FTP scan the file paths in `groups` were mapped back to ftp:// URLs in
// AppendHits, so the extras are already what FtpOps Delete expects (canonical
// URLs, no password). These wrappers keep the deletion branch readable.
std::vector<std::wstring> DuplicateScanSession::FtpFilesToDelete(size_t group) const {
    return FilesToDelete(group);
}

std::vector<std::wstring> DuplicateScanSession::AllFtpFilesToDelete() const {
    return AllFilesToDelete();
}

bool DuplicateScanSession::BuildCleanupRequest(ops::OpRequest& request, size_t selected) const {
    request = {};
    if (scanning || (selected != SIZE_MAX && selected >= groups.size())) return false;
    request.type = ops::OpType::RecycleDelete;
    request.duplicate_cleanup = true;
    for (size_t index = 0; index < groups.size(); ++index) {
        if (selected != SIZE_MAX && index != selected) continue;
        const auto& group = groups[index];
        if (group.files.size() < 2 || group.keep_index >= group.files.size()) continue;
        const auto& kept = group.files[group.keep_index];
        ops::DuplicateCleanupGroup cleanup;
        cleanup.keeper = {kept.path, kept.size, kept.modified};
        for (size_t file = 0; file < group.files.size(); ++file) {
            if (file == group.keep_index) continue;
            const auto& extra = group.files[file];
            cleanup.extras.push_back({extra.path, extra.size, extra.modified});
            request.sources.push_back(extra.path);
        }
        request.duplicate_groups.push_back(std::move(cleanup));
    }
    return !request.sources.empty();
}

void DuplicateScanSession::RemoveDeleted(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    ++result_epoch;
    const DeletedPaths deleted(paths);
    for (auto& group : groups) {
        const std::wstring kept = group.keep_index < group.files.size()
            ? group.files[group.keep_index].path : std::wstring{};
        const bool keeper_deleted = deleted.Covers(kept);
        if (keeper_deleted) {
            // Do not silently replace the promised retained copy with an old
            // scan result. Only a new scan can make this group actionable again.
            invalidated_groups_.insert(group.id);
            group.files.clear();
            continue;
        }
        group.files.erase(std::remove_if(group.files.begin(), group.files.end(),
                                         [&](const DuplicateFile& file) {
                                             return deleted.Covers(file.path);
                                         }),
                          group.files.end());
        group.keep_index = 0;
        for (size_t index = 0; index < group.files.size(); ++index) {
            if (SamePath(group.files[index].path, kept)) {
                group.keep_index = index;
                break;
            }
        }
    }
    for (auto it = groups.begin(); it != groups.end();) {
        if (it->files.size() >= 2) {
            ++it;
            continue;
        }
        if (it->files.size() == 1)
            pending_groups_[it->id] = std::move(it->files.front());
        it = groups.erase(it);
    }
    for (auto it = pending_groups_.begin(); it != pending_groups_.end();) {
        if (deleted.Covers(it->second.path)) {
            invalidated_groups_.insert(it->first);
            it = pending_groups_.erase(it);
        } else ++it;
    }
    SortGroups();
}

size_t DuplicateScanSession::ExtraCount() const {
    size_t count = 0;
    for (const auto& group : groups) {
        if (group.files.size() > 1) count += group.files.size() - 1;
    }
    return count;
}

} // namespace pulse::app
