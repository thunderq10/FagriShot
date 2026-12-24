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
std::atomic<int> g_patience{20};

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

// A virus scanner, a backup or a cloud drive holds a file for a moment. That must not cost the player a save: `attempt` (0: done, else the
// Windows error) runs again for up to a second.
bool busy_error(DWORD e) {
    return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_USER_MAPPED_FILE;
}

// What is tried again later anyway does not wait: the game mounts its save for every operation, and would stand still each time.
thread_local bool t_hurry = false;
struct Hurry {
    explicit Hurry(bool on = true) : before(t_hurry) { t_hurry = before || on; }
    ~Hurry() { t_hurry = before; }
    const bool before;
};

template <class F>
DWORD while_busy(F&& attempt) {
    for (int i = 0;; ++i) {
        const DWORD e = attempt();
        if (!e || !busy_error(e) || t_hurry || i >= g_patience) return e;
        Sleep(50);
    }
}

// The same file in another spelling: Windows does not tell upper case from lower case.
std::wstring folded(const std::string& path) {
    std::wstring s = u8(path).wstring();
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

struct JournalWrites {
    std::mutex mu;
    bool decided = false;
    uint64_t round = 0;                 // one higher after each commit
    std::set<std::wstring> unwritten;   // files whose new version the game could not make or write: the others alone are not what it saves
};

// Positioned I/O on a Win32 handle (several threads may call it at once).
class HostFile final : public VFile {
public:
    HostFile(HANDLE h, uint32_t mode, std::shared_ptr<JournalWrites> journal, std::wstring name)
        : h_(h), mode_(mode), journal_(std::move(journal)), round_(journal_ ? journal_->round : 0), name_(std::move(name)) {}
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
            const DWORD e = while_busy([&]() -> DWORD { return ReadFile(h_, d, chunk, &n, &ov) ? 0 : GetLastError(); });
            if (e == ERROR_HANDLE_EOF) break;
            if (e) return rc::kGenericFailure;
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
            if (while_busy([&]() -> DWORD { return WriteFile(h_, s, chunk, &n, &ov) ? 0 : GetLastError(); }) || n == 0) return unwritten();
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
        if (while_busy([&]() -> DWORD { return SetFilePointerEx(h_, li, nullptr, FILE_BEGIN) && SetEndOfFile(h_) ? 0 : GetLastError(); })) return unwritten();
        return 0;
    }
    uint32_t get_size(int64_t* size) override {
        LARGE_INTEGER li;
        if (!GetFileSizeEx(h_, &li)) return rc::kGenericFailure;
        *size = li.QuadPart;
        return 0;
    }

private:
    uint32_t unwritten() const {        // the caller holds the journal's lock
        if (journal_) journal_->unwritten.insert(name_);
        return rc::kGenericFailure;
    }
    std::unique_lock<std::mutex> lock_journal() const {
        if (journal_) return std::unique_lock<std::mutex>(journal_->mu);
        return {};
    }
    HANDLE h_;
    uint32_t mode_;
    std::shared_ptr<JournalWrites> journal_;
    const uint64_t round_;      // a commit moves the file into the committed folder: this handle must not write there
    const std::wstring name_;   // folded()
    std::mutex size_mu_;
};

