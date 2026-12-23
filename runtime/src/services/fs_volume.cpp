// SPDX-License-Identifier: GPL-3.0-or-later
// Host-folder volumes for fsp-srv; see fs_volume.h for the model. The journal idea (committed folder, copy-on-write work folder,
// tombstones, commit decided by one rename) is from smo-recomp runtime/fs/nnfs.c (GPL-3.0); the code is new.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "fs_volume.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <utility>

#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

namespace {

std::atomic<int> g_crash_point{0};

stdfs::path u8(const std::string& s) { return stdfs::u8path(s); }
std::string to_u8(const stdfs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string rel_of(const std::string& path) { return path.size() > 1 ? path.substr(1) : std::string(); }

std::string parent_of(const std::string& path) {
    const size_t i = path.rfind('/');
    return i == 0 || i == std::string::npos ? std::string("/") : path.substr(0, i);
}

struct JournalWrites {
    std::mutex mu;
    bool decided = false;
    uint64_t round = 0;     // one higher after each commit
};

// Positioned I/O on a Win32 handle (several threads may call it at once).
class HostFile final : public VFile {
public:
    HostFile(HANDLE h, uint32_t mode, std::shared_ptr<JournalWrites> journal)
        : h_(h), mode_(mode), journal_(std::move(journal)), round_(journal_ ? journal_->round : 0) {}
    ~HostFile() override {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    uint32_t read(int64_t offset, void* dst, uint64_t size, uint64_t* got) override {
        *got = 0;
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeRead)) return rc::kReadNotPermitted;
        uint8_t* d = static_cast<uint8_t*>(dst);
        if (!mem::heap_touch(reinterpret_cast<uint64_t>(d), size)) return rc::kGenericFailure;   // [memory] heap_lazy_commit
        const mem::ww::OsWriteScope ws(d, size);   // ReadFile fails on a page the write tracker made read-only
        while (size) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
            DWORD n = 0;
            if (!ReadFile(h_, d, chunk, &n, &ov)) {
                if (GetLastError() == ERROR_HANDLE_EOF) break;
                return rc::kGenericFailure;
            }
            if (n == 0) break;
            *got += n;
            d += n;
            offset += n;
            size -= n;
            if (n < chunk) break;
        }
        return 0;
    }
    uint32_t write(int64_t offset, const void* src, uint64_t size) override {
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        const uint8_t* s = static_cast<const uint8_t*>(src);
        // [memory] heap_lazy_commit. Before the journal lock: short of memory this can wait for seconds, and commit() needs that lock.
        if (!mem::heap_touch(reinterpret_cast<uint64_t>(s), size)) return rc::kGenericFailure;
        auto lock = lock_journal();
        if (journal_ && (journal_->decided || journal_->round != round_)) return rc::kTargetLocked;
        int64_t cur = 0;
        get_size(&cur);
        if (static_cast<uint64_t>(offset) + size > static_cast<uint64_t>(cur) && !(mode_ & kModeAppend)) return rc::kNoAppend;
        const mem::ww::OsReadScope rs(s, size);   // WriteFile fails on a page the write tracker guarded (a deferred GPU result)
        while (size) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
            DWORD n = 0;
            if (!WriteFile(h_, s, chunk, &n, &ov) || n == 0) return rc::kGenericFailure;
            s += n;
            offset += n;
            size -= n;
        }
        return 0;
    }
    uint32_t flush() override { return (mode_ & kModeWrite) ? (FlushFileBuffers(h_) ? 0 : rc::kGenericFailure) : 0; }
    uint32_t set_size(int64_t size) override {
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        if (size < 0) return rc::kOutOfRange;
        auto lock = lock_journal();
        if (journal_ && (journal_->decided || journal_->round != round_)) return rc::kTargetLocked;
        std::lock_guard<std::mutex> lk(size_mu_);
        LARGE_INTEGER li;
        li.QuadPart = size;
        if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN) || !SetEndOfFile(h_)) return rc::kGenericFailure;
        return 0;
    }
    uint32_t get_size(int64_t* size) override {
        LARGE_INTEGER li;
        if (!GetFileSizeEx(h_, &li)) return rc::kGenericFailure;
        *size = li.QuadPart;
        return 0;
    }

private:
    std::unique_lock<std::mutex> lock_journal() const {
        if (journal_) return std::unique_lock<std::mutex>(journal_->mu);
        return {};
    }
    HANDLE h_;
    uint32_t mode_;
    std::shared_ptr<JournalWrites> journal_;
    const uint64_t round_;      // a commit moves the file into the committed folder: this handle must not write there
    std::mutex size_mu_;
};

HANDLE open_host(const stdfs::path& p, bool write, DWORD disposition) {
    return CreateFileW(p.c_str(), write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// A virus scanner, a backup or a cloud drive holds a file for a moment. That must not cost the player a save: `attempt` (0: done, else the
// Windows error) runs again for up to a second.
bool busy_error(DWORD e) {
    return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_USER_MAPPED_FILE;
}

template <class F>
DWORD while_busy(F&& attempt) {
    for (int i = 0;; ++i) {
        const DWORD e = attempt();
        if (!e || !busy_error(e) || i >= 20) return e;
        Sleep(50);
    }
}

// The same for the std::filesystem calls: `attempt` sets the error code.
template <class F>
bool fs_while_busy(std::error_code& ec, F&& attempt) {
    while_busy([&]() -> DWORD {
        ec.clear();
        attempt(ec);
        return ec ? static_cast<DWORD>(ec.value()) : 0;
    });
    return !ec;
}

// Hands the contents of a file to `take` piece by piece, after waiting for a program that holds it. 0, or the Windows error.
template <class F>
DWORD read_through(const stdfs::path& path, F&& take) {
    HANDLE h = INVALID_HANDLE_VALUE;
    if (const DWORD e = while_busy([&]() -> DWORD {
            h = open_host(path, false, OPEN_EXISTING);
            return h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        }))
        return e;
    std::vector<char> piece(0x10000);
    DWORD e = 0;
    for (DWORD n = 0;;) {
        if (!ReadFile(h, piece.data(), static_cast<DWORD>(piece.size()), &n, nullptr)) {
            e = GetLastError();
            break;
        }
        if (!n) break;
        take(piece.data(), static_cast<size_t>(n));
    }
    CloseHandle(h);
    return e;
}

// A number for the contents of a file (FNV-1a, 64 bits): tells a staged file that was moved into place from the older file it replaces.
DWORD content_check(const stdfs::path& path, uint64_t* check) {
    uint64_t h = 0xcbf29ce484222325ull;
    const DWORD e = read_through(path, [&h](const char* p, size_t n) {
        for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(p[i])) * 0x100000001b3ull;
    });
    *check = h;
    return e;
}

std::string hex16(uint64_t v) {
    char s[17];
    std::snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(v));
    return s;
}

