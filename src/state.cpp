// headroom · state.cpp — see state.h.
#include "state.h"

#include <shlobj.h>

#include "flatjson.h"

namespace headroom {

namespace {

std::wstring env(const wchar_t* name) {
    wchar_t buf[2048];
    const DWORD n = GetEnvironmentVariableW(name, buf, 2048);
    return n > 0 && n < 2048 ? std::wstring(buf, n) : std::wstring();
}

std::wstring journal_path() { return state_dir() + L"\\journal.jsonl"; }

}  // namespace

std::wstring state_dir() {
    std::wstring d = env(L"HEADROOM_STATE");
    if (d.empty()) d = env(L"LOCALAPPDATA") + L"\\headroom";
    SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);  // fine if it exists
    return d;
}

std::wstring pipe_name() {
    const std::wstring p = env(L"HEADROOM_PIPE");
    return p.empty() ? std::wstring(L"\\\\.\\pipe\\headroom") : p;
}

// Windows takes several spellings for one pipe: either slash, any case, the \\?\ prefix for \\.\,
// and trailing dots or spaces on a name given without \\?\. A daemon on the user's pipe under any
// of them is still the user's daemon (problem 4 of the review of stage 2's fixes).
bool is_default_pipe_name(const std::wstring& name) {
    std::wstring p = name;
    for (wchar_t& ch : p)
        if (ch == L'/') ch = L'\\';
    const bool verbatim = p.rfind(L"\\\\?\\", 0) == 0;  // taken as written, with no trimming
    if (verbatim)
        p[2] = L'.';
    else
        while (!p.empty() && (p.back() == L'.' || p.back() == L' ')) p.pop_back();
    return iequals(p, L"\\\\.\\pipe\\headroom");
}

bool on_default_pipe() { return is_default_pipe_name(pipe_name()); }

ULONG memory_priority(HANDLE h) {
    MEMORY_PRIORITY_INFORMATION m{};
    return GetProcessInformation(h, ProcessMemoryPriority, &m, sizeof(m)) ? m.MemoryPriority : 0;
}

void set_memory_priority(HANDLE h, ULONG v) {
    MEMORY_PRIORITY_INFORMATION m{};
    m.MemoryPriority = v;
    SetProcessInformation(h, ProcessMemoryPriority, &m, sizeof(m));
}

int class_rank(DWORD cls) {
    switch (cls) {
        case IDLE_PRIORITY_CLASS: return 0;
        case BELOW_NORMAL_PRIORITY_CLASS: return 1;
        case NORMAL_PRIORITY_CLASS: return 2;
        case ABOVE_NORMAL_PRIORITY_CLASS: return 3;
        case HIGH_PRIORITY_CLASS: return 4;
        case REALTIME_PRIORITY_CLASS: return 5;
        default: return 2;
    }
}

bool journal_write(const Journal& j) {
    const std::wstring path = journal_path();
    const std::wstring tmp = path + L".tmp";
    std::string body = Line()
                           .i("headroom_journal", 1)
                           .u("daemon_pid", j.daemon_pid)
                           .u("daemon_created", j.daemon_created)
                           .u("guard_pid", j.guard_pid)
                           .u("guard_created", j.guard_created)
                           .b("clean", j.clean)
                           .i("level", j.level)
                           .b("enabled", j.enabled)
                           .s("note", j.note)
                           .str() +
                       "\n";
    // The suspend ledger comes first: it is what must never be lost (invariant 2).
    for (const FrozenRecord& z : j.frozen)
        body += Line()
                    .s("kind", "suspended")
                    .u("pid", z.proc.pid)
                    .u("created", z.proc.created)
                    .u("group_pid", z.group.pid)
                    .u("group_created", z.group.created)
                    .str() +
                "\n";
    for (const TreeRecord& t : j.trees)
        body += Line()
                    .s("job", utf8(t.job))
                    .u("pid", t.root.pid)
                    .u("created", t.root.created)
                    .u("orig_class", t.orig.cls)
                    .u("orig_io", t.orig.io)
                    .u("orig_mem", t.orig.mem)
                    .u("set_class", t.set.cls)
                    .u("set_io", t.set.io)
                    .u("set_mem", t.set.mem)
                    .u("squeeze_mem", t.squeeze_mem)
                    .u("guard", t.guard_handle)
                    .str() +
                "\n";
    for (const ProcRecord& p : j.procs)
        body += Line()
                    .s("kind", "process")
                    .u("pid", p.key.pid)
                    .u("created", p.key.created)
                    .u("orig_class", p.orig.cls)
                    .u("orig_io", p.orig.io)
                    .u("orig_mem", p.orig.mem)
                    .u("orig_mask", p.orig_mask)
                    .u("set_class", p.set.cls)
                    .u("set_io", p.set.io)
                    .u("set_mem", p.set.mem)
                    .u("squeeze_mem", p.squeeze_mem)
                    .u("set_mask", p.set_mask)
                    .str() +
                "\n";
    // The temporary file is opened unshared. Another writer may hold it for a moment, so a sharing
    // violation is tried again; anything else (no space, no such folder) is a failure at once.
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 5 && h == INVALID_HANDLE_VALUE; ++tries) {
        h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                        nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_SHARING_VIOLATION) return false;
            Sleep(10);
        }
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool written = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &put, nullptr) && put == body.size();
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!written) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    // A reader may hold the old file open for a moment; it shares delete, so a retry succeeds.
    for (int tries = 0; tries < 20; ++tries) {
        if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        Sleep(10);
    }
    DeleteFileW(tmp.c_str());
    return false;
}

