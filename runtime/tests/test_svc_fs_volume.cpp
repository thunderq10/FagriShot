// SPDX-License-Identifier: GPL-3.0-or-later
// Host-folder volumes (fs_volume.h): plain file operations, the journalled save semantics (copy on write, tombstones, two-phase commit,
// recovery after a crash between the phases) and path hygiene.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <fstream>

#include "../src/services/fs_volume.h"
#include "test_framework.h"

NXTEST_GROUP(svc_fs_volume)

namespace stdfs = std::filesystem;
using namespace nxrt::services::fs;

namespace {

struct TempDir {
    stdfs::path p;
    explicit TempDir(const char* tag) {
        p = stdfs::temp_directory_path() / (std::string("nxrt_fsv_") + tag + "_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        stdfs::remove_all(p, ec);
        stdfs::create_directories(p, ec);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(p, ec);
    }
    std::string root(const char* leaf) const { return (p / leaf).string(); }
};

std::string read_all(Volume& v, const std::string& path) {
    std::shared_ptr<VFile> f;
    if (v.open_file(path, kModeRead, &f)) return "<open failed>";
    int64_t sz = 0;
    f->get_size(&sz);
    std::string s(static_cast<size_t>(sz), '\0');
    uint64_t got = 0;
    f->read(0, s.data(), s.size(), &got);
    s.resize(static_cast<size_t>(got));
    return s;
}

bool put(Volume& v, const std::string& path, const std::string& data, bool create = true) {
    if (create && v.create_file(path, 0) != 0) return false;
    std::shared_ptr<VFile> f;
    if (v.open_file(path, kModeWrite | kModeAppend, &f)) return false;
    return f->write(0, data.data(), data.size()) == 0 && f->set_size(static_cast<int64_t>(data.size())) == 0;
}

// For cases in which a file stays held: it is tried once, without the second of waiting that a brief lock gets.
struct Impatient {
    Impatient() { Volume::set_patience_for_tests(0); }
    ~Impatient() { Volume::set_patience_for_tests(20); }
};

// The work folder that a mount of this process uses now: the one with the highest number.
stdfs::path own_work(const stdfs::path& root) {
    const std::string stem = root.filename().string() + ".work." + std::to_string(GetCurrentProcessId()) + ".";
    stdfs::path found = root.parent_path() / (stem + "0");
    int best = 0;
    std::error_code ec;
    for (stdfs::directory_iterator it(root.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        const int n = name.compare(0, stem.size(), stem) == 0 ? std::atoi(name.c_str() + stem.size()) : 0;
        if (n > best) best = n, found = it->path();
    }
    return found;
}

bool names_are(Volume& v, const std::string& dir, std::initializer_list<const char*> want) {
    std::vector<DirItem> items;
    if (v.list_dir(dir, &items)) return false;
    if (items.size() != want.size()) return false;
    size_t i = 0;
    for (const char* w : want)
        if (items[i++].name != w) return false;
    return true;
}

}  // namespace

NXTEST(normalize_paths) {
    std::string out;
    uint32_t err = 0;
    CHECK(normalize_path("/a/b", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/a/b"));
    CHECK(normalize_path("//a///b//", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/a/b"));
    CHECK(normalize_path("/", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/"));
    CHECK(!normalize_path("a/b", 0x301, &out, &err));            // not rooted
    CHECK(!normalize_path("/a/../b", 0x301, &out, &err));
    CHECK(!normalize_path("/a/./b", 0x301, &out, &err));
    CHECK(!normalize_path("/a\\b", 0x301, &out, &err));
    CHECK(!normalize_path("/a:b", 0x301, &out, &err));
    CHECK(normalize_path("/a./b. /c", 0x301, &out, &err));       // Windows leaves out dots and spaces at the end of a name
    CHECK_EQ(out, std::string("/a/b/c"));
    CHECK(!normalize_path("/a/...", 0x301, &out, &err));
    CHECK(!normalize_path("/ /a", 0x301, &out, &err));
    CHECK_EQ(err, nxrt::services::fs::rc::kInvalidArgument);
    std::string longp = "/" + std::string(0x310, 'x');
    CHECK(!normalize_path(longp.c_str(), 0x301, &out, &err));
    CHECK_EQ(err, nxrt::services::fs::rc::kTooLongPath);
    char unterminated[4] = {'/', 'a', 'b', 'c'};
    CHECK(!normalize_path(unterminated, 4, &out, &err));
}

NXTEST(direct_volume_basic_operations) {
    TempDir t("direct");
    Volume v(t.root("d"), false, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(v.create_dir("/sub"), 0u);
    CHECK_EQ(v.create_dir("/sub"), rc::kPathAlreadyExists);
    CHECK_EQ(v.create_dir("/x/y"), rc::kPathNotFound);          // parent missing
    CHECK(put(v, "/sub/a.txt", "hello"));
    CHECK_EQ(v.create_file("/sub/a.txt", 0), rc::kPathAlreadyExists);
    CHECK_EQ(read_all(v, "/sub/a.txt"), std::string("hello"));
    uint32_t type = 9;
    CHECK_EQ(v.entry_type("/sub", &type), 0u);
    CHECK_EQ(type, 0u);
    CHECK_EQ(v.entry_type("/sub/a.txt", &type), 0u);
    CHECK_EQ(type, 1u);
    CHECK_EQ(v.entry_type("/nope", &type), rc::kPathNotFound);
    CHECK_EQ(v.delete_dir("/sub"), rc::kDirectoryNotEmpty);
    CHECK_EQ(v.rename_file("/sub/a.txt", "/sub/b.txt"), 0u);
    CHECK(names_are(v, "/sub", {"b.txt"}));
    CHECK_EQ(v.rename_dir("/sub", "/moved"), 0u);
    CHECK_EQ(read_all(v, "/moved/b.txt"), std::string("hello"));
    CHECK_EQ(v.delete_file("/moved/b.txt"), 0u);
    CHECK_EQ(v.delete_dir("/moved"), 0u);
    CHECK(names_are(v, "/", {}));
    // size, sparse growth
    CHECK_EQ(v.create_file("/big", 4096), 0u);
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/big", kModeRead, &f) == 0);
    int64_t sz = 0;
    f->get_size(&sz);
    CHECK_EQ(sz, 4096);
    // commit on a direct volume is a no-op
    CHECK_EQ(v.commit(), 0u);
}

NXTEST(file_open_modes) {
    TempDir t("modes");
    Volume v(t.root("d"), false, false, 0);
    REQUIRE(put(v, "/f", "abcd"));
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/f", kModeRead, &f) == 0);
    CHECK_EQ(f->write(0, "x", 1), rc::kWriteNotPermitted);
    uint64_t got = 99;
    char buf[8] = {};
    CHECK_EQ(f->read(2, buf, 8, &got), 0u);                   // short read at the end
    CHECK_EQ(got, 2u);
    CHECK_EQ(f->read(10, buf, 8, &got), 0u);                  // past the end: nothing, not an error
    CHECK_EQ(got, 0u);
    REQUIRE(v.open_file("/f", kModeWrite, &f) == 0);
    CHECK_EQ(f->write(2, "xyz", 3), rc::kNoAppend);           // would extend the file without the append mode
    CHECK_EQ(f->write(1, "XY", 2), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("aXYd"));
    REQUIRE(v.open_file("/f", kModeWrite | kModeAppend, &f) == 0);
    CHECK_EQ(f->write(4, "!!", 2), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("aXYd!!"));
    CHECK_EQ(v.open_file("/missing", kModeRead, &f), rc::kPathNotFound);
}

NXTEST(read_only_volume_refuses_writes) {
    TempDir t("ro");
    {
        Volume w(t.root("d"), false, false, 0);
        REQUIRE(put(w, "/f", "data"));
    }
    Volume v(t.root("d"), false, true, 0);
    REQUIRE(v.ok());
    CHECK_EQ(read_all(v, "/f"), std::string("data"));
    CHECK_EQ(v.create_file("/g", 0), rc::kReadOnlyFileSystem);
    CHECK_EQ(v.delete_file("/f"), rc::kReadOnlyFileSystem);
    CHECK_EQ(v.create_dir("/d"), rc::kReadOnlyFileSystem);
    std::shared_ptr<VFile> f;
    CHECK_EQ(v.open_file("/f", kModeWrite, &f), rc::kReadOnlyFileSystem);
}

NXTEST(journal_uncommitted_changes_are_dropped) {
    TempDir t("drop");
    {
        Volume v(t.root("save"), true, false, 0);
        REQUIRE(v.ok());
        CHECK(put(v, "/kept", "one"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/lost", "two"));
        CHECK_EQ(read_all(v, "/lost"), std::string("two"));    // visible inside the session
        CHECK(put(v, "/kept", "changed", false));
        CHECK_EQ(read_all(v, "/kept"), std::string("changed"));
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/kept"), std::string("one"));         // the committed content
    uint32_t type;
    CHECK_EQ(v.entry_type("/lost", &type), rc::kPathNotFound);
    // The committed folder was never written outside commit: the file there still holds the old bytes.
    std::ifstream in(t.p / "save" / "kept", std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(s, std::string("one"));
}

NXTEST(journal_commit_applies_changes_and_deletions) {
    TempDir t("commit");
    Volume v(t.root("save"), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(v.create_dir("/d"), 0u);
    CHECK(put(v, "/d/a", "A"));
    CHECK(put(v, "/d/b", "B"));
    CHECK(put(v, "/top", "T"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(stdfs::exists(t.p / "save" / "d" / "a"));
    // modify, delete, create, rename, all in one commit
    CHECK(put(v, "/d/a", "A2", false));
    CHECK_EQ(v.delete_file("/d/b"), 0u);
    CHECK(put(v, "/d/c", "C"));
    CHECK_EQ(v.rename_file("/top", "/d/top2"), 0u);
    CHECK(names_are(v, "/d", {"a", "c", "top2"}));              // the union view before the commit
    CHECK(names_are(v, "/", {"d"}));
    CHECK(stdfs::exists(t.p / "save" / "d" / "b"));             // still committed on disk
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "d" / "b"));
    CHECK(!stdfs::exists(t.p / "save" / "top"));
    CHECK(stdfs::exists(t.p / "save" / "d" / "top2"));
    CHECK_EQ(read_all(v, "/d/a"), std::string("A2"));
    CHECK(names_are(v, "/d", {"a", "c", "top2"}));
    CHECK(!stdfs::exists(t.p / "save.commit"));                 // marker removed
    // delete a directory tree that is committed, re-create it empty, commit: children are gone
    CHECK_EQ(v.delete_dir_recursive("/d"), 0u);
    CHECK_EQ(v.create_dir("/d"), 0u);
    CHECK(names_are(v, "/d", {}));
    CHECK(put(v, "/d/new", "N"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "d" / "a"));
    CHECK_EQ(read_all(v, "/d/new"), std::string("N"));
    CHECK(names_are(v, "/d", {"new"}));
}

NXTEST(journal_delete_then_recreate_same_path) {
    TempDir t("recreate");
    Volume v(t.root("save"), true, false, 0);
    CHECK(put(v, "/f", "old"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.delete_file("/f"), 0u);
    uint32_t type;
    CHECK_EQ(v.entry_type("/f", &type), rc::kPathNotFound);
    CHECK(put(v, "/f", "new"));
    CHECK_EQ(read_all(v, "/f"), std::string("new"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("new"));
    std::ifstream in(t.p / "save" / "f", std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(s, std::string("new"));
}

NXTEST(journal_rename_directory_with_committed_children) {
    TempDir t("rendir");
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(v.create_dir("/a"), 0u);
    CHECK_EQ(v.create_dir("/a/sub"), 0u);
    CHECK(put(v, "/a/x", "X"));
    CHECK(put(v, "/a/sub/y", "Y"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.rename_dir("/a", "/b"), 0u);
    CHECK(names_are(v, "/", {"b"}));
    CHECK_EQ(read_all(v, "/b/sub/y"), std::string("Y"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "a"));
    CHECK_EQ(read_all(v, "/b/x"), std::string("X"));
    CHECK_EQ(read_all(v, "/b/sub/y"), std::string("Y"));
}

NXTEST(journal_crash_after_decision_rolls_forward) {
    TempDir t("crash1");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/f", "before"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/f", "after", false));
        CHECK(put(v, "/g", "G"));
        Volume::set_crash_point_for_tests(1);       // decided (marker renamed), nothing applied
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
        CHECK(stdfs::exists(t.p / "save.commit"));
        // the committed folder is still the old state
        std::ifstream in(t.p / "save" / "f", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK_EQ(s, std::string("before"));
    }   // the "crashed" process goes away: work folder kept because the marker exists
    Volume v(t.root("save"), true, false, 0);       // next mount recovers
    CHECK_EQ(read_all(v, "/f"), std::string("after"));
    CHECK_EQ(read_all(v, "/g"), std::string("G"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
}

NXTEST(journal_crash_inside_apply_rolls_forward) {
    TempDir t("crash2");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/a", "1"));
        CHECK(put(v, "/b", "2"));
        CHECK(put(v, "/c", "3"));
        Volume::set_crash_point_for_tests(2);       // stop after the first applied step
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/a"), std::string("1"));
    CHECK_EQ(read_all(v, "/b"), std::string("2"));
    CHECK_EQ(read_all(v, "/c"), std::string("3"));
}

NXTEST(journal_rejects_marker_selected_roots) {
    TempDir t("marker_roots");
    const stdfs::path root = t.p / "save";
    const stdfs::path outside = t.p / "outside";
    const stdfs::path outside_work = t.p / "outside_work";
    std::error_code ec;
    stdfs::create_directories(root, ec);
    stdfs::create_directories(outside, ec);
    stdfs::create_directories(outside_work, ec);
    std::ofstream(outside / "victim") << "keep";
    std::ofstream(outside_work / "placed") << "payload";
    const stdfs::path marker(root.string() + ".commit");
    std::ofstream(marker) << "W " << outside_work.string() << "\nR " << outside.string() << "\nD victim\nF placed\n";

    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK(stdfs::exists(outside / "victim"));
    CHECK(!stdfs::exists(outside / "placed"));
    CHECK(!stdfs::exists(marker));
    CHECK(stdfs::exists(stdfs::path(marker.string() + ".invalid")));
}

NXTEST(journal_rejects_escaping_marker_operands) {
    TempDir t("marker_operands");
    const DWORD pid = GetCurrentProcessId();
    for (int i = 0; i < 3; ++i) {
        const stdfs::path root = t.p / ("save" + std::to_string(i));
        const stdfs::path victim = t.p / ("victim" + std::to_string(i));
        const stdfs::path work(root.string() + ".work." + std::to_string(pid));
        const stdfs::path marker(root.string() + ".commit");
        std::error_code ec;
        stdfs::create_directories(root, ec);
        stdfs::create_directories(work, ec);
        std::ofstream(victim) << "keep";
        std::string operand;
        if (i == 0) operand = "../" + victim.filename().string();
        else if (i == 1) operand = victim.generic_string();
        else operand = "..\\" + victim.filename().string();
        std::ofstream(marker) << "W " << work.string() << "\nR " << root.string() << "\nD " << operand << "\n";

        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        CHECK(stdfs::exists(victim));
        CHECK(!stdfs::exists(marker));
        CHECK(stdfs::exists(stdfs::path(marker.string() + ".invalid")));
    }
}

NXTEST(journal_valid_legacy_marker_rolls_forward) {
    TempDir t("marker_legacy");
    const stdfs::path root = t.p / "save";
    const stdfs::path work(root.string() + ".work." + std::to_string(GetCurrentProcessId()));
    const stdfs::path marker(root.string() + ".commit");
    std::error_code ec;
    stdfs::create_directories(root, ec);
    stdfs::create_directories(work, ec);
    std::ofstream(work / "recovered") << "data";
    std::ofstream(marker) << "W " << work.string() << "\nR " << root.string() << "\nF recovered\n";

    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(read_all(v, "/recovered"), std::string("data"));
    CHECK(!stdfs::exists(marker));
}

NXTEST(journal_locked_destination_preserves_pending_commit) {
    Impatient quick;
    TempDir t("locked_commit");
    const auto root = t.p / "save";
    Volume writer(root.string(), true, false, 0);
    REQUIRE(put(writer, "/slot", "old"));
    REQUIRE(writer.commit() == 0);
    REQUIRE(put(writer, "/slot", "new", false));
    std::shared_ptr<VFile> file;
    REQUIRE(writer.open_file("/slot", kModeWrite, &file) == 0);
    HANDLE reader = CreateFileW((root / "slot").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(reader != INVALID_HANDLE_VALUE);
    CHECK(writer.commit() != 0);
    CHECK(writer.commit() != 0);
    CHECK_EQ(writer.delete_file("/slot"), rc::kTargetLocked);
    CHECK_EQ(file->write(0, "bad", 3), rc::kTargetLocked);
    {
        Volume reopen(root.string(), true, false, 0);      // the next mount sees what was decided, and cannot change anything yet
        REQUIRE(reopen.ok());
        CHECK_EQ(read_all(reopen, "/slot"), std::string("new"));
        CHECK_EQ(reopen.delete_file("/slot"), rc::kTargetLocked);
        CHECK(!put(reopen, "/slot", "bad", false));
        Volume reader_view(root.string(), true, true, 0);
        REQUIRE(reader_view.ok());
        CHECK_EQ(read_all(reader_view, "/slot"), std::string("new"));
    }
    CloseHandle(reader);
    REQUIRE(writer.commit() == 0);
    file.reset();
    CHECK_EQ(read_all(writer, "/slot"), std::string("new"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
    CHECK(put(writer, "/slot", "next", false));
    {
        Volume reader_view(root.string(), true, true, 0);
        REQUIRE(reader_view.ok());
        CHECK_EQ(read_all(reader_view, "/slot"), std::string("new"));
    }
    CHECK_EQ(writer.commit(), 0u);
    CHECK_EQ(read_all(writer, "/slot"), std::string("next"));
}

NXTEST(journal_retries_partially_applied_commit_of_exited_writer) {
    Impatient quick;
    TempDir t("locked_replay");
    const auto root = t.p / "save", work = t.p / "save.work.4000000000", marker = t.p / "save.commit";
    Volume next_writer(root.string(), true, false, 0);
    REQUIRE(next_writer.ok());
    REQUIRE(put(next_writer, "/later", "independent"));
    // The previous writer recreated a directory and moved its first file before it exited.
    stdfs::create_directories(root / "dir");
    stdfs::create_directories(work);
    std::ofstream(root / "dir" / "restored") << "kept";
    std::ofstream(root / "slot") << "old";
    std::ofstream(work / "slot") << "new";
    std::ofstream(marker) << "V 2\nP 4000000000\nD dir\nM dir\nF dir/restored\nF slot\n";
    HANDLE reader = CreateFileW((root / "slot").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(reader != INVALID_HANDLE_VALUE);
    CHECK(!Volume::recover(root.string()));
    CHECK(next_writer.commit() != 0);
    CHECK(stdfs::exists(marker));
    CHECK(stdfs::exists(work / "slot"));
    CloseHandle(reader);
    CHECK_EQ(next_writer.commit(), 0u);
    CHECK_EQ(read_all(next_writer, "/dir/restored"), std::string("kept"));
    CHECK_EQ(read_all(next_writer, "/slot"), std::string("new"));
    CHECK_EQ(read_all(next_writer, "/later"), std::string("independent"));
}

NXTEST(journal_crash_before_decision_changes_nothing) {
    TempDir t("crash0");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/f", "base"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/f", "wip", false));
        // process killed with only a half written journal and no marker
        std::ofstream(t.p / ("save.journal." + std::to_string(GetCurrentProcessId()))) << "W x\nR y\nD f\n";
    }
    stdfs::remove(t.p / ("save.journal." + std::to_string(GetCurrentProcessId())));
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/f"), std::string("base"));
}

NXTEST(journal_dead_process_leftovers_are_discarded) {
    TempDir t("dead");
    stdfs::create_directories(t.p / "save");
    stdfs::create_directories(t.p / "save.work.4000000000");   // a pid that does not run
    std::ofstream(t.p / "save.journal.4000000000") << "junk";
    Volume v(t.root("save"), true, false, 0);
    CHECK(!stdfs::exists(t.p / "save.work.4000000000"));
    CHECK(!stdfs::exists(t.p / "save.journal.4000000000"));
}

NXTEST(journal_space_accounting) {
    TempDir t("space");
    Volume v(t.root("save"), true, false, 1000);
    CHECK_EQ(v.capacity(), 1000u);
    CHECK(put(v, "/f", std::string(300, 'x')));
    CHECK_EQ(v.used_bytes(), 300u);
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.used_bytes(), 300u);
    CHECK_EQ(v.delete_file("/f"), 0u);
    CHECK_EQ(v.used_bytes(), 0u);
}

// Another program (a backup tool, a virus scanner) holds a staged file while the game commits. The commit must not decide on a list it could
// not read completely: nothing changes on disk, the session goes on, and the next commit writes everything.
NXTEST(journal_busy_staged_file_is_never_decided) {
    Impatient quick;
    TempDir t("busy_stage");
    const auto root = t.p / "save", marker = t.p / "save.commit";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "old"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/slot", "new", false));
    REQUIRE(put(v, "/other", "other"));
    const stdfs::path work = own_work(root);
    HANDLE busy = CreateFileW((work / "slot").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(busy != INVALID_HANDLE_VALUE);
    CHECK(v.commit() != 0);
    CHECK(!stdfs::exists(marker));
    CHECK(!stdfs::exists(root / "other"));
    CHECK_EQ(stdfs::file_size(root / "slot"), 3u);
    CHECK(put(v, "/third", "3"));                   // no decision is pending, so the game can go on writing
    CloseHandle(busy);
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(marker));
    Volume again(root.string(), true, true, 0);
    CHECK_EQ(read_all(again, "/slot"), std::string("new"));
    CHECK_EQ(read_all(again, "/other"), std::string("other"));
    CHECK_EQ(read_all(again, "/third"), std::string("3"));
}

// ---- what a save has to survive -----------------------------------------------------------------------------------------------------
// Found by an independent review of the save code. Each case states what must hold; one that fails shows a way to lose or mix up a save.
#include <winioctl.h>

#include <atomic>
#include <memory>
#include <functional>
#include <map>
#include <random>
#include <thread>

namespace {

// These cases run for a few seconds. After a change to the save code run them at full length: NXRT_SAVE_STRESS=1.
bool stress() { return std::getenv("NXRT_SAVE_STRESS") != nullptr; }

std::string host_text(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "<missing>";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Another program's handle on a file or folder. Share mode 0 shuts everybody out; read | write is what Python's open() and many tools use.
struct OtherProgram {
    HANDLE h;
    OtherProgram(const stdfs::path& p, DWORD share, DWORD access = GENERIC_READ)
        : h(CreateFileW(p.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)) {}
    ~OtherProgram() { close(); }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
    void close() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
};

bool make_junction(const stdfs::path& link, const stdfs::path& target) {
    std::error_code ec;
    stdfs::create_directories(link, ec);
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring print = stdfs::absolute(target).wstring(), sub = L"\\??\\" + print;
    struct {
        DWORD tag;
        WORD len, reserved, sub_off, sub_len, print_off, print_len;
        wchar_t path[1024];
    } b{};
    b.tag = IO_REPARSE_TAG_MOUNT_POINT;
    b.sub_len = static_cast<WORD>(sub.size() * 2);
    b.print_off = static_cast<WORD>(b.sub_len + 2);
    b.print_len = static_cast<WORD>(print.size() * 2);
    std::memcpy(b.path, sub.data(), b.sub_len);
    std::memcpy(b.path + sub.size() + 1, print.data(), b.print_len);
    b.len = static_cast<WORD>(8 + b.sub_len + 2 + b.print_len + 2);
    DWORD n = 0;
    const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &b, b.len + 8u, nullptr, 0, &n, nullptr) != FALSE;
    CloseHandle(h);
    return ok;
}

// The way a game saves: open for writing, write, close, commit; it stops at the first error.
uint32_t game_save(Volume& v, const std::string& path, const std::string& data) {
    {
        uint32_t type = 0;
        if (v.entry_type(path, &type) == rc::kPathNotFound)
            if (const uint32_t r = v.create_file(path, 0)) return r;
        std::shared_ptr<VFile> f;
        if (const uint32_t r = v.open_file(path, kModeWrite | kModeAppend, &f)) return r;
        if (const uint32_t r = f->set_size(static_cast<int64_t>(data.size()))) return r;
        if (const uint32_t r = f->write(0, data.data(), data.size())) return r;
        if (const uint32_t r = f->flush()) return r;
    }
    return v.commit();
}


}  // namespace

// A marker that is refused because a folder of the save is a junction (or, the same attribute, a file kept by OneDrive or another cloud drive).
NXTEST(save_refused_marker_is_not_a_successful_save) {
    TempDir t("rev_reparse");
    const auto root = t.p / "save", elsewhere = t.p / "other_drive";
    stdfs::create_directories(root);
    stdfs::create_directories(elsewhere);
    std::ofstream(elsewhere / "slot") << "old";
    REQUIRE(make_junction(root / "000", elsewhere));
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    REQUIRE(read_all(v, "/000/slot") == "old");
    REQUIRE(put(v, "/000/slot", "new", false));
    const uint32_t first = v.commit(), second = v.commit();
    std::printf("    commit 0x%x, commit again 0x%x, on disk '%s', the game reads '%s'\n", first, second, host_text(elsewhere / "slot").c_str(),
                read_all(v, "/000/slot").c_str());
    if (first == 0 || second == 0) CHECK_EQ(host_text(elsewhere / "slot"), std::string("new"));
}

// The same when a part of it was applied before: it stays, the save does not open half old and half new, and the rest follows later.
NXTEST(save_refused_marker_after_a_partial_apply_does_not_mix) {
    Impatient quick;
    TempDir t("rev_mix");
    const auto root = t.p / "save", elsewhere = t.p / "other_drive";
    stdfs::create_directories(elsewhere);
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/a", "1"));
        REQUIRE(put(v, "/b", "1"));
        REQUIRE(v.create_dir("/c") == 0);
        REQUIRE(put(v, "/c/x", "1"));
        REQUIRE(v.commit() == 0);
        REQUIRE(put(v, "/a", "2", false));
        REQUIRE(put(v, "/b", "2", false));
        REQUIRE(put(v, "/c/x", "2", false));
        OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        CHECK(v.commit() != 0);           // a is moved, b is busy
        backup.close();
        // the player (or a sync program) turns the folder into a link before the next attempt
        stdfs::rename(root / "c" / "x", elsewhere / "x");
        stdfs::remove(root / "c");
        REQUIRE(make_junction(root / "c", elsewhere));
        CHECK(v.commit() != 0);
    }
    {
        Volume next(root.string(), true, false, 0);       // on disk the save is half old, half new: the game sees the decided state
        REQUIRE(next.ok());
        CHECK_EQ(read_all(next, "/a") + read_all(next, "/b") + read_all(next, "/c/x"), std::string("222"));
        CHECK(next.create_file("/y", 0) != 0);
        CHECK(next.commit() != 0);
    }
    CHECK(stdfs::exists(t.p / "save.commit"));
    // the link is gone again: the rest follows
    stdfs::remove(root / "c");
    stdfs::create_directories(root / "c");
    stdfs::rename(elsewhere / "x", root / "c" / "x");
    Volume again(root.string(), true, false, 0);
    REQUIRE(again.ok());
    CHECK_EQ(host_text(root / "a"), std::string("2"));
    CHECK_EQ(host_text(root / "b"), std::string("2"));
    CHECK_EQ(host_text(root / "c" / "x"), std::string("2"));
}

// A backup program holds the old file for a moment while the game saves. The lock is gone long before the next save.
NXTEST(save_brief_lock_does_not_end_saving_for_the_session) {
    TempDir t("rev_latch");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(game_save(v, "/auto", "1") == 0);
        {
            OtherProgram backup(root / "auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(game_save(v, "/auto", "2") != 0);
        }
        for (int i = 3; i <= 6; ++i) {
            const uint32_t r = game_save(v, "/auto", std::to_string(i));
            std::printf("    save %d -> 0x%x\n", i, r);
            CHECK_EQ(r, 0u);
        }
    }
    Volume next(root.string(), true, false, 0);
    std::printf("    after the restart the game reads '%s'\n", read_all(next, "/auto").c_str());
    CHECK_EQ(read_all(next, "/auto"), std::string("6"));
}

// The same when only clearing the work folder fails: the save is complete on disk, yet the session cannot save any more.
NXTEST(save_busy_work_folder_does_not_end_saving_for_the_session) {
    TempDir t("rev_latch2");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/000") == 0);
    REQUIRE(game_save(v, "/000/auto", "1") == 0);
    uint32_t r2;
    {
        std::shared_ptr<VFile> f;
        REQUIRE(v.open_file("/000/auto", kModeWrite | kModeAppend, &f) == 0);   // makes <work>/000
        f.reset();
        OtherProgram scanner(own_work(root) / "000", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        r2 = game_save(v, "/000/auto", "2");
    }
    const uint32_t r3 = game_save(v, "/000/auto", "3");
    std::printf("    save 2 -> 0x%x (on disk '%s'), save 3 -> 0x%x\n", r2, host_text(root / "000" / "auto").c_str(), r3);
    CHECK_EQ(r2, 0u);
    CHECK_EQ(r3, 0u);
    CHECK_EQ(read_all(v, "/000/auto"), std::string("3"));
}

// The staged files are gone (another mount's destructor, a cleaning tool): Commit must not say that they were saved.
NXTEST(save_commit_without_the_staged_files_is_not_a_success) {
    TempDir t("rev_gone");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/slot", "one") == 0);
    REQUIRE(put(v, "/slot", "two", false));
    stdfs::remove_all(own_work(root));
    const uint32_t r = v.commit();
    std::printf("    commit 0x%x, on disk '%s'\n", r, host_text(root / "slot").c_str());
    CHECK(r != 0);
}

// open_save_volume makes a new Volume as soon as the last reference to the old one is gone, while the old destructor may still run on another
// thread. Both use the work folder of the process id.
NXTEST(save_closing_the_old_mount_keeps_the_files_of_the_new_one) {
    TempDir t("rev_two");
    const auto root = t.p / "save";
    auto old_mount = std::make_unique<Volume>(root.string(), true, false, 0);
    REQUIRE(game_save(*old_mount, "/slot", "one") == 0);
    Volume new_mount(root.string(), true, false, 0);
    REQUIRE(new_mount.ok());
    REQUIRE(put(new_mount, "/slot", "two", false));
    old_mount.reset();
    const uint32_t r = new_mount.commit();
    std::printf("    commit 0x%x, on disk '%s'\n", r, host_text(root / "slot").c_str());
    if (r == 0) CHECK_EQ(host_text(root / "slot"), std::string("two"));
}

// The same with real threads, as tight as it gets: the new Volume is made the moment the weak pointer has expired.
NXTEST(save_remount_race) {
    TempDir t("rev_race");
    const auto root = t.p / "save";
    int lost = 0, refused = 0, first_lost = -1;
    const int rounds = stress() ? 1500 : 60;
    for (int i = 0; i < rounds; ++i) {
        auto old_mount = std::make_shared<Volume>(root.string(), true, false, 0);
        std::weak_ptr<Volume> weak = old_mount;
        std::thread closer([m = std::move(old_mount)]() mutable { m.reset(); });
        while (!weak.expired()) YieldProcessor();
        uint32_t r = 1;
        const std::string data = std::to_string(i);
        {
            Volume v(root.string(), true, false, 0);
            if (v.ok()) r = game_save(v, "/slot", data);
        }
        closer.join();
        if (r) refused++;
        else if (host_text(root / "slot") != data && !lost++) first_lost = i;
    }
    std::printf("    %d rounds: %d reported as saved but not on disk (first in round %d), %d refused\n", rounds, lost, first_lost, refused);
    CHECK_EQ(lost, 0);
    CHECK_EQ(refused, 0);
}

// Delete a committed folder, create a file of the same name.
NXTEST(save_file_in_place_of_a_deleted_folder) {
    TempDir t("rev_type");
    const auto root = t.p / "save";
    uint32_t r = 0;
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/x", "x"));
        REQUIRE(put(v, "/slot", "progress"));
        REQUIRE(v.commit() == 0);
        REQUIRE(v.delete_dir_recursive("/d") == 0);
        REQUIRE(put(v, "/d", "now a file"));
        r = v.commit();
    }
    Volume next(root.string(), true, false, 0);
    std::printf("    commit 0x%x, the next start opens the save: %s\n", r, next.ok() ? "yes" : "no");
    CHECK_EQ(r, 0u);
    CHECK(next.ok());
}

// A committed file with the read-only attribute (copied back from a disc or a backup, or set by the player to keep a save).
NXTEST(save_read_only_file_in_the_save) {
    TempDir t("rev_ro");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/slot", "one"));
        REQUIRE(put(v, "/other", "one"));
        REQUIRE(v.commit() == 0);
    }
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_READONLY);
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        const uint32_t slot = game_save(v, "/slot", "two"), other = game_save(v, "/other", "two");
        std::printf("    saving the read-only file 0x%x, then another file 0x%x (on disk '%s')\n", slot, other, host_text(root / "other").c_str());
        CHECK(slot != rc::kPathNotFound);
        CHECK_EQ(other, 0u);
    }
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        REQUIRE(v.delete_file("/slot") == 0);
        REQUIRE(put(v, "/slot", "three"));
        const uint32_t r = v.commit();
        std::printf("    delete, create and commit 0x%x (on disk '%s')\n", r, host_text(root / "slot").c_str());
        CHECK_EQ(r, 0u);
    }
    {
        Volume v(root.string(), true, false, 0);
        std::printf("    the next start opens the save: %s\n", v.ok() ? "yes" : "no");
        CHECK(v.ok());
    }
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_NORMAL);
}

// The listing of a folder fails for a moment. That is not an empty folder.
NXTEST(save_unreadable_folder_is_not_an_empty_one) {
    TempDir t("rev_scan");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/d") == 0);
    REQUIRE(put(v, "/d/x", "progress"));
    REQUIRE(v.commit() == 0);
    uint32_t listed = 0, deleted = 0;
    std::vector<DirItem> items;
    {
        OtherProgram backup(root / "d", 0);
        REQUIRE(backup.ok());
        listed = v.list_dir("/d", &items);
        deleted = v.delete_dir("/d");          // the console refuses: the folder is not empty
    }
    const uint32_t r = v.commit();
    std::printf("    list 0x%x (%zu entries), delete_dir 0x%x, commit 0x%x, /d/x on disk '%s'\n", listed, items.size(), deleted, r,
                host_text(root / "d" / "x").c_str());
    CHECK(listed != 0);
    CHECK(deleted != 0);
    CHECK_EQ(host_text(root / "d" / "x"), std::string("progress"));
}

// rename_dir copies the committed files first; a listing that fails half way must not count as all of them.
NXTEST(save_rename_of_an_unreadable_folder_keeps_its_files) {
    TempDir t("rev_ren");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/d") == 0);
    REQUIRE(put(v, "/d/x", "progress"));
    REQUIRE(v.commit() == 0);
    uint32_t renamed = 0;
    {
        OtherProgram backup(root / "d", 0);
        REQUIRE(backup.ok());
        renamed = v.rename_dir("/d", "/e");
    }
    const uint32_t r = v.commit();
    std::printf("    rename_dir 0x%x, commit 0x%x, d/x '%s', e/x '%s'\n", renamed, r, host_text(root / "d" / "x").c_str(), host_text(root / "e" / "x").c_str());
    CHECK(host_text(root / "d" / "x") == "progress" || host_text(root / "e" / "x") == "progress");
}

// A file another program has open exclusively is there. "Path not found" tells the game that the player has no such save.
NXTEST(save_busy_file_is_not_a_missing_one) {
    TempDir t("rev_busy");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "progress"));
    REQUIRE(v.commit() == 0);
    OtherProgram backup(root / "slot", 0);
    REQUIRE(backup.ok());
    std::shared_ptr<VFile> f;
    const uint32_t r = v.open_file("/slot", kModeRead, &f), w = v.open_file("/slot", kModeWrite, &f);
    std::printf("    open for reading 0x%x, for writing 0x%x\n", r, w);
    CHECK(r != 0 && r != rc::kPathNotFound);
}

// Deleting a staged file that another program holds.
NXTEST(save_failed_delete_is_not_a_success) {
    TempDir t("rev_del");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "one"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/slot", "two", false));
    uint32_t r = 0, type = 9, there = 0;
    {
        OtherProgram scanner(own_work(root) / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        r = v.delete_file("/slot");
        there = v.entry_type("/slot", &type);
    }
    const uint32_t c = v.commit();
    std::printf("    delete 0x%x, entry type after it 0x%x, commit 0x%x, on disk '%s'\n", r, there, c, host_text(root / "slot").c_str());
    if (r == 0) CHECK_EQ(host_text(root / "slot"), std::string("<missing>"));
}

// What the runtime before this one leaves behind: its recovery deleted the work folder of the dead process although a busy file had stopped the
// commit, and kept the marker. The next start must open the save.
NXTEST(save_old_marker_without_its_work_folder_still_opens) {
    TempDir t("rev_oldmarker");
    const auto root = t.p / "save", work = t.p / "save.work.4000000000", marker = t.p / "save.commit";
    stdfs::create_directories(root);
    std::ofstream(root / "auto") << "old";
    std::ofstream(marker) << "W " << work.string() << "\nR " << root.string() << "\nF auto\nF new_slot\n";
    Volume v(root.string(), true, false, 0);
    std::printf("    the save opens: %s, marker still there: %s\n", v.ok() ? "yes" : "no", stdfs::exists(marker) ? "yes" : "no");
    CHECK(v.ok());
}

// The folder holds the committed state and is never written outside commit().
NXTEST(save_write_handle_open_across_a_commit) {
    TempDir t("rev_handle");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "one"));
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/slot", kModeWrite, &f) == 0);
    REQUIRE(v.commit() == 0);
    const uint32_t r = f->write(0, "TWO", 3);      // not committed
    std::printf("    write after the commit 0x%x, committed file '%s'\n", r, host_text(root / "slot").c_str());
    f.reset();
    CHECK_EQ(host_text(root / "slot"), std::string("one"));
}


// CreateFile that fails (no room) leaves nothing on the console. Here the empty file stays and the next commit saves it.
NXTEST(save_failed_create_leaves_no_file) {
    TempDir t("rev_create");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "progress"));
    REQUIRE(v.commit() == 0);
    REQUIRE(v.delete_file("/slot") == 0);
    const uint32_t r = v.create_file("/slot", int64_t{1} << 46);     // more than the drive holds
    uint32_t type = 9;
    const uint32_t there = v.entry_type("/slot", &type);
    std::printf("    create 0x%x, entry type after it 0x%x\n", r, there);
    CHECK(r != 0);
    CHECK_EQ(there, rc::kPathNotFound);
}

// ---- kill the writer at any moment ----
namespace {

// Every generation g changes a set of files in different ways; a consistent save shows one generation everywhere.
std::string generation_text(int g, char file) { return std::to_string(g) + ":" + std::string(1 + (g * 7919 + file * 104729) % 60000, file); }

uint32_t write_generation(Volume& v, int g) {
    const auto rewrite = [&](const std::string& p, const std::string& data) -> uint32_t {
        std::shared_ptr<VFile> f;
        if (const uint32_t r = v.open_file(p, kModeWrite | kModeAppend, &f)) return r;
        if (const uint32_t r = f->set_size(static_cast<int64_t>(data.size()))) return r;
        return f->write(0, data.data(), data.size());
    };
    const auto create = [&](const std::string& p, const std::string& data) -> uint32_t {
        if (const uint32_t r = v.create_file(p, 0)) return r;
        return rewrite(p, data);
    };
    if (g == 1) {
        if (const uint32_t r = v.create_dir("/000")) return r;
        if (const uint32_t r = create("/000/a", generation_text(g, 'a'))) return r;
        if (const uint32_t r = create("/000/b", generation_text(g, 'b'))) return r;
        if (const uint32_t r = create("/000/r1", generation_text(g, 'r'))) return r;
        if (const uint32_t r = v.create_dir("/dir")) return r;
        return create("/dir/n1", generation_text(g, 'n'));
    }
    if (const uint32_t r = rewrite("/000/a", generation_text(g, 'a'))) return r;                                   // copy on write
    if (const uint32_t r = v.delete_file("/000/b")) return r;                                                      // delete, create
    if (const uint32_t r = create("/000/b", generation_text(g, 'b'))) return r;
    if (const uint32_t r = v.rename_file("/000/r" + std::to_string(g - 1), "/000/r" + std::to_string(g))) return r;   // new name
    if (const uint32_t r = rewrite("/000/r" + std::to_string(g), generation_text(g, 'r'))) return r;
    if (g % 3 == 0) {                                                                                             // a folder emptied by a rename
        if (const uint32_t r = v.rename_dir("/dir", "/gone")) return r;
        if (const uint32_t r = v.delete_dir_recursive("/gone")) return r;
    } else if (const uint32_t r = v.delete_dir_recursive("/dir")) {
        return r;
    }
    if (const uint32_t r = v.create_dir("/dir")) return r;
    return create("/dir/n" + std::to_string(g), generation_text(g, 'n'));
}

// The generation the save shows; 0: empty save, -1: mixed (`why` says how).
int read_generation(Volume& v, std::string* why) {
    std::vector<DirItem> top;
    if (v.list_dir("/", &top)) { *why = "no listing"; return -1; }
    if (top.empty()) return 0;
    const int g = std::atoi(read_all(v, "/000/a").c_str());
    const std::string n = std::to_string(g);
    if (read_all(v, "/000/a") != generation_text(g, 'a')) *why += " a";
    if (read_all(v, "/000/b") != generation_text(g, 'b')) *why += " b";
    if (read_all(v, "/000/r" + n) != generation_text(g, 'r')) *why += " r";
    if (read_all(v, "/dir/n" + n) != generation_text(g, 'n')) *why += " n";
    if (!names_are(v, "/", {"000", "dir"})) *why += " top";
    if (!names_are(v, "/000", {"a", "b", ("r" + n).c_str()})) *why += " 000";
    if (!names_are(v, "/dir", {("n" + n).c_str()})) *why += " dir";
    if (!why->empty()) *why = "a says " + n + ", wrong:" + *why;
    return why->empty() ? g : -1;
}

HANDLE start_child(const std::string& args) {
    char exe[32768];
    GetModuleFileNameA(nullptr, exe, sizeof exe);
    std::string cmd = std::string("\"") + exe + "\" --child " + args;
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

}  // namespace

NXTEST_CHILD(save_save_writer) {
    if (argc < 2) return 90;
    Volume v(argv[0], true, false, 0);
    if (!v.ok()) return 3;
    std::string why;
    int g = read_generation(v, &why);
    if (g < 0) return 5;
    HANDLE ack = CreateFileA(argv[1], GENERIC_WRITE, 7, nullptr, OPEN_ALWAYS, 0, nullptr);
    for (;;) {
        ++g;
        if (write_generation(v, g)) return 6;
        if (v.commit()) return 7;
        DWORD n = 0;
        OVERLAPPED at{};
        WriteFile(ack, &g, sizeof g, &n, &at);       // the game was told that generation g is saved
    }
}

NXTEST(save_kill_at_any_moment_keeps_a_complete_save) {
    TempDir t("rev_kill");
    const auto root = t.p / "save", ack = t.p / "ack";
    std::mt19937 rng(20261223);
    int kills = 0, mixed = 0, lost = 0, not_open = 0, last = 0, rolled = 0, own_exit = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 90000 : 7000);
    while (kills < 400 && GetTickCount64() < until) {
        HANDLE p = start_child("save_save_writer \"" + root.string() + "\" \"" + ack.string() + "\"");
        REQUIRE(p != nullptr);
        LARGE_INTEGER freq, a, b;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&a);
        const double wait_ms = 40 + (rng() % 360000) / 1000.0;
        do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart < wait_ms);
        TerminateProcess(p, 99);
        WaitForSingleObject(p, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(p, &code);
        CloseHandle(p);
        if (code != 99) { own_exit++; std::printf("    the writer ended by itself with %lu\n", code); }
        kills++;
        if (stdfs::exists(t.p / "save.commit")) rolled++;
        int acked = 0;
        { std::ifstream in(ack, std::ios::binary); in.read(reinterpret_cast<char*>(&acked), sizeof acked); }
        Volume v(root.string(), true, (kills % 2) != 0, 0);
        if (!v.ok()) { not_open++; break; }
        std::string why;
        const int g = read_generation(v, &why);
        if (g < 0) { mixed++; std::printf("    mixed after kill %d: %s\n", kills, why.c_str()); break; }
        if (g < acked || g < last) { lost++; std::printf("    generation %d, reported as saved %d, before %d\n", g, acked, last); }
        last = g;
    }
    std::printf("    %d kills, %d with a decided commit pending, generation %d; mixed %d, lost %d, not opened %d, writer errors %d\n", kills, rolled, last, mixed,
                lost, not_open, own_exit);
    CHECK_EQ(mixed + lost + not_open + own_exit, 0);
}

// Two processes save different files of one save; each pair of files belongs together.
NXTEST_CHILD(save_pair_writer) {
    if (argc < 3) return 90;
    const std::string name = argv[2];
    Volume v(argv[0], true, false, 0);
    if (!v.ok()) return 3;
    HANDLE ack = CreateFileA(argv[1], GENERIC_WRITE, 7, nullptr, OPEN_ALWAYS, 0, nullptr);
    const ULONGLONG until = GetTickCount64() + (stress() ? 5000 : 1500);
    int g = 0;
    while (GetTickCount64() < until) {
        ++g;
        for (const char* side : {"1", "2"}) {
            const std::string p = "/" + name + side, data = generation_text(g, side[0]);
            if (g == 1 && v.create_file(p, 0)) return 6;
            std::shared_ptr<VFile> f;
            if (v.open_file(p, kModeWrite | kModeAppend, &f)) return 6;
            if (f->set_size(static_cast<int64_t>(data.size())) || f->write(0, data.data(), data.size())) return 6;
        }
        if (v.commit()) return 7;
        DWORD n = 0;
        OVERLAPPED at{};
        WriteFile(ack, &g, sizeof g, &n, &at);
    }
    return 0;
}

NXTEST(save_two_processes_save_at_once) {
    TempDir t("rev_pair");
    const auto root = t.p / "save";
    HANDLE p[2];
    for (int i = 0; i < 2; ++i)
        p[i] = start_child("save_pair_writer \"" + root.string() + "\" \"" + (t.p / ("ack" + std::to_string(i))).string() + "\" " + (i ? "y" : "x"));
    REQUIRE(p[0] && p[1]);
    int opened = 0, refused = 0;
    while (WaitForSingleObject(p[0], 0) == WAIT_TIMEOUT || WaitForSingleObject(p[1], 0) == WAIT_TIMEOUT) {
        Volume reader(root.string(), true, true, 0);
        reader.ok() ? opened++ : refused++;
        Sleep(3);
    }
    DWORD code[2] = {};
    int acked[2] = {};
    for (int i = 0; i < 2; ++i) {
        GetExitCodeProcess(p[i], &code[i]);
        CloseHandle(p[i]);
        std::ifstream in(t.p / ("ack" + std::to_string(i)), std::ios::binary);
        in.read(reinterpret_cast<char*>(&acked[i]), sizeof(int));
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    std::printf("    writers ended with %lu and %lu after %d and %d saves; a read-only mount opened %d times, refused %d\n", code[0], code[1], acked[0], acked[1],
                opened, refused);
    CHECK(code[0] == 0 && code[1] == 0);
    for (int i = 0; i < 2; ++i)
        for (const char* side : {"1", "2"})
            CHECK_MSG(read_all(v, std::string("/") + (i ? "y" : "x") + side) == generation_text(acked[i], side[0]), "not the last save");
    CHECK_EQ(refused, 0);
}

// Copy on write fails half way (another program locks part of the committed file, or the drive is full). No half file may stay behind.
NXTEST(save_failed_copy_leaves_no_half_file) {
    TempDir t("rev_copy");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    const std::string big(6u << 20, 'p');
    REQUIRE(put(v, "/slot", big));
    REQUIRE(v.commit() == 0);
    uint32_t w;
    {
        OtherProgram other(root / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        REQUIRE(other.ok());
        OVERLAPPED at{};
        at.Offset = 5u << 20;
        REQUIRE(LockFileEx(other.h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 4096, 0, &at));
        std::shared_ptr<VFile> f;
        w = v.open_file("/slot", kModeWrite, &f);
    }
    std::error_code ec;
    const bool left = stdfs::exists(own_work(root) / "slot", ec);
    const std::string seen = read_all(v, "/slot");
    std::printf("    open for writing 0x%x, staged file left behind: %s, the game now reads %zu of %zu bytes%s\n", w, left ? "yes" : "no", seen.size(), big.size(),
                seen == big ? "" : " (different)");
    CHECK(seen == big);
}

// Somebody still has the committed file open for reading while the new one is committed: the game itself, a read-only mount, or another program
// that shares everything (FILE_SHARE_DELETE too).
NXTEST(save_commit_over_a_file_open_for_reading) {
    const char* who[] = {"the game's own read handle", "a read-only mount", "another program, sharing read, write and delete"};
    for (int i = 0; i < 3; ++i) {
        TempDir t("rev_open");
        const auto root = t.p / "save";
        Volume v(root.string(), true, false, 0);
        REQUIRE(game_save(v, "/slot", "one") == 0);
        uint32_t r;
        {
            Volume mount(root.string(), true, true, 0);
            std::shared_ptr<VFile> f;
            std::unique_ptr<OtherProgram> other;
            if (i == 0) REQUIRE(v.open_file("/slot", kModeRead, &f) == 0);
            if (i == 1) REQUIRE(mount.open_file("/slot", kModeRead, &f) == 0);
            if (i == 2) other = std::make_unique<OtherProgram>(root / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            r = game_save(v, "/slot", "two");
        }
        const uint32_t next = game_save(v, "/slot", "three");
        std::printf("    %s: commit 0x%x; closed, the next save 0x%x, on disk '%s'\n", who[i], r, next, host_text(root / "slot").c_str());
        CHECK_EQ(r, 0u);
        CHECK_EQ(next, 0u);
    }
}

// The staged file itself is being read by another program (the usual moment for a scan: it was just written).
NXTEST(save_brief_lock_on_the_staged_file) {
    TempDir t("rev_staged");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/auto", "1") == 0);
    REQUIRE(put(v, "/auto", "2", false));
    uint32_t r2;
    {
        OtherProgram scanner(own_work(root) / "auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        r2 = v.commit();
    }
    const uint32_t r3 = game_save(v, "/auto", "3");
    std::printf("    save 2 -> 0x%x, save 3 -> 0x%x, on disk '%s'\n", r2, r3, host_text(root / "auto").c_str());
    CHECK_EQ(r3, 0u);
}

// A marker that says nothing, and one whose staged files are gone: the save opens with what its folder holds.
NXTEST(save_unusable_markers_do_not_block_the_save) {
    TempDir t("rev_marker");
    {
        const auto root = t.p / "save1", marker = t.p / "save1.commit";
        stdfs::create_directories(root);
        std::ofstream(root / "slot") << "old";
        std::ofstream(marker).flush();
        Volume v(root.string(), true, false, 0);
        std::printf("    empty marker: opens %s, slot '%s'\n", v.ok() ? "yes" : "no", host_text(root / "slot").c_str());
        CHECK(v.ok());
    }
    {
        const auto root = t.p / "save3", marker = t.p / "save3.commit";
        stdfs::create_directories(root);
        std::ofstream(root / "slot") << "old";
        std::ofstream(marker) << "V 2\nP 4000000000\nF slot\nF missing\n";      // no work folder at all: nothing of this can be done
        Volume v(root.string(), true, false, 0);
        std::printf("    marker of this version without its work folder: opens %s, slot '%s'\n", v.ok() ? "yes" : "no", host_text(root / "slot").c_str());
        CHECK(v.ok());
    }
}

// One start of the game that saves "auto" and "new_slot" and is killed. Run with the test program of an older version, it leaves what that version
// leaves (work/review: the volume code of 3086483 linked with these tests).
NXTEST_CHILD(save_old_runtime_start) {
    if (argc < 2) return 90;
    Volume v(argv[0], true, false, 0);
    if (!std::strcmp(argv[1], "first")) {
        if (!put(v, "/auto", "1") || v.commit()) return 2;
    } else if (!std::strcmp(argv[1], "save")) {
        if (!put(v, "/auto", "2", false) || !put(v, "/new_slot", "2")) return 3;
        std::printf("    old version: commit 0x%x\n", v.commit());
    }
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

// Random operations against a model of the console's rules, with commits, dropped mounts and crashes in the middle of a commit.
NXTEST(save_random_operations_match_a_model) {
    using Tree = std::map<std::string, std::string>;       // path -> content; a folder is "<dir>"
    const std::string dir = "<dir>";
    std::mt19937 rng(99);
    int histories = 0, ops_done = 0, bad = 0, crashes = 0, other = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 45000 : 4000);
    while (GetTickCount64() < until && histories < 3000) {
        ++histories;
        TempDir t("rev_model");
        const std::string root = t.root("save");
        auto v = std::make_unique<Volume>(root, true, false, 0);
        Tree now{{"/", dir}}, saved = now;
        std::string trace;
        const auto parent = [](const std::string& p) { const size_t i = p.rfind('/'); return i ? p.substr(0, i) : std::string("/"); };
        const auto below = [](const std::string& p, const std::string& q) { return q.size() > p.size() && q.compare(0, p.size(), p) == 0 && q[p.size()] == '/'; };
        const auto pick = [&] {
            static const char* n[] = {"a", "b"};
            std::string p;
            for (int d = rng() % 10 < 5 ? 1 : rng() % 10 < 8 ? 2 : 3; d; --d) p += std::string("/") + n[rng() % 2];
            return p;
        };
        std::function<void(const std::string&, Tree*)> walk = [&](const std::string& p, Tree* out) {
            (*out)[p] = dir;
            std::vector<DirItem> items;
            if (v->list_dir(p, &items)) { (*out)[p] = "<unlisted>"; return; }
            for (const DirItem& it : items) {
                const std::string c = (p == "/" ? "" : p) + "/" + it.name;
                if (it.is_dir) walk(c, out);
                else (*out)[c] = read_all(*v, c);
            }
        };
        std::string problem;
        for (int i = 0; i < 40 && problem.empty(); ++i, ++ops_done) {
            const std::string p = pick(), q = pick();
            const auto it = now.find(p);
            const bool there = it != now.end(), is_dir = there && it->second == dir, room = now.count(parent(p)) && now[parent(p)] == dir;
            bool want = false;
            uint32_t got = 0;
            Tree next = now;
            const int op = static_cast<int>(rng() % 13);
            // the case of save_file_in_place_of_a_deleted_folder, left out of every second history so that others show
            if (op <= 1 && (histories & 1) && !there && saved.count(p) && saved[p] == dir) continue;
            if (op <= 1) {
                trace += " create " + p;
                want = !there && room;
                if (want) next[p] = "";
                got = v->create_file(p, 0);
            } else if (op == 2) {
                trace += " mkdir " + p;
                want = !there && room;
                if (want) next[p] = dir;
                got = v->create_dir(p);
            } else if (op == 3) {
                trace += " delete " + p;
                want = there && !is_dir;
                if (want) next.erase(p);
                got = v->delete_file(p);
            } else if (op == 4) {
                trace += " rmdir " + p;
                want = is_dir;
                for (auto& kv : now) if (below(p, kv.first)) want = false;
                if (want) next.erase(p);
                got = v->delete_dir(p);
            } else if (op == 5) {
                trace += " rmtree " + p;
                want = is_dir;
                if (want) for (auto k = next.begin(); k != next.end();) k = (k->first == p || below(p, k->first)) ? next.erase(k) : std::next(k);
                got = v->delete_dir_recursive(p);
            } else if (op == 6) {
                trace += " mv " + p + " " + q;
                const bool q_room = now.count(parent(q)) && now[parent(q)] == dir;
                if (there && !is_dir) {
                    want = p == q || (!now.count(q) && q_room);
                    if (want && p != q) { next[q] = next[p]; next.erase(p); }
                    got = v->rename_file(p, q);
                } else {
                    want = is_dir && (p == q || (!below(p, q) && !now.count(q) && q_room));
                    if (want && p != q)
                        for (const auto& kv : now)
                            if (kv.first == p || below(p, kv.first)) { next.erase(kv.first); next[q + kv.first.substr(p.size())] = kv.second; }
                    got = v->rename_dir(p, q);
                }
            } else if (op <= 9) {
                const std::string data = std::to_string(rng() % 100000);
                trace += " write " + p;
                want = there && !is_dir;
                if (want) next[p] = data;
                got = put(*v, p, data, false) ? 0 : 1;
            } else if (op <= 11) {
                const int crash = static_cast<int>(rng() % 12);       // 1: decided, 2 to 6: after the first, second, ... step
                const bool dies = crash >= 1 && crash <= 6;
                trace += dies ? " commit(crash)" : " commit";
                want = true;
                if (dies) {
                    ++crashes;
                    Volume::set_crash_point_for_tests(crash);
                    v->commit();
                    Volume::set_crash_point_for_tests(0);
                    (void)v.release();              // a killed process unmounts nothing
                    v = std::make_unique<Volume>(root, true, false, 0);
                    got = v->ok() ? 0 : 1;
                } else {
                    got = v->commit();
                }
                saved = now;
            } else {
                trace += " remount";
                want = true;
                v.reset();
                v = std::make_unique<Volume>(root, true, false, 0);
                got = v->ok() ? 0 : 1;
                next = saved;
            }
            if ((got == 0) != want) problem = "result " + std::to_string(got) + ", wanted " + (want ? "success" : "an error");
            if (problem.empty()) {
                now = next;
                Tree seen;
                walk("/", &seen);
                if (seen != now) {
                    problem = "tree differs:";
                    for (auto& kv : seen) if (!now.count(kv.first) || now[kv.first] != kv.second) problem += " +" + kv.first + "=" + kv.second;
                    for (auto& kv : now) if (!seen.count(kv.first)) problem += " -" + kv.first;
                }
            }
        }
        if (!problem.empty()) {
            if (histories & 1) ++other;
            if (++bad <= 4 || (histories & 1)) std::printf("    history %d: %s\n      after:%s\n", histories, problem.c_str(), trace.size() > 420 ? trace.substr(trace.size() - 420).c_str() : trace.c_str());
        }
        v.reset();
    }
    std::printf("    %d histories, %d operations, %d crashes inside a commit, %d histories went wrong, %d of them without a file in place of a deleted folder\n",
                histories, ops_done, crashes, bad, other);
    CHECK_EQ(bad, 0);
}

// Links left in place of work folders, or inside folders that are deleted: only the link goes.
NXTEST(save_links_are_never_followed_by_deletions) {
    TempDir t("rev_links");
    const auto root = t.p / "save", outside = t.p / "outside";
    stdfs::create_directories(outside);
    std::ofstream(outside / "keep") << "keep";
    stdfs::create_directories(t.p / "save.work.4000000001");
    REQUIRE(make_junction(t.p / "save.work.4000000000", outside));
    REQUIRE(make_junction(t.p / "save.work.4000000001" / "in", outside));
    REQUIRE(make_junction(own_work(root), outside));
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/x", "x"));
        REQUIRE(v.commit() == 0);
        REQUIRE(make_junction(root / "d" / "link", outside));
        CHECK_EQ(v.delete_dir_recursive("/d"), 0u);
        CHECK_EQ(v.commit(), 0u);
    }
    // a decided marker whose work folder is a link
    REQUIRE(make_junction(t.p / "save.work.4000000002", outside));
    std::ofstream(t.p / "save.commit") << "V 2\nP 4000000002\nF keep\n";
    Volume again(root.string(), true, false, 0);
    CHECK(again.ok());
    CHECK(!stdfs::exists(root / "d"));
    CHECK_EQ(host_text(root / "keep"), std::string("<missing>"));
    CHECK_EQ(host_text(outside / "keep"), std::string("keep"));
}


// ---- from the second independent review of the save code ------------------------------------------------------------------------------
// Each case states what must hold.

namespace {

// Holds a path the moment it appears (a scanner that looks at every new file), for `ms` milliseconds.
struct Scanner {
    std::atomic<bool> stop{false};
    std::atomic<int> caught{0};
    std::thread t;
    Scanner(const stdfs::path& p, DWORD share, int ms)
        : t([this, p, share, ms] {
              while (!stop) {
                  HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr);
                  if (h == INVALID_HANDLE_VALUE) continue;
                  caught++;
                  Sleep(ms);
                  CloseHandle(h);
                  return;
              }
          }) {}
    ~Scanner() {
        stop = true;
        t.join();
    }
};

const char* yes(bool b) { return b ? "yes" : "no"; }

// A process that is killed in a commit: at `point` 1 it is decided and nothing is applied, at 2 the first change is applied.
void killed_while_saving(std::unique_ptr<Volume> v, int point) {
    Volume::set_crash_point_for_tests(point);
    v->commit();
    Volume::set_crash_point_for_tests(0);
    v.release();                             // no destructor runs
}

}  // namespace

// The player deletes a slot whose file has the read-only attribute. Nothing takes the attribute away later: a decided commit that cannot delete the
// file can never finish, and then the whole save cannot be opened.
NXTEST(save2_delete_of_a_read_only_file) {
    TempDir t("r2_rodel");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/slot", "one"));
        REQUIRE(put(v, "/auto", "one"));
        REQUIRE(v.commit() == 0);
    }
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_READONLY);
    uint32_t del, c, later;
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        del = v.delete_file("/slot");
        c = v.commit();
        later = game_save(v, "/auto", "two");
    }
    Volume next(root.string(), true, false, 0);
    std::printf("    delete 0x%x, commit 0x%x, the next autosave 0x%x (on disk '%s'), the next start opens the save: %s\n", del, c, later,
                host_text(root / "auto").c_str(), yes(next.ok()));
    CHECK_EQ(later, 0u);
    CHECK(next.ok());
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_NORMAL);
}

NXTEST(save2_rename_of_a_read_only_file) {
    TempDir t("r2_roren");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/slot", "one"));
        REQUIRE(v.commit() == 0);
    }
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_READONLY);
    uint32_t ren, c;
    {
        Volume v(root.string(), true, false, 0);
        ren = v.rename_file("/slot", "/slot_old");
        c = v.commit();
    }
    Volume next(root.string(), true, false, 0);
    std::printf("    rename 0x%x, commit 0x%x, the next start opens the save: %s\n", ren, c, yes(next.ok()));
    CHECK(next.ok());
    SetFileAttributesW((root / "slot").c_str(), FILE_ATTRIBUTE_NORMAL);
}

// The same for a folder with the attribute (Explorer sets it on folders with their own icon or view).
NXTEST(save2_delete_of_a_read_only_folder) {
    TempDir t("r2_rodir");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/x", "one"));
        REQUIRE(v.commit() == 0);
    }
    SetFileAttributesW((root / "d").c_str(), FILE_ATTRIBUTE_READONLY);
    uint32_t del, c;
    {
        Volume v(root.string(), true, false, 0);
        del = v.delete_dir_recursive("/d");
        c = v.commit();
    }
    Volume next(root.string(), true, false, 0);
    std::printf("    delete 0x%x, commit 0x%x, the next start opens the save: %s\n", del, c, yes(next.ok()));
    CHECK(next.ok());
    SetFileAttributesW((root / "d").c_str(), FILE_ATTRIBUTE_NORMAL);
}

// "Safe save": write a new file, delete the old one, rename the new one into its place. The commit is decided, the first file is moved, the next one is
// busy. Until the rest can follow the game must not be told that the moved file is missing.
NXTEST(save2_moved_file_is_not_missing_while_the_commit_waits) {
    Impatient quick;
    TempDir t("r2_tomb");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "old"));
    REQUIRE(put(v, "/b", "old"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/tmp", "new"));
    REQUIRE(v.delete_file("/a") == 0);
    REQUIRE(v.rename_file("/tmp", "/a") == 0);
    REQUIRE(put(v, "/b", "new", false));
    OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(backup.ok());
    const uint32_t c = v.commit();
    uint32_t type = 9;
    std::shared_ptr<VFile> f;
    const uint32_t there = v.entry_type("/a", &type), opened = v.open_file("/a", kModeRead, &f);
    std::vector<DirItem> items;
    v.list_dir("/", &items);
    std::printf("    commit 0x%x; on disk a='%s' b='%s'; the game asks for /a: 0x%x, opens it: 0x%x, sees %zu files\n", c, host_text(root / "a").c_str(),
                host_text(root / "b").c_str(), there, opened, items.size());
    CHECK_EQ(there, 0u);
    CHECK(opened != rc::kPathNotFound);
    CHECK_EQ(items.size(), 2u);
}

// One staged file of a decided commit is gone for good (quarantined by an antivirus program, or the runtime before this one deleted what it could).
NXTEST(save2_lost_staged_file_does_not_block_the_save_for_ever) {
    TempDir t("r2_lost1");
    const auto root = t.p / "save", work = t.p / "save.work.4000000000";
    stdfs::create_directories(root);
    stdfs::create_directories(work);
    std::ofstream(root / "auto") << "old";
    std::ofstream(work / "auto") << "new";
    std::ofstream(t.p / "save.commit") << "V 2\nP 4000000000\nF auto\nF new_slot\n";
    Volume v(root.string(), true, false, 0);
    std::printf("    the save opens: %s, auto '%s'\n", yes(v.ok()), host_text(root / "auto").c_str());
    CHECK(v.ok());
}

// The same, but the file that is gone replaces one that the save has: that is not a file that was moved already.
NXTEST(save2_lost_staged_file_is_not_a_moved_one) {
    TempDir t("r2_lost2");
    const auto root = t.p / "save";
    auto v = std::make_unique<Volume>(root.string(), true, false, 0);
    REQUIRE(put(*v, "/a", "old"));
    REQUIRE(put(*v, "/b", "old"));
    REQUIRE(v->commit() == 0);
    REQUIRE(put(*v, "/a", "new", false));
    REQUIRE(put(*v, "/b", "new", false));
    killed_while_saving(std::move(v), 1);
    REQUIRE(stdfs::remove(own_work(root) / "a"));
    Volume next(root.string(), true, false, 0);
    const std::string a = host_text(root / "a"), b = host_text(root / "b");
    std::printf("    the save opens: %s, a '%s', b '%s'\n", yes(next.ok()), a.c_str(), b.c_str());
    CHECK(next.ok());
    CHECK_EQ(a, std::string("old"));
    CHECK_EQ(b, std::string("old"));
}

// A staged file is lost after the first one was moved: neither the old nor the new state can be complete. The save opens with the rest of the new one,
// and a later start does not try again.
NXTEST(save2_lost_staged_file_after_a_partial_apply_does_not_block_the_save) {
    TempDir t("r2_lost3");
    const auto root = t.p / "save";
    auto v = std::make_unique<Volume>(root.string(), true, false, 0);
    for (const char* p : {"/a", "/b", "/c"}) REQUIRE(put(*v, p, "old"));
    REQUIRE(v->commit() == 0);
    for (const char* p : {"/a", "/b", "/c"}) REQUIRE(put(*v, p, "new", false));
    killed_while_saving(std::move(v), 2);
    REQUIRE(host_text(root / "a") == "new");
    REQUIRE(stdfs::remove(own_work(root) / "b"));
    Volume next(root.string(), true, false, 0);
    std::printf("    the save opens: %s, a '%s', b '%s', c '%s'\n", yes(next.ok()), host_text(root / "a").c_str(), host_text(root / "b").c_str(),
                host_text(root / "c").c_str());
    CHECK(next.ok());
    CHECK_EQ(host_text(root / "a") + host_text(root / "b") + host_text(root / "c"), std::string("newoldnew"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
    CHECK_EQ(game_save(next, "/b", "newer"), 0u);
}

// The same with a folder that the commit deletes and makes again: once a part of the old one is deleted, the rest of the new one is put in place. A file
// that the new folder has as well stays until its new version arrives, so the lost one keeps its older version.
NXTEST(save2_lost_staged_file_after_a_deletion_keeps_the_others) {
    for (const bool begun : {false, true}) {
        TempDir t("r2_lost4");
        const auto root = t.p / "save";
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(v->create_dir("/d") == 0);
        REQUIRE(put(*v, "/d/x", "old"));
        REQUIRE(put(*v, "/d/z", "old"));
        REQUIRE(v->commit() == 0);
        REQUIRE(v->delete_dir_recursive("/d") == 0);
        REQUIRE(v->create_dir("/d") == 0);
        REQUIRE(put(*v, "/d/x", "new"));
        REQUIRE(put(*v, "/d/y", "new"));
        killed_while_saving(std::move(v), begun ? 2 : 1);
        REQUIRE(stdfs::exists(root / "d" / "z") != begun);
        REQUIRE(stdfs::remove(own_work(root) / "d" / "x"));
        Volume next(root.string(), true, false, 0);
        const std::string x = host_text(root / "d" / "x"), y = host_text(root / "d" / "y"), z = host_text(root / "d" / "z");
        std::printf("    the deletion had run: %s; the save opens: %s, x '%s', y '%s', z '%s'\n", yes(begun), yes(next.ok()), x.c_str(), y.c_str(), z.c_str());
        CHECK(next.ok());
        CHECK_EQ(x + " " + y + " " + z, std::string(begun ? "old new <missing>" : "old <missing> old"));
    }
}

// The drive or the share with the save goes away while a decided commit waits. (Here its folder is renamed: every path is "not found", as after pulling
// out a USB drive.) Commit must not report success.
NXTEST(save2_commit_without_the_drive_is_not_a_success) {
    Impatient quick;
    TempDir t("r2_drive");
    const auto drive = t.p / "drive", root = drive / "save";
    stdfs::create_directories(drive);
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/slot", "one") == 0);
    REQUIRE(put(v, "/slot", "two", false));
    uint32_t first;
    {
        OtherProgram backup(root / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        first = v.commit();
    }
    std::error_code ec;
    stdfs::rename(drive, t.p / "gone", ec);
    REQUIRE(!ec);
    const uint32_t second = v.commit();
    stdfs::rename(t.p / "gone", drive, ec);
    std::printf("    commit 0x%x, commit without the drive 0x%x, on disk '%s'\n", first, second, host_text(root / "slot").c_str());
    CHECK(second != 0);
    CHECK_EQ(v.commit(), 0u);                        // the drive is back
    CHECK_EQ(host_text(root / "slot"), std::string("two"));
}

// A scanner looks at the marker the moment it appears, for a fifth of a second.
NXTEST(save2_brief_lock_on_the_marker) {
    TempDir t("r2_marker");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/slot", "one") == 0);
    REQUIRE(put(v, "/slot", "two", false));
    uint32_t r;
    int caught;
    {
        Scanner s(t.p / "save.commit", 0, 200);
        r = v.commit();
        caught = s.caught;
    }
    std::printf("    caught %d, commit 0x%x, on disk '%s'\n", caught, r, host_text(root / "slot").c_str());
    if (caught) CHECK_EQ(r, 0u);
}

// The same for the journal file, right after it is written.
NXTEST(save2_brief_lock_on_the_journal) {
    TempDir t("r2_journal");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/slot", "one") == 0);
    REQUIRE(put(v, "/slot", "two", false));
    uint32_t r;
    int caught;
    {
        Scanner s(t.p / ("save.journal." + std::to_string(GetCurrentProcessId())), FILE_SHARE_READ, 200);
        r = v.commit();
        caught = s.caught;
    }
    std::printf("    caught %d, commit 0x%x, on disk '%s'\n", caught, r, host_text(root / "slot").c_str());
    if (caught) CHECK_EQ(r, 0u);
}

// Deleting a folder with staged files stops half way. What is left must not be old and new files side by side.
NXTEST(save2_failed_recursive_delete_does_not_bring_old_files_back) {
    Impatient quick;
    TempDir t("r2_rmtree");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/s") == 0);
    REQUIRE(put(v, "/s/a", "old"));
    REQUIRE(put(v, "/s/b", "old"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/s/a", "new", false));
    REQUIRE(put(v, "/s/b", "new", false));
    uint32_t del;
    {
        OtherProgram scanner(own_work(root) / "s" / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        del = v.delete_dir_recursive("/s");
    }
    const std::string a = read_all(v, "/s/a"), b = read_all(v, "/s/b");
    const uint32_t c = v.commit();
    std::printf("    delete 0x%x, the game then reads a='%s' b='%s'; commit 0x%x, on disk a='%s' b='%s'\n", del, a.c_str(), b.c_str(), c,
                host_text(root / "s" / "a").c_str(), host_text(root / "s" / "b").c_str());
    CHECK(del != 0);
    CHECK(a != "old");
}

// What the waiting costs while a file stays busy: every step of a save that the game goes on with. (Measured at full length only.)
NXTEST(save2_time_of_a_save_while_a_file_stays_busy) {
    if (!stress()) return;
    TempDir t("r2_time");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/auto", "1") == 0);
    OtherProgram backup(root / "auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(backup.ok());
    ULONGLONG t0 = GetTickCount64();
    const uint32_t r1 = game_save(v, "/auto", "2");
    const ULONGLONG first = GetTickCount64() - t0;
    t0 = GetTickCount64();
    const uint32_t r2 = game_save(v, "/auto", "3");
    const ULONGLONG second = GetTickCount64() - t0;
    t0 = GetTickCount64();
    std::shared_ptr<VFile> f;
    uint32_t type;
    v.entry_type("/other", &type);
    v.create_file("/other", 0);
    v.open_file("/other", kModeWrite, &f);
    v.delete_file("/other");
    v.commit();
    const ULONGLONG ignoring = GetTickCount64() - t0;
    std::printf("    first save 0x%x after %llu ms, the next one 0x%x after %llu ms, a game that ignores errors (4 calls) %llu ms\n", r1, first, r2, second, ignoring);
}

// Random operations against a model while other programs hold random files and folders of the save (committed, staged, marker, journal), with
// kills in the middle, remounts and read-only mounts beside the writer. What must hold:
//   * an operation that reports success did what the model says; one that reports an error changed nothing the game can see;
//   * nothing that exists is ever "not found", whatever is busy;
//   * the next start shows one of the states that a commit was asked for, never a mixture, and opens as soon as nothing is held;
//   * without a held file nothing fails.
// Every busy step waits for a second, so few histories fit into the normal run: NXRT_SAVE_FUZZ_MS sets the time, NXRT_SAVE_FUZZ_SEED the seed.
NXTEST(save2_random_operations_with_busy_files_match_a_model) {
    using Tree = std::map<std::string, std::string>;
    const std::string dir = "<dir>";
    const char* ms = std::getenv("NXRT_SAVE_FUZZ_MS");
    const char* sd = std::getenv("NXRT_SAVE_FUZZ_SEED");
    const unsigned seed = sd ? static_cast<unsigned>(std::atoi(sd)) : 4242u;
    const ULONGLONG until = GetTickCount64() + (ms ? static_cast<ULONGLONG>(std::atoi(ms)) : stress() ? 60000ull : 6000ull);
    int histories = 0, ops_done = 0, bad = 0, locks = 0, errors = 0, crashes = 0, reverted = 0, stuck_opens = 0;
    std::map<std::string, int> kinds;
    while (GetTickCount64() < until) {
        ++histories;
        std::mt19937 rng(seed + histories);
        TempDir t("r2_fuzz");
        const auto root = t.p / "save";
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        Tree now{{"/", dir}};
        std::vector<Tree> disk{now};
        struct Held { std::unique_ptr<OtherProgram> h; int left; };
        std::vector<Held> held;
        std::string trace, problem;
        const auto parent = [](const std::string& p) { const size_t i = p.rfind('/'); return i ? p.substr(0, i) : std::string("/"); };
        const auto below = [](const std::string& p, const std::string& q) { return q.size() > p.size() && q.compare(0, p.size(), p) == 0 && q[p.size()] == '/'; };
        const auto pick = [&] {
            static const char* n[] = {"a", "b", "c", "d"};
            std::string p;
            for (int d = rng() % 10 < 6 ? 1 : 2; d; --d) p += std::string("/") + n[rng() % 4];
            return p;
        };
        const auto walk = [&](Volume& m, Tree* out) {
            std::function<void(const std::string&)> go = [&](const std::string& p) {
                (*out)[p] = dir;
                std::vector<DirItem> items;
                if (m.list_dir(p, &items)) { (*out)[p] = "<unlisted>"; return; }
                for (const DirItem& it : items) {
                    const std::string c = (p == "/" ? "" : p) + "/" + it.name;
                    if (it.is_dir) go(c);
                    else (*out)[c] = read_all(m, c);
                }
            };
            go("/");
        };
        const auto text = [&](const Tree& tr) { std::string s; for (auto& kv : tr) s += " " + kv.first + "=" + kv.second; return s; };
        // Every path the model knows, asked for by name, by opening it and by listing its folder.
        const auto look = [&](bool locked) {
            for (const auto& kv : now) {
                uint32_t type = 9;
                const uint32_t r = v->entry_type(kv.first, &type);
                if (r == rc::kPathNotFound) { problem = "missing: " + kv.first; return; }
                if (r || type != (kv.second == dir ? 0u : 1u)) { problem = "entry type of " + kv.first; return; }
                if (kv.second == dir) {
                    std::vector<DirItem> items;
                    const uint32_t l = v->list_dir(kv.first, &items);
                    if (l) {
                        if (!locked || l == rc::kPathNotFound) { problem = "listing of " + kv.first; return; }
                        continue;
                    }
                    size_t n = 0;
                    for (const auto& c : now) if (c.first != "/" && parent(c.first) == kv.first) ++n;
                    if (items.size() != n) { problem = "listing of " + kv.first + " shows " + std::to_string(items.size()) + " of " + std::to_string(n); return; }
                } else {
                    std::shared_ptr<VFile> f;
                    const uint32_t o = v->open_file(kv.first, kModeRead, &f);
                    if (o) {
                        if (!locked || o == rc::kPathNotFound) { problem = "opening " + kv.first + (o == rc::kPathNotFound ? " -> not found" : " fails"); return; }
                        continue;
                    }
                    f.reset();
                    if (!locked) if (const std::string s = read_all(*v, kv.first); s != kv.second) { problem = "content of " + kv.first + " is '" + s + "', not '" + kv.second + "'"; return; }
                }
            }
            for (const char* p : {"/a", "/b", "/c", "/d", "/a/a", "/a/b", "/b/a", "/b/b", "/c/a", "/d/a"}) {
                uint32_t type = 9;
                if (!now.count(p) && v->entry_type(p, &type) != rc::kPathNotFound) { problem = std::string("shows a deleted path: ") + p; return; }
            }
        };
        // A start of the game after `how`.
        const auto start = [&](const char* how) {
            v = std::make_unique<Volume>(root.string(), true, false, 0);
            if (!v->ok()) {
                if (held.empty()) { problem = std::string("does not open after ") + how; return; }
                ++stuck_opens;
                held.clear();
                v = std::make_unique<Volume>(root.string(), true, false, 0);
                if (!v->ok()) { problem = std::string("does not open after ") + how + ", nothing is held any more"; return; }
            }
            held.clear();
            Tree seen;
            walk(*v, &seen);
            if (std::find(disk.begin(), disk.end(), seen) == disk.end()) {
                problem = std::string("mixed or lost after ") + how + ": shows" + text(seen) + " | expected" + text(disk.back());
                return;
            }
            now = seen;
            disk = {now};
        };
        // a save with some files to begin with
        for (const char* p : {"/a", "/b", "/c"})
            if (rng() % 4) {
                const std::string data = "s" + std::to_string(rng() % 1000);
                if (put(*v, p, data)) now[p] = data;
            }
        if (rng() % 2 && v->create_dir("/d") == 0) {
            now["/d"] = dir;
            if (put(*v, "/d/a", "s")) now["/d/a"] = "s";
        }
        if (v->commit() == 0) disk = {now};
        trace = "start" + text(now) + " |";
        for (int i = 0; i < 40 && problem.empty() && GetTickCount64() < until; ++i, ++ops_done) {
            for (auto it = held.begin(); it != held.end();) it = --it->left < 0 ? held.erase(it) : std::next(it);
            if (rng() % 2 == 0 && held.size() < 2) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                const bool committed = rng() % 2;      // half of them on what the next commit has to replace or delete
                for (stdfs::recursive_directory_iterator it(committed ? root : t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (!all.empty()) {
                    static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE};
                    const stdfs::path& p = all[rng() % all.size()];
                    const int k = static_cast<int>(rng() % 4), left = static_cast<int>(rng() % 8);
                    auto o = std::make_unique<OtherProgram>(p, share[k]);
                    if (o->ok()) {
                        ++locks;
                        trace += " [hold " + stdfs::relative(p, t.p).generic_string() + " share " + std::to_string(share[k]) + " for " + std::to_string(left + 1) + "]";
                        held.push_back({std::move(o), left});
                    }
                }
            }
            const bool locked = !held.empty();
            const std::string p = pick(), q = pick();
            const auto it = now.find(p);
            const bool there = it != now.end(), is_dir = there && it->second == dir, room = now.count(parent(p)) && now[parent(p)] == dir;
            bool want = false, commit = false, rmtree = false;
            uint32_t got = 0;
            Tree next = now;
            int op = static_cast<int>(rng() % 16);
            if (op == 14 && rng() % 4) op = 13;        // a kill now and then
            if (op == 15 && rng() % 4) op = 8;
            if (op <= 1) {
                trace += " create " + p;
                want = !there && room;
                if (want) next[p] = "";
                got = v->create_file(p, 0);
            } else if (op == 2) {
                trace += " mkdir " + p;
                want = !there && room;
                if (want) next[p] = dir;
                got = v->create_dir(p);
            } else if (op == 3) {
                trace += " delete " + p;
                want = there && !is_dir;
                if (want) next.erase(p);
                got = v->delete_file(p);
            } else if (op == 4) {
                trace += " rmdir " + p;
                want = is_dir;
                for (auto& kv : now) if (below(p, kv.first)) want = false;
                if (want) next.erase(p);
                got = v->delete_dir(p);
            } else if (op == 5) {
                trace += " rmtree " + p;
                want = is_dir;
                rmtree = true;
                if (want) for (auto k = next.begin(); k != next.end();) k = (k->first == p || below(p, k->first)) ? next.erase(k) : std::next(k);
                got = v->delete_dir_recursive(p);
            } else if (op == 6 || op == 7) {
                trace += " mv " + p + " " + q;
                const bool q_room = now.count(parent(q)) && now[parent(q)] == dir;
                if (there && !is_dir) {
                    want = p == q || (!now.count(q) && q_room);
                    if (want && p != q) { next[q] = next[p]; next.erase(p); }
                    got = v->rename_file(p, q);
                } else {
                    want = is_dir && (p == q || (!below(p, q) && !now.count(q) && q_room));
                    if (want && p != q)
                        for (const auto& kv : now)
                            if (kv.first == p || below(p, kv.first)) { next.erase(kv.first); next[q + kv.first.substr(p.size())] = kv.second; }
                    got = v->rename_dir(p, q);
                }
            } else if (op <= 10) {
                const std::string data = std::to_string(rng() % 100000);
                trace += " write " + p + "=" + data;
                want = there && !is_dir;
                if (want) next[p] = data;
                got = put(*v, p, data, false) ? 0 : 1;
            } else if (op <= 13) {
                trace += " commit";
                want = commit = true;
                got = v->commit();
            } else if (op == 14) {
                const int crash = static_cast<int>(rng() % 3);
                trace += " kill" + std::to_string(crash);
                ++crashes;
                if (crash) {
                    Volume::set_crash_point_for_tests(crash);
                    disk.push_back(now);
                    v->commit();
                    Volume::set_crash_point_for_tests(0);
                }
                v.release();                 // killed: no destructor runs
                start("a kill");
                continue;
            } else if (rng() % 2) {
                trace += " remount";
                v.reset();
                start("a remount");
                continue;
            } else {
                trace += " look-ro";
                Volume ro(root.string(), true, true, 0);
                if (!ro.ok()) {
                    if (!locked) problem = "a read-only mount does not open";
                } else if (!locked) {
                    Tree seen;
                    walk(ro, &seen);
                    if (std::find(disk.begin(), disk.end(), seen) == disk.end()) problem = "a read-only mount shows" + text(seen);
                }
                if (problem.empty()) look(locked);
                continue;
            }
            trace += got ? "(!)" : "";
            if (!got && !want) problem = "success, wanted an error";
            if (got && want) {
                ++errors;
                if (!locked) problem = "an error although nothing is held";
                if (commit) disk.push_back(now);
                if (rmtree) {                // may stop half way: what is left is what counts, but old files must not come back
                    held.clear();
                    Tree seen;
                    walk(*v, &seen);
                    for (const auto& kv : seen) if (!now.count(kv.first) || now[kv.first] != kv.second) { ++reverted; break; }
                    now = seen;
                }
            } else if (!got && want) {
                now = next;
                if (commit) disk = {now};
            }
            if (problem.empty()) look(!held.empty());
        }
        if (problem.empty()) {
            held.clear();
            trace += " | end";
            if (v->commit()) problem = "the last commit fails although nothing is held";
            else {
                disk = {now};
                v.reset();
                start("the end");
            }
        }
        if (!problem.empty()) {
            ++bad;
            const std::string kind = problem.substr(0, problem.find_first_of(":/"));
            if (++kinds[kind] <= 2) std::printf("    seed %u: %s\n      after:%s\n", seed + histories, problem.c_str(), trace.size() > 700 ? trace.substr(trace.size() - 700).c_str() : trace.c_str());
        }
        held.clear();
        v.reset();
    }
    std::printf("    %d histories, %d operations, %d files held, %d operations failed, %d kills, %d starts waited, %d deletes brought old files back; %d histories went wrong\n",
                histories, ops_done, locks, errors, crashes, stuck_opens, reverted, bad);
    for (const auto& kv : kinds) std::printf("      %5d x %s\n", kv.second, kv.first.c_str());
    CHECK_EQ(bad, 0);
    CHECK_EQ(reverted, 0);
}

// One of two staged files is gone before the commit (an antivirus program took it). The other one alone is not what the game saved.
NXTEST(save2_commit_without_one_staged_file_is_not_a_success) {
    TempDir t("r2_one");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "old"));
    REQUIRE(put(v, "/b", "old"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "new", false));
    REQUIRE(put(v, "/b", "new", false));
    stdfs::remove(own_work(root) / "a");
    const uint32_t r = v.commit();
    std::printf("    commit 0x%x, on disk a='%s' b='%s'\n", r, host_text(root / "a").c_str(), host_text(root / "b").c_str());
    CHECK(r != 0 || host_text(root / "a") == host_text(root / "b"));
}

// A marker that lost its end must not delete a folder whose new files it does not mention any more. At full length it is cut at every byte.
NXTEST(save2_cut_marker_does_not_delete_the_save) {
    TempDir t("r2_cut");
    std::string body;
    int applied = 0, kept = 0, wrong = 0;
    for (size_t cut = 0; cut == 0 || cut < body.size(); ++cut) {
        if (!stress() && cut % 9 && cut + 3 < body.size()) continue;
        const auto root = t.p / ("save" + std::to_string(cut)), marker = stdfs::path(root.string() + ".commit");
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(v->create_dir("/000") == 0);
        REQUIRE(put(*v, "/000/slot", "old"));
        REQUIRE(v->commit() == 0);
        REQUIRE(v->delete_dir_recursive("/000") == 0);
        REQUIRE(v->create_dir("/000") == 0);
        REQUIRE(put(*v, "/000/slot", "new"));
        killed_while_saving(std::move(v), 1);
        body = host_text(marker);
        REQUIRE(body.size() > 20);
        std::ofstream(marker, std::ios::binary | std::ios::trunc) << body.substr(0, cut);
        Volume next(root.string(), true, false, 0);
        const std::string slot = host_text(root / "000" / "slot");
        if (slot == "new") applied++;
        else if (slot == "old") kept++;
        else wrong++;
        if (!next.ok()) wrong++;
    }
    std::printf("    a marker of %zu bytes, cut short: %d times the old save, %d times the new one, %d times neither\n", body.size(), kept, applied, wrong);
    CHECK_EQ(wrong, 0);
    CHECK_EQ(applied, 1);        // only the last line break is missing
}

// Marker records with a check that is not one.
NXTEST(save2_marker_checks_are_validated) {
    TempDir t("r2_check");
    int n = 0;
#define OLD "F 0123456789abcdef "
    for (const char* record : {"F slot", "F 0123456789abcde slot", "F 0123456789ABCDEF slot", "F 0123456789abcdef", OLD, "F 0123456789abcdefslot", OLD "slot",
                               OLD "0123456789abcde slot", OLD "0123456789ABCDEF slot", OLD "0123456789abcdef", OLD "0123456789abcdef ", OLD "0123456789abcdefslot",
                               OLD "0123456789abcdef ../slot", OLD "0123456789abcdef /slot"}) {
#undef OLD
        const std::string name = "save" + std::to_string(n++);
        const auto root = t.p / name, work = t.p / (name + ".work.4000000000");
        stdfs::create_directories(root);
        stdfs::create_directories(work);
        std::ofstream(root / "slot") << "old";
        std::ofstream(work / "slot") << "new";
        std::ofstream(t.p / (name + ".commit")) << "V 3\nP 4000000000\n" << record << "\nE 1\n";
        Volume v(root.string(), true, false, 0);
        CHECK(v.ok());
        CHECK_EQ(host_text(root / "slot"), std::string("old"));
    }
}

// An ordinary evening: a scanner opens every file of the save for up to 150 ms, one after the other, without sharing deletion; one thread saves three
// files at a time, others read, list and open read-only mounts. Every save that was reported is on disk, nothing that exists is missing, nobody hangs.
NXTEST(save2_threads_and_a_scanner) {
    TempDir t("r2_threads");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/000") == 0);
    for (const char* p : {"/000/Auto", "/000/Global", "/000/Slot1"}) REQUIRE(put(v, p, "0"));
    REQUIRE(v.commit() == 0);
    std::atomic<bool> stop{false};
    std::atomic<int> missing{0}, reads{0}, mounts{0}, not_open{0}, scans{0};
    std::thread scanner([&] {
        std::mt19937 rng(5);
        while (!stop) {
            std::vector<stdfs::path> all;
            std::error_code ec;
            for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
            for (const auto& p : all) {
                OtherProgram o(p, FILE_SHARE_READ | FILE_SHARE_WRITE);
                if (!o.ok()) continue;
                scans++;
                Sleep(rng() % 150);
                if (stop) return;
            }
        }
    });
    std::thread reader([&] {
        while (!stop) {
            std::shared_ptr<VFile> f;
            uint32_t type = 9;
            if (v.entry_type("/000/Auto", &type) == rc::kPathNotFound || v.open_file("/000/Slot1", kModeRead, &f) == rc::kPathNotFound) missing++;
            std::vector<DirItem> items;
            if (v.list_dir("/000", &items) == 0 && items.size() != 3) missing++;
            reads++;
            Sleep(1);
        }
    });
    std::thread mounter([&] {
        while (!stop) {
            Volume ro(root.string(), true, true, 0);
            ro.ok() ? mounts++ : not_open++;
            Sleep(20);
        }
    });
    int failed = 0, lost = 0, saves = 0;
    ULONGLONG slowest = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 60000 : 5000);
    while (GetTickCount64() < until) {
        const std::string data = std::to_string(++saves);
        const ULONGLONG t0 = GetTickCount64();
        bool ok = true;
        for (const char* p : {"/000/Auto", "/000/Global", "/000/Slot1"}) ok = ok && put(v, p, data, false);
        const uint32_t r = ok ? v.commit() : 1;
        slowest = std::max<ULONGLONG>(slowest, GetTickCount64() - t0);
        if (r) failed++;
        else for (const char* p : {"Auto", "Global", "Slot1"}) if (host_text(root / "000" / p) != data) lost++;
        Sleep(50);
    }
    stop = true;
    scanner.join();
    reader.join();
    mounter.join();
    std::printf("    %d saves, %d failed, %d reported but not on disk, slowest %llu ms; %d reads, %d times something was missing; %d read-only mounts, %d did not open; %d scans\n",
                saves, failed, lost, slowest, reads.load(), missing.load(), mounts.load(), not_open.load(), scans.load());
    CHECK_EQ(lost, 0);
    CHECK_EQ(missing.load(), 0);
}

// The staged files keep their names through every kind of change, in either spelling: a save is never refused for a file that the game itself moved
// or deleted.
NXTEST(save2_moved_and_deleted_staged_files_are_not_lost_ones) {
    TempDir t("r2_names");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/d") == 0);
    REQUIRE(v.create_dir("/d/e") == 0);
    for (const char* p : {"/a", "/b", "/d/x", "/d/e/y", "/Slot"}) REQUIRE(put(v, p, "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "2", false));
    REQUIRE(v.rename_file("/a", "/a2") == 0);
    REQUIRE(put(v, "/b", "2", false));
    REQUIRE(v.delete_file("/B") == 0);                // the other spelling
    REQUIRE(put(v, "/slot", "2", false));
    REQUIRE(put(v, "/d/x", "2", false));
    REQUIRE(v.rename_dir("/d", "/f") == 0);
    REQUIRE(v.rename_dir("/f/e", "/g") == 0);
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(host_text(root / "a2") + host_text(root / "Slot") + host_text(root / "f" / "x") + host_text(root / "g" / "y"), std::string("2221"));
    CHECK(!stdfs::exists(root / "b"));
    REQUIRE(put(v, "/f/x", "3", false));
    REQUIRE(put(v, "/f/z", "3"));
    REQUIRE(v.delete_dir_recursive("/f") == 0);
    REQUIRE(put(v, "/g/y", "3", false));
    REQUIRE(v.clean_dir_recursive("/g") == 0);
    CHECK_EQ(v.commit(), 0u);
    CHECK(names_are(v, "/", {"a2", "g", "slot"}));    // the file that replaces another one brings its spelling
    int beside = 0;                                   // nothing is left beside the save but its work folder
    for (const auto& e : stdfs::directory_iterator(t.p)) beside += e.path() != root && e.path() != own_work(root);
    CHECK_EQ(beside, 0);
}

// The marker of a half applied commit is gone (somebody cleaned up the folder): the files that have not moved yet still follow.
NXTEST(save2_marker_removed_by_hand_does_not_drop_the_rest) {
    Impatient quick;
    for (const bool changes_first : {false, true}) {
        TempDir t("r2_hand");
        const auto root = t.p / "save";
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/a", "/b"}) REQUIRE(put(v, p, "old"));
        REQUIRE(v.commit() == 0);
        for (const char* p : {"/a", "/b"}) REQUIRE(put(v, p, "new", false));
        {
            OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v.commit() != 0);
        }
        REQUIRE(stdfs::remove(t.p / "save.commit"));
        if (changes_first) REQUIRE(put(v, "/c", "new"));
        CHECK_EQ(v.commit(), 0u);
        CHECK_EQ(host_text(root / "a") + host_text(root / "b"), std::string("newnew"));
        CHECK_EQ(host_text(root / "c"), std::string(changes_first ? "new" : "<missing>"));
    }
}

// A decided commit waits for a busy file inside a folder that was deleted and made again: the game sees the files that have moved and the one that has
// not, and not the deleted one.
NXTEST(save2_folder_made_again_is_complete_while_the_commit_waits) {
    Impatient quick;
    TempDir t("r2_again");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/d") == 0);
    for (const char* p : {"/d/gone", "/d/x", "/z"}) REQUIRE(put(v, p, "old"));
    REQUIRE(v.commit() == 0);
    REQUIRE(v.delete_dir_recursive("/d") == 0);
    REQUIRE(v.create_dir("/d") == 0);
    REQUIRE(put(v, "/d/x", "new"));
    REQUIRE(put(v, "/z", "new", false));
    OtherProgram backup(root / "z", FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(backup.ok());
    CHECK(v.commit() != 0);
    CHECK_EQ(host_text(root / "d" / "x"), std::string("new"));       // it has moved
    CHECK(names_are(v, "/", {"d", "z"}));
    CHECK(names_are(v, "/d", {"x"}));
    CHECK_EQ(read_all(v, "/d/x") + read_all(v, "/z"), std::string("newnew"));
    uint32_t type = 9;
    CHECK_EQ(v.entry_type("/d/gone", &type), rc::kPathNotFound);
    backup.close();
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(host_text(root / "z"), std::string("new"));
}

// ---- from the third independent review of the save code -------------------------------------------------------------------------------

// The folder was deleted and made again by the marker, then the staged file is taken: "untouched" is decided by the folder that M made.
NXTEST(save3_lost_file_after_a_folder_was_made_again) {
    Impatient quick;
    TempDir t("r3a");
    const stdfs::path root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/a", "old a"));
        REQUIRE(put(v, "/d/b", "old b"));
        REQUIRE(put(v, "/z", "old z"));
        REQUIRE(v.commit() == 0);
        REQUIRE(v.delete_dir_recursive("/d") == 0);
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/a", "new a"));
        REQUIRE(put(v, "/z", "new z", false));
        {
            OtherProgram scanner(own_work(root) / "d" / "a", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(scanner.ok());
            CHECK(v.commit() != 0);
        }
        stdfs::remove(own_work(root) / "d" / "a");
        CHECK(v.commit() != 0);
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    const std::string a = host_text(root / "d" / "a"), b = host_text(root / "d" / "b"), z = host_text(root / "z");
    std::printf("  a=%s b=%s z=%s\n", a.c_str(), b.c_str(), z.c_str());
    const bool old_state = a == "old a" && b == "old b" && z == "old z";
    const bool rest_applied = b == "<missing>" && z == "new z";
    CHECK(old_state || rest_applied);
}

// The deletion of a folder stopped half way (one of its files is held), then the staged file is taken.
NXTEST(save3_lost_file_after_half_a_folder_was_deleted) {
    Impatient quick;
    TempDir t("r3a2");
    const stdfs::path root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/d") == 0);
        REQUIRE(put(v, "/d/p", "old p"));
        REQUIRE(put(v, "/d/q", "old q"));
        REQUIRE(put(v, "/z", "old z"));
        REQUIRE(v.commit() == 0);
        REQUIRE(v.delete_dir_recursive("/d") == 0);
        REQUIRE(put(v, "/y", "new y"));
        REQUIRE(put(v, "/z", "new z", false));
        {
            OtherProgram backup(root / "d" / "q", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v.commit() != 0);
        }
        stdfs::remove(own_work(root) / "y");
        CHECK(v.commit() != 0);
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    const std::string p = host_text(root / "d" / "p"), q = host_text(root / "d" / "q"), z = host_text(root / "z");
    std::printf("  p=%s q=%s z=%s\n", p.c_str(), q.c_str(), z.c_str());
    const bool old_state = p == "old p" && q == "old q" && z == "old z";
    const bool rest_applied = p == "<missing>" && q == "<missing>" && z == "new z";
    CHECK(old_state || rest_applied);
}

// A commit that waited is finished, but the work folder holds a file of another program: the old deletions run again over the new files.
NXTEST(save3_foreign_file_in_the_work_folder) {
    Impatient quick;
    for (int how = 0; how < 2; ++how) {          // 0: the game commits again, 1: the game writes something else first
        TempDir t(how ? "r3b1" : "r3b0");
        const stdfs::path root = t.p / "save";
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/slot", "old"));
        REQUIRE(put(v, "/z", "old z"));
        REQUIRE(v.commit() == 0);
        REQUIRE(put(v, "/temp", "new"));           // write a new file, delete the old one, rename
        REQUIRE(v.delete_file("/slot") == 0);
        REQUIRE(v.rename_file("/temp", "/slot") == 0);
        REQUIRE(put(v, "/z", "new z", false));
        {
            OtherProgram scanner(own_work(root) / "z", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(scanner.ok());
            CHECK(v.commit() != 0);
        }
        std::ofstream(own_work(root) / "desktop.ini") << "x";
        if (how) CHECK(put(v, "/other", "o"));
        std::printf("  how=%d: before the second commit the game sees slot=%s\n", how, read_all(v, "/slot").c_str());
        const uint32_t r = v.commit();
        std::printf("  how=%d: commit=0x%x slot=%s z=%s\n", how, r, host_text(root / "slot").c_str(), host_text(root / "z").c_str());
        CHECK_EQ(host_text(root / "slot"), std::string("new"));
        CHECK_EQ(host_text(root / "z"), std::string("new z"));
    }
}

// The marker is deleted by another program after a part was applied, and the commit had a deletion.
NXTEST(save3_marker_deleted_after_a_part_with_a_deletion) {
    Impatient quick;
    TempDir t("r3b2");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "old"));
    REQUIRE(put(v, "/z", "old z"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/temp", "new"));
    REQUIRE(v.delete_file("/slot") == 0);
    REQUIRE(v.rename_file("/temp", "/slot") == 0);
    REQUIRE(put(v, "/z", "new z", false));
    {
        OtherProgram scanner(own_work(root) / "z", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        CHECK(v.commit() != 0);
    }
    REQUIRE(stdfs::remove(stdfs::path(root.string() + ".commit")));
    const uint32_t r = v.commit();
    std::printf("  commit=0x%x slot=%s z=%s\n", r, host_text(root / "slot").c_str(), host_text(root / "z").c_str());
    CHECK_EQ(host_text(root / "slot"), std::string("new"));
}

// Write a new file, delete the old one, rename; the staged file is held, then taken.
NXTEST(save3_replaced_by_rename_then_staged_file_taken) {
    Impatient quick;
    TempDir t("r3c");
    const stdfs::path root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/slot", "old"));
        REQUIRE(v.commit() == 0);
        REQUIRE(put(v, "/temp", "new"));
        REQUIRE(v.delete_file("/slot") == 0);
        REQUIRE(v.rename_file("/temp", "/slot") == 0);
        {
            OtherProgram scanner(own_work(root) / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(scanner.ok());
            CHECK(v.commit() != 0);
        }
        stdfs::remove(own_work(root) / "slot");
        CHECK(v.commit() != 0);
    }
    std::printf("  slot=%s\n", host_text(root / "slot").c_str());
    CHECK_EQ(host_text(root / "slot"), std::string("old"));
}

// The commit failed and dropped everything; the game asks again.
NXTEST(save3_commit_asked_again_after_the_changes_were_dropped) {
    TempDir t("r3d");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "2", false));
    REQUIRE(put(v, "/b", "2"));
    stdfs::remove(own_work(root) / "b");
    CHECK(v.commit() != 0);
    const uint32_t again = v.commit();
    std::printf("  second commit=0x%x a=%s b=%s\n", again, host_text(root / "a").c_str(), host_text(root / "b").c_str());
    CHECK(again != 0 || (host_text(root / "a") == "2" && host_text(root / "b") == "2"));
    CHECK(v.commit() != 0);
    CHECK_EQ(host_text(root / "a"), std::string("1"));         // the last complete state
    REQUIRE(put(v, "/a", "3", false));                         // the game saves again: from here on it counts again
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(host_text(root / "a"), std::string("3"));
}

// The commit waits, the rest is lost, and the next change (not the next commit) finds out.
NXTEST(save3_loss_found_by_a_change_is_told) {
    Impatient quick;
    TempDir t("r3e");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "1"));
    REQUIRE(put(v, "/b", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "2", false));
    REQUIRE(put(v, "/b", "2", false));
    {
        OtherProgram scanner(own_work(root) / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        CHECK(v.commit() != 0);
    }
    stdfs::remove(own_work(root) / "b");
    CHECK(put(v, "/c", "3"));
    const uint32_t r = v.commit();
    std::printf("  commit=0x%x a=%s b=%s c=%s\n", r, host_text(root / "a").c_str(), host_text(root / "b").c_str(), host_text(root / "c").c_str());
    CHECK(r != 0 || host_text(root / "b") == "2");
}

// A second mount (read only) refuses the marker; the writer then commits again.
NXTEST(save3_reader_refuses_the_marker_and_the_writer_is_told) {
    Impatient quick;
    TempDir t("r3f");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/slot", "2", false));
    {
        OtherProgram scanner(own_work(root) / "slot", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(scanner.ok());
        CHECK(v.commit() != 0);
    }
    stdfs::remove(own_work(root) / "slot");
    {
        Volume reader(root.string(), true, true, 0);
        CHECK(reader.ok());
    }
    const uint32_t r = v.commit();
    std::printf("  commit=0x%x slot=%s\n", r, host_text(root / "slot").c_str());
    CHECK(r != 0 || host_text(root / "slot") == "2");
}

// Names that Windows shortens.
NXTEST(save3_names_that_windows_trims) {
    TempDir t("r3g");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    std::string dot, space;
    uint32_t err = 0;
    REQUIRE(normalize_path("/save.", 0x301, &dot, &err));       // the way the paths of the game come in
    REQUIRE(normalize_path("/data ", 0x301, &space, &err));
    REQUIRE(put(v, dot, "1"));
    CHECK_EQ(v.commit(), 0u);
    REQUIRE(put(v, space, "1"));
    CHECK_EQ(v.commit(), 0u);
    REQUIRE(v.delete_file(dot) == 0);
    CHECK_EQ(v.commit(), 0u);
    CHECK(names_are(v, "/", {"data"}));
}

// Another program locks the bytes of a staged file for a moment.
NXTEST(save3_brief_byte_lock_on_the_staged_file) {
    TempDir t("r3h");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/slot", "1"));
    HANDLE h = CreateFileW((own_work(root) / "slot").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    OVERLAPPED ov{};
    REQUIRE(LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 0xFFFFFFFF, 0, &ov) != FALSE);
    std::thread release([&] { Sleep(300); CloseHandle(h); });
    CHECK_EQ(v.commit(), 0u);
    release.join();
}

// The first staged file has the same contents as the committed one and is taken before anything was applied: the deletions are skipped.
NXTEST(save3_unchanged_file_lost_before_the_deletions) {
    Impatient quick;
    TempDir t("r3j");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "same"));
    REQUIRE(put(v, "/gone", "old"));
    REQUIRE(put(v, "/z", "old z"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "same", false));        // the game writes all of its files, this one did not change
    REQUIRE(v.delete_file("/gone") == 0);
    REQUIRE(put(v, "/z", "new z", false));
    {
        OtherProgram backup(root / "gone", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        CHECK(v.commit() != 0);                  // nothing is applied: the deletion comes first
    }
    stdfs::remove(own_work(root) / "a");
    const uint32_t r = v.commit();
    uint32_t type = 9;
    std::printf("  commit=0x%x gone=%s z=%s visible=%x\n", r, host_text(root / "gone").c_str(), host_text(root / "z").c_str(), v.entry_type("/gone", &type));
    CHECK(r != 0 || host_text(root / "gone") == "<missing>");
    CHECK((host_text(root / "gone") == "old") == (host_text(root / "z") == "old z"));
}

// The program ends inside destroy(), after the marker was moved aside and before the folder is.
NXTEST(save3_kill_inside_destroy_with_a_commit_that_waits) {
    TempDir t("r3k");
    const stdfs::path root = t.p / "save";
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(put(*v, "/a", "old a"));
        REQUIRE(put(*v, "/b", "old b"));
        REQUIRE(v->commit() == 0);
        REQUIRE(put(*v, "/a", "new a", false));
        killed_while_saving(std::move(v), 1);
    }
    stdfs::rename(stdfs::path(root.string() + ".commit"), stdfs::path(root.string() + ".deleted.4000000000.1"));      // the first step of destroy()
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    const std::string a = host_text(root / "a"), b = host_text(root / "b");
    std::printf("  a=%s b=%s\n", a.c_str(), b.c_str());
    CHECK_EQ(a, std::string("old a"));
    CHECK_EQ(b, std::string("old b"));
    CHECK(!stdfs::exists(stdfs::path(root.string() + ".deleted.4000000000.1")));
}

// The marker is held while the save is deleted, and the folder cannot go back.
NXTEST(save3_destroy_that_cannot_go_back) {
    TempDir t("r3l");
    const stdfs::path root = t.p / "save", marker(root.string() + ".commit");
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(put(*v, "/a", "old a"));
        REQUIRE(put(*v, "/b", "old b"));
        REQUIRE(v->commit() == 0);
        REQUIRE(put(*v, "/a", "new a", false));
        killed_while_saving(std::move(v), 1);
    }
    OtherProgram scanner(marker, FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(scanner.ok());
    // a scanner opens a file of the folder as soon as it was moved
    std::atomic<bool> stop{false};
    std::unique_ptr<OtherProgram> second;
    std::thread other([&] {
        while (!stop) {
            for (const auto& e : stdfs::directory_iterator(t.p))
                if (e.path().filename().string().find(".deleted.") != std::string::npos) {
                    second = std::make_unique<OtherProgram>(e.path() / "a", FILE_SHARE_READ | FILE_SHARE_WRITE);
                    if (second->ok()) return;
                }
            Sleep(5);
        }
    });
    const uint32_t r = Volume::destroy(root.string());
    stop = true;
    other.join();
    std::printf("  destroy=0x%x, the save folder is %s\n", r, stdfs::exists(root) ? "there" : "not there");
    CHECK(r == 0 || stdfs::exists(root));
}

// The save folder itself is a junction (moved to another drive by the player).
NXTEST(save3_save_folder_is_a_junction) {
    TempDir t("r3m");
    const stdfs::path real = t.p / "elsewhere", root = t.p / "save";
    stdfs::create_directories(real);
    REQUIRE(make_junction(root, real));
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    REQUIRE(put(v, "/a", "1"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(host_text(real / "a"), std::string("1"));
}

// Two entries that differ only in the spelling: deleted under one, made again under the other.
NXTEST(save3_deleted_and_made_again_in_another_spelling) {
    TempDir t("r3n");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/Slot", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(v.delete_file("/slot") == 0);
    uint32_t type = 9;
    CHECK_EQ(v.entry_type("/Slot", &type), rc::kPathNotFound);
}

// A staged file is taken, the game writes it again and commits.
NXTEST(save3_reset_leaves_the_game_with_the_old_state) {
    TempDir t("r3o");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "1"));
    REQUIRE(put(v, "/b", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "2", false));
    REQUIRE(put(v, "/b", "2", false));
    stdfs::remove(own_work(root) / "b");
    // The game notices nothing and rewrites b only.
    CHECK(put(v, "/b", "2", false));
    const uint32_t r = v.commit();
    std::printf("  commit=0x%x a=%s b=%s\n", r, host_text(root / "a").c_str(), host_text(root / "b").c_str());
    CHECK(r != 0 || (host_text(root / "a") == "2" && host_text(root / "b") == "2"));
}

// A staged file is taken, and the game opens it for writing a part of it before it commits: the old contents come back under its changes.
NXTEST(save3_lost_staged_file_opened_again) {
    TempDir t("r3p");
    const stdfs::path root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(put(v, "/a", "1111"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/a", "2222", false));
    stdfs::remove(own_work(root) / "a");
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/a", kModeWrite, &f) == 0);
    REQUIRE(f->write(3, "3", 1) == 0);
    f.reset();
    const uint32_t r = v.commit();
    std::printf("  commit=0x%x a=%s\n", r, host_text(root / "a").c_str());
    CHECK(r != 0 || host_text(root / "a") == "2223");
    CHECK(host_text(root / "a") != "1113");          // neither what was saved nor what the game wrote
    CHECK(v.commit() != 0);
    CHECK_EQ(game_save(v, "/a", "3333"), 0u);
    CHECK_EQ(host_text(root / "a"), std::string("3333"));
}

// ---- the finished state ------------------------------------------------------------------------------------------------------------

namespace {

using HostTree = std::map<std::string, std::string>;       // path -> contents; a folder is "<dir>"

HostTree host_tree(const stdfs::path& root) {
    HostTree out;
    for (const auto& e : stdfs::recursive_directory_iterator(root))
        out["/" + stdfs::relative(e.path(), root).generic_string()] = e.is_directory() ? "<dir>" : host_text(e.path());
    return out;
}

// The same tree as the game sees it.
void game_tree(Volume& v, const std::string& dir, HostTree* out) {
    std::vector<DirItem> items;
    if (v.list_dir(dir, &items)) (*out)[dir] = "<unlisted>";
    for (const DirItem& it : items) {
        const std::string p = (dir == "/" ? "" : dir) + "/" + it.name;
        (*out)[p] = it.is_dir ? "<dir>" : read_all(v, p);
        if (it.is_dir) game_tree(v, p, out);
    }
}

HostTree game_tree(Volume& v) {
    HostTree out;
    game_tree(v, "/", &out);
    return out;
}

// A game that makes, writes, deletes and renames files and folders without a plan: files take the place of folders, and the other way round.
void change_at_random(Volume& v, std::mt19937& rng, int n) {
    const auto pick = [&] {
        static const char* names[] = {"a", "b", "c"};
        std::string p;
        for (int d = rng() % 3 ? 1 : 2; d; --d) p += std::string("/") + names[rng() % 3];
        return p;
    };
    for (; n > 0; --n) {
        const std::string p = pick(), q = pick(), data = std::to_string(rng() % 100000);
        switch (rng() % 9) {
        case 0: case 1: put(v, p, data); break;
        case 2: case 3: put(v, p, data, false); break;
        case 4: v.create_dir(p); break;
        case 5: v.delete_file(p); break;
        case 6: v.delete_dir_recursive(p); break;
        case 7: v.rename_file(p, q); break;
        default: v.rename_dir(p, q); break;
        }
    }
}

std::string text_of(const HostTree& tree) {
    std::string s;
    for (const auto& kv : tree) s += " " + kv.first + "=" + kv.second;
    return s;
}

// The marker as 0.4.0 writes it: without checks and without the last line.
std::string older_marker(const std::string& marker) {
    std::istringstream in(marker);
    std::string line, out;
    while (std::getline(in, line)) {
        if (line == "V 3") line = "V 2";
        if (line[0] == 'E') continue;
        if (line[0] == 'D' || line[0] == 'M' || line[0] == 'F') line.erase(2, line[0] == 'F' ? 34 : 17);
        out += line + "\n";
    }
    return out;
}

unsigned fuzz_seed() {                   // NXRT_SAVE_FUZZ_SEED: other histories
    const char* s = std::getenv("NXRT_SAVE_FUZZ_SEED");
    return s ? 100000u * static_cast<unsigned>(std::atoi(s)) : 0u;
}

}  // namespace

// A marker describes the finished state. Applied up to any step (a kill, also in the middle of a deletion), then as a whole, then once more: it always
// gives the same save.
NXTEST(save3_marker_can_run_again_from_any_step) {
    const ULONGLONG until = GetTickCount64() + (stress() ? 60000 : 5000);
    int histories = 0, runs = 0, wrong = 0;
    while (GetTickCount64() < until && wrong < 3) {
        std::mt19937 rng(7000u + fuzz_seed() + static_cast<unsigned>(++histories));
        TempDir t("r3_again");
        const stdfs::path first = t.p / "first" / "save";
        auto v = std::make_unique<Volume>(first.string(), true, false, 0);
        change_at_random(*v, rng, 14);
        REQUIRE(v->commit() == 0);
        change_at_random(*v, rng, 14);
        const HostTree want = game_tree(*v);
        killed_while_saving(std::move(v), 1);
        std::string marker = host_text(first.string() + ".commit");
        REQUIRE(marker != "<missing>");
        const int steps = static_cast<int>(std::count(marker.begin(), marker.end(), '\n')) - 3;
        if (histories % 2) marker = older_marker(marker);
        for (int step = 0; step <= steps; ++step, ++runs) {
            const stdfs::path at = t.p / std::to_string(step), save = at / "save";
            stdfs::copy(t.p / "first", at, stdfs::copy_options::recursive);
            const auto marker_again = [&] { std::ofstream(save.string() + ".commit", std::ios::binary | std::ios::trunc) << marker; };
            marker_again();
            if (step) {
                Volume::set_crash_point_for_tests(step + 1);
                Volume::recover(save.string());
                Volume::set_crash_point_for_tests(0);
            }
            if (rng() % 2)
                for (const auto& e : host_tree(save))
                    if (!want.count(e.first) && e.second != "<dir>" && rng() % 3 == 0) stdfs::remove(save / e.first.substr(1));
            bool ok = Volume::recover(save.string()) && host_tree(save) == want;
            const HostTree once = host_tree(save);
            marker_again();
            ok = ok && Volume::recover(save.string()) && host_tree(save) == want;
            if (!ok && ++wrong <= 3)
                std::printf("    history %d, step %d of %d:\n%s      wanted%s\n      got%s\n      then%s\n", histories, step, steps, marker.c_str(),
                            text_of(want).c_str(), text_of(once).c_str(), text_of(host_tree(save)).c_str());
        }
    }
    std::printf("    %d histories, stopped and repeated %d times, %d wrong\n", histories, runs, wrong);
    CHECK_EQ(wrong, 0);
}

// Random changes of a game while other programs hold its files, take staged ones, delete or damage the marker and drop files of their own, with kills and
// restarts. What must hold:
//   * a commit that reports success has everything on disk;
//   * one that fails without a loss succeeds as soon as nothing is held;
//   * after a loss commit() fails until the game changes something again. The save then holds the state before; only when a part of the commit had been
//     applied it holds the new one, without the file that was taken;
//   * the game sees what is on disk, the save opens again, and nothing is left beside it.
NXTEST(save3_random_interference_never_mixes_a_save) {
    Impatient quick;
    const ULONGLONG until = GetTickCount64() + (stress() ? 60000 : 6000);
    int histories = 0, rounds = 0, held_commits = 0, takes = 0, losses = 0, forward = 0, restarts = 0, markers = 0, bad = 0;
    while (GetTickCount64() < until && bad < 4) {
        std::mt19937 rng(9000u + fuzz_seed() + static_cast<unsigned>(++histories));
        TempDir t("r3_others");
        const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
        stdfs::path work;
        bool held_work = false;
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        change_at_random(*v, rng, 12);
        REQUIRE(v->commit() == 0);
        HostTree before = host_tree(root);
        std::string trace, problem;
        const auto staged_files = [&] {
            std::vector<std::string> out;
            if (stdfs::exists(work))
                for (const auto& e : host_tree(work)) if (e.second != "<dir>") out.push_back(e.first);
            return out;
        };
        for (int round = 0; round < 8 && problem.empty(); ++round, ++rounds) {
            change_at_random(*v, rng, 1 + static_cast<int>(rng() % 8));
            work = own_work(root);
            const HostTree want = game_tree(*v);
            std::string taken;
            const auto take = [&] {
                const auto files = staged_files();
                if (files.empty()) return;
                taken = files[rng() % files.size()];
                stdfs::remove(work / taken.substr(1));
                ++takes;
                trace += " take" + taken;
            };
            trace += " |";
            if (rng() % 5 == 0) take();
            const bool early = !taken.empty();
            std::unique_ptr<OtherProgram> hold;
            if (rng() % 3) {
                std::vector<stdfs::path> all;
                for (const auto& e : stdfs::recursive_directory_iterator(rng() % 2 ? root : t.p)) all.push_back(e.path());
                static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE};
                if (!all.empty()) {
                    const stdfs::path& path = all[rng() % all.size()];
                    hold = std::make_unique<OtherProgram>(path, share[rng() % 3]);
                    held_work = held_work || path.string().find(".work.") != std::string::npos;      // such a folder stays until a later start
                    trace += " hold " + stdfs::relative(path, t.p).generic_string();
                }
            }
            uint32_t r = v->commit();
            if (hold) hold->close();
            bool decided = false;
            if (r) {
                ++held_commits;
                decided = stdfs::exists(marker);
                const int what = static_cast<int>(rng() % 7);
                if (decided && what == 0) take();
                if (decided && what == 1 && !staged_files().empty()) { stdfs::remove(marker); ++markers; trace += " no-marker"; }
                if (decided && what == 2 && !staged_files().empty()) { std::ofstream(marker, std::ios::trunc) << (rng() % 2 ? "" : "V 3\nP 1\nD "); ++markers; trace += " bad-marker"; }
                if (decided && what == 3) { std::ofstream(work / "desktop.ini") << "x"; trace += " stray"; }
                if (what == 4) {
                    trace += decided ? " kill" : " kill(undecided)";
                    ++restarts;
                    if (rng() % 2) v.reset();
                    else {
                        (void)v.release();
                        held_work = held_work || !decided;      // the folder of a killed process goes at a start with another process id
                    }
                    v = std::make_unique<Volume>(root.string(), true, false, 0);
                    if (!v->ok()) { problem = "does not open after a restart"; break; }
                    const HostTree disk = host_tree(root);
                    if (disk != (decided && !early ? want : before)) problem = "after a restart: shows" + text_of(disk) + " | before" + text_of(before) + " | wanted" + text_of(want);
                    before = disk;
                    continue;
                }
                r = v->commit();
            }
            HostTree disk = host_tree(root), rest = want;
            if (!r) {
                if (disk != want) problem = "success, but on disk" + text_of(disk) + " | wanted" + text_of(want);
            } else if (taken.empty()) {
                problem = "fails although nothing is held and nothing was taken";
            } else {
                ++losses;
                if (v->commit() == 0) problem = "a repeated commit reports success after a loss";
                if (disk != before) {
                    ++forward;
                    // what was taken is missing or still the older file
                    HostTree now = disk;
                    now.erase(taken);
                    rest.erase(taken);
                    if (!decided || early || now != rest || (disk.count(taken) && (!before.count(taken) || disk[taken] != before[taken])))
                        problem = "after a loss: on disk" + text_of(disk) + " | before" + text_of(before) + " | wanted" + text_of(want);
                }
            }
            if (problem.empty() && game_tree(*v) != disk) problem = "the game sees" + text_of(game_tree(*v)) + " | on disk" + text_of(disk);
            for (const auto& e : stdfs::directory_iterator(t.p))
                if (e.path() != root && e.path() != stdfs::path(marker.string() + ".invalid") && !(held_work && e.path().filename().string().find(".work.") != std::string::npos))
                    problem = "left beside the save: " + e.path().filename().string();
            before = disk;
        }
        if (problem.empty()) {
            v.reset();
            Volume again(root.string(), true, false, 0);
            if (!again.ok() || game_tree(again) != before) problem = "the next start shows something else";
        }
        if (!problem.empty()) {
            ++bad;
            std::printf("    history %d: %s\n      after%s\n", histories, problem.c_str(), trace.size() > 500 ? trace.substr(trace.size() - 500).c_str() : trace.c_str());
        }
    }
    std::printf("    %d histories, %d commits, %d of them held up, %d markers deleted or damaged, %d restarts; %d staged files taken: %d losses, %d of them after a part was applied; %d wrong\n",
                histories, rounds, held_commits, markers, restarts, takes, losses, forward, bad);
    CHECK_EQ(bad, 0);
}

// The way Fortune's Weave saves: it mounts the save anew for every save, writes two files, commits and unmounts. When it cannot write a file it leaves out
// the rest of that save; it does not look at what commit() returns. Beside it a program holds any file or folder that has to do with the save, for a
// moment or for longer than a commit waits. What must hold:
//   * the two files on disk always belong together, unless a decided commit waits;
//   * a save that was reported is on disk, or a newer one;
//   * once nothing is held, the next mount has the last save that was decided.
NXTEST(save3_a_mount_for_every_save_beside_a_holding_program) {
    TempDir t("r3_mounts");
    const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
    std::atomic<bool> stop{false};
    std::atomic<int> holds{0};
    std::vector<std::thread> others;
    for (unsigned k = 0; k < 2; ++k)
        others.emplace_back([&, k] {
            std::mt19937 rng(77u + fuzz_seed() + k);
            static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE};
            while (!stop) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (all.empty()) continue;
                OtherProgram o(all[rng() % all.size()], share[rng() % 4]);
                if (!o.ok()) continue;
                holds++;
                Sleep(rng() % 8 ? rng() % 120 : 1200 + rng() % 400);
            }
        });
    int saves = 0, reported = 0, no_mount = 0, refused = 0, waited = 0, last = 0, wrong = 0;
    const auto pair = [&](std::string* a, std::string* b) {
        // read past the program that holds them; the marker is looked at before and after
        const bool pending = stdfs::exists(marker);
        for (int i = 0; i < 100; ++i) {
            *a = host_text(root / "000" / "Auto");
            *b = host_text(root / "000" / "Global");
            if (*a != "<missing>" && *b != "<missing>") break;
            Sleep(20);
        }
        return !pending;
    };
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/000") == 0);
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "0"));
        while (v.commit()) Sleep(20);
    }
    const ULONGLONG until = GetTickCount64() + (stress() ? 60000 : 6000);
    while (GetTickCount64() < until) {
        const std::string data = std::to_string(++saves);
        {
            Volume v(root.string(), true, false, 0);
            if (!v.ok()) {
                no_mount++;
                continue;
            }
            if (!put(v, "/000/Auto", data, false) || !put(v, "/000/Global", data, false)) {
                refused++;
            } else if (v.commit() == 0) {
                reported++;
                last = saves;
            } else if (stdfs::exists(marker)) {
                waited++;
            }
        }
        std::string a, b;
        if (pair(&a, &b) && a != b && a != "<missing>" && b != "<missing>") {
            ++wrong;
            std::printf("    after save %d: Auto %s, Global %s\n", saves, a.c_str(), b.c_str());
        }
        if (a != "<missing>" && std::atoi(a.c_str()) < last) {
            ++wrong;
            std::printf("    save %d was reported, on disk %s\n", last, a.c_str());
        }
    }
    stop = true;
    for (auto& o : others) o.join();
    const std::string decided = stdfs::exists(marker) ? host_text(own_work(root) / "000" / "Auto") : "<missing>";
    Volume v(root.string(), true, false, 0);
    const std::string a = host_text(root / "000" / "Auto"), b = host_text(root / "000" / "Global");
    std::printf("    %d saves, %d reported, %d waited for the next mount, %d times a file or the save did not open; %d holds; at the end %s and %s (last reported %d); %d wrong\n",
                saves, reported, waited, no_mount + refused, holds.load(), a.c_str(), b.c_str(), last, wrong);
    CHECK(v.ok());
    CHECK_EQ(a, b);
    CHECK(std::atoi(a.c_str()) >= last);
    if (decided != "<missing>") CHECK_EQ(a, decided);
    CHECK_EQ(wrong, 0);
    CHECK(reported > 0);
}

// The marker is damaged while the commit waits: the mount still knows what it decided.
NXTEST(save3_damaged_marker_is_written_again) {
    Impatient quick;
    int n = 0;
    for (const char* text : {"", "garbage", "V 3\nP 1\n", "V 3\nP 4000000000\nD 0000000000000001 b\nE 2\n"}) {
        TempDir t(("r3_damaged" + std::to_string(n++)).c_str());
        const auto root = t.p / "save";
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/a", "/b", "/c"}) REQUIRE(put(v, p, "old"));
        REQUIRE(v.commit() == 0);
        for (const char* p : {"/a", "/b"}) REQUIRE(put(v, p, "new", false));
        REQUIRE(v.delete_file("/c") == 0);
        {
            OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v.commit() != 0);
        }
        std::ofstream(t.p / "save.commit", std::ios::binary | std::ios::trunc) << text;
        CHECK_EQ(v.commit(), 0u);
        CHECK_EQ(host_text(root / "a") + host_text(root / "b") + host_text(root / "c"), std::string("newnew<missing>"));
    }
}

// A commit that only deletes, and its marker is deleted before the file goes: nobody can tell any more whether it was finished, so it is not a success.
NXTEST(save3_deletion_that_did_not_happen_is_told) {
    Impatient quick;
    TempDir t("r3_deletion");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(game_save(v, "/a", "1") == 0);
    REQUIRE(v.delete_file("/a") == 0);
    {
        OtherProgram backup(root / "a", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        CHECK(v.commit() != 0);
    }
    REQUIRE(stdfs::remove(t.p / "save.commit"));
    const uint32_t r = v.commit();
    std::printf("    commit 0x%x, on disk '%s'\n", r, host_text(root / "a").c_str());
    CHECK(r != 0 || host_text(root / "a") == "<missing>");
    CHECK_EQ(read_all(v, "/a"), host_text(root / "a"));
}

// Two mounts of one process. Each has its own changes: what one has staged is not the other's business, whoever closes or commits first.
NXTEST(save3_two_mounts_keep_their_own_changes) {
    Impatient quick;
    TempDir t("r3_two");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    for (const char* p : {"/a", "/b"}) REQUIRE(put(*late, p, "1"));
    REQUIRE(late->commit() == 0);
    for (const char* p : {"/a", "/b"}) REQUIRE(put(*late, p, "2", false));
    {
        OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        CHECK(late->commit() != 0);
    }
    Volume v(root.string(), true, false, 0);               // finishes that commit
    REQUIRE(v.ok());
    CHECK_EQ(host_text(root / "a") + host_text(root / "b"), std::string("22"));
    REQUIRE(put(v, "/a", "3", false));
    REQUIRE(put(v, "/c", "3"));
    CHECK_EQ(late->commit(), 0u);                          // it was finished, and nothing else is committed with it
    CHECK_EQ(host_text(root / "a") + host_text(root / "c"), std::string("2<missing>"));
    REQUIRE(put(*late, "/x", "late"));
    CHECK_EQ(read_all(v, "/x"), std::string("<open failed>"));
    late.reset();                                          // unmounted without a commit
    CHECK_EQ(read_all(v, "/a") + read_all(v, "/c"), std::string("33"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(host_text(root / "a") + host_text(root / "b") + host_text(root / "c") + host_text(root / "x"), std::string("323<missing>"));
}

// The save folder is a link to another drive (NXRT_OTHER_DRIVE names a folder there): a move between drives is a copy.
NXTEST(save3_save_folder_on_another_drive) {
    Impatient quick;
    const char* other = std::getenv("NXRT_OTHER_DRIVE");
    if (!other) {
        nxtest::skip("NXRT_OTHER_DRIVE not set (a folder on another drive)");
        return;
    }
    TempDir t("r3_drive");
    const stdfs::path root = t.p / "save", real = stdfs::path(other) / ("nxrt_fsv_drive_" + std::to_string(GetCurrentProcessId()));
    stdfs::create_directories(real);
    REQUIRE(make_junction(root, real));
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(v->ok());
        for (const char* p : {"/a", "/b", "/c"}) REQUIRE(put(*v, p, "1"));
        CHECK_EQ(v->commit(), 0u);
        CHECK_EQ(host_text(real / "a") + host_text(real / "b"), std::string("11"));
        for (const char* p : {"/a", "/b"}) REQUIRE(put(*v, p, "2", false));
        REQUIRE(v->delete_file("/c") == 0);
        {
            OtherProgram backup(real / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v->commit() != 0);
        }
        CHECK_EQ(v->commit(), 0u);
        CHECK_EQ(host_text(real / "a") + host_text(real / "b") + host_text(real / "c"), std::string("22<missing>"));
        for (const char* p : {"/a", "/b"}) REQUIRE(put(*v, p, "3", false));
        killed_while_saving(std::move(v), 2);
    }
    {
        Volume next(root.string(), true, false, 0);
        CHECK(next.ok());
        CHECK_EQ(host_text(real / "a") + host_text(real / "b"), std::string("33"));
    }
    std::error_code ec;
    stdfs::remove_all(real, ec);
}

// ---- from the third review (2026-12-24) ----------------------------------------------------------------------------------------------------

namespace {

// Another program locks all bytes of a file.
struct ByteLock {
    HANDLE h;
    bool locked = false;
    explicit ByteLock(const stdfs::path& p)
        : h(CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr)) {
        OVERLAPPED ov{};
        locked = h != INVALID_HANDLE_VALUE && LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0xFFFFFFFF, 0, &ov);
    }
    ~ByteLock() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

// The first error of a game that writes one file.
uint32_t write_file(Volume& v, const std::string& path, const std::string& data) {
    std::shared_ptr<VFile> f;
    if (const uint32_t r = v.open_file(path, kModeWrite | kModeAppend, &f)) return r;
    if (const uint32_t r = f->set_size(static_cast<int64_t>(data.size()))) return r;
    return f->write(0, data.data(), data.size());
}

void pair_in(const stdfs::path& root, std::string* a, std::string* b) {
    *a = host_text(root / "000" / "Auto");
    *b = host_text(root / "000" / "Global");
}

void first_pair(Volume& v, const std::string& data) {
    REQUIRE(v.create_dir("/000") == 0);
    for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, data));
    REQUIRE(v.commit() == 0);
}

}  // namespace