// 0, or the Windows error.
DWORD flush_path(const stdfs::path& path) {
    return while_busy([&]() -> DWORD {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return GetLastError();
        const DWORD e = FlushFileBuffers(h) ? 0 : GetLastError();
        CloseHandle(h);
        return e;
    });
}

bool pid_alive(DWORD pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

bool parse_pid(const std::string& s, DWORD* pid) {
    if (s.empty() || (s.size() > 1 && s[0] == '0')) return false;
    uint64_t value = 0;
    for (const unsigned char c : s) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > MAXDWORD) return false;
    }
    if (!value) return false;
    *pid = static_cast<DWORD>(value);
    return true;
}

stdfs::path work_for(const stdfs::path& root, DWORD pid) {
    return stdfs::path(root.string() + ".work." + std::to_string(pid));
}

// A mutex shared by every process that opens the same save folder: commit and recovery do not interleave.
class RootLock {
public:
    explicit RootLock(const std::string& root) {
        size_t h = std::hash<std::string>{}(root);
        wchar_t name[64];
        std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(h));
        m_ = CreateMutexW(nullptr, FALSE, name);
        if (m_) WaitForSingleObject(m_, INFINITE);
    }
    ~RootLock() {
        if (m_) {
            ReleaseMutex(m_);
            CloseHandle(m_);
        }
    }

private:
    HANDLE m_ = nullptr;
};

constexpr int kInvalidMarker = -2, kFinishedInPart = -3;

struct MarkerOp {
    char kind = 0;
    std::string name;
    stdfs::path relative;
    uint64_t check = 0;         // F records of version three: content_check() of the staged file
};

struct MarkerPlan {
    stdfs::path work;
    std::vector<MarkerOp> ops;
    bool checked = false;       // version three
};

// Marker paths use one portable spelling. In particular, rejecting backslashes, drive prefixes, empty/dot components and names that
// Win32 aliases by trimming prevents a rooted or parent-relative operand from being reinterpreted after validation.
bool marker_relative(const std::string& arg, stdfs::path* out) {
    if (arg.empty() || arg.size() > 0x300 || arg.front() == '/' || arg.back() == '/') return false;
    size_t first = 0;
    for (size_t i = 0; i <= arg.size(); ++i) {
        if (i < arg.size()) {
            const unsigned char c = static_cast<unsigned char>(arg[i]);
            if (c == '\\' || c < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
            if (c != '/') continue;
        }
        const std::string part = arg.substr(first, i - first);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ') return false;
        first = i + 1;
    }
    try {
        *out = u8(arg);
    } catch (...) {
        return false;
    }
    return out->is_relative() && !out->has_root_name() && !out->has_root_directory();
}

enum class HostPathState { kSafe, kMissing, kReparse, kUnavailable };

HostPathState host_path_state(const stdfs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? HostPathState::kMissing : HostPathState::kUnavailable;
    }
    // Junctions and symbolic links lead somewhere else. A file that a cloud drive keeps, or a deduplicated one, has the reparse attribute as
    // well, and is an ordinary file of this folder.
    // The kind is asked for only with that attribute: a drive without reparse points (FAT32, exFAT) does not know the question.
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    bool leads_away = false;
    if (ok && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO tag{};
        leads_away = !GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) || IsReparseTagNameSurrogate(tag.ReparseTag);
    }
    CloseHandle(h);
    if (!ok) return HostPathState::kUnavailable;
    return leads_away ? HostPathState::kReparse : HostPathState::kSafe;
}

// Check each existing component without following that component when it is opened. A missing tail is safe for create/idempotent
// operations; an inaccessible path fails closed. Callers repeat this immediately before every filesystem mutation.
int check_marker_path(const stdfs::path& base, const stdfs::path& relative, bool base_must_exist) {
    HostPathState state = host_path_state(base);
    if (base_must_exist && state == HostPathState::kMissing) return -1;
    stdfs::path current = base;
    for (const stdfs::path& part : relative) {
        if (state != HostPathState::kSafe) break;
        current /= part;
        state = host_path_state(current);
    }
    if (state == HostPathState::kReparse) return kInvalidMarker;
    return state == HostPathState::kUnavailable ? -1 : 0;
}

bool legacy_work(const std::string& raw, const stdfs::path& root, stdfs::path* work) {
    stdfs::path candidate;
    try {
        candidate = u8(raw);
    } catch (...) {
        return false;
    }
    if (candidate.parent_path() != root.parent_path()) return false;
    const std::string prefix = to_u8(root.filename()) + ".work.";
    const std::string name = to_u8(candidate.filename());
    if (name.rfind(prefix, 0) != 0) return false;
    DWORD pid = 0;
    if (!parse_pid(name.substr(prefix.size()), &pid)) return false;
    *work = work_for(root, pid);
    return candidate == *work;
}

bool parse_marker(std::istream& in, const stdfs::path& root, const stdfs::path* expected_work, MarkerPlan* plan) {
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    if (in.bad() || lines.empty()) return false;

    size_t first_op = 0;
    if (lines[0] == "V 3" || lines[0] == "V 2") {
        if (lines.size() < 2 || lines[1].size() < 3 || lines[1].compare(0, 2, "P ") != 0) return false;
        DWORD pid = 0;
        if (!parse_pid(lines[1].substr(2), &pid)) return false;
        plan->work = work_for(root, pid);
        first_op = 2;
        plan->checked = lines[0] == "V 3";
        if (plan->checked) {
            // The last line counts the records: a marker that lost its end would delete files and not put the new ones in their place.
            if (lines.size() < 3 || lines.back() != "E " + std::to_string(lines.size() - 3)) return false;
            lines.pop_back();
        }
    } else {
        // Version-one markers are accepted for upgrade recovery, but their serialized paths are assertions, never authority.
        if (lines.size() < 2 || lines[0].size() < 3 || lines[0].compare(0, 2, "W ") != 0 || lines[1].size() < 3 ||
            lines[1].compare(0, 2, "R ") != 0)
            return false;
        stdfs::path marker_root;
        try {
            marker_root = u8(lines[1].substr(2));
        } catch (...) {
            return false;
        }
        if (marker_root != root || !legacy_work(lines[0].substr(2), root, &plan->work)) return false;
        first_op = 2;
    }
    if (expected_work && plan->work != *expected_work) return false;

    for (size_t i = first_op; i < lines.size(); ++i) {
        if (lines[i].size() < 3 || lines[i][1] != ' ') return false;
        MarkerOp op;
        op.kind = lines[i][0];
        op.name = lines[i].substr(2);
        if (plan->checked && op.kind == 'F') {
            if (op.name.size() < 18 || op.name[16] != ' ') return false;
            for (int k = 0; k < 16; ++k) {
                const char c = op.name[k];
                if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
                op.check = op.check * 16 + static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
            }
            op.name.erase(0, 17);
        }
        if ((op.kind != 'D' && op.kind != 'M' && op.kind != 'F') || !marker_relative(op.name, &op.relative)) return false;
        plan->ops.push_back(std::move(op));
    }
    return true;
}