HANDLE open_host(const stdfs::path& p, bool write, DWORD disposition) {
    return CreateFileW(p.c_str(), write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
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

// The contents of a file, after waiting for a program that holds it. 0, or the Windows error.
DWORD read_file(const stdfs::path& path, std::string* out) {
    return while_busy([&]() -> DWORD {
        out->clear();
        HANDLE h = open_host(path, false, OPEN_EXISTING);
        if (h == INVALID_HANDLE_VALUE) return GetLastError();
        char piece[0x1000];
        DWORD n = 0, e = 0;
        do {
            if (!ReadFile(h, piece, sizeof piece, &n, nullptr)) {
                e = GetLastError();
                break;
            }
            out->append(piece, n);
        } while (n);
        CloseHandle(h);
        return e;
    });
}

// A number for the contents of a file (FNV-1a, 64 bits): tells a staged file that was moved into place from the older file it replaces.
DWORD content_check(const stdfs::path& path, uint64_t* check) {
    std::string data;
    const DWORD e = read_file(path, &data);
    *check = 0xcbf29ce484222325ull;
    for (const unsigned char c : data) *check = (*check ^ c) * 0x100000001b3ull;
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

// Every round of every mount has a work folder of its own. Its tag is the process id and a number ("1234.7"); releases up to 0.4.0 had one folder for
// the process, and its id was the tag.
stdfs::path work_for(const stdfs::path& root, const std::string& tag) {
    return stdfs::path(root.string() + ".work." + tag);
}

bool valid_tag(const std::string& tag) {
    const size_t dot = tag.find('.');
    DWORD n = 0;
    return parse_pid(tag.substr(0, dot), &n) && (dot == std::string::npos || parse_pid(tag.substr(dot + 1), &n));
}

// A mutex shared by every process that opens the same save folder: commit and recovery do not interleave.
class RootLock {
public:
    explicit RootLock(const std::string& root) {
        size_t h = std::hash<std::string>{}(root);
        wchar_t name[64];
        std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(h));
        m_ = CreateMutexW(nullptr, FALSE, name);
        if (!m_) m_ = OpenMutexW(SYNCHRONIZE, FALSE, name);      // a process that runs as administrator has made it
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
constexpr uint64_t kNotRead = ~uint64_t{0};      // MarkerOp::old of a file that could not be read when the commit was decided

struct MarkerOp {
    char kind = 0;
    std::string name;
    stdfs::path relative;
    uint64_t check = 0;         // version three: content_check() of the staged file (F), entries_at() the path in the save before (D, M)
    uint64_t old = 0;           // version three, F records: committed_check() of the file that it replaces
    bool staged = false;        // F records: the file waits in the work folder for its move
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
// operations; an inaccessible path fails closed. Callers repeat this immediately before every filesystem mutation. The save folder itself has to
// be there and may be a link: then the player has moved it to another place.
int check_marker_path(const stdfs::path& base, const stdfs::path& relative, bool save_folder) {
    HostPathState state = host_path_state(base);
    if (save_folder && state == HostPathState::kMissing) return -1;
    if (save_folder && state == HostPathState::kReparse) state = HostPathState::kSafe;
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
    *work = work_for(root, std::to_string(pid));
    return candidate == *work;
}

// Takes "0123456789abcdef " off the front of a record.
bool take_check(std::string* record, uint64_t* check) {
    if (record->size() < 18 || (*record)[16] != ' ') return false;
    for (int k = 0; k < 16; ++k) {
        const char c = (*record)[k];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
        *check = *check * 16 + static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    record->erase(0, 17);
    return true;
}

bool parse_marker(const std::string& text, const stdfs::path& root, MarkerPlan* plan) {
    std::istringstream in(text);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    if (lines.empty()) return false;

    size_t first_op = 0;
    if (lines[0] == "V 3" || lines[0] == "V 2") {
        if (lines.size() < 2 || lines[1].size() < 3 || lines[1].compare(0, 2, "P ") != 0) return false;
        if (!valid_tag(lines[1].substr(2))) return false;
        plan->work = work_for(root, lines[1].substr(2));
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

    for (size_t i = first_op; i < lines.size(); ++i) {
        if (lines[i].size() < 3 || lines[i][1] != ' ') return false;
        MarkerOp op;
        op.kind = lines[i][0];
        op.name = lines[i].substr(2);
        if (plan->checked && ((op.kind == 'F' && !take_check(&op.name, &op.old)) || !take_check(&op.name, &op.check))) return false;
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
            // The save folder can be a link to another drive: then this is a copy, and one that breaks off is made again from the staged file.
            const DWORD how = MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH;
            e = MoveFileExW(from.c_str(), to.c_str(), how) ? 0 : GetLastError();
        }
        return e;
    });
}

// What a marker puts in place, by folded() name: 'F' files and 'M' folders, with the folders above them.
using Listed = std::map<std::wstring, char>;

Listed listed_in(const MarkerPlan& plan) {
    Listed out;
    for (const MarkerOp& op : plan.ops) {
        if (op.kind == 'D') continue;
        const std::wstring name = folded(op.name);
        for (size_t i = name.find(L'/'); i != std::wstring::npos; i = name.find(L'/', i + 1)) out.emplace(name.substr(0, i), 'M');
        out[name] = op.kind;
    }
    return out;
}

// A deletion of a marker: `target` with everything below it goes, except what the same marker puts in place. A marker describes the finished state, so
// its deletions can run again at any time, also when the new files have arrived. A link is removed, not followed. 0, or the Windows error.
DWORD delete_unlisted(const stdfs::path& target, const std::wstring& name, const Listed& listed) {
    std::error_code ec;
    const auto it = listed.find(name);
    const stdfs::file_type type = stdfs::symlink_status(target, ec).type();
    if (type == stdfs::file_type::not_found) return 0;
    if (ec || type == stdfs::file_type::unknown) return ec ? static_cast<DWORD>(ec.value()) : ERROR_SHARING_VIOLATION;     // never guess what may go
    if (it != listed.end() && it->second == 'F' && type == stdfs::file_type::regular) return 0;       // its move replaces it in one step
    if (it != listed.end() && it->second == 'M' && type == stdfs::file_type::directory) {
        std::vector<stdfs::path> children;
        fs_while_busy(ec, [&](std::error_code& e) {
            children.clear();
            for (stdfs::directory_iterator child(target, e), end; !e && child != end; child.increment(e)) children.push_back(child->path());
        });
        if (ec) return static_cast<DWORD>(ec.value());
        for (const stdfs::path& child : children)
            if (const DWORD e = delete_unlisted(child, name + L"/" + folded(to_u8(child.filename())), listed)) return e;
        return 0;
    }
    return fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove_all(target, e); }) ? 0 : static_cast<DWORD>(ec.value());
}

// The number of files and folders at a path and below it, links not followed: a deletion that stopped half way leaves fewer.
uint64_t entries_at(const stdfs::path& path) {
    std::error_code ec;
    const stdfs::file_status status = stdfs::symlink_status(path, ec);
    uint64_t n = stdfs::exists(status) ? 1 : 0;
    if (stdfs::is_directory(status))
        for (stdfs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) n++;
    return n;
}

// content_check() of a file of the save, 0 when there is none. False: it cannot be read now.
bool committed_check(const stdfs::path& file, uint64_t* check) {
    std::error_code ec;
    *check = 0;
    if (!stdfs::is_regular_file(file, ec)) return !ec || ec == std::errc::no_such_file_or_directory;
    const DWORD e = content_check(file, check);
    if (e) NXLOG_E("fs", "commit: reading %s failed: error %lu", to_u8(file).c_str(), e);
    return !e;
}

// Whether the save folder holds the new version of a file of the marker: 1 yes, 0 no, -1 it cannot be read now. Markers of older versions do not
// describe the contents: there a file that exists counts.
int in_place(const stdfs::path& root, const MarkerPlan& plan, const MarkerOp& op) {
    uint64_t now = 0;
    if (plan.checked) return committed_check(root / op.relative, &now) ? now == op.check : -1;
    std::error_code ec;
    return stdfs::is_regular_file(root / op.relative, ec) ? 1 : ec && ec != std::errc::no_such_file_or_directory ? -1 : 0;
}

// The save has gone on without this commit: one of its files is neither what the commit replaces nor what it brings. (Through a link to another drive a
// move is a copy, and one that stopped half way looks the same: there it is not asked.)
bool gone_on(const stdfs::path& root, const MarkerPlan& plan) {
    if (!plan.checked || host_path_state(root) == HostPathState::kReparse) return false;
    return std::any_of(plan.ops.begin(), plan.ops.end(), [&](const MarkerOp& op) {
        uint64_t now = 0;
        return op.kind == 'F' && op.old != kNotRead && committed_check(root / op.relative, &now) && now && now != op.old && now != op.check;
    });
}

// Applies a decided commit. A marker holds a process id plus root-relative records: D deletions, M folders, F files; version three adds a check to
// each of them, and a last line with their number. The expected committed root is always supplied by the caller. Every step can run
// again at any time, so a commit that stopped anywhere is finished by running all of it. Returns the number of steps, -1 when it has to wait (a file
// is held, the drive fails), kInvalidMarker for a marker that must not be applied, and kFinishedInPart. A staged file can be gone for good (an
// antivirus program took it): while nothing was applied the marker is invalid, and the save keeps its last complete state; after that the rest is
// applied, because the save would never open again otherwise.
int apply_marker(const stdfs::path& marker, const stdfs::path& root) {
    if (host_path_state(marker) == HostPathState::kReparse) return kInvalidMarker;
    std::string text;
    if (const DWORD e = read_file(marker, &text)) {
        NXLOG_E("fs", "commit: reading the marker failed: error %lu", e);
        return -1;
    }
    MarkerPlan plan;
    if (!parse_marker(text, root, &plan)) return kInvalidMarker;
    if (const int error = check_marker_path(root, {}, true)) return error;

    // Look at the complete plan before changing anything, then repeat the check for links at each mutation boundary.
    const auto links = [&](const MarkerOp& op) {
        const int error = check_marker_path(root, op.relative, true);
        return error || op.kind != 'F' ? error : check_marker_path(plan.work, op.relative, false);
    };
    std::error_code ec;
    bool refused = false, waiting = false, touched = false;       // touched: some of it may have been applied before
    std::string lost;
    for (MarkerOp& op : plan.ops) {
        if (const int error = links(op)) {
            if (error != kInvalidMarker) return error;
            refused = true;
        } else if (op.kind == 'D') {
            // Without a check: gone already, or a folder that may have lost some of its files.
            touched = touched || (plan.checked ? entries_at(root / op.relative) != op.check : !stdfs::is_regular_file(root / op.relative, ec));
        } else if (op.kind == 'F') {
            op.staged = stdfs::exists(plan.work / op.relative, ec);
            if (op.staged && plan.checked) {
                // A file that was cut or changed since the decision is as good as gone: it must not replace the good one.
                uint64_t check = 0;
                if (content_check(plan.work / op.relative, &check)) return -1;
                op.staged = check == op.check;
            }
            waiting = waiting || op.staged;
            // Without a check the order tells: the files move one after the other, so one behind a file that waits has not moved.
            const int there = op.staged || (waiting && !plan.checked) ? 0 : ec ? -1 : in_place(root, plan, op);
            if (there < 0) return -1;
            if (there) touched = touched || !plan.checked || op.old != op.check;
            else if (!op.staged) lost = op.name;
        }
    }
    if (refused) NXLOG_E("fs", "commit: a link inside %s is in the way", to_u8(root).c_str());
    if (!lost.empty()) NXLOG_E("fs", "commit: the staged file %s is gone", lost.c_str());
    if (refused && touched) return -1;
    const bool newer = !touched && gone_on(root, plan);
    if (newer) NXLOG_E("fs", "commit: %s has gone on without this commit", to_u8(root).c_str());
    if (refused || newer || (!lost.empty() && !touched)) {
        for (auto op = plan.ops.rbegin(); op != plan.ops.rend(); ++op)       // folders that it has made already go again, while they are empty
            if (op->kind == 'M' && plan.checked && !op->check && !links(*op)) RemoveDirectoryW((root / op->relative).c_str());
        return kInvalidMarker;
    }

    const Listed listed = listed_in(plan);
    // The files come last. When one is lost and no other waits, the save stays as it is: a deletion would only take more away. Without checks a lost file
    // cannot be told from one that has arrived.
    const bool no_files = std::none_of(plan.ops.begin(), plan.ops.end(), [](const MarkerOp& op) { return op.kind == 'F'; });
    const bool only_files = !waiting && (plan.checked ? !lost.empty() : !no_files);
    int deletions = 0, folders = 0, files = 0;
    const auto steps = [&] { return deletions + folders + files; };
    for (const MarkerOp& op : plan.ops) {
        if (op.kind == 'F' ? !op.staged : only_files) continue;
        const stdfs::path target = root / op.relative;
        if (const int error = links(op)) return steps() || touched ? -1 : error;
        if (op.kind == 'D') {
            if (const DWORD e = delete_unlisted(target, folded(op.name), listed)) {
                NXLOG_E("fs", "commit: deleting %s failed: error %lu", op.name.c_str(), e);
                return -1;
            }
            deletions++;
        } else if (op.kind == 'M') {
            if (stdfs::is_regular_file(target, ec)) stdfs::remove(target, ec);
            stdfs::create_directories(target, ec);
            if (ec) return -1;
            folders++;
        } else {
            stdfs::create_directories(target.parent_path(), ec);
            if (ec || links(op)) return -1;
            // A marker of 0.4.0 does not say that the file takes the place of a folder.
            DWORD e = delete_unlisted(target, folded(op.name), listed);
            if (!e) e = replace_file(plan.work / op.relative, target);
            if (e) {
                NXLOG_E("fs", "commit: moving %s failed: error %lu", op.name.c_str(), e);
                return -1;
            }
            files++;
        }
        if (g_crash_point > 1 && steps() >= g_crash_point - 1) return -1;
    }
    if (!fs_while_busy(ec, [&](std::error_code& e) { stdfs::remove(marker, e); })) {
        NXLOG_E("fs", "commit: removing the marker failed: error %d", ec.value());
        return -1;
    }
    stdfs::remove_all(plan.work, ec);      // nothing in it is needed any more
    NXLOG_I("fs", "save commit %s: %d deletions, %d folders, %d files", to_u8(root).c_str(), deletions, folders, files);
    return lost.empty() ? steps() : kFinishedInPart;
}

bool quarantine_marker(const stdfs::path& marker) {
    const stdfs::path rejected(marker.string() + ".invalid");
    return replace_file(marker, rejected) == 0;
}

// The caller holds RootLock. Every staged file stays in place until a pending decision can finish.
enum class Pending {
    kNone,       // no marker waits: there was none, or it was refused and is set aside, or it could be applied in part only
    kFinished,   // it was applied
    kRefused,    // it must not be applied, and could not be set aside yet: the save folder is right, and nothing can be committed until then
    kStuck       // it cannot be finished now (a file is held, the drive fails): the marker stays for the next attempt
};

Pending finish_pending_commit(const stdfs::path& root, const stdfs::path& marker) {
    if (host_path_state(marker) == HostPathState::kMissing) return Pending::kNone;
    const int n = apply_marker(marker, root);
    if (n == kInvalidMarker) {
        const bool quarantined = quarantine_marker(marker);
        NXLOG_E("fs", "rejected an invalid commit marker for %s%s", to_u8(root).c_str(), quarantined ? "" : " (quarantine failed)");
        return quarantined ? Pending::kNone : Pending::kRefused;
    }
    return n == kFinishedInPart ? Pending::kNone : n < 0 ? Pending::kStuck : Pending::kFinished;
}

// The same for a save that is opened, and removes what processes that no longer run have left beside it.
Pending recover_save(const stdfs::path& root, const stdfs::path& marker) {
    const Pending p = finish_pending_commit(root, marker);
    if (p >= Pending::kRefused) NXLOG_E("fs", "could not finish an interrupted commit of %s", to_u8(root).c_str());
    if (p == Pending::kFinished) NXLOG_W("fs", "finished an interrupted commit of %s", to_u8(root).c_str());
    if (p >= Pending::kRefused) return p;
    const std::string stem = root.filename().string();
    std::error_code ec;
    for (stdfs::directory_iterator it(root.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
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
    return p;
}

// The tag of a new round: no other mount uses it, and nothing has its name that another program may still hold.
std::string next_tag(const stdfs::path& root) {
    static std::atomic<uint32_t> rounds{0};
    for (;;) {
        const std::string tag = std::to_string(GetCurrentProcessId()) + "." + std::to_string(++rounds);
        const HostPathState state = host_path_state(work_for(root, tag));
        if (state == HostPathState::kMissing || state == HostPathState::kUnavailable) return tag;
    }
}

// `stem` followed by the first number that no file or folder uses.
stdfs::path free_name(const std::wstring& stem) {
    stdfs::path p;
    for (int i = 1; i <= 1000; ++i) {
        p = stem + std::to_wstring(i);
        if (host_path_state(p) == HostPathState::kMissing) break;
    }
    return p;
}

// Moves a file or a folder. Windows moves a folder as a whole or, while another program holds a file in it, not at all. 0, or the Windows error.
DWORD move_aside(const stdfs::path& from, const stdfs::path& to) {
    return while_busy([&]() -> DWORD { return MoveFileExW(from.c_str(), to.c_str(), 0) ? 0 : GetLastError(); });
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
            // Windows leaves out dots and spaces at the end of a name, so "save." and "save" are one file. Here they are one name as well.
            const bool named = !cur.empty();
            while (!cur.empty() && (cur.back() == '.' || cur.back() == ' ')) cur.pop_back();
            if (named && cur.empty()) {
                *err = rc::kInvalidArgument;
                return false;
            }
            if (named) parts.push_back(cur);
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
    // Journalled volumes, since the last commit. The names are folded(), with the game's spelling behind them.
    std::map<std::wstring, std::string> tomb;      // committed paths that the game deleted
    std::map<std::wstring, std::string> changed;   // files of the work folder: all of them have to be there when the game commits
    std::string marker_text;      // the decided commit, until it is finished
    bool staged = false;          // the game changed something
    bool lost = false;            // some of its changes are lost: commit() fails, until the game has heard it and changes something again
    bool patient = true;          // the decided commit was not waited for yet
    bool journal = false, ro = false, ok = false;

    bool direct() const { return !journal; }
    bool decision_pending() const { return writes && writes->decided; }   // protected by mu on the volume methods

    void begin_round() {
        const std::string tag = next_tag(root);
        work = work_for(root, tag);
        journal_file = stdfs::path(root.string() + ".journal." + tag);
        tomb.clear();
        changed.clear();
        marker_text.clear();
        staged = false;
        patient = true;
        writes->decided = false;
        writes->round++;
    }
    // What is still in the work folder is committed, or lost. A file or folder that another program holds there stays behind and cannot get into the next
    // round; a later start removes it (recover).
    void end_round() {
        std::error_code ec;
        stdfs::remove_all(work, ec);
        begin_round();
    }
    // The decided commit of an earlier mount waits for a file that another program holds. This mount takes it over: the game sees the decided state, and the
    // commit is finished before the first change. (A save that does not open is worse: Fortune's Weave quits.)
    bool adopt() {
        MarkerPlan plan;
        DWORD e = 0;
        for (int i = 0; i < 3 && (e = read_file(marker, &marker_text)) != 0; ++i)
            if (!busy_error(e)) return e == ERROR_FILE_NOT_FOUND;        // another process has finished it
        if (e) return false;                                             // half of it may be applied, and nobody can tell which
        if (!parse_marker(marker_text, root, &plan)) return true;        // it says nothing, and will be set aside
        work = plan.work;
        for (const MarkerOp& op : plan.ops)
            if (op.kind != 'M') (op.kind == 'D' ? tomb : changed)[folded("/" + op.name)] = "/" + op.name;
        writes->decided = true;
        return true;
    }
    // Every failure names its step in the log: a save that was not written must not pass unnoticed.
    uint32_t failed(const std::string& step, DWORD error = 0) const {
        const std::string code = error ? " (error " + std::to_string(error) + ")" : std::string();
        NXLOG_E("fs", "save commit %s: %s failed%s", to_u8(root).c_str(), step.c_str(), code.c_str());
        return rc::kGenericFailure;
    }
    // One rename makes marker_text the decided marker.
    uint32_t write_marker() const {
        if (const DWORD error = while_busy([&]() -> DWORD {
                HANDLE h = open_host(journal_file, true, CREATE_ALWAYS);
                if (h == INVALID_HANDLE_VALUE) return GetLastError();
                DWORD n = 0;
                const bool written = WriteFile(h, marker_text.data(), static_cast<DWORD>(marker_text.size()), &n, nullptr) && FlushFileBuffers(h);
                const DWORD e = written ? 0 : GetLastError();
                CloseHandle(h);
                return written && n != marker_text.size() ? ERROR_DISK_FULL : e;
            }))
            return failed("writing the journal", error);
        if (const DWORD error = while_busy([&]() -> DWORD {
                return MoveFileExW(journal_file.c_str(), marker.c_str(), MOVEFILE_WRITE_THROUGH) ? 0 : GetLastError();
            }))
            return failed("making the decided marker", error);
        return 0;
    }
    // Finishes the commit that this mount has decided. False: it has to wait, and nothing may change until then. True: it is over, and `lost` tells
    // when the save does not hold all of it.
    bool finish_decided() {
        const Hurry hurry(!patient);       // the game stands still meanwhile: one wait is enough
        patient = false;
        if (host_path_state(root) == HostPathState::kMissing) return false;      // the drive is gone
        MarkerPlan plan;
        parse_marker(marker_text, root, &plan);
        std::error_code ec;
        std::string text;
        const bool own = !read_file(marker, &text) && text == marker_text;       // not that of another process
        Pending p = finish_pending_commit(root, marker);
        if (p == Pending::kFinished && !own) p = Pending::kNone;
        if (p == Pending::kNone && !gone_on(root, plan) && std::any_of(plan.ops.begin(), plan.ops.end(), [&](const MarkerOp& op) {
                return op.kind == 'F' && stdfs::exists(work / op.relative, ec);
            })) {
            // Something has removed or damaged the marker. The decision stands: it is written again, but never over something newer.
            if (write_marker()) return false;
            p = finish_pending_commit(root, marker);
        }
        if (p >= Pending::kRefused) return false;
        bool complete = true;
        if (p == Pending::kNone) {
            // Somebody else has finished it, or a part of it is gone: what the save folder holds decides.
            const Listed listed = listed_in(plan);
            for (const MarkerOp& op : plan.ops) {
                if (op.kind == 'M' || (op.kind == 'D' && listed.count(folded(op.name)))) continue;
                const int there = op.kind == 'F' ? in_place(root, plan, op) : !stdfs::exists(root / op.relative, ec);
                if (there < 0 || (op.kind == 'D' && ec)) return false;
                complete = complete && there;
            }
        }
        end_round();
        lost = lost || !complete;
        return true;
    }
    // Called with mu held before every change. A commit that was decided but could not be applied is finished first, so a file that another
    // program held for a moment does not end saving for the session. False: it still cannot be finished, and nothing may change.
    bool settle() {
        if (!journal) return true;
        if (!staged) lost = false;       // the last commit has told it, and the game goes on
        if (decision_pending()) {
            RootLock lock(to_u8(root));
            std::lock_guard<std::mutex> hold(writes->mu);
            if (!finish_decided()) return false;
        }
        std::error_code ec;
        if (!staged) stdfs::create_directories(work, ec);        // from now on a missing work folder means that something took it
        if (ec) return false;
        staged = true;
        return true;
    }
    // A part of what the game changed is missing, and the rest alone is not what it saved: go back to the last complete state.
    uint32_t drop(const std::string& why) {
        end_round();
        writes->unwritten.clear();
        lost = true;
        return failed(why + "; saving the changes");
    }
    // Remembers a file that the game could not make or open for writing, until it can. (To find no file is an answer, not a failure.)
    uint32_t noted(const std::string& path, uint32_t r) {
        if (!writes) return r;
        std::lock_guard<std::mutex> hold(writes->mu);
        if (!r) writes->unwritten.erase(folded(path));
        else if (r == rc::kGenericFailure || r == rc::kTargetLocked) writes->unwritten.insert(folded(path));
        return r;
    }
    // Decides and applies a commit of everything that is staged (the caller holds the locks).
    uint32_t save() {
        // Phase 1: flush the changed files, write the change list, make it the decided marker with one rename.
        std::error_code ec;
        const bool there = stdfs::exists(work, ec);
        if (ec) return failed("looking for the work folder", static_cast<DWORD>(ec.value()));
        if (!there) return drop("the work folder is gone");
        std::vector<std::pair<std::string, bool>> entries;       // path, and whether it is a folder
        if (!fs_while_busy(ec, [&](std::error_code& e) {
                entries.clear();
                for (stdfs::recursive_directory_iterator it(work, e), end; !e && it != end; it.increment(e)) {
                    std::string g = to_u8(stdfs::relative(it->path(), work, e));
                    std::replace(g.begin(), g.end(), '\\', '/');
                    const bool folder = !e && it->is_directory(e);
                    if (e) break;
                    entries.emplace_back(std::move(g), folder);
                }
            }))
            return failed("listing the changed files", static_cast<DWORD>(ec.value()));   // a partial list must never be decided
        std::string folders, files;
        std::map<std::wstring, std::string> missing = changed;
        for (const auto& [g, folder] : entries) {
            if (folder) {
                folders += "M " + hex16(entries_at(root / u8(g))) + " " + g + "\n";
                continue;
            }
            uint64_t check = 0, old = 0;
            if (const DWORD error = flush_path(work / u8(g))) return failed("flushing " + g, error);
            if (const DWORD error = content_check(work / u8(g), &check)) return failed("reading " + g, error);
            if (!committed_check(root / u8(g), &old)) old = kNotRead;      // held by another program: the commit is decided, and waits for it
            files += "F " + hex16(old) + " " + hex16(check) + " " + g + "\n";
            missing.erase(folded("/" + g));
        }
        if (!missing.empty()) return drop(missing.begin()->second + " has disappeared");
        // Deleted, or the drive is gone. Another mount may make the save again: these changes do not belong to that one.
        if (host_path_state(root) == HostPathState::kMissing) return drop("the save folder is gone");
        marker_text = "V 3\nP " + to_u8(work.filename()).substr(to_u8(root.filename()).size() + 6) + "\n";       // what follows ".work."
        for (const auto& [name, path] : tomb) marker_text += "D " + hex16(entries_at(cpath(path))) + " " + rel_of(path) + "\n";
        marker_text += folders + files + "E " + std::to_string(tomb.size() + entries.size()) + "\n";
        MarkerPlan plan;
        if (!parse_marker(marker_text, root, &plan)) return failed("describing the changes");     // nobody could finish such a commit
        if (const uint32_t r = write_marker()) return r;
        writes->decided = true;

        // Phase 2: apply. A crash in here is repaired by the next recover().
        if (g_crash_point) {
            if (g_crash_point > 1) apply_marker(marker, root);
            return rc::kGenericFailure;
        }
        return finish_decided() ? 0 : failed("applying the decided marker");   // the marker and the staged files stay for the next attempt
    }
    stdfs::path cpath(const std::string& path) const { return root / u8(rel_of(path)); }
    stdfs::path wpath(const std::string& path) const { return (journal ? work : root) / u8(rel_of(path)); }

    // `path` or one of its parents was deleted since the last commit. While a decided commit waits for a busy file, some of its files are in the
    // committed folder already: they, and the folders that hold them, are not hidden.
    bool hidden(const std::string& path) const {
        const std::wstring name = folded(path);
        bool deleted = false;
        for (size_t i = 1; i <= name.size() && !deleted; ++i)
            if (i == name.size() || name[i] == L'/') deleted = tomb.count(name.substr(0, i)) != 0;
        if (!deleted || !decision_pending()) return deleted;
        const auto below = changed.lower_bound(name + L"/");
        return !changed.count(name) && (below == changed.end() || below->first.compare(0, name.size() + 1, name + L"/") != 0);
    }
    // The committed layer shows `path` unless it was deleted since the last commit.
    bool committed_visible(const std::string& path) const {
        if (!journal) return false;   // direct volumes have one layer (wpath == cpath)
        if (hidden(path)) return false;
        std::error_code ec;
        return stdfs::exists(cpath(path), ec) || ec;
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
        // What Windows cannot look at now is there: "not found" would tell the game that the player has no such save.
        const stdfs::path w = wpath(path);
        if (stdfs::exists(w, ec) || ec) {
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
        if (!changed.emplace(folded(path), path).second) {
            // Something took the version that the game had staged, and what it writes now goes on top of the committed one: such a mixture is not committed.
            std::lock_guard<std::mutex> hold(writes->mu);
            writes->unwritten.insert(L"?");
        }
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
        if (ec) return;
        RootLock lock(root);
        s.marker = stdfs::path(s.root.string() + ".commit");
        s.writes = std::make_shared<JournalWrites>();
        s.begin_round();                 // every mount starts from the committed state
        Pending p;
        {
            const Hurry hurry;           // what waits is taken over at once; the first change waits for it
            p = recover_save(s.root, s.marker);
        }
        if (p == Pending::kStuck && !s.adopt()) return;
        if (!read_only && !s.decision_pending() && !fs_while_busy(ec, [&](std::error_code& e) { stdfs::create_directories(s.work, e); })) {
            // The game does not tell the player when it cannot save. A save that can only be read must not look like a good one.
            NXLOG_E("fs", "nothing can be saved in %s: error %d", root.c_str(), ec.value());
            return;
        }
        s.ok = true;
        if (read_only) s.journal = s.decision_pending();      // it sees the committed files, or the decided state that still waits
    } else {
        s.ok = stdfs::is_directory(s.root, ec);
        if (!s.ok && !read_only) {
            stdfs::create_directories(s.root, ec);
            s.ok = stdfs::is_directory(s.root, ec);
        }
    }
}

Volume::~Volume() {
    if (!p_ || !p_->ok || !p_->writes || read_only_) return;
    RootLock lock(to_u8(p_->root));
    std::lock_guard<std::mutex> hold(p_->writes->mu);
    // A decided commit is tried once more. One that still has to wait keeps its work folder for the next mount. Changes that were not committed are dropped,
    // as they are when a save is unmounted on the console without Commit.
    const Hurry hurry;
    if (p_->decision_pending() && !p_->finish_decided()) return;
    std::error_code ec;
    stdfs::remove_all(p_->work, ec);
}

bool Volume::ok() const { return p_->ok; }

void Volume::set_crash_point_for_tests(int point) { g_crash_point = point; }
void Volume::set_patience_for_tests(int tries) { g_patience = tries; }

bool Volume::recover(const std::string& root) {
    RootLock lock(root);
    return recover_save(u8(root), stdfs::path(u8(root).string() + ".commit")) < Pending::kRefused;
}

uint32_t Volume::destroy(const std::string& root_s) {
    const stdfs::path root = u8(root_s), marker(root.string() + ".commit");
    RootLock lock(root_s);
    const stdfs::path old_root = free_name(root.wstring() + L".deleted." + std::to_wstring(GetCurrentProcessId()) + L".");
    DWORD e = 0;
    if (host_path_state(root) != HostPathState::kMissing) {
        // A commit that waits is finished first, or nothing is deleted: a process that is killed here leaves a whole save.
        if (finish_pending_commit(root, marker) >= Pending::kRefused) e = ERROR_SHARING_VIOLATION;
        if (!e) e = move_aside(root, old_root);
    }
    if (e) {
        NXLOG_E("fs", "deleting the save %s failed (error %lu)", root_s.c_str(), e);
        return rc::kTargetLocked;
    }
    std::error_code ec;                   // what another program still holds goes at a later start (recover)
    stdfs::remove(marker, ec);            // that of a save folder that somebody has removed by hand: the next save of this name would take over its files
    stdfs::remove_all(old_root, ec);
    return 0;
}

uint32_t Volume::create_file(const std::string& path, int64_t size) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    if (size < 0) return rc::kOutOfRange;
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->noted(path, make_file(path, size));
}

uint32_t Volume::make_file(const std::string& path, int64_t size) {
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
    if (p_->journal) p_->changed[folded(path)] = path;
    return 0;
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
    if (p_->committed_visible(path)) p_->tomb[folded(path)] = path;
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
    if (p_->committed_visible(path)) p_->tomb[folded(path)] = path;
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
        if (const DWORD e = move_aside(staged, aside)) {
            NXLOG_E("fs", "deleting the folder %s failed (error %lu)", path.c_str(), e);
            return rc::kTargetLocked;
        }
        stdfs::remove_all(aside, ec);     // what another program still holds goes at a later start (recover)
    }
    const std::wstring below = folded(path + "/");
    std::erase_if(p_->changed, [&](const auto& file) { return file.first.compare(0, below.size(), below) == 0; });
    if (p_->committed_visible(path)) p_->tomb[folded(path)] = path;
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
    if (p_->changed.erase(folded(from))) p_->changed[folded(to)] = to;
    if (p_->committed_visible(from)) p_->tomb[folded(from)] = from;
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
    const std::wstring below = folded(from + "/");
    const std::map<std::wstring, std::string> before = std::move(p_->changed);
    p_->changed.clear();
    for (const auto& [name, path] : before) {
        const std::string now = name.compare(0, below.size(), below) == 0 ? to + path.substr(from.size()) : path;
        p_->changed.emplace(name.compare(0, below.size(), below) == 0 ? folded(now) : name, now);
    }
    if (p_->committed_visible(from)) p_->tomb[folded(from)] = from;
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
    uint32_t r = open_host_file(path, mode, out);
    // The late unmount of another mount can move the file from the work folder to the save between the look and the opening: "not found" is asked twice.
    if (r == rc::kPathNotFound) r = open_host_file(path, mode, out);
    return mode & (kModeWrite | kModeAppend) ? p_->noted(path, r) : r;
}

uint32_t Volume::open_host_file(const std::string& path, uint32_t mode, std::shared_ptr<VFile>* out) {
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
    *out = std::make_shared<HostFile>(h, mode, write ? p_->writes : nullptr, folded(path));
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
    if (!p_->journal || read_only_) return 0;
    if (!ok()) return rc::kGenericFailure;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    RootLock lock(to_u8(s.root));
    std::lock_guard<std::mutex> hold_writes(s.writes->mu);
    if (s.decision_pending() ? !s.finish_decided() : finish_pending_commit(s.root, s.marker) >= Pending::kRefused)
        return s.failed("finishing the commit before");
    if (!s.writes->unwritten.empty()) return s.drop("a file could not be written");
    // Until a commit is decided, giving up means that the save is lost with this mount: a program that holds a file gets three times as long.
    uint32_t r = 0;
    for (int i = 0; i < 3 && s.staged && !s.decision_pending(); ++i) r = s.save();
    if (r) return r;
    return s.lost ? s.failed("some changes are lost; saving all of them") : 0;
}

}  // namespace nxrt::services::fs