// The write of one file fails (its bytes are locked, the disk is full, ...) and the game commits all the same. A half-written file must not replace the good one.
NXTEST(save4_failed_write_then_commit) {
    TempDir t("r4c_write");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    first_pair(v, "old");
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/000/Auto", kModeWrite | kModeAppend, &f) == 0);
    const std::string data = "new data";
    uint32_t w;
    REQUIRE(f->set_size(static_cast<int64_t>(data.size())) == 0);
    {
        ByteLock other(own_work(root) / "000" / "Auto");
        REQUIRE(other.locked);
        w = f->write(0, data.data(), data.size());
    }
    f.reset();
    REQUIRE(put(v, "/000/Global", data, false));
    const uint32_t r = v.commit();
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    write 0x%x, commit 0x%x, on disk Auto '%s' (%zu bytes), Global '%s'\n", w, r, a.c_str(), a.size(), b.c_str());
    CHECK(w != 0);
    CHECK(a == "old" || a == data);
    CHECK_EQ(a, b);
}

// The same with a disk that is full: growing the file fails.
NXTEST(save4_failed_growth_then_commit) {
    TempDir t("r4c_growth");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    first_pair(v, "old");
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/000/Auto", kModeWrite | kModeAppend, &f) == 0);
    REQUIRE(f->write(0, "new", 3) == 0);                       // the first part fits
    const uint32_t s = f->set_size(int64_t{1} << 46);          // the rest does not
    f.reset();
    REQUIRE(put(v, "/000/Global", "new and longer", false));
    const uint32_t r = v.commit();
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    set size 0x%x, commit 0x%x, on disk Auto '%s', Global '%s'\n", s, r, a.c_str(), b.c_str());
    CHECK(s != 0);
    CHECK(r != 0);
    CHECK(a == "old" && b == "old");
}