// Moves a staged file over the committed one. POSIX semantics: a reader that shares deletion (the game's own handle, most scanners) does not
// stand in the way; nor does the read-only attribute. 0, or the Windows error.
DWORD replace_file(const stdfs::path& from, const stdfs::path& to) {
    std::error_code ec;
    const std::wstring name = stdfs::absolute(to, ec).wstring();
    if (ec) return static_cast<DWORD>(ec.value());
    std::vector<char> buf(sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t));
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    info->Flags = 0x1 | 0x2 | 0x40;   // FILE_RENAME_FLAG_REPLACE_IF_EXISTS, _POSIX_SEMANTICS, _IGNORE_READONLY_ATTRIBUTE
    info->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, name.data(), info->FileNameLength);
    return while_busy([&]() -> DWORD {
        HANDLE h = CreateFileW(from.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD e = SetFileInformationByHandle(h, FileRenameInfoEx, info, static_cast<DWORD>(buf.size())) ? 0 : GetLastError();
        CloseHandle(h);
        if (e) {
            // An older Windows, or a drive that is not NTFS. Their errors differ, so the plain move is tried after every one.
            const DWORD attr = GetFileAttributesW(to.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(to.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
            e = MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) ? 0 : GetLastError();
        }
        return e;
    });
}

// Applies a decided commit. Markers contain a process id plus root-relative D/M/F records (deletions, folders, files; version three adds a
// check of each file's contents and a last line with the number of records); the expected committed root is always supplied by the caller.
// Every step can be repeated, so a commit interrupted here is finished by running it again. Returns the number of steps, -1 on an I/O error
// and kInvalidMarker when untrusted marker state fails validation. A marker that was applied in part is never invalid: refusing it would
// leave new and old files side by side, so it stays (-1) until the rest can follow. A staged file can be gone for good (an antivirus program
// took it): before anything was applied the marker is refused, and the save keeps its last complete state; after that the rest is applied,
// the marker removed and kFinishedInPart returned, because the save would never open again otherwise.
int apply_marker(const stdfs::path& marker, const stdfs::path& root, const stdfs::path* expected_work = nullptr, int stop_after = 0) {
    const HostPathState marker_state = host_path_state(marker);
    if (marker_state == HostPathState::kReparse) return kInvalidMarker;
    if (marker_state != HostPathState::kSafe) return -1;
    std::string text;
    if (const DWORD e = read_through(marker, [&text](const char* p, size_t n) { text.append(p, n); })) {
        NXLOG_E("fs", "commit: reading the marker failed: error %lu", e);
        return -1;
    }
    std::istringstream in(text);
    MarkerPlan plan;
    if (!parse_marker(in, root, expected_work, &plan)) return kInvalidMarker;

    // Validate the complete plan before changing anything, then repeat the relevant check at each mutation boundary.
    if (int error = check_marker_path(root, {}, true)) return error;
    std::error_code ec;
    if (!plan.checked && std::any_of(plan.ops.begin(), plan.ops.end(), [](const MarkerOp& op) { return op.kind == 'F'; }) &&
        host_path_state(plan.work) == HostPathState::kMissing) {
        NXLOG_E("fs", "commit: the staged files of %s are gone", to_u8(root).c_str());
        return kInvalidMarker;   // they cannot come back: the save keeps what its folder holds
    }
    int refused = 0;
    size_t first_file = plan.ops.size();            // the deletions and the folders come before the files
    std::vector<char> staged(plan.ops.size(), 0);   // files that wait for their move
    bool waiting = false;                           // there is one
    bool begun = false;                             // a file was moved: what comes before the files is done, and must not run again
    std::vector<std::string> lost;
    for (size_t i = 0; i < plan.ops.size(); ++i) {
        const MarkerOp& op = plan.ops[i];
        if (int error = check_marker_path(root, op.relative, true)) {
            if (error != kInvalidMarker) return error;
            refused = error;
        }
        if (op.kind == 'F') {
            if (int error = check_marker_path(plan.work, op.relative, false)) {
                if (error != kInvalidMarker) return error;
                refused = error;
            }
            first_file = std::min(first_file, i);
            if (stdfs::exists(plan.work / op.relative, ec)) {
                staged[i] = 1;
                waiting = true;
                continue;
            }
            if (ec) return -1;
            // The move consumes a staged file, and the files move in their order: the new one is in the committed folder, or it is lost.
            bool in_place = stdfs::is_regular_file(root / op.relative, ec);
            if (!in_place && ec && ec != std::errc::no_such_file_or_directory) return -1;
            if (in_place && plan.checked) {
                uint64_t check = 0;
                if (const DWORD e = content_check(root / op.relative, &check)) {
                    NXLOG_E("fs", "commit: reading %s failed: error %lu", op.name.c_str(), e);
                    return -1;
                }
                in_place = check == op.check;
            } else if (waiting) {
                in_place = false;                   // an older marker does not describe the contents; the order says that it has not moved
            }
            if (!in_place) lost.push_back(op.name);
            else if (!waiting) begun = true;
        }
    }

    if (refused) return begun ? -1 : refused;
    if (!lost.empty()) {
        NXLOG_E("fs", "commit: %zu staged files of %s are gone, the first is %s", lost.size(), to_u8(root).c_str(), lost[0].c_str());
        const bool untouched = !begun && std::all_of(plan.ops.begin(), plan.ops.end(), [&](const MarkerOp& op) {
            return op.kind != 'D' || stdfs::exists(root / op.relative, ec);
        });
        if (untouched) return kInvalidMarker;
    }

    int n = begun ? static_cast<int>(first_file) : 0;
    const auto link_error = [&n](int error) { return n ? -1 : error; };
    for (size_t i = begun ? first_file : 0; i < plan.ops.size(); ++i) {
        const MarkerOp& op = plan.ops[i];
        if (op.kind == 'F' && !staged[i]) {         // in place, or lost
            n++;
            continue;
        }
        const stdfs::path target = root / op.relative;
        if (int error = check_marker_path(root, op.relative, true)) return link_error(error);
        if (op.kind == 'D') {
            if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove_all(target, e); })) {
                NXLOG_E("fs", "commit: deleting %s failed: error %d", op.name.c_str(), ec.value());
                return -1;
            }
        } else if (op.kind == 'M') {
            stdfs::create_directories(target, ec);
            if (ec) return -1;
        } else {
            const stdfs::path source = plan.work / op.relative;
            stdfs::create_directories(target.parent_path(), ec);
            if (ec) return -1;
            if (int error = check_marker_path(plan.work, op.relative, true)) return link_error(error);
            if (int error = check_marker_path(root, op.relative, true)) return link_error(error);
            if (const DWORD e = replace_file(source, target)) {
                NXLOG_E("fs", "commit: moving %s failed: error %lu", op.name.c_str(), e);
                return -1;
            }
        }
        n++;
        if (stop_after > 0 && n >= stop_after) return n;
    }
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove(marker, e); })) {
        NXLOG_E("fs", "commit: removing the marker failed: error %d", ec.value());
        return -1;
    }
    return lost.empty() ? n : kFinishedInPart;
}