bool journal_exists() { return GetFileAttributesW(journal_path().c_str()) != INVALID_FILE_ATTRIBUTES; }

bool journal_read(Journal& j) {
    j = Journal{};
    const HANDLE h = CreateFileW(journal_path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string text;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got != 0) text.append(buf, got);
    CloseHandle(h);
    size_t at = 0;
    bool header = true;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string_view line(text.data() + at, end - at);
        at = end + 1;
        if (line.empty()) continue;
        Flat f;
        if (!Flat::parse(line, f)) return false;
        if (header) {
            if (f.i64("headroom_journal") != 1) return false;
            j.daemon_pid = static_cast<DWORD>(f.u64("daemon_pid"));
            j.daemon_created = f.u64("daemon_created");
            j.guard_pid = static_cast<DWORD>(f.u64("guard_pid"));
            j.guard_created = f.u64("guard_created");
            j.clean = f.boolean("clean", true);
            j.level = static_cast<int>(f.i64("level", 2));
            j.enabled = f.boolean("enabled", true);
            j.has_state = f.has("enabled");
            j.note = f.str("note");
            header = false;
            continue;
        }
        if (f.str("kind") == "suspended") {
            FrozenRecord z;
            z.proc = Key{static_cast<DWORD>(f.u64("pid")), f.u64("created")};
            z.group = Key{static_cast<DWORD>(f.u64("group_pid")), f.u64("group_created")};
            j.frozen.push_back(z);
            continue;
        }
        if (f.str("kind") == "process") {
            ProcRecord p;
            p.key = Key{static_cast<DWORD>(f.u64("pid")), f.u64("created")};
            p.orig = Priorities{static_cast<DWORD>(f.u64("orig_class")), static_cast<ULONG>(f.u64("orig_io")),
                                static_cast<ULONG>(f.u64("orig_mem"))};
            p.set = Priorities{static_cast<DWORD>(f.u64("set_class")), static_cast<ULONG>(f.u64("set_io")),
                               static_cast<ULONG>(f.u64("set_mem"))};
            p.orig_mask = f.u64("orig_mask");
            p.set_mask = f.u64("set_mask");
            p.squeeze_mem = static_cast<ULONG>(f.u64("squeeze_mem"));  // 0 in a journal from before the squeeze
            j.procs.push_back(p);
            continue;
        }
        TreeRecord t;
        t.job = wide(f.str("job"));
        t.root = Key{static_cast<DWORD>(f.u64("pid")), f.u64("created")};
        t.orig = Priorities{static_cast<DWORD>(f.u64("orig_class")), static_cast<ULONG>(f.u64("orig_io")),
                            static_cast<ULONG>(f.u64("orig_mem"))};
        t.set = Priorities{static_cast<DWORD>(f.u64("set_class")), static_cast<ULONG>(f.u64("set_io")),
                           static_cast<ULONG>(f.u64("set_mem"))};
        t.guard_handle = f.u64("guard");
        t.squeeze_mem = static_cast<ULONG>(f.u64("squeeze_mem"));
        j.trees.push_back(t);
    }
    return !header;
}