// One file cannot be opened for writing, the game leaves it out and commits: old and new files side by side.
NXTEST(save4_file_that_did_not_open_then_commit) {
    Impatient quick;
    TempDir t("r4c_open");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    first_pair(v, "old");
    REQUIRE(put(v, "/000/Auto", "new", false));
    uint32_t o;
    {
        OtherProgram other(root / "000" / "Global", 0);
        REQUIRE(other.ok());
        o = write_file(v, "/000/Global", "new");
    }
    const uint32_t r = v.commit();
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    open 0x%x, commit 0x%x, on disk Auto '%s', Global '%s'\n", o, r, a.c_str(), b.c_str());
    CHECK(o != 0);
    CHECK_EQ(a, b);
}

namespace {

constexpr DWORD kShareModes[] = {0, FILE_SHARE_READ, FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_DELETE};

// A save, and the place in it that another program holds for 250 ms.
struct Held {
    TempDir t;
    std::string where, want, result;
    DWORD share;
    std::unique_ptr<Volume> v;
    stdfs::path path;
    bool was_held = false;
    ULONGLONG ms = 0;
    Held(const char* name, std::string place, DWORD mode) : t(name), where(std::move(place)), share(mode) {}
};

// All of them at the same time: they only wait.
template <class F>
void side_by_side(std::vector<std::unique_ptr<Held>>& all, F&& act) {
    std::vector<std::thread> threads;
    for (auto& p : all)
        threads.emplace_back([&act, p = p.get()] {
            OtherProgram other(p->path, p->share);
            p->was_held = other.ok();
            std::thread release([&] { Sleep(250); other.close(); });
            const ULONGLONG t0 = GetTickCount64();
            act(*p);
            p->ms = GetTickCount64() - t0;
            release.join();
        });
    for (auto& one : threads) one.join();
}

}  // namespace