bool quarantine_marker(const stdfs::path& marker) {
    const stdfs::path rejected(marker.string() + ".invalid");
    return MoveFileExW(marker.c_str(), rejected.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// The caller holds RootLock. Every staged file stays in place until a pending decision can finish.
enum class Pending {
    kNone,       // finished now, finished before, or there was none
    kInPart,     // finished as far as possible: a staged file was gone
    kRefused,    // the marker was not acceptable and is set aside; nothing of it was applied
    kStuck       // it cannot be finished now (a file is held, the drive fails): the marker stays for the next attempt
};

Pending finish_pending_commit(const stdfs::path& root, const stdfs::path& marker) {
    if (host_path_state(marker) == HostPathState::kMissing) return Pending::kNone;
    const int n = apply_marker(marker, root);
    if (n == kInvalidMarker) {
        const bool quarantined = quarantine_marker(marker);
        NXLOG_E("fs", "rejected an invalid commit marker for %s%s", to_u8(root).c_str(), quarantined ? "" : " (quarantine failed)");
        return quarantined ? Pending::kRefused : Pending::kStuck;
    }
    if (n == kFinishedInPart) return Pending::kInPart;
    if (n < 0) {
        NXLOG_E("fs", "could not finish an interrupted commit of %s", to_u8(root).c_str());
        return Pending::kStuck;
    }
    NXLOG_W("fs", "finished an interrupted commit of %s (%d changes)", to_u8(root).c_str(), n);
    return Pending::kNone;
}

// The work folder carries the process id, so two mounts of one save share it when the old one closes on one thread while the new one opens on
// another. Only the mount that set it up last may remove it.
class WorkOwners {
public:
    static void take(const stdfs::path& work, const void* mount) {
        std::lock_guard<std::mutex> lk(mu());
        map()[work.wstring()] = mount;
    }
    static bool give_back(const stdfs::path& work, const void* mount) {
        std::lock_guard<std::mutex> lk(mu());
        const auto it = map().find(work.wstring());
        if (it == map().end() || it->second != mount) return false;
        map().erase(it);
        return true;
    }
    static bool is(const stdfs::path& work, const void* mount) {
        std::lock_guard<std::mutex> lk(mu());
        const auto it = map().find(work.wstring());
        return it != map().end() && it->second == mount;
    }

private:
    // never destroyed: a volume may close during static destruction at exit
    static std::mutex& mu() { static std::mutex* m = new std::mutex; return *m; }
    static std::map<std::wstring, const void*>& map() { static auto* m = new std::map<std::wstring, const void*>; return *m; }
};

// `stem` followed by the first number that no file or folder uses.
stdfs::path free_name(const std::wstring& stem) {
    stdfs::path p;
    for (int i = 1; i <= 1000; ++i) {
        p = stem + std::to_wstring(i);
        if (host_path_state(p) == HostPathState::kMissing) break;
    }
    return p;
}

// Moves a folder. Windows moves it as a whole or, while another program holds a file in it, not at all. 0, or the Windows error.
DWORD move_folder(const stdfs::path& from, const stdfs::path& to) {
    return while_busy([&]() -> DWORD { return MoveFileExW(from.c_str(), to.c_str(), 0) ? 0 : GetLastError(); });
}

// The same file in another spelling: Windows does not tell upper case from lower case.
std::wstring folded(const std::string& path) {
    std::wstring s = u8(path).wstring();
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

}  // namespace

// ---- path hygiene ----------------------------------------------------------------------------------------------------------------

bool normalize_path(const char* raw, size_t max_len, std::string* out, uint32_t* err) {
    out->clear();
    if (!raw) {
        *err = rc::kInvalidArgument;
        return false;
    }
    size_t n = 0;
    while (n < max_len && raw[n]) n++;
    if (n == max_len) {   // no terminator inside the buffer
        *err = rc::kTooLongPath;
        return false;
    }
    if (n > 0x300) {
        *err = rc::kTooLongPath;
        return false;
    }
    if (n == 0 || raw[0] != '/') {
        *err = rc::kInvalidArgument;
        return false;
    }
    std::string cur;
    std::vector<std::string> parts;
    for (size_t i = 0; i <= n; ++i) {
        const char c = i < n ? raw[i] : '/';
        if (c == '/') {
            if (cur == "." || cur == "..") {
                *err = rc::kInvalidArgument;
                return false;
            }
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else if (c == '\\' || static_cast<unsigned char>(c) < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            *err = rc::kInvalidArgument;
            return false;
        } else {
            cur += c;
        }
    }
    for (const std::string& p : parts) {
        *out += "/";
        *out += p;
    }
    if (out->empty()) *out = "/";
    return true;
}

// ---- Volume ----------------------------------------------------------------------------------------------------------------------

struct Volume::Impl {
    stdfs::path root, work, marker, journal_file;
    std::mutex mu;
    std::shared_ptr<JournalWrites> writes;
    std::set<std::string> tomb;   // committed paths deleted since the last commit (journalled volumes)
    std::set<std::wstring> changed;   // the files of the work folder, folded(): all of them have to be there when the game commits
    std::set<std::string> moving;     // the files of the decided commit
    bool journal = false, ro = false, ok = false;
    bool staged = false;          // something was changed since the last commit (journalled volumes)

    bool direct() const { return !journal; }
    bool decision_pending() const { return writes && writes->decided; }   // protected by mu on the volume methods
    bool reset_work() {
        std::error_code ec;
        if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove_all(work, e); })) return false;
        stdfs::create_directories(work, ec);
        if (ec) return false;
        forget_changes();
        return true;
    }
    void forget_changes() {
        tomb.clear();
        changed.clear();
        moving.clear();
        staged = false;
        writes->decided = false;
        writes->round++;
    }
    // Everything that was staged is committed: the work folder holds empty folders at most. They do no harm, so one that another program still
    // holds does not turn a finished save into a failed one.
    void after_commit() {
        std::error_code ec;
        stdfs::remove_all(work, ec);
        stdfs::create_directories(work, ec);
        forget_changes();
    }
    enum class Left { kNone, kSome, kUnknown };
    Left staged_files_left() const {
        const HostPathState folder = host_path_state(work);
        // Whoever finished the commit may have removed the work folder. Without the save folder as well, the drive is gone.
        if (folder == HostPathState::kMissing && host_path_state(root) == HostPathState::kSafe) return Left::kNone;
        if (folder != HostPathState::kSafe) return Left::kUnknown;
        std::error_code ec;
        for (stdfs::recursive_directory_iterator it(work, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_directory(e2)) return Left::kSome;
        }
        return ec ? Left::kUnknown : Left::kNone;
    }
    // Called with mu held before every change. A commit that was decided but could not be applied is finished first, so a file that another
    // program held for a moment does not end saving for the session. False: it still cannot be finished, and nothing may change.
    bool settle() {
        if (!journal) return true;
        staged = true;
        if (!decision_pending()) return true;
        RootLock lock(to_u8(root));
        std::lock_guard<std::mutex> hold(writes->mu);
        const Pending p = finish_pending_commit(root, marker);
        if (p == Pending::kStuck) return false;
        const Left left = staged_files_left();
        if (left == Left::kUnknown) return false;
        if (p == Pending::kRefused || left == Left::kSome) {
            writes->decided = false;      // the changes are still staged, and the next commit decides again
            if (p != Pending::kRefused) changed.clear();      // the marker is gone, and some of them may have moved already
            return true;
        }
        after_commit();
        staged = true;
        return true;
    }
    stdfs::path cpath(const std::string& path) const { return root / u8(rel_of(path)); }
    stdfs::path wpath(const std::string& path) const { return (journal ? work : root) / u8(rel_of(path)); }

    // While a decided commit waits for a busy file, some of its files are in the committed folder already: `path` is one, or holds one.
    bool moved_already(const std::string& path) const {
        if (!decision_pending()) return false;
        if (moving.count(path)) return true;
        const std::string below = path + "/";
        const auto it = moving.lower_bound(below);
        return it != moving.end() && it->compare(0, below.size(), below) == 0;
    }
    // `path` or one of its parents was deleted since the last commit.
    bool hidden(const std::string& path) const {
        for (size_t i = 1; i <= path.size(); ++i)
            if (i == path.size() || path[i] == '/')
                if (tomb.count(path.substr(0, i))) return !moved_already(path);
        return false;
    }
    // The committed layer shows `path` unless it was deleted since the last commit.
    bool committed_visible(const std::string& path) const {
        if (!journal) return false;   // direct volumes have one layer (wpath == cpath)
        if (hidden(path)) return false;
        std::error_code ec;
        return stdfs::exists(cpath(path), ec);
    }

    struct Found {
        bool exists = false, is_dir = false, in_work = false;
        stdfs::path host;
    };
    Found lookup(const std::string& path) const {
        Found f;
        std::error_code ec;
        if (path == "/") {
            f.exists = f.is_dir = f.in_work = true;
            f.host = wpath(path);
            return f;
        }
        const stdfs::path w = wpath(path);
        if (stdfs::exists(w, ec)) {
            f.exists = f.in_work = true;
            f.is_dir = stdfs::is_directory(w, ec);
            f.host = w;
            return f;
        }
        if (committed_visible(path)) {
            const stdfs::path c = cpath(path);
            f.exists = true;
            f.is_dir = stdfs::is_directory(c, ec);
            f.host = c;
        }
        return f;
    }

    // The parents of `path` exist as directories (in some layer); creates them in the work layer.
    uint32_t ensure_parents(const std::string& path) {
        const std::string par = parent_of(path);
        const Found f = lookup(par);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::error_code ec;
        stdfs::create_directories(wpath(par), ec);
        return ec ? rc::kGenericFailure : 0;
    }

    // Makes sure a committed file also exists in the work layer (copy on write).
    uint32_t materialize_file(const std::string& path) {
        std::error_code ec;
        if (!journal || stdfs::exists(wpath(path), ec)) return 0;
        if (!committed_visible(path)) return rc::kPathNotFound;
        if (const uint32_t r = ensure_parents(path)) return r;
        if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::copy_file(cpath(path), wpath(path), stdfs::copy_options::overwrite_existing, e); })) {
            NXLOG_E("fs", "preparing %s for writing failed (error %d)", path.c_str(), ec.value());
            return rc::kGenericFailure;
        }
        SetFileAttributesW(wpath(path).c_str(), FILE_ATTRIBUTE_NORMAL);   // the committed file may be read-only, its staged copy may not
        changed.insert(folded(path));
        return 0;
    }

    // Copies the visible committed subtree under `path` into the work layer (before a directory rename).
    uint32_t materialize_tree(const std::string& path) {
        std::vector<DirItem> items;
        if (const uint32_t r = list(path, &items)) return r;
        std::error_code ec;
        stdfs::create_directories(wpath(path), ec);
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            if (it.is_dir) {
                if (const uint32_t r = materialize_tree(child)) return r;
            } else if (const uint32_t r = materialize_file(child)) {
                return r;
            }
        }
        return 0;
    }

    uint32_t list(const std::string& path, std::vector<DirItem>* out) {
        const Found f = lookup(path);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::map<std::string, DirItem> m;
        std::error_code ec;
        auto scan = [&](const stdfs::path& dir, bool committed, std::error_code& ec) {
            for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                DirItem d;
                d.name = to_u8(it->path().filename());
                const std::string child = (path == "/" ? "" : path) + "/" + d.name;
                if (committed && hidden(child)) continue;
                std::error_code e2;
                d.is_dir = it->is_directory(e2);
                d.size = d.is_dir ? 0 : static_cast<int64_t>(it->file_size(e2));
                if (committed && m.count(d.name)) continue;
                m[d.name] = d;
            }
        };
        out->clear();
        if (!fs_while_busy(ec, [&](std::error_code& e) {
                m.clear();
                if (stdfs::exists(wpath(path), e)) scan(wpath(path), false, e);
                if (!e && journal && committed_visible(path)) scan(cpath(path), true, e);
            })) {
            NXLOG_E("fs", "listing %s failed (error %d)", path.c_str(), ec.value());
            return rc::kGenericFailure;      // never an empty folder: the game could take it for one and delete it
        }
        for (auto& kv : m) out->push_back(kv.second);
        std::sort(out->begin(), out->end(), [](const DirItem& a, const DirItem& b) { return a.name < b.name; });
        return 0;
    }

    uint64_t used(const std::string& path) {
        std::vector<DirItem> items;
        if (list(path, &items)) return 0;
        uint64_t total = 0;
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            total += it.is_dir ? used(child) : static_cast<uint64_t>(it.size);
        }
        return total;
    }
};

