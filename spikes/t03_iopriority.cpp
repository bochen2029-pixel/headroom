// spikes/t03_iopriority.cpp — claim T3, part one, and A13: can headroom set the I/O priority of
// ANOTHER process through NtSetInformationProcess(ProcessIoPriority)? At which levels, with which
// access rights, and does reading it back agree?
//
// CLASS: quiet. The only process it changes is a sleeping copy of itself that it starts, holds
// for a few seconds and ends. It also sets its own I/O priority briefly and restores it. No disk
// load: what a level costs in throughput is part two, which needs the owner's go-ahead.
//
// Settles:   which IO_PRIORITY_HINT levels are accepted from outside and the status of each
//            refusal; the smallest access mask that works for setting and for reading back; the
//            default level of a new process.
// Does not:  say what any level does to throughput or to a foreground reader (T3 part two).
//
// Output: a table for people, then one JSON line to paste into the lab notebook.
// Exit:   0 measured, 2 could not measure.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

#ifndef PROCESS_SET_LIMITED_INFORMATION
#define PROCESS_SET_LIMITED_INFORMATION 0x2000
#endif

namespace {

// The native calls, resolved at run time so the spike needs no ntdll.lib. The real signatures take
// a PROCESSINFOCLASS enum, which is 32 bits wide; ULONG is the same in the calling convention.
using NtSetInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

constexpr ULONG kProcessIoPriority = 33;  // PROCESSINFOCLASS value; not in the Win32 headers
constexpr ULONG kLevels = 5;              // IO_PRIORITY_HINT: very low, low, normal, high, critical
const char* const kLevelNames[kLevels] = {"very_low", "low", "normal", "high", "critical"};

NtSetInformationProcessFn g_nt_set = nullptr;
NtQueryInformationProcessFn g_nt_query = nullptr;

bool load_ntdll() {
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (nt == nullptr) return false;
    g_nt_set = reinterpret_cast<NtSetInformationProcessFn>(GetProcAddress(nt, "NtSetInformationProcess"));
    g_nt_query = reinterpret_cast<NtQueryInformationProcessFn>(GetProcAddress(nt, "NtQueryInformationProcess"));
    return g_nt_set != nullptr && g_nt_query != nullptr;
}

const char* status_name(LONG s) {
    switch (static_cast<unsigned long>(s)) {
        case 0x00000000ul: return "SUCCESS";
        case 0xC0000022ul: return "ACCESS_DENIED";
        case 0xC0000061ul: return "PRIVILEGE_NOT_HELD";
        case 0xC000000Dul: return "INVALID_PARAMETER";
        case 0xC0000003ul: return "INVALID_INFO_CLASS";
        case 0xC0000004ul: return "INFO_LENGTH_MISMATCH";
        case 0xC0000008ul: return "INVALID_HANDLE";
        default: return "OTHER";
    }
}

const char* level_name(ULONG v) { return v < kLevels ? kLevelNames[v] : "?"; }

struct Read {
    LONG status = -1;
    ULONG value = 0xFFFFFFFFu;
};

Read read_io(HANDLE h) {
    Read r;
    ULONG len = 0;
    r.status = g_nt_query(h, kProcessIoPriority, &r.value, sizeof(r.value), &len);
    return r;
}

LONG set_io(HANDLE h, ULONG level) {
    ULONG v = level;
    return g_nt_set(h, kProcessIoPriority, &v, sizeof(v));
}

// Is SeIncreaseBasePriorityPrivilege in this token, and is it enabled? It explains a refusal of
// "high". Headroom only ever lowers I/O priority, so this spike does not enable it.
std::string base_priority_privilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return "unknown";
    std::string out = "absent";
    LUID luid{};
    if (LookupPrivilegeValueW(nullptr, L"SeIncreaseBasePriorityPrivilege", &luid)) {
        DWORD len = 0;
        GetTokenInformation(tok, TokenPrivileges, nullptr, 0, &len);
        std::vector<BYTE> buf(len);
        if (len != 0 && GetTokenInformation(tok, TokenPrivileges, buf.data(), len, &len)) {
            const auto* tp = reinterpret_cast<const TOKEN_PRIVILEGES*>(buf.data());
            const LUID_AND_ATTRIBUTES* p = tp->Privileges;
            for (DWORD i = 0; i < tp->PrivilegeCount; ++i, ++p)
                if (p->Luid.LowPart == luid.LowPart && p->Luid.HighPart == luid.HighPart)
                    out = (p->Attributes & SE_PRIVILEGE_ENABLED) != 0 ? "present, enabled" : "present, disabled";
        }
    }
    CloseHandle(tok);
    return out;
}

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    return std::wstring(buf.data(), n);
}

// A copy of this exe that only sleeps. No console window, no inherited handles.
bool start_sleeper(const std::wstring& self, DWORD ms, PROCESS_INFORMATION& pi) {
    std::wstring cmd = L"\"" + self + L"\" --sleep " + std::to_wstring(ms);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                          &pi) != FALSE;
}

struct Access {
    const char* name;
    DWORD mask;  // 0 = use the full handle CreateProcess returned
};

const Access kAccess[] = {
    {"full handle from CreateProcess", 0},
    {"SET_INFORMATION | QUERY_INFORMATION", PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION},
    {"SET_INFORMATION | QUERY_LIMITED", PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION},
    {"SET_LIMITED | QUERY_LIMITED", PROCESS_SET_LIMITED_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION},
};