// A program holds a folder or file of the save that commit() needs for a moment, at every place: a commit waits for it like for the others.
NXTEST(save4_brief_hold_on_every_place_while_saving) {
    std::vector<std::unique_ptr<Held>> all;
    for (const char* where : {"work", "work/000", "work/000/Auto", "save", "save/000", "save/000/Auto", "", "journal"})
        for (const DWORD share : kShareModes) {
            auto p = std::make_unique<Held>(("r4c_brief" + std::to_string(all.size())).c_str(), where, share);
            const auto root = p->t.p / "save";
            p->v = std::make_unique<Volume>(root.string(), true, false, 0);
            first_pair(*p->v, "old");
            for (const char* f : {"/000/Auto", "/000/Global"}) REQUIRE(put(*p->v, f, "new", false));
            const std::string w = where;
            std::string journal = own_work(root).string();           // the name that this round's journal gets
            journal.replace(journal.rfind(".work."), 6, ".journal.");
            if (w == "journal") std::ofstream(journal) << "left behind by a commit that failed";
            p->path = w == "journal" ? stdfs::path(journal) : w.rfind("work", 0) == 0 ? stdfs::path(own_work(root).string() + w.substr(4)) : p->t.p / w;
            all.push_back(std::move(p));
        }
    side_by_side(all, [](Held& p) { p.result = p.v->commit() ? "the commit fails" : "saved"; });
    int wrong = 0;
    for (const auto& p : all)
        if (!p->was_held || p->result != "saved") {
            ++wrong;
            std::printf("    %s held for 250 ms with share mode %lu (%s): %s after %llu ms\n", p->where.c_str(), p->share, yes(p->was_held), p->result.c_str(), p->ms);
        }
    std::printf("    %zu places and share modes\n", all.size());
    CHECK_EQ(wrong, 0);
}