void selftest_state(Checks& c) {
    const std::wstring before = env(L"HEADROOM_STATE");
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"headroom-selftest-" + std::to_wstring(GetCurrentProcessId());
    SetEnvironmentVariableW(L"HEADROOM_STATE", dir.c_str());

    Journal j;
    j.daemon_pid = 4242;
    j.daemon_created = 133981234567890123ull;
    j.guard_pid = 4343;
    j.guard_created = 133981234567833333ull;
    j.clean = false;
    j.level = 3;
    j.note = "selftest";
    TreeRecord t;
    t.job = L"Local\\headroom-tree-1-2";
    t.root = Key{1234, 133981234567899999ull};
    t.orig = Priorities{NORMAL_PRIORITY_CLASS, 2, 5};
    t.set = Priorities{BELOW_NORMAL_PRIORITY_CLASS, 1, 2};
    j.trees.push_back(t);
    j.trees.push_back(t);
    j.trees[1].job = L"Local\\headroom-tree-3-4";
    j.trees[1].squeeze_mem = 1;
    ProcRecord pr;
    pr.key = Key{5678, 133981234567811111ull};
    pr.orig = Priorities{NORMAL_PRIORITY_CLASS, 2, 5};
    pr.set = Priorities{BELOW_NORMAL_PRIORITY_CLASS, 1, 2};
    pr.orig_mask = 0xFFFF;
    pr.set_mask = 0xFFF0;
    pr.squeeze_mem = 1;
    j.procs.push_back(pr);
    j.enabled = false;
    j.frozen.push_back(FrozenRecord{Key{777, 133981234567822222ull}, t.root});

    Journal back;
    const bool round = journal_write(j) && journal_read(back);
    check(c, round, "state: a journal is written atomically and read back");
    check(c, is_default_pipe_name(L"\\\\.\\pipe\\headroom") && is_default_pipe_name(L"//./pipe/HEADROOM") &&
                 is_default_pipe_name(L"\\\\?\\pipe\\headroom") && is_default_pipe_name(L"\\\\.\\pipe\\headroom. ") &&
                 !is_default_pipe_name(L"\\\\.\\pipe\\headroom-test-1") && !is_default_pipe_name(L"\\\\.\\pipe\\headroom2") &&
                 !is_default_pipe_name(L""),
          "state: the user's pipe is known under every spelling Windows takes for it, so a test knob is never read on it");
    check(c, round && back.daemon_pid == 4242 && back.daemon_created == j.daemon_created && back.guard_pid == 4343 &&
                 back.guard_created == j.guard_created && !back.clean && back.level == 3,
          "state: the header survives");
    check(c, round && back.trees.size() == 2 && back.trees[1].job == L"Local\\headroom-tree-3-4" &&
                 back.trees[0].root == t.root && back.trees[0].set.cls == BELOW_NORMAL_PRIORITY_CLASS &&
                 back.trees[0].orig.mem == 5,
          "state: every tree record survives");
    check(c, round && back.procs.size() == 1 && back.procs[0].key == pr.key && back.procs[0].set_mask == 0xFFF0 &&
                 back.procs[0].orig.cls == NORMAL_PRIORITY_CLASS && back.trees.size() == 2,
          "state: a demoted process's record survives beside the tree records");
    check(c, round && back.frozen.size() == 1 && back.frozen[0].proc == Key{777, 133981234567822222ull} &&
                 back.frozen[0].group == t.root && !back.enabled && back.has_state,
          "state: the suspend ledger and the governor's on/off state survive");
    const Priorities was{NORMAL_PRIORITY_CLASS, 2, 5}, low{BELOW_NORMAL_PRIORITY_CLASS, 1, 2};
    check(c, round && back.trees[0].squeeze_mem == 0 && back.trees[1].squeeze_mem == 1 && back.procs[0].squeeze_mem == 1 &&
                 mem_is_headrooms(2, was, low, 0) && mem_is_headrooms(1, was, low, 1) && !mem_is_headrooms(1, was, low, 0) &&
                 !mem_is_headrooms(5, was, low, 1) && !mem_is_headrooms(3, was, low, 1) && mem_is_headrooms(1, was, was, 1),
          "state: the squeeze's memory priority survives; a restore knows both values headroom may have left, and no other");
    check(c, class_rank(IDLE_PRIORITY_CLASS) < class_rank(BELOW_NORMAL_PRIORITY_CLASS) &&
                 class_rank(BELOW_NORMAL_PRIORITY_CLASS) < class_rank(NORMAL_PRIORITY_CLASS),
          "state: priority classes rank Idle < Below Normal < Normal");

    // A journal that cannot be written must say so: every restricting action waits on that answer
    // (invariant 2). A folder where the temporary file belongs makes the write fail.
    const std::wstring blocker = dir + L"\\journal.jsonl.tmp";
    CreateDirectoryW(blocker.c_str(), nullptr);
    const bool refused = !journal_write(j);
    RemoveDirectoryW(blocker.c_str());
    check(c, refused && journal_write(j), "state: a journal that cannot be written says so, and is written again once it can be");

    DeleteFileW((dir + L"\\journal.jsonl").c_str());
    RemoveDirectoryW(dir.c_str());
    SetEnvironmentVariableW(L"HEADROOM_STATE", before.empty() ? nullptr : before.c_str());
}

}  // namespace headroom