Volume::Volume(const std::string& root, bool journal, bool read_only, uint64_t capacity)
    : p_(std::make_unique<Impl>()), capacity_(capacity), journal_(journal), read_only_(read_only) {
    Impl& s = *p_;
    s.root = u8(root);
    s.journal = journal;
    s.ro = read_only;
    std::error_code ec;
    if (journal) {
        stdfs::create_directories(s.root, ec);
        if (ec || !recover(root)) return;
        if (read_only) {
            // A read-only mount sees the committed files and never owns a writer's per-process work directory.
            s.journal = false;
            s.ok = true;
            return;
        }
        s.writes = std::make_shared<JournalWrites>();
        s.marker = stdfs::path(s.root.string() + ".commit");
        s.work = work_for(s.root, GetCurrentProcessId());
        s.journal_file = stdfs::path(s.root.string() + ".journal." + std::to_string(GetCurrentProcessId()));
        RootLock lock(root);
        s.ok = s.reset_work();       // a second mount in this process starts from the committed state
        if (s.ok) WorkOwners::take(s.work, this);
    } else {
        s.ok = stdfs::is_directory(s.root, ec);
        if (!s.ok && !read_only) {
            stdfs::create_directories(s.root, ec);
            s.ok = stdfs::is_directory(s.root, ec);
        }
    }
}