// The same for the mount and for opening the files.
NXTEST(save4_brief_hold_on_every_place_while_mounting) {
    std::vector<std::unique_ptr<Held>> all;
    for (const char* where : {"work", "work/000", "work/000/Auto", "save", "save/000", "save/000/Auto", "", "commit"})
        for (const DWORD share : kShareModes)
            for (const bool waits : {false, true}) {
                const std::string w = where;
                if (w == "commit" && !waits) continue;
                auto p = std::make_unique<Held>(("r4c_mount" + std::to_string(all.size())).c_str(), w + (waits ? " beside a commit that waits" : ""), share);
                const auto root = p->t.p / "save";
                p->v = std::make_unique<Volume>(root.string(), true, false, 0);
                first_pair(*p->v, "old");
                for (const char* f : {"/000/Auto", "/000/Global"}) REQUIRE(put(*p->v, f, "new", false));
                p->path = w == "commit" ? stdfs::path(root.string() + ".commit") : w.rfind("work", 0) == 0 ? stdfs::path(own_work(root).string() + w.substr(4)) : p->t.p / w;
                if (waits) killed_while_saving(std::move(p->v), 1);
                p->want = waits ? "new" : "old";
                all.push_back(std::move(p));
            }
    side_by_side(all, [](Held& p) {
        Volume next((p.t.p / "save").string(), true, false, 0);
        p.result = next.ok() ? read_all(next, "/000/Auto") : "<no mount>";
    });
    int wrong = 0;
    for (const auto& p : all)
        if (!p->was_held || p->result != p->want) {
            ++wrong;
            std::printf("    %s held for 250 ms with share mode %lu (%s): Auto is %s after %llu ms\n", p->where.c_str(), p->share, yes(p->was_held), p->result.c_str(), p->ms);
        }
    std::printf("    %zu places and share modes\n", all.size());
    CHECK_EQ(wrong, 0);
}

// The staged file is cut or changed by another program after the commit was decided and before it was applied.
NXTEST(save4_staged_file_changed_after_the_decision) {
    Impatient quick;
    TempDir t("r4c_changed");
    const auto root = t.p / "save";
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        first_pair(*v, "old");
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(*v, p, "new", false));
        killed_while_saving(std::move(v), 1);
    }
    std::ofstream(own_work(root) / "000" / "Auto", std::ios::binary | std::ios::trunc) << "";       // nothing is left in it
    Volume next(root.string(), true, false, 0);
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    mounted %s, Auto '%s', Global '%s'\n", yes(next.ok()), a.c_str(), b.c_str());
    CHECK(next.ok());
    CHECK_EQ(a, std::string("old"));
    CHECK_EQ(b, std::string("old"));
}