struct Row {
    std::string access;
    ULONG level = 0;
    bool opened = true;
    DWORD open_error = 0;
    LONG set_status = -1;
    Read same;  // read back through the same handle
    Read full;  // read back through a full handle, to tell "set failed" from "read was refused"
};

std::string hex32(LONG s) {
    char b[16];
    std::snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(s));
    return b;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wcscmp(argv[1], L"--sleep") == 0) {
        const unsigned long ms = std::wcstoul(argv[2], nullptr, 10);
        Sleep(ms > 60000ul ? 60000ul : static_cast<DWORD>(ms));  // a sleeper never outlives a minute
        return 0;
    }

    if (!load_ntdll()) {
        std::fprintf(stderr, "t03_iopriority: ntdll entry points not found\n");
        std::printf("{\"spike\":\"t03_iopriority\",\"error\":\"ntdll entry points not found\"}\n");
        return 2;
    }

    const std::wstring self = self_path();
    const std::string privilege = base_priority_privilege();
    const Read self_default = read_io(GetCurrentProcess());

    PROCESS_INFORMATION pi{};
    if (!start_sleeper(self, 20000, pi)) {
        std::fprintf(stderr, "t03_iopriority: could not start the sleeper (%lu)\n", GetLastError());
        std::printf("{\"spike\":\"t03_iopriority\",\"error\":\"could not start the sleeper\"}\n");
        return 2;
    }
    CloseHandle(pi.hThread);
    const Read child_default = read_io(pi.hProcess);

    std::vector<Row> rows;
    for (const Access& a : kAccess) {
        HANDLE h = pi.hProcess;
        DWORD open_error = 0;
        if (a.mask != 0) {
            h = OpenProcess(a.mask, FALSE, pi.dwProcessId);
            if (h == nullptr) open_error = GetLastError();
        }
        for (ULONG level = 0; level < kLevels; ++level) {
            Row r;
            r.access = a.name;
            r.level = level;
            if (h == nullptr) {
                r.opened = false;
                r.open_error = open_error;
            } else {
                r.set_status = set_io(h, level);
                r.same = read_io(h);
                r.full = read_io(pi.hProcess);
            }
            rows.push_back(r);
        }
        set_io(pi.hProcess, 2);  // back to normal before the next access mask
        if (a.mask != 0 && h != nullptr) CloseHandle(h);
    }

    // On itself, for comparison, and only the levels headroom would use; then restored.
    for (ULONG level = 0; level <= 2; ++level) {
        Row r;
        r.access = "self (GetCurrentProcess)";
        r.level = level;
        r.set_status = set_io(GetCurrentProcess(), level);
        r.same = read_io(GetCurrentProcess());
        r.full = r.same;
        rows.push_back(r);
    }
    set_io(GetCurrentProcess(), self_default.status == 0 ? self_default.value : 2);

    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);

    std::printf("T3 part one: I/O priority set on another process (quiet)\n");
    std::printf("  SeIncreaseBasePriorityPrivilege: %s\n", privilege.c_str());
    std::printf("  default I/O priority: this process %lu (%s, read %s), new child %lu (%s, read %s)\n\n",
                self_default.value, level_name(self_default.value), status_name(self_default.status),
                child_default.value, level_name(child_default.value), status_name(child_default.status));
    std::printf("  %-38s  %-9s  %-20s  %-28s  %s\n", "access", "level", "set", "read back, same handle",
                "read back, full handle");
    for (const Row& r : rows) {
        if (!r.opened) {
            std::printf("  %-38s  %-9s  OpenProcess failed (%lu)\n", r.access.c_str(), kLevelNames[r.level], r.open_error);
            continue;
        }
        char same[64], full[64];
        if (r.same.status == 0)
            std::snprintf(same, sizeof(same), "%lu %s", r.same.value, level_name(r.same.value));
        else
            std::snprintf(same, sizeof(same), "%s", status_name(r.same.status));
        std::snprintf(full, sizeof(full), "%lu %s", r.full.value, level_name(r.full.value));
        std::printf("  %-38s  %-9s  %-20s  %-28s  %s\n", r.access.c_str(), kLevelNames[r.level],
                    status_name(r.set_status), same, full);
    }
    std::printf("\n");

    std::string j = "{\"spike\":\"t03_iopriority\",\"privilege\":\"" + privilege + "\",\"default_self\":" +
                    std::to_string(self_default.value) + ",\"default_child\":" + std::to_string(child_default.value) +
                    ",\"rows\":[";
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        if (i) j += ",";
        j += "{\"access\":\"" + r.access + "\",\"level\":\"" + kLevelNames[r.level] + "\"";
        if (!r.opened) {
            j += ",\"open_error\":" + std::to_string(r.open_error) + "}";
            continue;
        }
        j += ",\"set\":\"" + hex32(r.set_status) + "\",\"set_name\":\"" + status_name(r.set_status) + "\"";
        j += ",\"read_same\":\"" + hex32(r.same.status) + "\",\"value_same\":" +
             (r.same.status == 0 ? std::to_string(r.same.value) : std::string("null"));
        j += ",\"value_full\":" + (r.full.status == 0 ? std::to_string(r.full.value) : std::string("null")) + "}";
    }
    j += "]}";
    std::printf("%s\n", j.c_str());
    return 0;
}