Volume::~Volume() {
    if (!p_ || !p_->journal || !p_->ok) return;
    RootLock lock(to_u8(p_->root));
    std::error_code ec;
    // A decided commit that was not finished keeps its work folder: the next open rolls it forward. Otherwise the uncommitted
    // changes are dropped, as they are when a save is unmounted on the console without Commit.
    if (WorkOwners::give_back(p_->work, this) && host_path_state(p_->marker) == HostPathState::kMissing) stdfs::remove_all(p_->work, ec);
}

bool Volume::ok() const { return p_->ok; }

void Volume::set_crash_point_for_tests(int point) { g_crash_point = point; }

bool Volume::recover(const std::string& root_s) {
    const stdfs::path root = u8(root_s);
    RootLock lock(root_s);
    std::error_code ec;
    const stdfs::path marker(root.string() + ".commit");
    if (finish_pending_commit(root, marker) == Pending::kStuck) return false;
    // Work folders and journals of processes that no longer run.
    const stdfs::path dir = root.parent_path();
    const std::string stem = root.filename().string();
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.compare(0, stem.size(), stem) != 0) continue;
        const std::string tail = name.substr(stem.size());
        const bool is_work = tail.rfind(".work.", 0) == 0, is_journal = tail.rfind(".journal.", 0) == 0;
        const bool is_deleted = tail.rfind(".deleted.", 0) == 0;
        if (!is_work && !is_journal && !is_deleted) continue;
        const DWORD pid = static_cast<DWORD>(std::strtoul(tail.c_str() + (is_work ? 6 : 9), nullptr, 10));
        if (!pid || pid == GetCurrentProcessId() || pid_alive(pid)) continue;
        std::error_code e2;
        stdfs::remove_all(it->path(), e2);
        NXLOG_I("fs", "%s of process %lu discarded (%s)", is_work ? "uncommitted work folder" : is_journal ? "uncommitted journal" : "deleted save",
                static_cast<unsigned long>(pid), name.c_str());
    }
    return true;
}

uint32_t Volume::destroy(const std::string& root_s) {
    const stdfs::path root = u8(root_s), marker(root.string() + ".commit");
    RootLock lock(root_s);
    const stdfs::path aside = free_name(root.wstring() + L".deleted." + std::to_wstring(GetCurrentProcessId()) + L".");
    if (host_path_state(root) != HostPathState::kMissing) {
        if (const DWORD e = move_folder(root, aside)) {
            NXLOG_E("fs", "deleting the save %s failed (error %lu)", root_s.c_str(), e);
            return rc::kTargetLocked;
        }
    }
    // A commit that was decided but not finished goes with it: the next save of the same name would take over its files.
    std::error_code ec;
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove(marker, e); })) {
        const DWORD back = move_folder(aside, root);
        NXLOG_E("fs", "deleting the marker of the save %s failed (error %d; the save is %s)", root_s.c_str(), ec.value(), back ? "set aside" : "back");
        return rc::kTargetLocked;
    }
    stdfs::remove_all(aside, ec);         // what another program still holds goes at a later start (recover)
    return 0;
}