// Everything in the save directory gets the read-only attribute (a player who protects his save, a restored backup), at any stage.
NXTEST(save4_read_only_attribute_everywhere) {
    Impatient quick;
    int wrong = 0;
    for (int stage = 0; stage < 6; ++stage) {
        TempDir t(("r4c_attr" + std::to_string(stage)).c_str());
        const auto root = t.p / "save";
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        first_pair(*v, "old");
        const auto protect = [&] {
            for (const auto& e : stdfs::recursive_directory_iterator(t.p)) SetFileAttributesW(e.path().c_str(), GetFileAttributesW(e.path().c_str()) | FILE_ATTRIBUTE_READONLY);
        };
        std::string want = "new";
        if (stage == 0) {                                                                  // the committed files
            protect();
        } else if (stage == 1) {                                                           // a decided commit, nothing applied
            for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(*v, p, "mid", false));
            killed_while_saving(std::move(v), 1);
            protect();
        } else if (stage == 2) {                                                           // the first change is applied
            for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(*v, p, "mid", false));
            killed_while_saving(std::move(v), 3);
            protect();
        } else if (stage == 3) {                                                           // a journal that was left behind
            std::ofstream(root.string() + ".journal." + std::to_string(GetCurrentProcessId())) << "x";
            protect();
        } else if (stage == 4) {                                                           // a marker that was refused some time ago, and another one
            std::ofstream(root.string() + ".commit.invalid") << "x";
            std::ofstream(root.string() + ".commit") << "garbage";
            protect();
        } else {                                                                           // staged files
            for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(*v, p, "mid", false));
            protect();
            std::printf("    stage 5: commit 0x%x\n", v->commit());
        }
        v.reset();
        std::string a = "<no mount>", b;
        uint32_t r = 0;
        for (int i = 0; i < 2; ++i) {
            Volume next(root.string(), true, false, 0);
            if (!next.ok()) continue;
            for (const char* p : {"/000/Auto", "/000/Global"}) if (!r) r = write_file(next, p, want);
            if (!r) r = next.commit();
            pair_in(root, &a, &b);
        }
        std::printf("    stage %d: save 0x%x, Auto '%s', Global '%s'\n", stage, r, a.c_str(), b.c_str());
        if (r || a != want || b != want) ++wrong;
        for (const auto& e : stdfs::recursive_directory_iterator(t.p)) SetFileAttributesW(e.path().c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    CHECK_EQ(wrong, 0);
}

// The game is started twice, and both save the way it does, a mount for every save, beside a program that holds, locks and protects files.
NXTEST_CHILD(save4_second_game) {
    if (argc < 3) return 90;
    const stdfs::path root = argv[0];
    const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(std::atoi(argv[2]));
    int n = 0, ok = 0, held = 0, unsaved = 0;
    while (GetTickCount64() < until) {
        const std::string data = std::string(argv[1]) + std::to_string(++n);
        Volume v(root.string(), true, false, 0);
        if (!v.ok()) { ++held; continue; }
        if (write_file(v, "/000/Auto", data) || write_file(v, "/000/Global", data)) { ++held; continue; }
        v.commit() ? ++unsaved : ++ok;
    }
    std::printf("    game %s: %d saves, %d reported, %d commits failed, %d times the mount or a file did not open\n", argv[1], n, ok, unsaved, held);
    std::fflush(stdout);
    return ok ? 0 : 1;
}

namespace {

// `locked` false: the two processes cannot use the lock that they share (one of them runs as administrator).
void two_games(bool locked) {
    TempDir t(locked ? "r4c_two" : "r4c_two_free");
    const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "0");
    }
    wchar_t name[64];
    std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(std::hash<std::string>{}(root.string())));
    // What a process without administrator rights may do with the mutex of one that has them: wait for it, no more.
    SECURITY_DESCRIPTOR sd;
    BYTE everyone[SECURITY_MAX_SID_SIZE], acl[256];
    DWORD size = sizeof everyone;
    REQUIRE(CreateWellKnownSid(WinWorldSid, nullptr, everyone, &size) != FALSE);
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    InitializeAcl(reinterpret_cast<ACL*>(acl), sizeof acl, ACL_REVISION);
    REQUIRE(AddAccessAllowedAce(reinterpret_cast<ACL*>(acl), ACL_REVISION, SYNCHRONIZE | READ_CONTROL, everyone) != FALSE);
    SetSecurityDescriptorDacl(&sd, TRUE, reinterpret_cast<ACL*>(acl), FALSE);
    SECURITY_ATTRIBUTES sa{sizeof sa, &sd, FALSE};
    HANDLE shut = locked ? nullptr : CreateMutexW(&sa, FALSE, name);
    const int ms = stress() ? 45000 : 6000;
    HANDLE games[2];
    for (int i = 0; i < 2; ++i) {
        games[i] = start_child("save4_second_game \"" + root.string() + "\" " + (i ? "B" : "A") + " " + std::to_string(ms));
        REQUIRE(games[i] != nullptr);
    }
    std::atomic<bool> stop{false};
    std::atomic<int> acts{0};
    std::vector<std::thread> rude;
    for (unsigned k = 0; k < 2; ++k)
        rude.emplace_back([&, k] {
            std::mt19937 rng(177u + fuzz_seed() + k);
            static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE};
            while (!stop) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (all.empty()) continue;
                const stdfs::path& p = all[rng() % all.size()];
                const int wait = rng() % 40 ? static_cast<int>(rng() % 30) : 1100;
                const unsigned what = rng() % 40;
                if (what == 0 && p.string().find(".journal.") == std::string::npos) {
                    const DWORD a = GetFileAttributesW(p.c_str());
                    if (a != INVALID_FILE_ATTRIBUTES && SetFileAttributesW(p.c_str(), a | FILE_ATTRIBUTE_READONLY)) acts++;
                } else if (what < 12) {
                    ByteLock b(p);
                    if (b.locked) { acts++; Sleep(wait); }
                } else {
                    OtherProgram o(p, share[rng() % 4]);
                    if (o.ok()) { acts++; Sleep(wait); }
                }
                Sleep(rng() % 10);
            }
        });
    // While no decided commit waits, the two files belong together. What is seen twice in a row is not a moment inside of a commit.
    int looks = 0, mixed = 0;
    while (WaitForMultipleObjects(2, games, TRUE, 1) == WAIT_TIMEOUT) {
        std::string a[2], b[2];
        bool quiet = true;
        for (int i = 0; i < 2; ++i) {
            quiet = quiet && GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES;
            pair_in(root, &a[i], &b[i]);
        }
        if (!quiet || a[0] != a[1] || b[0] != b[1] || a[0] == "<missing>" || b[0] == "<missing>" || a[0].empty() || b[0].empty()) continue;
        ++looks;
        if (a[0] != b[0] && ++mixed < 6) std::printf("    Auto '%s', Global '%s'\n", a[0].c_str(), b[0].c_str());
    }
    stop = true;
    for (auto& r : rude) r.join();
    DWORD code[2] = {99, 99};
    for (int i = 0; i < 2; ++i) { GetExitCodeProcess(games[i], &code[i]); CloseHandle(games[i]); }
    if (shut) CloseHandle(shut);
    Volume v(root.string(), true, false, 0);
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    %d looks, %d mixed; %d acts; exit codes %lu %lu; at the end '%s' and '%s', mounted %s\n", looks, mixed, acts.load(), code[0], code[1], a.c_str(), b.c_str(), yes(v.ok()));
    CHECK_EQ(mixed, 0);
    CHECK(v.ok());
    CHECK_EQ(a, b);
    CHECK_EQ(code[0] + code[1], 0u);
    CHECK_EQ(write_file(v, "/000/Auto", "end"), 0u);
    CHECK_EQ(v.commit(), 0u);
}

}  // namespace

NXTEST(save4_two_games_and_a_rude_program) { two_games(true); }
NXTEST(save4_two_games_that_cannot_share_the_lock) { two_games(false); }

// The save is deleted while a mount has staged changes, and made again by the next mount. The old mount is late with everything.
NXTEST(save4_deleted_while_mounted_and_made_again) {
    Impatient quick;
    TempDir t("r4c_deleted");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    first_pair(*late, "1");
    REQUIRE(put(*late, "/000/Auto", "2", false));
    std::shared_ptr<VFile> open;
    REQUIRE(late->open_file("/000/Global", kModeWrite | kModeAppend, &open) == 0);
    REQUIRE(Volume::destroy(root.string()) == 0);
    CHECK(late->commit() != 0);
    CHECK_EQ(host_text(root / "000" / "Auto"), std::string("<missing>"));
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK(names_are(v, "/", {}));
    first_pair(v, "new");
    REQUIRE(put(v, "/000/Auto", "newer", false));
    open->write(0, "x", 1);
    CHECK(late->commit() != 0);
    open.reset();
    late.reset();
    REQUIRE(put(v, "/000/Global", "newer", false));
    CHECK_EQ(v.commit(), 0u);
    std::string a, b;
    pair_in(root, &a, &b);
    CHECK_EQ(a, std::string("newer"));
    CHECK_EQ(b, std::string("newer"));
}

// An old marker was refused some time ago, and that file has the read-only attribute now. The next marker that has to be refused must not close the save.
NXTEST(save4_refused_marker_beside_a_read_only_one) {
    Impatient quick;
    TempDir t("r4c_invalid");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "1");
    }
    const stdfs::path old(root.string() + ".commit.invalid");
    std::ofstream(old) << "x";
    SetFileAttributesW(old.c_str(), FILE_ATTRIBUTE_READONLY);
    std::ofstream(root.string() + ".commit") << "garbage";
    for (int i = 0; i < 3; ++i) {
        Volume v(root.string(), true, false, 0);
        std::printf("    mount %d: %s\n", i + 1, yes(v.ok()));
        if (i == 2) CHECK(v.ok());
    }
    SetFileAttributesW(old.c_str(), FILE_ATTRIBUTE_NORMAL);
}

// A virus scanner looks at the staged file for a moment while the game writes it: it has mapped the file, or it has locked the bytes. The game reads or
// writes at that moment. It is waited for, like everywhere else.
NXTEST(save4_brief_hold_on_the_bytes_of_an_open_file) {
    int wrong = 0;
    for (const char* how : {"mapped, the game makes the file shorter", "locked, the game writes", "locked, the game reads"}) {
        TempDir t("r4c_bytes");
        const auto root = t.p / "save";
        Volume v(root.string(), true, false, 0);
        first_pair(v, "a longer old save");
        const std::string w = how;
        const bool reads = w.find("reads") != std::string::npos;
        std::shared_ptr<VFile> f;
        REQUIRE(v.open_file("/000/Auto", reads ? kModeRead : kModeWrite | kModeAppend, &f) == 0);
        const stdfs::path file = (reads ? root : own_work(root)) / "000" / "Auto";
        std::atomic<bool> held{false};
        std::thread scanner([&] {
            if (w[0] == 'm') {
                HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
                HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
                void* view = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : nullptr;
                held = true;
                Sleep(250);
                if (view) UnmapViewOfFile(view);
                if (m) CloseHandle(m);
                CloseHandle(h);
            } else {
                ByteLock b(file);
                held = true;
                Sleep(250);
            }
        });
        while (!held) Sleep(1);
        const ULONGLONG t0 = GetTickCount64();
        char buf[32];
        uint64_t got = 0;
        const uint32_t r = reads ? f->read(0, buf, sizeof buf, &got) : w[0] == 'm' ? f->set_size(3) : f->write(0, "new", 3);
        const ULONGLONG ms = GetTickCount64() - t0;
        scanner.join();
        f.reset();
        uint32_t c = 0;
        std::string a, b;
        if (!reads) {
            REQUIRE(put(v, "/000/Global", "new", false));
            c = v.commit();
        }
        pair_in(root, &a, &b);
        std::printf("    %s: 0x%x after %llu ms; commit 0x%x, Auto '%s', Global '%s'\n", how, r, ms, c, a.c_str(), b.c_str());
        if (r) ++wrong;
    }
    CHECK_EQ(wrong, 0);
}

// A commit waits, a cleaning tool deletes its marker, and the game unmounts, as it does after every save. The mount still knows what it had decided.
NXTEST(save4_marker_deleted_before_the_unmount) {
    Impatient quick;
    TempDir t("r4c_unmount");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "old");
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "new", false));
        {
            OtherProgram backup(root / "000" / "Global", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v.commit() != 0);
        }
        REQUIRE(stdfs::remove(t.p / "save.commit"));
    }
    Volume next(root.string(), true, false, 0);
    REQUIRE(next.ok());
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    Auto '%s', Global '%s'\n", a.c_str(), b.c_str());
    CHECK_EQ(a, b);
}

// A marker of 0.4.0 whose work folder is gone (a cleaner or the player removed "save.work.1234"; the versions before it did that themselves). Nothing of
// the commit can be done any more: the save has to stay as it is. 0.4.0 and the commit before HEAD keep the chapter.
NXTEST(save4_older_marker_without_its_work_folder_deletes_nothing) {
    int n = 0;
    for (const char* text : {"V 2\nP 4000000000\nD 000/Chapter_1\nM 000\nF 000/Auto\nF 000/Global\n",
                             "V 2\nP 4000000000\nD 000/Chapter_1\nM 000\nF 000/Auto\nF 000/Global\nF 000/Route_9\n"}) {
        TempDir t(("r4a_v2" + std::to_string(n++)).c_str());
        const auto root = t.p / "save";
        stdfs::create_directories(root / "000");
        for (const char* f : {"Auto", "Global", "Chapter_1"}) std::ofstream(root / "000" / f) << "old";
        std::ofstream(t.p / "save.commit", std::ios::binary) << text;
        Volume v(root.string(), true, false, 0);
        std::printf("    opens %s; Auto '%s', Global '%s', Chapter_1 '%s'\n", v.ok() ? "yes" : "no", host_text(root / "000" / "Auto").c_str(),
                    host_text(root / "000" / "Global").c_str(), host_text(root / "000" / "Chapter_1").c_str());
        CHECK(v.ok());
        CHECK_EQ(host_text(root / "000" / "Chapter_1"), std::string("old"));
    }
}

// The same for a marker of this version: Global was written with the contents it had before, and the work folder is gone before anything was applied.
NXTEST(save4_unchanged_file_is_no_proof_that_a_part_was_applied) {
    TempDir t("r4a_same");
    const auto root = t.p / "save";
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        for (const char* p : {"/Auto", "/Chapter_1", "/Global"}) REQUIRE(put(*v, p, "old"));
        REQUIRE(v->commit() == 0);
        REQUIRE(put(*v, "/Auto", "new", false));
        REQUIRE(put(*v, "/Global", "old", false));
        REQUIRE(v->delete_file("/Chapter_1") == 0);
        killed_while_saving(std::move(v), 1);
    }
    stdfs::remove_all(own_work(root));
    Volume v(root.string(), true, false, 0);
    std::printf("    opens %s; Auto '%s', Global '%s', Chapter_1 '%s'\n", v.ok() ? "yes" : "no", host_text(root / "Auto").c_str(),
                host_text(root / "Global").c_str(), host_text(root / "Chapter_1").c_str());
    CHECK(v.ok());
    CHECK_EQ(host_text(root / "Auto") + host_text(root / "Chapter_1"), std::string("oldold"));
}

// The save folder is a link and the drive behind it is not there at the start of the game: that is not an empty save.
NXTEST(save4_link_to_a_missing_drive_is_not_an_empty_save) {
    TempDir t("r4a_dangling");
    const auto root = t.p / "save", real = t.p / "drive", away = t.p / "drive_away";
    stdfs::create_directories(real / "000");
    std::ofstream(real / "000" / "Auto") << "progress";
    REQUIRE(make_junction(root, real));
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        REQUIRE(read_all(v, "/000/Auto") == "progress");
    }
    stdfs::rename(real, away);
    std::string seen;
    uint32_t type = 9, r = 9, c = 9;
    {
        Volume v(root.string(), true, false, 0);
        r = v.entry_type("/000/Auto", &type);
        std::printf("    without the drive: opens %s, entry type 0x%x\n", v.ok() ? "yes" : "no", r);
        CHECK(!v.ok() || r != rc::kPathNotFound);
        if (v.ok()) {
            const uint32_t d = v.create_dir("/000");
            const bool w = put(v, "/000/Auto", "a new game");
            c = v.commit();
            std::printf("    a new game: mkdir 0x%x, written %s, commit 0x%x, marker %s\n", d, yes(w), c, yes(stdfs::exists(t.p / "save.commit")));
        }
    }
    stdfs::rename(away, real);
    Volume v(root.string(), true, false, 0);
    std::printf("    the drive is back: opens %s, Auto '%s'\n", v.ok() ? "yes" : "no", read_all(v, "/000/Auto").c_str());
    CHECK_EQ(read_all(v, "/000/Auto"), std::string("progress"));
}

// A program that lists or watches the work folder without sharing it holds it for a fifth of a second. A held file is waited for; a held folder is not.
NXTEST(save4_brief_lock_on_a_staged_folder) {
    TempDir t("r4a_dirlock");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.create_dir("/000") == 0);
    REQUIRE(put(v, "/000/Auto", "1"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/000/Auto", "2", false));
    auto h = std::make_unique<OtherProgram>(own_work(root) / "000", 0);
    REQUIRE(h->ok());
    std::thread release([&] { Sleep(200); h->close(); });
    const ULONGLONG t0 = GetTickCount64();
    const uint32_t r = v.commit();
    const ULONGLONG ms = GetTickCount64() - t0;
    release.join();
    std::printf("    commit 0x%x after %llu ms, on disk '%s'\n", r, ms, host_text(root / "000" / "Auto").c_str());
    CHECK_EQ(r, 0u);
}

// The same for the marker that is refused: the save does not open at the start.
NXTEST(save4_brief_lock_on_a_refused_marker) {
    TempDir t("r4a_quarantine");
    const auto root = t.p / "save", marker = t.p / "save.commit";
    stdfs::create_directories(root);
    std::ofstream(root / "Auto") << "progress";
    std::ofstream(marker) << "damaged";
    auto h = std::make_unique<OtherProgram>(marker, FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(h->ok());
    std::thread release([&] { Sleep(200); h->close(); });
    Volume v(root.string(), true, false, 0);
    release.join();
    std::printf("    the save opens: %s\n", yes(v.ok()));
    CHECK(v.ok());
}

// The marker is deleted by another program while the commit waits half applied, and the game is closed in the ordinary way.
NXTEST(save4_marker_gone_and_the_game_closes) {
    Impatient quick;
    for (const bool damaged : {false, true}) {
        TempDir t(damaged ? "r4a_close1" : "r4a_close0");
        const auto root = t.p / "save";
        {
            Volume v(root.string(), true, false, 0);
            for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "old"));
            REQUIRE(v.commit() == 0);
            for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "new", false));
            OtherProgram backup(root / "Global", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v.commit() != 0);
            if (damaged) std::ofstream(t.p / "save.commit", std::ios::trunc) << "x";
            else stdfs::remove(t.p / "save.commit");
            backup.close();
        }
        Volume v(root.string(), true, false, 0);
        const std::string both = host_text(root / "Auto") + " " + host_text(root / "Global");
        std::printf("    marker %s: the next start shows '%s'\n", damaged ? "damaged" : "deleted", both.c_str());
        CHECK(both == "old old" || both == "new new");
    }
}

// Reserved names in a hostile marker.
NXTEST(save4_marker_with_device_names) {
    Impatient quick;
    int n = 0;
    for (const char* text : {"V 2\nP 4000000000\nF NUL\n", "V 2\nP 4000000000\nD NUL\n", "V 2\nP 4000000000\nD CON\nF Auto\n", "V 2\nP 4000000000\nM NUL\n",
                             "V 2\nP 4000000000\nM AUX/x\nF Auto\n", "V 2\nP 4000000000\nD COM1\n"}) {
        TempDir t(("r4a_device" + std::to_string(n++)).c_str());
        const auto root = t.p / "save";
        stdfs::create_directories(root);
        std::ofstream(root / "Auto") << "progress";
        std::ofstream(t.p / "save.commit", std::ios::binary) << text;
        Volume v(root.string(), true, false, 0);
        std::printf("    marker %d: opens %s, Auto '%s'\n", n, yes(v.ok()), host_text(root / "Auto").c_str());
        CHECK(v.ok());
        CHECK_EQ(host_text(root / "Auto"), std::string("progress"));
    }
}

// Staged files disappear at any time between the changes of the game (an antivirus program), and files are held for some calls. The model is what the
// game was told. A commit that reports success has all of it on disk; after one that fails, and once nothing is held, the save is the one before or
// all of the new one; the game sees what is on disk.
NXTEST(save4_random_takes_between_the_changes) {
    Impatient quick;
    const ULONGLONG until = GetTickCount64() + (stress() ? 80000 : 6000);
    int histories = 0, commits = 0, good = 0, failed_first = 0, losses = 0, takes = 0, holds = 0, restarts = 0, bad = 0;
    const std::string dir = "<dir>";
    while (GetTickCount64() < until && bad < 6) {
        const unsigned seed = 50000u + fuzz_seed() + static_cast<unsigned>(++histories);
        std::mt19937 rng(seed);
        TempDir t("r4a_takes");
        const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        change_at_random(*v, rng, 10);
        REQUIRE(v->commit() == 0);
        HostTree before = host_tree(root), belief = before;
        std::string trace, problem;
        std::vector<std::pair<std::unique_ptr<OtherProgram>, int>> held;
        const auto pick = [&] {
            static const char* names[] = {"a", "b", "c"};
            std::string p;
            for (int d = rng() % 3 ? 1 : 2; d; --d) p += std::string("/") + names[rng() % 3];
            return p;
        };
        const auto below = [](const std::string& p, const std::string& q) { return q.size() > p.size() && q.compare(0, p.size(), p) == 0 && q[p.size()] == '/'; };
        const auto drop = [&](const std::string& p) { std::erase_if(belief, [&](const auto& kv) { return kv.first == p || below(p, kv.first); }); };
        bool lost_before = false;            // a commit without a new change says it again
        for (int round = 0; round < 8 && problem.empty(); ++round) {
            bool taken = false, not_opened = false;       // a file that did not open for writing: what the game wanted to save is not complete
            const auto opened = [&](uint32_t r) { not_opened = not_opened || r == rc::kGenericFailure || r == rc::kTargetLocked; return r == 0; };
            for (int n = 1 + static_cast<int>(rng() % 8); n > 0; --n) {
                for (auto it = held.begin(); it != held.end();) it = --it->second < 0 ? held.erase(it) : std::next(it);
                const stdfs::path work = own_work(root);
                if (rng() % 6 == 0 && stdfs::exists(work)) {
                    std::vector<std::string> files;
                    std::error_code se;
                    for (stdfs::recursive_directory_iterator it(work, se), end; !se && it != end; it.increment(se))
                        if (it->is_regular_file()) files.push_back("/" + stdfs::relative(it->path(), work).generic_string());
                    if (!files.empty()) {
                        const std::string f = files[rng() % files.size()];
                        std::error_code ec;
                        if (stdfs::remove(work / f.substr(1), ec)) { taken = true; ++takes; trace += " TAKE" + f; }
                    }
                }
                if (rng() % 5 == 0) {
                    std::vector<stdfs::path> all;
                    std::error_code ec;
                    for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                    static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE};
                    const stdfs::path& path = all[rng() % all.size()];
                    auto o = std::make_unique<OtherProgram>(path, share[rng() % 3]);
                    if (o->ok()) { ++holds; trace += " [hold " + stdfs::relative(path, t.p).generic_string() + "]"; held.emplace_back(std::move(o), static_cast<int>(rng() % 4)); }
                }
                const std::string p = pick(), q = pick(), data = std::to_string(rng() % 100000);
                switch (rng() % 9) {
                case 0:
                    if (opened(v->create_file(p, 0))) { drop(p); belief[p] = ""; trace += " create" + p; }
                    break;
                case 1: case 2: case 3: {
                    std::shared_ptr<VFile> f;
                    if (!opened(v->open_file(p, kModeWrite | kModeAppend, &f))) break;
                    if (f->set_size(static_cast<int64_t>(data.size())) == 0 && f->write(0, data.data(), data.size()) == 0) { belief[p] = data; trace += " write" + p + "=" + data; }
                    else problem = "write fails";
                    break;
                }
                case 4: if (v->create_dir(p) == 0) { drop(p); belief[p] = dir; trace += " mkdir" + p; } break;
                case 5: if (v->delete_file(p) == 0) { drop(p); trace += " rm" + p; } break;
                case 6:
                    if (rng() % 2) { if (v->delete_dir_recursive(p) == 0) { drop(p); trace += " rmtree" + p; } }
                    else if (v->delete_dir(p) == 0) { drop(p); trace += " rmdir" + p; }
                    break;
                case 7:
                    if (p != q && v->rename_file(p, q) == 0) { const std::string c = belief.count(p) ? belief[p] : "?"; drop(q); drop(p); belief[q] = c; trace += " mv" + p + q; }
                    break;
                default:
                    if (p != q && v->rename_dir(p, q) == 0) {
                        HostTree moved;
                        for (const auto& kv : belief) if (kv.first == p || below(p, kv.first)) moved[q + kv.first.substr(p.size())] = kv.second;
                        drop(q); drop(p);
                        belief.insert(moved.begin(), moved.end());
                        trace += " mvdir" + p + q;
                    }
                }
            }
            if (!problem.empty()) break;
            ++commits;
            uint32_t r = v->commit();
            trace += r ? " commit(!)" : " commit";
            if (rng() % 8 == 0) {
                ++restarts;
                trace += " kill";
                held.clear();
                if (rng() % 2) v.reset(); else v.release();
                v = std::make_unique<Volume>(root.string(), true, false, 0);
                const HostTree disk = host_tree(root);
                if (!v->ok()) problem = "does not open";
                else if (r == 0 ? disk != belief : disk != belief && disk != before) problem = "after a restart: on disk" + text_of(disk) + " | before" + text_of(before) + " | told" + text_of(belief);
                before = belief = disk;
                lost_before = false;
                continue;
            }
            if (r) {
                ++failed_first;
                held.clear();
                r = v->commit();
                trace += r ? " again(!)" : " again";
            }
            held.clear();
            const HostTree disk = host_tree(root);
            if (!r) {
                ++good;
                if (disk != belief) problem = "success, on disk" + text_of(disk) + " | told" + text_of(belief);
            } else {
                ++losses;
                if (!taken && !lost_before && !not_opened) problem = "fails without a reason";
                else if (disk != before && disk != belief) problem = "a mixture: on disk" + text_of(disk) + " | before" + text_of(before) + " | told" + text_of(belief);
            }
            held.clear();
            if (problem.empty() && game_tree(*v) != disk) problem = "the game sees" + text_of(game_tree(*v)) + " | on disk" + text_of(disk);
            lost_before = r != 0;
            before = belief = disk;
            trace += " |";
        }
        if (!problem.empty()) {
            ++bad;
            std::printf("    seed %u: %s\n      after%s\n", seed, problem.c_str(), trace.size() > 900 ? trace.substr(trace.size() - 900).c_str() : trace.c_str());
        }
        held.clear();
    }
    std::printf("    %d histories, %d commits, %d good, %d failed at first, %d losses, %d takes, %d holds, %d restarts; %d wrong\n", histories, commits, good, failed_first, losses,
                takes, holds, restarts, bad);
    CHECK_EQ(bad, 0);
}

// The way this game uses its save: it mounts the save for every operation, writes Auto and Global, commits and unmounts; the next mount is made the moment
// the old one is closed, which may still run on another thread. Another program holds files and folders, each for less than a fifth of a second.
NXTEST(save4_mount_for_every_save_beside_a_scanner) {
    TempDir t("r4a_mounts");
    const auto root = t.p / "save";
    const auto both = [](Volume& v) { const std::string a = read_all(v, "/000/Auto"), g = read_all(v, "/000/Global"); return a == g ? a : "MIXED " + a + " " + g; };
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/000") == 0);
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "0"));
        REQUIRE(v.commit() == 0);
    }
    std::atomic<bool> stop{false}, folders{false};
    std::atomic<int> scans{0};
    std::vector<std::thread> scanners;
    for (int k = 0; k < 2; ++k)
        scanners.emplace_back([&, k] {
            std::mt19937 rng(77 + k + fuzz_seed());
            static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 7};
            while (!stop) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (all.empty()) continue;
                const stdfs::path p = all[rng() % all.size()];
                if (!folders && stdfs::is_directory(p, ec)) continue;
                OtherProgram o(p, share[rng() % 4]);
                if (!o.ok()) continue;
                scans++;
                Sleep(rng() % 200);
            }
        });
    for (const bool with_folders : {false, true}) {
        folders = with_folders;
        int saves = 0, failed = 0, dropped = 0, no_mount = 0, wrong = 0, last = 0;
        std::map<std::string, int> seen;
        std::string known = "";
        const ULONGLONG until = GetTickCount64() + (stress() ? 35000 : 4000);
        std::thread closer;
        std::set<std::string> allowed;
        while (GetTickCount64() < until) {
            auto v = std::make_shared<Volume>(root.string(), true, false, 0);
            if (closer.joinable()) closer.join();
            if (!v->ok()) { ++no_mount; continue; }
            std::string now;
            for (int tries = 0; tries < 40; ++tries) {           // a reader waits as well
                now = both(*v);
                if (now.find("<open failed>") == std::string::npos) break;
                Sleep(25);
            }
            if (!allowed.empty() && !allowed.count(now) && now.find("<open failed>") == std::string::npos) {
                if (++wrong <= 3) std::printf("    shows %s, allowed:", now.c_str());
                if (wrong <= 3) { for (const auto& a : allowed) std::printf(" %s", a.c_str()); std::printf("\n"); }
            }
            if (last && now != std::to_string(last)) ++dropped;       // asked for, and gone after the next mount
            const std::string data = std::to_string(++saves);
            bool ok = true;
            for (const char* p : {"/000/Auto", "/000/Global"}) ok = ok && put(*v, p, data, false);
            const uint32_t r = v->commit();
            last = ok ? saves : 0;
            if (r) ++failed;
            allowed = {data};
            if (r || !ok) allowed.insert(now);
            std::weak_ptr<Volume> weak = v;
            closer = std::thread([m = std::move(v)]() mutable { m.reset(); });
            while (!weak.expired()) YieldProcessor();
        }
        if (closer.joinable()) closer.join();
        std::printf("    %s: %d saves, %d commits failed, %d saves gone at the next mount, %d mounts refused, %d wrong; %d scans\n", with_folders ? "files and folders" : "files only", saves,
                    failed, dropped, no_mount, wrong, scans.load());
        CHECK_EQ(wrong, 0);
        CHECK_EQ(dropped, 0);
        CHECK_EQ(no_mount, 0);
    }
    stop = true;
    for (auto& s : scanners) s.join();
}