uint32_t Volume::create_file(const std::string& path, int64_t size) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    if (size < 0) return rc::kOutOfRange;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    if (path == "/") return rc::kPathAlreadyExists;
    if (p_->lookup(path).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(path)) return r;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (while_busy([&]() -> DWORD {
            h = open_host(p_->wpath(path), true, CREATE_NEW);
            return h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        }))
        return rc::kGenericFailure;
    uint32_t r = 0;
    if (size) {
        LARGE_INTEGER li;
        li.QuadPart = size;
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) r = rc::kGenericFailure;
    }
    CloseHandle(h);
    if (r) {
        DeleteFileW(p_->wpath(path).c_str());
        return r;
    }
    if (p_->journal) p_->changed.insert(folded(path));
    std::error_code tomb_ec;
    if (!stdfs::is_directory(p_->cpath(path), tomb_ec)) p_->tomb.erase(path);   // a folder has to go before a file can take its place
    return r;
}

uint32_t Volume::delete_file(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    const Impl::Found f = p_->lookup(path);
    if (!f.exists || f.is_dir) return rc::kPathNotFound;
    std::error_code ec;
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove(p_->wpath(path), e); })) return rc::kTargetLocked;
    p_->changed.erase(folded(path));
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::create_dir(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    if (path == "/" || p_->lookup(path).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(path)) return r;
    std::error_code ec;
    stdfs::create_directory(p_->wpath(path), ec);
    return ec ? rc::kGenericFailure : 0;
}

uint32_t Volume::delete_dir(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    const Impl::Found f = p_->lookup(path);
    if (path == "/" || !f.exists || !f.is_dir) return rc::kPathNotFound;
    std::vector<DirItem> items;
    if (const uint32_t r = p_->list(path, &items)) return r;
    if (!items.empty()) return rc::kDirectoryNotEmpty;
    std::error_code ec;
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove(p_->wpath(path), e); })) return rc::kTargetLocked;
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::delete_dir_recursive(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    const Impl::Found f = p_->lookup(path);
    if (path == "/" || !f.exists || !f.is_dir) return rc::kPathNotFound;
    std::error_code ec;
    if (!p_->journal) {
        if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove_all(p_->wpath(path), e); })) return rc::kTargetLocked;
        return 0;
    }
    // All of it or nothing: where a staged file went and the next one could not, the committed file would show again beside the new ones.
    const stdfs::path staged = p_->wpath(path);
    if (host_path_state(staged) != HostPathState::kMissing) {
        const stdfs::path aside = free_name(p_->work.wstring() + L".old");
        if (const DWORD e = move_folder(staged, aside)) {
            NXLOG_E("fs", "deleting the folder %s failed (error %lu)", path.c_str(), e);
            return rc::kTargetLocked;
        }
        stdfs::remove_all(aside, ec);     // what another program still holds goes at a later start (recover)
    }
    const std::wstring below = folded(path + "/");
    for (auto it = p_->changed.lower_bound(below); it != p_->changed.end() && it->compare(0, below.size(), below) == 0;) it = p_->changed.erase(it);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    // work-layer tombstones below a re-created directory no longer apply
    for (auto it = p_->tomb.begin(); it != p_->tomb.end();)
        it = (it->size() > path.size() && it->compare(0, path.size(), path) == 0 && (*it)[path.size()] == '/') ? p_->tomb.erase(it) : std::next(it);
    return 0;
}

uint32_t Volume::clean_dir_recursive(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::vector<DirItem> items;
    {
        std::lock_guard<std::mutex> lk(p_->mu);
        if (!p_->settle()) return rc::kTargetLocked;
        if (const uint32_t r = p_->list(path, &items)) return r;
    }
    for (const DirItem& it : items) {
        const std::string child = (path == "/" ? "" : path) + "/" + it.name;
        const uint32_t r = it.is_dir ? delete_dir_recursive(child) : delete_file(child);
        if (r) return r;
    }
    return 0;
}

uint32_t Volume::rename_file(const std::string& from, const std::string& to) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    const Impl::Found a = p_->lookup(from);
    if (!a.exists || a.is_dir) return rc::kPathNotFound;
    if (from == to) return 0;
    if (p_->lookup(to).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(to)) return r;
    if (const uint32_t r = p_->materialize_file(from)) return r;
    std::error_code ec;
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::rename(p_->wpath(from), p_->wpath(to), e); })) return rc::kGenericFailure;
    if (p_->changed.erase(folded(from))) p_->changed.insert(folded(to));
    if (p_->committed_visible(from)) p_->tomb.insert(from);
    return 0;
}

uint32_t Volume::rename_dir(const std::string& from, const std::string& to) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (!p_->settle()) return rc::kTargetLocked;
    const Impl::Found a = p_->lookup(from);
    if (from == "/" || !a.exists || !a.is_dir) return rc::kPathNotFound;
    if (from == to) return 0;
    if (to.size() > from.size() && to.compare(0, from.size(), from) == 0 && to[from.size()] == '/') return rc::kInvalidArgument;   // into itself
    if (p_->lookup(to).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(to)) return r;
    if (const uint32_t r = p_->materialize_tree(from)) return r;
    std::error_code ec;
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::rename(p_->wpath(from), p_->wpath(to), e); })) return rc::kGenericFailure;
    const std::wstring below = folded(from + "/"), above = folded(to + "/");
    std::vector<std::wstring> moved;
    for (auto it = p_->changed.lower_bound(below); it != p_->changed.end() && it->compare(0, below.size(), below) == 0;) {
        moved.push_back(above + it->substr(below.size()));
        it = p_->changed.erase(it);
    }
    p_->changed.insert(moved.begin(), moved.end());
    if (p_->committed_visible(from)) p_->tomb.insert(from);
    return 0;
}

uint32_t Volume::entry_type(const std::string& path, uint32_t* type) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists) return rc::kPathNotFound;
    *type = f.is_dir ? 0 : 1;
    return 0;
}

uint32_t Volume::open_file(const std::string& path, uint32_t mode, std::shared_ptr<VFile>* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const bool write = (mode & (kModeWrite | kModeAppend)) != 0;
    if (write && !read_only_ && !p_->settle()) return rc::kTargetLocked;
    const Impl::Found f = p_->lookup(path);
    if (!f.exists || f.is_dir) return rc::kPathNotFound;
    if (write && read_only_) return rc::kReadOnlyFileSystem;
    stdfs::path host = f.host;
    if (write) {
        if (const uint32_t r = p_->materialize_file(path)) return r;
        host = p_->wpath(path);
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    const DWORD e = while_busy([&]() -> DWORD {
        h = open_host(host, write, OPEN_EXISTING);
        return h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    });
    if (e) {
        // "Not found" tells the game that the player has no such save, and it may start a new one over it: only for a file that is not there.
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return rc::kPathNotFound;
        NXLOG_E("fs", "opening %s failed (error %lu)", path.c_str(), e);
        return busy_error(e) ? rc::kTargetLocked : rc::kGenericFailure;
    }
    *out = std::make_shared<HostFile>(h, mode, write ? p_->writes : nullptr);
    return 0;
}

uint32_t Volume::list_dir(const std::string& path, std::vector<DirItem>* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->list(path, out);
}

uint32_t Volume::file_times(const std::string& path, FileTimes* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists) return rc::kPathNotFound;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(f.host.c_str(), GetFileExInfoStandard, &d)) return rc::kGenericFailure;
    auto posix = [](const FILETIME& ft) {
        const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return static_cast<int64_t>(t / 10000000ull) - 11644473600ll;
    };
    out->created = posix(d.ftCreationTime);
    out->modified = posix(d.ftLastWriteTime);
    out->accessed = posix(d.ftLastAccessTime);
    out->valid = true;
    return 0;
}

uint64_t Volume::used_bytes() {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->used("/");
}

uint32_t Volume::commit() {
    if (!p_->journal) return 0;
    if (read_only_) return 0;
    if (!ok()) return rc::kGenericFailure;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    RootLock lock(to_u8(s.root));
    std::error_code ec;
    // Every failure names its step in the log: a save that was not written must not pass unnoticed. (finish_pending_commit logs its own.)
    const auto failed = [&s](const std::string& step, DWORD error) -> uint32_t {
        const std::string code = error ? " (error " + std::to_string(error) + ")" : std::string();
        NXLOG_E("fs", "save commit %s: %s failed%s", to_u8(s.root).c_str(), step.c_str(), code.c_str());
        return rc::kGenericFailure;
    };
    std::lock_guard<std::mutex> hold_writes(s.writes->mu);
    const Pending pending = finish_pending_commit(s.root, s.marker);
    if (pending == Pending::kStuck) return rc::kGenericFailure;
    if (s.writes->decided) {
        // This mount tries its own decision again.
        const Impl::Left left = s.staged_files_left();
        if (left == Impl::Left::kUnknown) return failed("looking for the staged files", 0);
        s.writes->decided = false;
        if (pending == Pending::kInPart) {
            s.after_commit();
            return failed("a staged file was gone; saving it", 0);
        }
        if (pending == Pending::kRefused) return failed("applying a marker that was refused", 0);   // the changes are still staged
        // Recovery, here or in another process, has finished it when no staged file is left. Otherwise it is decided again below.
        if (left == Impl::Left::kNone) {
            s.after_commit();
            return 0;
        }
        s.changed.clear();       // some of them may have moved already
    }
    if (!stdfs::exists(s.work, ec)) {
        if (ec) return failed("looking for the work folder", static_cast<DWORD>(ec.value()));
        const bool lost = s.staged;
        const bool clear = s.reset_work();       // go on from the committed state
        if (lost) return failed("the staged files are gone; saving them", 0);
        return clear ? 0u : failed("making the work folder", 0);
    }

    // Phase 1: flush the changed files, write the change list, make it the decided marker with one rename.
    std::string body = "V 3\nP " + std::to_string(GetCurrentProcessId()) + "\n";
    for (const std::string& t : s.tomb) body += "D " + rel_of(t) + "\n";
    int changes = static_cast<int>(s.tomb.size());
    std::vector<std::string> files, dirs;
    for (stdfs::recursive_directory_iterator it(s.work, ec), end; !ec && it != end; it.increment(ec)) {
        std::string g = to_u8(stdfs::relative(it->path(), s.work, ec));
        if (ec) break;
        std::replace(g.begin(), g.end(), '\\', '/');
        const bool directory = it->is_directory(ec);
        if (ec) break;
        if (directory) {
            dirs.push_back(g);
        } else {
            if (const DWORD error = flush_path(it->path())) return failed("flushing " + g, error);
            files.push_back(g);
        }
    }
    if (ec) return failed("listing the changed files", static_cast<DWORD>(ec.value()));   // a partial list must never be decided
    std::set<std::wstring> found;
    for (const std::string& f : files) found.insert(folded("/" + f));
    if (!std::includes(found.begin(), found.end(), s.changed.begin(), s.changed.end())) {
        // Something took a file that the game changed. The others alone are not what the game saved: go on from the committed state.
        if (WorkOwners::is(s.work, this)) s.reset_work();
        else s.forget_changes();         // the folder belongs to a later mount
        return failed("a staged file is gone; saving the others", 0);
    }
    if (host_path_state(s.root) != HostPathState::kSafe) return failed("looking for the save folder", 0);   // deleted, or the drive is gone
    for (const std::string& d : dirs) body += "M " + d + "\n";
    for (const std::string& f : files) {
        uint64_t check = 0;
        if (const DWORD error = content_check(s.work / u8(f), &check)) return failed("reading " + f, error);
        body += "F " + hex16(check) + " " + f + "\n";
    }
    changes += static_cast<int>(dirs.size() + files.size());
    body += "E " + std::to_string(changes) + "\n";
    {
        std::ofstream j(s.journal_file, std::ios::binary | std::ios::trunc);
        j << body;
        j.close();
        if (!j) return failed("writing the journal", GetLastError());
    }
    if (const DWORD error = flush_path(s.journal_file)) return failed("flushing the journal", error);
    if (const DWORD error = while_busy([&]() -> DWORD {
            return MoveFileExW(s.journal_file.c_str(), s.marker.c_str(), MOVEFILE_WRITE_THROUGH) ? 0 : GetLastError();
        }))
        return failed("making the decided marker", error);
    for (const std::string& f : files) s.moving.insert("/" + f);
    s.writes->decided = true;
    if (g_crash_point == 1) return rc::kGenericFailure;   // decided, nothing applied

    // Phase 2: apply. A crash in here is repaired by the next recover().
    const int applied = apply_marker(s.marker, s.root, &s.work, g_crash_point == 2 ? 1 : 0);
    if (g_crash_point == 2) return rc::kGenericFailure;
    if (applied == kFinishedInPart) s.after_commit();
    if (applied < 0) return failed("applying the decided marker", 0);   // the marker and the staged files stay for the next attempt
    s.after_commit();
    NXLOG_I("fs", "save commit %s: %d changes applied", to_u8(s.root).c_str(), changes);
    return 0;
}

}  // namespace nxrt::services::fs