// Another program keeps the work folder of the last mount open (its current folder, a watcher). Nothing waits: the game must be able to read its save, and to
// write the next one.
NXTEST(save4_held_empty_work_folder_and_the_next_mount) {
    TempDir t("r4a_workdir");
    const auto root = t.p / "save";
    std::unique_ptr<OtherProgram> watcher;
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(game_save(v, "/Auto", "progress") == 0);
        REQUIRE(put(v, "/Auto", "given up", false));
        watcher = std::make_unique<OtherProgram>(own_work(root), FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(watcher->ok());
    }
    const ULONGLONG t0 = GetTickCount64();
    Volume v(root.string(), true, false, 0);
    std::printf("    the next mount opens: %s after %llu ms, Auto '%s' on disk\n", yes(v.ok()), GetTickCount64() - t0, host_text(root / "Auto").c_str());
    REQUIRE(v.ok());
    CHECK_EQ(read_all(v, "/Auto"), std::string("progress"));
    CHECK_EQ(game_save(v, "/Auto", "more progress"), 0u);
    CHECK_EQ(host_text(root / "Auto"), std::string("more progress"));
}

// A staged file is held for longer than the commit waits (three times as long as for other things): it gives up before the decision, and the unmount drops
// the changes, as on the console. The save stays complete, and the next one works.
NXTEST(save4_failed_commit_and_unmount_drop_the_save) {
    TempDir t("r4a_drop");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(game_save(v, "/Auto", "old") == 0);
    }
    uint32_t r = 0;
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(put(v, "/Auto", "new", false));
        OtherProgram h(own_work(root) / "Auto", FILE_SHARE_READ);
        REQUIRE(h.ok());
        r = v.commit();
        h.close();
    }
    Volume v(root.string(), true, false, 0);
    std::printf("    commit 0x%x, the next mount shows '%s'\n", r, read_all(v, "/Auto").c_str());
    CHECK(r != 0);
    CHECK_EQ(read_all(v, "/Auto"), std::string("old"));
    CHECK_EQ(game_save(v, "/Auto", "newer"), 0u);
    CHECK_EQ(host_text(root / "Auto"), std::string("newer"));
}

// A committed file is held for longer than a commit waits, and the game goes on: it mounts the save to read it, and to save again. The commit is decided, so
// its result can be shown; only writing has to wait.
NXTEST(save4_next_mount_while_a_commit_waits) {
    TempDir t("r4a_waits");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "old"));
        REQUIRE(v.commit() == 0);
    }
    OtherProgram backup(root / "Global", FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(backup.ok());
    uint32_t r;
    {
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "new", false));
        r = v.commit();
    }
    {
        Volume v(root.string(), true, false, 0);
        const std::string seen = v.ok() ? read_all(v, "/Auto") + " " + read_all(v, "/Global") : "nothing";
        std::printf("    commit 0x%x; the next mount opens: %s and shows %s\n", r, yes(v.ok()), seen.c_str());
        CHECK(v.ok());
        if (v.ok()) {
            CHECK_EQ(seen, std::string("new new"));
            CHECK(!put(v, "/Auto", "newer", false));           // the game gives this save up
        }
    }
    backup.close();
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(host_text(root / "Auto") + " " + host_text(root / "Global"), std::string("new new"));
    CHECK_EQ(game_save(v, "/Auto", "newest"), 0u);
    CHECK_EQ(host_text(root / "Auto"), std::string("newest"));
}

// The same pattern in a process that is killed at any moment, while a scanner holds files: no mixture, and nothing older than what the game was told.
NXTEST_CHILD(save4_mount_writer) {
    if (argc < 3) return 90;
    int g = std::atoi(argv[2]);
    HANDLE ack = CreateFileA(argv[1], GENERIC_WRITE, 7, nullptr, OPEN_ALWAYS, 0, nullptr);
    std::thread closer;
    for (;;) {
        auto v = std::make_shared<Volume>(argv[0], true, false, 0);
        if (closer.joinable()) closer.join();
        if (!v->ok()) continue;
        uint32_t type = 9;
        if (v->entry_type("/000", &type)) v->create_dir("/000");
        ++g;
        const std::string data = std::to_string(g) + ":" + std::string(1 + (g * 7919) % 90000, 'x');
        bool ok = true;
        for (const char* p : {"/000/Auto", "/000/Global"}) ok = ok && put(*v, p, data, v->entry_type(p, &type) != 0);
        const uint32_t r = ok ? v->commit() : 1;
        if (!r) {
            DWORD n = 0;
            OVERLAPPED at{};
            WriteFile(ack, &g, sizeof g, &n, &at);
        }
        closer = std::thread([m = std::move(v)]() mutable { m.reset(); });
    }
}

NXTEST(save4_kill_while_mounting_for_every_save) {
    TempDir t("r4a_kill");
    const auto root = t.p / "save", ack = t.p / "ack";
    std::atomic<bool> stop{false};
    std::thread scanner([&] {
        std::mt19937 rng(3 + fuzz_seed());
        static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 7};
        while (!stop) {
            std::vector<stdfs::path> all;
            std::error_code ec;
            for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) if (it->path() != ack) all.push_back(it->path());
            if (all.empty()) continue;
            OtherProgram o(all[rng() % all.size()], share[rng() % 4]);
            if (o.ok()) Sleep(rng() % 60);
        }
    });
    std::mt19937 rng(11 + fuzz_seed());
    int kills = 0, mixed = 0, older = 0, closed = 0, forward = 0, last = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 70000 : 6000);
    while (GetTickCount64() < until && mixed + older < 5) {
        HANDLE child = start_child("save4_mount_writer \"" + root.string() + "\" \"" + ack.string() + "\" " + std::to_string(last));
        REQUIRE(child != nullptr);
        Sleep(30 + rng() % 900);
        TerminateProcess(child, 1);
        WaitForSingleObject(child, INFINITE);
        CloseHandle(child);
        ++kills;
        int told = 0;
        { std::ifstream in(ack, std::ios::binary); in.read(reinterpret_cast<char*>(&told), sizeof told); }
        std::unique_ptr<Volume> v;
        for (int i = 0; i < 20; ++i) {
            v = std::make_unique<Volume>(root.string(), true, false, 0);
            if (v->ok()) break;
            ++closed;
        }
        REQUIRE(v->ok());
        std::string a, b;
        for (int i = 0; i < 80; ++i) {
            a = read_all(*v, "/000/Auto");
            b = read_all(*v, "/000/Global");
            if (a != "<open failed>" && b != "<open failed>") break;
            if (!told) break;
            Sleep(25);
        }
        if (a != b) { ++mixed; std::printf("    mixed: Auto %.12s (%zu), Global %.12s (%zu), told %d\n", a.c_str(), a.size(), b.c_str(), b.size(), told); continue; }
        const int g = std::atoi(a.c_str());
        if (g < told) { ++older; std::printf("    older: shows %d, told %d\n", g, told); }
        if (g > told) ++forward;
        last = std::max(last, std::max(g, told));
    }
    stop = true;
    scanner.join();
    std::printf("    %d kills, %d mixed, %d older than told, %d newer than told, %d mounts refused; the last save is %d\n", kills, mixed, older, forward, closed, last);
    CHECK_EQ(mixed + older, 0);
}

// Only the test hook: a simulated kill inside a repeated commit. apply_marker() returns the number of steps there, finish_decided() takes that for a finished
// commit and clears the work folder. save2_random_operations_with_busy_files_match_a_model fails for this reason now and then. No player can meet it.
NXTEST(save4_simulated_kill_in_a_repeated_commit) {
    Impatient quick;
    TempDir t("r4a_hook");
    const auto root = t.p / "save";
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        for (const char* p : {"/a", "/b"}) REQUIRE(put(*v, p, "old"));
        REQUIRE(v->commit() == 0);
        for (const char* p : {"/a", "/b"}) REQUIRE(put(*v, p, "new", false));
        REQUIRE(v->create_dir("/d") == 0);
        {
            OtherProgram backup(root / "b", FILE_SHARE_READ | FILE_SHARE_WRITE);
            REQUIRE(backup.ok());
            CHECK(v->commit() != 0);
        }
        killed_while_saving(std::move(v), 2);
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    std::printf("    a '%s', b '%s'\n", read_all(v, "/a").c_str(), read_all(v, "/b").c_str());
    CHECK_EQ(read_all(v, "/a"), read_all(v, "/b"));
}

// Another program takes a file of the save for itself after the game has written the new version, and before the commit: nobody can read what the commit
// replaces. It is decided all the same, and waits.
NXTEST(save5_committed_file_locked_before_the_commit) {
    Impatient quick;
    TempDir t("r5_locked");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "old");
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "new", false));
        OtherProgram other(root / "000" / "Global", 0);
        REQUIRE(other.ok());
        CHECK(v.commit() != 0);
        CHECK(stdfs::exists(t.p / "save.commit"));
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(host_text(root / "000" / "Auto") + host_text(root / "000" / "Global"), std::string("newnew"));
}

// ---- from the fourth review (2026-12-24) ---------------------------------------------------------------------------------------------------

// ---- second look at everything around the game: every mount has a work folder of its own (2026-12-24) --------------------------------------
// Each case states what must hold; one that fails shows a fault.

namespace {

// The newest file or folder beside the save whose name starts so (a work folder, a journal).
stdfs::path newest_beside(const stdfs::path& root, const std::string& stem) {
    stdfs::path best;
    int number = -1;
    for (const auto& e : stdfs::directory_iterator(root.parent_path())) {
        const std::string name = e.path().filename().string();
        if (name.rfind(root.filename().string() + stem, 0) != 0) continue;
        const int n = std::atoi(name.substr(name.rfind('.') + 1).c_str());
        if (n > number) number = n, best = e.path();
    }
    return best;
}

// A commit of Auto and Global that is decided and waits: another program holds the staged Auto, so nothing is applied yet.
std::unique_ptr<OtherProgram> wait_before_the_first_file(Volume& v, const stdfs::path& root, const std::string& data) {
    for (const char* p : {"/000/Auto", "/000/Global"}) if (!put(v, p, data, false)) return nullptr;
    auto scanner = std::make_unique<OtherProgram>(newest_beside(root, ".work.") / "000" / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
    if (!scanner->ok() || v.commit() == 0 || !stdfs::exists(root.string() + ".commit")) return nullptr;
    return scanner;
}

}  // namespace

// A mount stays open with a decided commit that waits. The save cannot be deleted meanwhile. Somebody removes it by hand, a new one is made and saved. Then
// the old mount closes.
NXTEST(save5_old_commit_does_not_come_into_a_save_made_again) {
    Impatient quick;
    TempDir t("r5c_again");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    first_pair(*late, "old");
    auto scanner = wait_before_the_first_file(*late, root, "deleted");
    REQUIRE(scanner != nullptr);
    std::string a, b;
    CHECK_EQ(Volume::destroy(root.string()), rc::kTargetLocked);
    pair_in(root, &a, &b);
    CHECK_EQ(a + b, std::string("oldold"));
    stdfs::remove_all(root);
    REQUIRE(stdfs::remove(t.p / "save.commit"));
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        first_pair(v, "new");
    }
    scanner->close();
    late.reset();
    pair_in(root, &a, &b);
    std::printf("    the new save holds Auto '%s', Global '%s'\n", a.c_str(), b.c_str());
    CHECK_EQ(a, std::string("new"));
    CHECK_EQ(b, std::string("new"));
}

// The same when nobody deletes the save, but a cleaning tool deletes the marker: the game goes on from the state before, and saves. The old mount closes late.
NXTEST(save5_old_commit_does_not_replace_a_newer_one) {
    Impatient quick;
    TempDir t("r5c_newer");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    first_pair(*late, "1");
    auto scanner = wait_before_the_first_file(*late, root, "2");
    REQUIRE(scanner != nullptr);
    REQUIRE(stdfs::remove(root.string() + ".commit"));
    uint32_t r = 0;
    for (const char* data : {"3", "4", "5"}) {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, data, false));
        r |= v.commit();
    }
    CHECK_EQ(r, 0u);
    scanner->close();
    late.reset();
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    reported save 5, on disk Auto '%s', Global '%s'\n", a.c_str(), b.c_str());
    CHECK_EQ(a, std::string("5"));
    CHECK_EQ(b, std::string("5"));
}

// The mount that waits for its commit closes late on another thread, while the next mount has taken the commit over and reads. The file moves from the work
// folder to the save at the moment it is opened: it is never "not found".
NXTEST(save5_reading_while_a_late_unmount_finishes_the_commit) {
    TempDir t("r5c_moves");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "0");
    }
    int missing = 0, opened = 0, rounds = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 60000 : 12000);
    while (GetTickCount64() < until && !missing) {
        const std::string data = std::to_string(++rounds);
        auto late = std::make_unique<Volume>(root.string(), true, false, 0);
        std::unique_ptr<OtherProgram> scanner;
        {
            Impatient quick;
            scanner = wait_before_the_first_file(*late, root, data);
        }
        REQUIRE(scanner != nullptr);
        std::unique_ptr<Volume> next;
        {
            Impatient quick;
            next = std::make_unique<Volume>(root.string(), true, false, 0);
        }
        REQUIRE(next->ok());
        const stdfs::path file = newest_beside(root, ".work.") / "000" / "Auto";
        scanner->close();
        scanner = std::make_unique<OtherProgram>(file, 0);            // the next program that looks at it shuts everybody out
        REQUIRE(scanner->ok());
        std::thread closer([&] { late.reset(); });
        std::thread release([&] { Sleep(60 + rounds % 40); scanner->close(); });
        std::shared_ptr<VFile> f;
        const uint32_t r = next->open_file("/000/Auto", kModeRead, &f);
        closer.join();
        release.join();
        if (r == rc::kPathNotFound) ++missing;
        else if (!r) ++opened;
    }
    std::printf("    %d rounds, %d opened, %d times 'not found' for a file that is there\n", rounds, opened, missing);
    CHECK_EQ(missing, 0);
}

// The save can be read, but nothing can be made beside it (the path is too long for Windows there; a folder without the right to write is the same). The
// game does not look at what a save returns: a mount that can never save must not look like a good one.
NXTEST(save5_save_that_can_never_be_written) {
    Impatient quick;
    TempDir t("r5c_never");
    const size_t have = t.p.wstring().size() + 1;
    REQUIRE(have < 200);
    const auto root = t.p / std::string(240 - have, 's');           // the files below fit into 260 characters, a folder ".work.<pid>.<n>" beside it does not
    stdfs::create_directories(root / "000");
    for (const char* n : {"Auto", "Global"}) std::ofstream(root / "000" / n) << "old";
    REQUIRE(host_text(root / "000" / "Global") == "old");
    Volume v(root.string(), true, false, 0);
    const uint32_t w = v.ok() ? write_file(v, "/000/Auto", "new") : 0;
    std::printf("    mounted %s, reads '%s', writing 0x%x, commit 0x%x\n", yes(v.ok()), v.ok() ? read_all(v, "/000/Auto").c_str() : "", w, v.commit());
    CHECK(!v.ok() || w == 0);
}

// Another program holds one place of the save, with one share mode, from one moment of a save on, and does not let go for several operations. The game goes on
// in its way: a mount for each save and each look. What must hold:
//   * a look shows files that belong together, never an older save than a look before, and never one that is older than what was reported;
//   * once nothing is held the save opens, shows the same, and the next save works.
NXTEST(save5_long_holds_at_every_stage) {
    Impatient quick;
    static const DWORD shares[] = {0, FILE_SHARE_READ, FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE};
    int n = 0, held = 0, wrong = 0, unopened = 0, unread = 0, reported = 0, given_up = 0;
    struct Case { std::string place; DWORD share; int stage; bool locks; };
    std::vector<Case> cases;
    for (const std::string place : {"save/000/Auto", "save/000/Global", "save/000", "save", "", "work/000/Auto", "work/000/Global", "work/000", "work", "commit", "journal", "meta"})
        for (const DWORD share : shares)
            for (int stage = 0; stage < 5; ++stage)
                for (const bool locks : {false, true})
                    if (!locks || (share == 7 && (place.find('A') != std::string::npos || place.find('G') != std::string::npos || place == "commit"))) cases.push_back({place, share, stage, locks});
    std::mt19937 order(5u + fuzz_seed());
    std::shuffle(cases.begin(), cases.end(), order);
    const ULONGLONG until = GetTickCount64() + (stress() ? 85000 : 12000);
    for (const auto& [place, share, stage, locks] : cases) {
                    if (GetTickCount64() > until) break;
                    TempDir t(("r5c_long" + std::to_string(n++)).c_str());
                    const auto root = t.p / "save";
                    std::ofstream(root.string() + ".meta") << "x";
                    {
                        Volume v(root.string(), true, false, 0);
                        first_pair(v, "0");
                    }
                    std::unique_ptr<OtherProgram> other;
                    std::unique_ptr<ByteLock> lock;
                    int number = 0, told = 0, seen = 0;
                    std::string problem, trace;
                    const auto hold = [&] {
                        const stdfs::path work = newest_beside(root, ".work.");
                        stdfs::path p = place == "commit" || place == "journal" || place == "meta" ? stdfs::path(root.string() + "." + place) : t.p / place;
                        if (place == "journal") p = newest_beside(root, ".journal.");
                        if (place.rfind("work", 0) == 0) p = work.empty() ? work : stdfs::path(work.string() + place.substr(4));
                        if (p.empty()) return;
                        if (locks) {
                            lock = std::make_unique<ByteLock>(p);
                            if (lock->locked) ++held; else lock.reset();
                        } else {
                            other = std::make_unique<OtherProgram>(p, share);
                            if (other->ok()) ++held; else other.reset();
                        }
                    };
                    const auto look = [&] {
                        const bool free = !other && !lock;
                        Volume v(root.string(), true, false, 0);
                        if (!v.ok()) { ++unopened; trace += " unopened"; if (free) problem = "does not open"; return; }
                        const std::string a = read_all(v, "/000/Auto"), b = read_all(v, "/000/Global");
                        trace += " look:" + a + "," + b;
                        if (a[0] == '<' || b[0] == '<' || a.empty() || b.empty()) { ++unread; if (free) problem = "cannot be read"; return; }
                        if (a != b) problem = "mixed: " + a + " and " + b;
                        const int now = std::atoi(a.c_str());
                        if (now < seen || now < told) problem = "went back to " + a;
                        seen = std::max(seen, now);
                    };
                    const auto save = [&](int at) {
                        const std::string data = std::to_string(++number);
                        if (at == 0) hold();
                        {
                            Volume v(root.string(), true, false, 0);
                            if (!v.ok()) { ++unopened; trace += " save:unopened"; return; }
                            if (at == 1) hold();
                            const bool ok = !write_file(v, "/000/Auto", data) && !write_file(v, "/000/Global", data);
                            if (at == 2) hold();
                            const uint32_t r = ok ? v.commit() : 1;
                            if (!r) told = number, ++reported; else ++given_up;
                            trace += " save" + data + ":" + (r ? "no" : "yes");
                            if (at == 3) hold();
                        }
                        if (at == 4) hold();
                    };
                    save(stage);
                    look();
                    save(9);
                    look();
                    save(9);
                    look();
                    other.reset();
                    lock.reset();
                    look();
                    save(9);
                    if (told != number && problem.empty()) problem = "does not save after the hold";
                    look();
                    if (!problem.empty() && ++wrong <= 12)
                        std::printf("    %s share %lu%s from stage %d: %s |%s\n", place.c_str(), share, locks ? " bytes locked" : "", stage, problem.c_str(), trace.c_str()), std::fflush(stdout);
    }
    std::printf("    %d runs of %zu, %d with a hold; %d saves reported, %d given up, %d mounts did not open, %d looks could not read; %d wrong\n", n, cases.size(), held, reported, given_up, unopened, unread, wrong);
    CHECK_EQ(wrong, 0);
}

// How long the game stands still while a program holds one committed file and does not let go.
NXTEST(save5_time_of_the_game_while_a_file_is_held) {
    TempDir t("r5c_time");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "old");
        for (int i = 0; i < 5; ++i) REQUIRE(put(v, "/000/Chapter_" + std::to_string(i), "old"));
        REQUIRE(v.commit() == 0);
    }
    ULONGLONG longest = 0;
    std::string of;
    const auto timed = [&](const std::string& what, auto&& f) {
        const ULONGLONG t0 = GetTickCount64();
        f();
        const ULONGLONG ms = GetTickCount64() - t0;
        if (ms > longest) longest = ms, of = what;
        return ms;
    };
    const auto save = [&](const std::string& data) {
        std::unique_ptr<Volume> v;
        uint32_t w1 = 0, w2 = 0, r = 0;
        const ULONGLONG m = timed("mount", [&] { v = std::make_unique<Volume>(root.string(), true, false, 0); });
        const ULONGLONG a = timed("write Auto", [&] { w1 = write_file(*v, "/000/Auto", data); });
        const ULONGLONG b = w1 ? 0 : timed("write Global", [&] { w2 = write_file(*v, "/000/Global", data); });
        const ULONGLONG c = w1 || w2 ? 0 : timed("commit", [&] { r = v->commit(); });
        const ULONGLONG u = timed("unmount", [&] { v.reset(); });
        std::printf("    save %s: mount %llu, Auto %llu (0x%x), Global %llu (0x%x), commit %llu (0x%x), unmount %llu: %llu ms\n", data.c_str(), m, a, w1, b, w2, c, r, u, m + a + b + c + u);
        return m + a + b + c + u;
    };
    const auto load = [&](const std::string& name) {
        std::unique_ptr<Volume> v;
        std::string s;
        const ULONGLONG m = timed("mount", [&] { v = std::make_unique<Volume>(root.string(), true, false, 0); });
        const ULONGLONG a = timed("read", [&] { s = v->ok() ? read_all(*v, name) : "<no mount>"; });
        const ULONGLONG u = timed("unmount", [&] { v.reset(); });
        std::printf("    load %s '%s': mount %llu, read %llu, unmount %llu: %llu ms\n", name.c_str(), s.c_str(), m, a, u, m + a + u);
        return m + a + u;
    };
    ULONGLONG worst = 0, list = 0;
    {
        OtherProgram backup(root / "000" / "Global", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        worst = std::max(worst, save("1"));
        worst = std::max(worst, load("/000/Auto"));
        worst = std::max(worst, save("2"));
        for (int i = 0; i < 5; ++i) list += load("/000/Chapter_" + std::to_string(i));
    }
    save("3");
    {
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "4", false));
        OtherProgram scanner(newest_beside(root, ".work.") / "000" / "Auto", FILE_SHARE_READ);
        REQUIRE(scanner.ok());
        uint32_t r = 0;
        const ULONGLONG c = timed("commit with a held staged file", [&] { r = v.commit(); });
        std::printf("    commit while the staged Auto is held: %llu ms (0x%x)\n", c, r);
    }
    std::printf("    longest single call: %s, %llu ms; longest operation %llu ms; a list of five slots with a mount for each %llu ms\n", of.c_str(), longest, worst, list);
    CHECK(longest <= 4500);
    CHECK(worst <= 4500);
    CHECK(list <= 4500);
}

// The game could not write its file (nothing could be made for it), and asks for the commit. That is not a success.
NXTEST(save5_commit_after_a_refused_file_is_not_a_success) {
    Impatient quick;
    TempDir t("r5c_refused");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "old");
        auto scanner = wait_before_the_first_file(v, root, "new");
        REQUIRE(scanner != nullptr);
        Volume next(root.string(), true, false, 0);              // takes the commit over
        REQUIRE(next.ok());
        const uint32_t w = write_file(next, "/000/Auto", "newer");
        scanner->close();
        const uint32_t r = next.commit();
        std::printf("    writing Auto 0x%x, commit 0x%x, on disk '%s'\n", w, r, host_text(root / "000" / "Auto").c_str());
        CHECK(w != 0);
        CHECK(r != 0 || host_text(root / "000" / "Auto") == "newer");
    }
}

// A program that copies folders between two computers has taken the marker and the work folder of a commit while it waited. The game finishes it and saves
// again. Then that program puts back what it has.
NXTEST(save5_sync_client_brings_an_old_commit_back) {
    Impatient quick;
    TempDir t("r5c_sync");
    const auto root = t.p / "save", cloud = t.p / "cloud";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "1");
        auto scanner = wait_before_the_first_file(v, root, "2");
        REQUIRE(scanner != nullptr);
        const stdfs::path work = newest_beside(root, ".work.");
        stdfs::create_directories(cloud);
        stdfs::copy(root.string() + ".commit", cloud / "save.commit");
        stdfs::copy(work, cloud / work.filename(), stdfs::copy_options::recursive);
        scanner->close();
    }
    for (const char* data : {"3", "4", "5"}) {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.ok());
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, data, false));
        REQUIRE(v.commit() == 0);
    }
    for (const auto& e : stdfs::directory_iterator(cloud)) stdfs::copy(e.path(), t.p / e.path().filename(), stdfs::copy_options::recursive);
    Volume v(root.string(), true, false, 0);
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    mounted %s, reported save 5, on disk Auto '%s', Global '%s'\n", yes(v.ok()), a.c_str(), b.c_str());
    CHECK_EQ(a, std::string("5"));
    CHECK_EQ(b, std::string("5"));
}

// Two processes save and look the way the game does, while other programs hold files and folders for up to three seconds. A look while nobody commits shows
// files that belong together.
NXTEST_CHILD(save5_game) {
    if (argc < 3) return 90;
    const stdfs::path root = argv[0];
    const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(std::atoi(argv[2]));
    wchar_t name[64];
    std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(std::hash<std::string>{}(root.string())));
    HANDLE m = CreateMutexW(nullptr, FALSE, name);
    int n = 0, mixed = 0, unopened = 0, looks = 0, ok = 0;
    ULONGLONG slowest = 0;
    std::string why;
    while (GetTickCount64() < until && !mixed) {
        const std::string data = std::string(argv[1]) + std::to_string(++n);
        const ULONGLONG t0 = GetTickCount64();
        {
            Volume v(root.string(), true, false, 0);
            if (!v.ok()) ++unopened;
            else if (!write_file(v, "/000/Auto", data) && !write_file(v, "/000/Global", data) && !v.commit()) ++ok;
        }
        slowest = std::max(slowest, GetTickCount64() - t0);
        WaitForSingleObject(m, INFINITE);
        {
            Volume v(root.string(), true, false, 0);
            if (!v.ok()) ++unopened;
            else {
                const std::string a = read_all(v, "/000/Auto"), b = read_all(v, "/000/Global");
                if (!a.empty() && !b.empty() && a[0] != '<' && b[0] != '<') {
                    ++looks;
                    if (a != b) ++mixed, why = a + " " + b;
                }
            }
        }
        ReleaseMutex(m);
    }
    std::ofstream(root.string() + ".log_" + argv[1]) << n << " saves, " << ok << " reported, " << looks << " looks, " << unopened << " times not opened, slowest save " << slowest << " ms, mixed "
                                                   << mixed << " " << why;
    return mixed ? 2 : unopened ? 3 : 0;
}

NXTEST(save5_two_games_beside_long_holds) {
    TempDir t("r5c_two");
    const stdfs::path root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        first_pair(v, "0");
    }
    const int ms = stress() ? 70000 : 12000;
    HANDLE games[2];
    for (int i = 0; i < 2; ++i) {
        games[i] = start_child("save5_game \"" + root.string() + "\" " + (i ? "B" : "A") + " " + std::to_string(ms));
        REQUIRE(games[i] != nullptr);
    }
    std::atomic<bool> stop{false};
    std::atomic<int> holds{0};
    std::vector<std::thread> others;
    for (unsigned k = 0; k < 2; ++k)
        others.emplace_back([&, k] {
            std::mt19937 rng(277u + fuzz_seed() + k);
            static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 7};
            while (!stop) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (all.empty()) continue;
                const stdfs::path& p = all[rng() % all.size()];
                const int wait = rng() % 3 ? static_cast<int>(rng() % 150) : static_cast<int>(500 + rng() % 2500);
                if (rng() % 4 == 0) {
                    ByteLock b(p);
                    if (b.locked) { holds++; Sleep(wait); }
                } else {
                    OtherProgram o(p, share[rng() % 4]);
                    if (o.ok()) { holds++; Sleep(wait); }
                }
                Sleep(rng() % 30);
            }
        });
    WaitForMultipleObjects(2, games, TRUE, static_cast<DWORD>(ms + 40000));
    stop = true;
    for (auto& o : others) o.join();
    DWORD code[2] = {99, 99};
    for (int i = 0; i < 2; ++i) { GetExitCodeProcess(games[i], &code[i]); CloseHandle(games[i]); }
    for (const char* g : {"A", "B"}) std::printf("    game %s: %s\n", g, host_text(root.string() + ".log_" + g).c_str());
    Volume v(root.string(), true, false, 0);
    std::string a, b;
    pair_in(root, &a, &b);
    std::printf("    %d holds; exit codes %lu %lu; at the end '%s' and '%s', mounted %s\n", holds.load(), code[0], code[1], a.c_str(), b.c_str(), yes(v.ok()));
    CHECK_EQ(code[0], 0u);
    CHECK_EQ(code[1], 0u);
    CHECK(v.ok());
    CHECK_EQ(a, b);
    CHECK(!write_file(v, "/000/Auto", "end") && !v.commit());
}

// Threads that mount, save, look, close and delete the same save at the same time. Nobody waits for ever.
NXTEST(save5_threads_that_mount_and_delete) {
    TempDir t("r5c_threads");
    const auto root = t.p / "save";
    std::atomic<int> rounds{0}, deletes{0}, running{0};
    const ULONGLONG until = GetTickCount64() + (stress() ? 40000 : 6000);
    std::vector<std::thread> threads;
    for (unsigned k = 0; k < 5; ++k) {
        running++;
        threads.emplace_back([&, k] {
            std::mt19937 rng(31u + k + fuzz_seed());
            std::shared_ptr<Volume> kept;
            while (GetTickCount64() < until) {
                rounds++;
                auto v = kept && rng() % 3 == 0 ? kept : std::make_shared<Volume>(root.string(), true, rng() % 4 == 0, 0);
                if (!v->ok()) continue;
                if (rng() % 5 == 0) kept = v;
                uint32_t type;
                if (v->entry_type("/000", &type)) v->create_dir("/000");
                for (const char* p : {"/000/Auto", "/000/Global"}) put(*v, p, std::to_string(k), v->entry_type(p, &type) != 0);
                if (rng() % 2) v->commit();
                std::vector<DirItem> items;
                v->list_dir("/000", &items);
                if (rng() % 40 == 0) { Volume::destroy(root.string()); deletes++; }
                if (rng() % 30 == 0) { OtherProgram o(root / "000" / "Auto", rng() % 4); Sleep(rng() % 150); }
            }
            kept.reset();
            running--;
        });
    }
    for (int i = 0; i < 900 && (running || GetTickCount64() < until); ++i) Sleep(100);
    std::printf("    %d rounds, %d deletes, %d threads still wait\n", rounds.load(), deletes.load(), running.load());
    std::fflush(stdout);
    if (running) TerminateProcess(GetCurrentProcess(), 7);
    for (auto& th : threads) th.join();
    CHECK_EQ(running.load(), 0);
}

// Several mounts of one save are open at a time, take over each other's waiting commit, save and close in any order, while programs hold files. The two files
// belong together in every mount that has not written itself, no file is ever "not found", and the save ends with the last commit that was decided.
NXTEST(save5_many_mounts_closed_in_any_order) {
    Impatient quick;
    const ULONGLONG until = GetTickCount64() + (stress() ? 70000 : 6000);
    int histories = 0, saves = 0, good = 0, waited = 0, dropped = 0, refused = 0, reads = 0, bad = 0;
    while (GetTickCount64() < until && bad < 5) {
        const unsigned seed = 61000u + fuzz_seed() + static_cast<unsigned>(++histories);
        std::mt19937 rng(seed);
        TempDir t("r5a_many");
        const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
        {
            Volume v(root.string(), true, false, 0);
            REQUIRE(v.create_dir("/000") == 0);
            for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "0"));
            REQUIRE(v.commit() == 0);
        }
        struct Mount { std::unique_ptr<Volume> v; bool wrote = false; int id = 0; bool open_before = false; };      // open_before: a commit that waits
        std::vector<Mount> mounts;
        std::vector<std::pair<std::unique_ptr<OtherProgram>, int>> held;
        std::set<int> allowed{0};
        int gen = 0, ids = 0;
        std::string trace, problem;
        const auto read = [&](Volume& v, const char* p) -> std::string {
            std::shared_ptr<VFile> f;
            const uint32_t r = v.open_file(p, kModeRead, &f);
            if (r == rc::kPathNotFound) return "NOT FOUND";
            if (r) return "";
            f.reset();
            const std::string s = read_all(v, p);
            return s == "<open failed>" ? "" : s;
        };
        for (int step = 0; step < 50 && problem.empty(); ++step) {
            for (auto it = held.begin(); it != held.end();) it = --it->second < 0 ? held.erase(it) : std::next(it);
            if (rng() % 3 == 0 && held.size() < 2) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE};
                const stdfs::path& path = all[rng() % all.size()];
                auto o = std::make_unique<OtherProgram>(path, share[rng() % 3]);
                if (o->ok()) { trace += " [hold " + stdfs::relative(path, t.p).generic_string() + "]"; held.emplace_back(std::move(o), static_cast<int>(rng() % 6)); }
            }
            const int op = static_cast<int>(rng() % 9);
            if (op <= 1 || mounts.empty()) {
                if (mounts.size() >= 4) continue;
                auto v = std::make_unique<Volume>(root.string(), true, false, 0);
                if (!v->ok()) { ++refused; trace += " mount(!)"; if (held.empty()) problem = "a mount is refused although nothing is held"; continue; }
                trace += " mount#" + std::to_string(++ids);
                mounts.push_back({std::move(v), false, ids, false});
                continue;
            }
            Mount& m = mounts[rng() % mounts.size()];
            const std::string name = "#" + std::to_string(m.id);
            if (op <= 5) {
                const std::string data = std::to_string(++gen), before = host_text(marker);
                ++saves;
                m.wrote = true;
                trace += " save" + name + "=" + data;
                bool ok = true;
                for (const char* p : {"/000/Auto", "/000/Global"}) ok = ok && put(*m.v, p, data, false);
                if (!ok) { trace += "(stopped)"; if (rng() % 4) continue; }       // sometimes a game that ignores it
                const uint32_t r = m.v->commit();
                const std::string after = host_text(marker);
                if (!r) {
                    trace += "(ok)";
                    ++good;
                    m.wrote = false;
                    if (!ok) { problem = "save " + data + " could not be written, and the commit reports success"; break; }
                    allowed = {gen};
                } else if (stdfs::exists(marker) && ok) {
                    trace += "(waits)";
                    ++waited;
                    if (after == "<missing>" || before == "<missing>") allowed.insert(gen);        // it could not be read
                    else if (after != before) allowed = {gen};
                    if (before == "<missing>" && after != "<missing>") allowed = {gen};
                    for (Mount& other : mounts) if (&other != &m) other.open_before = true;       // see save5_open_mount_beside_a_commit_that_waits
                    m.open_before = m.wrote = false;
                } else {
                    // a mount whose earlier commit was finished and replaced by others reports a loss, although this save is on disk
                    const bool there = host_text(root / "000" / "Auto") == data && host_text(root / "000" / "Global") == data;
                    trace += there ? "(saved, reported as lost)" : "(dropped)";
                    if (there) allowed = {gen};
                    else allowed.insert(gen);
                    ++dropped;
                }
            } else if (op == 6) {
                trace += " close" + name;
                mounts.erase(mounts.begin() + (&m - mounts.data()));
            } else {
                const std::string a = read(*m.v, "/000/Auto"), g = read(*m.v, "/000/Global");
                ++reads;
                trace += " read" + name + "=" + a + "," + g;
                if (a == "NOT FOUND" || g == "NOT FOUND") problem = "mount " + name + " does not find a file that exists";
                else if (!m.wrote && !(m.open_before && stdfs::exists(marker)) && !a.empty() && !g.empty() && a != g) problem = "mount " + name + " shows Auto " + a + " and Global " + g;
            }
        }
        held.clear();
        while (problem.empty() && !mounts.empty()) {
            const size_t i = rng() % mounts.size();
            trace += " close#" + std::to_string(mounts[i].id);
            mounts.erase(mounts.begin() + static_cast<ptrdiff_t>(i));
        }
        if (problem.empty()) {
            Volume v(root.string(), true, false, 0);
            const std::string a = host_text(root / "000" / "Auto"), g = host_text(root / "000" / "Global");
            if (!v.ok()) problem = "the last mount is refused";
            else if (a != g) problem = "at the end Auto " + a + " and Global " + g;
            else if (!allowed.count(std::atoi(a.c_str()))) problem = "at the end " + a + ", the last decided save is " + std::to_string(*allowed.rbegin());
        }
        if (!problem.empty()) {
            ++bad;
            std::printf("    seed %u: %s\n      after%s\n", seed, problem.c_str(), trace.size() > 1100 ? trace.substr(trace.size() - 1100).c_str() : trace.c_str());
        }
        mounts.clear();
    }
    std::printf("    %d histories, %d saves: %d good, %d waited, %d dropped; %d mounts refused, %d reads; %d wrong\n", histories, saves, good, waited, dropped, refused, reads, bad);
    CHECK_EQ(bad, 0);
}

// Two mounts have the same waiting commit. One of them finishes it (its unmount on another thread) at the moment the other opens a staged file that a
// scanner still holds: the file moves away under the waiting open. "Not found" means to the game that the player has no such save.
NXTEST(save5_file_that_moves_while_it_is_opened_is_not_a_missing_one) {
    int missing = 0, opened = 0, busy = 0;
    const int rounds = stress() ? 60 : 14;
    for (int i = 0; i < rounds; ++i) {
        TempDir t("r5a_moves");
        const auto root = t.p / "save";
        std::unique_ptr<Volume> late, next;
        std::unique_ptr<OtherProgram> scanner;
        {
            Impatient quick;
            late = std::make_unique<Volume>(root.string(), true, false, 0);
            REQUIRE(game_save(*late, "/Auto", "old") == 0);
            REQUIRE(put(*late, "/Auto", "new", false));
            {
                OtherProgram backup(root / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
                REQUIRE(late->commit() != 0);                    // decided, and waits
            }
            scanner = std::make_unique<OtherProgram>(own_work(root) / "Auto", 0);
            REQUIRE(scanner->ok());
            next = std::make_unique<Volume>(root.string(), true, false, 0);
            REQUIRE(next->ok());
        }
        std::thread closer([&] { late.reset(); });
        std::thread release([&] { Sleep(80 + (i * 13) % 50); scanner->close(); });
        Sleep(static_cast<DWORD>(i * 11 % 50));                      // the two wait in steps of 50 ms: every order comes up
        std::shared_ptr<VFile> f;
        const uint32_t r = next->open_file("/Auto", kModeRead, &f);
        closer.join();
        release.join();
        (r == rc::kPathNotFound ? missing : r ? busy : opened)++;
        f.reset();
        CHECK_EQ(read_all(*next, "/Auto"), std::string("new"));
    }
    std::printf("    %d rounds: opened %d, busy %d, \"not found\" %d\n", rounds, opened, busy, missing);
    CHECK_EQ(missing, 0);
}

// A deletion waits for a held file, and the only staged file of the commit, written with the contents it had before, is taken. Nothing waits any more, so
// the deletion is skipped, but it never happened.
NXTEST(save5_skipped_deletion_is_not_a_success) {
    Impatient quick;
    TempDir t("r5a_skipped");
    const auto root = t.p / "save";
    Volume v(root.string(), true, false, 0);
    for (const char* p : {"/Global", "/Route_2"}) REQUIRE(put(v, p, "same"));
    REQUIRE(v.commit() == 0);
    REQUIRE(put(v, "/Global", "same", false));
    REQUIRE(v.delete_file("/Route_2") == 0);
    {
        OtherProgram backup(root / "Route_2", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(backup.ok());
        CHECK(v.commit() != 0);
    }
    REQUIRE(stdfs::remove(own_work(root) / "Global"));
    const uint32_t r = v.commit();
    std::printf("    commit 0x%x, Route_2 on disk '%s'\n", r, host_text(root / "Route_2").c_str());
    CHECK(r != 0 || host_text(root / "Route_2") == "<missing>");
}

// A marker that has to be refused (a staged file was taken before anything was applied) cannot be set aside, because a program holds it. The next mount must
// not show its decided state: it will never be one.
NXTEST(save5_refused_marker_that_is_held_is_not_taken_over) {
    Impatient quick;
    TempDir t("r5a_refused");
    const auto root = t.p / "save";
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(*v, p, "old"));
        REQUIRE(v->commit() == 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(*v, p, "new", false));
        killed_while_saving(std::move(v), 1);
    }
    REQUIRE(stdfs::remove(own_work(root) / "Auto"));
    OtherProgram holder(t.p / "save.commit", FILE_SHARE_READ | FILE_SHARE_WRITE);
    REQUIRE(holder.ok());
    Volume v(root.string(), true, false, 0);
    std::printf("    opens %s; the game sees Auto '%s', Global '%s'\n", yes(v.ok()), read_all(v, "/Auto").c_str(), read_all(v, "/Global").c_str());
    CHECK(v.ok());
    CHECK_EQ(read_all(v, "/Auto"), read_all(v, "/Global"));
}

// The save is deleted while one of its commits waits for a staged file, a new one is made, and the old mount closes late: it writes its marker again.
NXTEST(save5_deleted_save_does_not_come_back_at_a_late_unmount) {
    Impatient quick;
    TempDir t("r5a_back");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    REQUIRE(game_save(*late, "/Auto", "1") == 0);
    REQUIRE(put(*late, "/Auto", "2", false));
    {
        OtherProgram backup(root / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(late->commit() != 0);
    }
    uint32_t d;
    {
        OtherProgram scanner(own_work(root) / "Auto", 0);
        REQUIRE(scanner.ok());
        d = Volume::destroy(root.string());
    }
    stdfs::create_directories(root);           // the new save
    late.reset();
    std::printf("    delete 0x%x, the new save holds Auto '%s'\n", d, host_text(root / "Auto").c_str());
    if (!d) CHECK_EQ(host_text(root / "Auto"), std::string("<missing>"));
}

// The next mount cannot write, because the commit before it waits. When that is over, its commit() has nothing of what the game wanted to save.
NXTEST(save5_commit_after_a_refused_write_is_not_a_success) {
    Impatient quick;
    TempDir t("r5a_refusedwrite");
    const auto root = t.p / "save";
    std::unique_ptr<OtherProgram> backup;
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(game_save(v, "/Auto", "1") == 0);
        REQUIRE(put(v, "/Auto", "2", false));
        backup = std::make_unique<OtherProgram>(root / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
        CHECK(v.commit() != 0);
    }
    Volume next(root.string(), true, false, 0);
    REQUIRE(next.ok());
    const bool written = put(next, "/Auto", "3", false);
    backup.reset();
    const uint32_t r = next.commit();
    std::printf("    written %s, commit 0x%x, on disk '%s'\n", yes(written), r, host_text(root / "Auto").c_str());
    CHECK(written || r != 0);
}

// The game mounts the save for every operation (13 times before the first save). How long does it stand still while a commit waits for a held file?
NXTEST(save5_time_of_a_mount_while_a_commit_waits) {
    TempDir t("r5a_time");
    const auto root = t.p / "save";
    std::unique_ptr<OtherProgram> backup;
    {
        Volume v(root.string(), true, false, 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "1"));
        REQUIRE(v.commit() == 0);
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(v, p, "2", false));
        backup = std::make_unique<OtherProgram>(root / "Global", FILE_SHARE_READ | FILE_SHARE_WRITE);
        CHECK(v.commit() != 0);
    }
    ULONGLONG open = 0, close = 0;
    for (int i = 0; i < 3; ++i) {
        ULONGLONG t0 = GetTickCount64();
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(v->ok());
        CHECK_EQ(read_all(*v, "/Global"), std::string("2"));
        open += GetTickCount64() - t0;
        t0 = GetTickCount64();
        v.reset();
        close += GetTickCount64() - t0;
    }
    std::printf("    a mount that only reads: %llu ms to open and read, %llu ms to close; 13 of them %llu ms\n", open / 3, close / 3, (open + close) * 13 / 3);
    CHECK((open + close) / 3 < 1500);
}

// RootLock falls back to a handle that may only wait. Does Windows let it release the mutex?
NXTEST(save5_mutex_opened_to_wait_can_be_released) {
    const wchar_t* name = L"nxrt_test_r5_mutex";
    HANDLE made = CreateMutexW(nullptr, FALSE, name), h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    REQUIRE(made != nullptr && h != nullptr);
    CHECK_EQ(WaitForSingleObject(h, 0), static_cast<DWORD>(WAIT_OBJECT_0));
    CHECK(ReleaseMutex(h) != FALSE);
    DWORD other = 99;
    std::thread([&] { other = WaitForSingleObject(made, 200); if (other == WAIT_OBJECT_0) ReleaseMutex(made); }).join();
    CHECK_EQ(other, static_cast<DWORD>(WAIT_OBJECT_0));
    CloseHandle(h);
    CloseHandle(made);
}

// The game's pattern with unmounts that come late, up to three at a time, each on a thread of its own, beside two programs that hold files and folders,
// sometimes for longer than a step waits. A mount shows two files that belong together, never an older save than one that was shown or reported before.
NXTEST(save5_late_unmounts_beside_a_holding_program) {
    TempDir t("r5a_late");
    const auto root = t.p / "save";
    {
        Volume v(root.string(), true, false, 0);
        REQUIRE(v.create_dir("/000") == 0);
        for (const char* p : {"/000/Auto", "/000/Global"}) REQUIRE(put(v, p, "0"));
        REQUIRE(v.commit() == 0);
    }
    Volume::set_patience_for_tests(5);
    std::atomic<bool> stop{false};
    std::atomic<int> scans{0};
    std::vector<std::thread> others;
    for (int k = 0; k < 2; ++k)
        others.emplace_back([&, k] {
            std::mt19937 rng(900 + k + fuzz_seed());
            static const DWORD share[] = {0, FILE_SHARE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 7};
            while (!stop) {
                std::vector<stdfs::path> all;
                std::error_code ec;
                for (stdfs::recursive_directory_iterator it(t.p, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
                if (all.empty()) continue;
                OtherProgram o(all[rng() % all.size()], share[rng() % 4]);
                if (!o.ok()) continue;
                scans++;
                Sleep(rng() % 6 ? rng() % 60 : 300 + rng() % 400);
            }
        });
    std::mt19937 rng(17 + fuzz_seed());
    std::vector<std::thread> closers;
    int saves = 0, reported = 0, stopped = 0, failed = 0, no_mount = 0, reads = 0, shown = 0, bad = 0;
    const ULONGLONG until = GetTickCount64() + (stress() ? 70000 : 6000);
    while (GetTickCount64() < until && bad < 5) {
        auto v = std::make_shared<Volume>(root.string(), true, false, 0);
        if (!v->ok()) { ++no_mount; continue; }
        std::string both[2];
        for (int i = 0; i < 2; ++i) {
            std::shared_ptr<VFile> f;
            const char* p = i ? "/000/Global" : "/000/Auto";
            const uint32_t r = v->open_file(p, kModeRead, &f);
            if (r == rc::kPathNotFound) { ++bad; std::printf("    %s is not found after save %d\n", p, saves); }
            if (r) continue;
            char buf[32] = {};
            uint64_t got = 0;
            if (f->read(0, buf, sizeof buf - 1, &got) == 0) both[i] = buf;
        }
        if (!both[0].empty() && !both[1].empty()) {
            ++reads;
            if (both[0] != both[1]) { ++bad; std::printf("    a mount shows Auto %s, Global %s after save %d\n", both[0].c_str(), both[1].c_str(), saves); }
            const int g = std::atoi(both[0].c_str());
            if (g < shown) { ++bad; std::printf("    a mount shows save %d, but %d was shown or reported before\n", g, shown); }
            shown = std::max(shown, g);
        }
        if (rng() % 3) {
            const std::string data = std::to_string(++saves);
            bool ok = true;
            for (const char* p : {"/000/Auto", "/000/Global"}) ok = ok && put(*v, p, data, false);
            if (!ok) ++stopped;
            else if (v->commit() == 0) { ++reported; shown = saves; }
            else ++failed;
        }
        if (closers.size() >= 3) { closers.front().join(); closers.erase(closers.begin()); }
        closers.emplace_back([m = std::move(v), ms = rng() % 120]() mutable { Sleep(ms); m.reset(); });
    }
    for (auto& c : closers) c.join();
    stop = true;
    for (auto& o : others) o.join();
    Volume::set_patience_for_tests(20);
    Volume v(root.string(), true, false, 0);
    const std::string a = host_text(root / "000" / "Auto"), g = host_text(root / "000" / "Global");
    std::printf("    %d saves: %d reported, %d stopped, %d failed; %d mounts refused, %d reads, %d scans; at the end %s and %s, shown before %d; %d wrong\n", saves, reported, stopped, failed,
                no_mount, reads, scans.load(), a.c_str(), g.c_str(), shown, bad);
    CHECK(v.ok());
    CHECK_EQ(a, g);
    CHECK(std::atoi(a.c_str()) >= shown);
    CHECK_EQ(bad, 0);
}

// Another program deletes the marker of a commit that waits. The next mount saves again; then the old mount closes, late, and writes its marker once more:
// the older save takes the place of the newer one, which was reported.
NXTEST(save5_late_unmount_does_not_bring_an_older_save_back) {
    Impatient quick;
    TempDir t("r5a_older");
    const auto root = t.p / "save";
    auto late = std::make_unique<Volume>(root.string(), true, false, 0);
    for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(*late, p, "1"));
    REQUIRE(late->commit() == 0);
    for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(*late, p, "2", false));
    {
        OtherProgram backup(root / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE);
        REQUIRE(late->commit() != 0);
    }
    REQUIRE(stdfs::remove(t.p / "save.commit"));
    uint32_t r;
    {
        Volume next(root.string(), true, false, 0);
        REQUIRE(next.ok());
        for (const char* p : {"/Auto", "/Global"}) REQUIRE(put(next, p, "3", false));
        r = next.commit();
    }
    late.reset();
    std::printf("    save 3 reported 0x%x, on disk Auto '%s', Global '%s'\n", r, host_text(root / "Auto").c_str(), host_text(root / "Global").c_str());
    if (!r) CHECK_EQ(host_text(root / "Auto") + host_text(root / "Global"), std::string("33"));
}

// Random saves, decided and applied up to any step, half of them with a marker as 0.4.0 writes it. A program holds a file, so the next mount takes the commit
// over: it has to show exactly the decided state, and the first change after that has to finish it.
NXTEST(save5_a_waiting_commit_is_shown_as_decided) {
    Impatient quick;
    const ULONGLONG until = GetTickCount64() + (stress() ? 70000 : 6000);
    int histories = 0, taken_over = 0, finished = 0, bad = 0;
    while (GetTickCount64() < until && bad < 4) {
        const unsigned seed = 83000u + fuzz_seed() + static_cast<unsigned>(++histories);
        std::mt19937 rng(seed);
        TempDir t("r5a_view");
        const stdfs::path root = t.p / "save", marker = t.p / "save.commit";
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        change_at_random(*v, rng, 14);
        REQUIRE(v->commit() == 0);
        change_at_random(*v, rng, 14);
        const HostTree want = game_tree(*v);
        killed_while_saving(std::move(v), 1 + static_cast<int>(rng() % 6));
        const std::string text = host_text(marker);
        if (text == "<missing>") continue;
        const bool older = rng() % 2;
        if (older) std::ofstream(marker, std::ios::binary | std::ios::trunc) << older_marker(text);
        std::vector<stdfs::path> all;
        for (const auto& e : stdfs::recursive_directory_iterator(rng() % 5 ? root : t.p)) if (e.path() != marker && (e.is_regular_file() || rng() % 4 == 0)) all.push_back(e.path());
        if (all.empty()) continue;
        const stdfs::path held = all[rng() % all.size()];
        OtherProgram backup(held, FILE_SHARE_READ | FILE_SHARE_WRITE);
        std::string problem;
        {
            Volume next(root.string(), true, false, 0), ro(root.string(), true, true, 0);
            const bool waits = stdfs::exists(marker);
            (waits ? taken_over : finished)++;
            if (!next.ok() || !ro.ok()) problem = "a mount is refused";
            else if (const HostTree seen = game_tree(next); seen != want) problem = std::string(waits ? "taken over" : "finished") + ", shows" + text_of(seen) + " | wanted" + text_of(want);
            else if (const HostTree also = game_tree(ro); also != want) problem = "a read-only mount shows" + text_of(also) + " | wanted" + text_of(want);
            backup.close();
            if (problem.empty()) {
                HostTree then = want;
                if (put(next, "/zz", "1")) then["/zz"] = "1";
                const uint32_t r = next.commit();
                if (r || host_tree(root) != then) problem = "after the next save (0x" + std::to_string(r) + ") on disk" + text_of(host_tree(root)) + " | wanted" + text_of(then);
            }
        }
        for (const auto& e : stdfs::recursive_directory_iterator(t.p))        // an empty folder that was held stays until a later start
            if (problem.empty() && e.is_regular_file() && stdfs::relative(e.path(), t.p).begin()->string() != "save") problem = "left beside the save: " + stdfs::relative(e.path(), t.p).generic_string();
        if (!problem.empty()) {
            ++bad;
            std::printf("    seed %u%s, held %s: %s\n%s", seed, older ? " (0.4.0)" : "", stdfs::relative(held, t.p).generic_string().c_str(), problem.c_str(), older ? older_marker(text).c_str() : text.c_str());
        }
    }
    std::printf("    %d histories, %d taken over, %d finished by the mount; %d wrong\n", histories, taken_over, finished, bad);
    CHECK_EQ(bad, 0);
}

// Everything of a commit is applied, only its marker could not be removed, because a program has it for itself. Nobody can tell then whether half of it is
// missing: the save does not open as long as that lasts (three times as long as for other things).
NXTEST(save5_marker_that_cannot_be_read) {
    Impatient quick;
    TempDir t("r5a_unreadable");
    const auto root = t.p / "save", marker = t.p / "save.commit";
    std::string text;
    {
        auto v = std::make_unique<Volume>(root.string(), true, false, 0);
        REQUIRE(put(*v, "/Auto", "new"));
        killed_while_saving(std::move(v), 1);
        text = host_text(marker);
        REQUIRE(Volume::recover(root.string()));
    }
    std::ofstream(marker, std::ios::binary) << text;
    {
        OtherProgram scanner(marker, 0);
        REQUIRE(scanner.ok());
        CHECK(!Volume(root.string(), true, false, 0).ok());
    }
    Volume v(root.string(), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(read_all(v, "/Auto"), std::string("new"));
    CHECK(!stdfs::exists(marker));
}
