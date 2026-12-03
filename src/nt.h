// headroom · nt.h — the one module that calls ntdll. Spec §16.3: native calls live behind one
// module and each brings a self-test. The entry points are resolved at run time, so the build
// needs no ntdll.lib.
//
// Measured on the target machine (docs/CLAIMS.md): the process table's fields agree with the
// documented per-process calls (A3) and one call costs about 18 ms of CPU with about 500
// processes (F21); I/O priority can be set on another process at very low, low and normal with
// PROCESS_SET_INFORMATION and read back with PROCESS_QUERY_LIMITED_INFORMATION (T3).
#pragma once
#include "util.h"

#include <winternl.h>

#include <cstdint>
#include <string>
#include <vector>

namespace headroom::nt {

// One entry of SystemProcessInformation (information class 5), laid out as the community headers
// give it. winternl.h names only some of these fields and calls the rest Reserved; nt.cpp pins
// the named ones to it with static_asserts. Each entry is followed by its threads' records, which
// NextEntryOffset steps over.
struct ProcessEntry {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    HANDLE InheritedFromUniqueProcessId;
    ULONG HandleCount;
    ULONG SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize;
    SIZE_T VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivatePageCount;
    LARGE_INTEGER ReadOperationCount;
    LARGE_INTEGER WriteOperationCount;
    LARGE_INTEGER OtherOperationCount;
    LARGE_INTEGER ReadTransferCount;
    LARGE_INTEGER WriteTransferCount;
    LARGE_INTEGER OtherTransferCount;
};

inline DWORD pid_of(HANDLE h) { return static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(h)); }

// True when every thread of the process is waiting for the reason Suspended: the scheduler's view,
// read from the table at no extra cost. A thread created suspended enters that wait when the
// scheduler first runs it; in 60 handshakes on 2026-11-27 it always had by the time the daemon
// looked (4.7 ms or more after creation). held_suspended() is the exact test, by suspend count.
// The threads' records follow each entry; winternl.h names their state fields. `end` is where
// this entry's records stop (the next entry, or the buffer's end).
inline bool all_threads_suspended(const ProcessEntry& e, const uint8_t* end) {
    constexpr ULONG kWaiting = 5, kSuspended = 5;  // KTHREAD_STATE Waiting, KWAIT_REASON Suspended
    const auto* t = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(reinterpret_cast<const uint8_t*>(&e) + sizeof(ProcessEntry));
    if (e.NumberOfThreads == 0) return false;
    for (ULONG i = 0; i < e.NumberOfThreads; ++i, ++t) {
        if (reinterpret_cast<const uint8_t*>(t + 1) > end) return false;
        if (t->ThreadState != kWaiting || t->WaitReason != kSuspended) return false;
    }
    return true;
}

// Resolves the entry points; false when one is missing. Every call below calls it first.
bool init();

// The whole process table in one call. `buf` grows as needed and is meant to be reused.
bool process_table(std::vector<uint8_t>& buf);

// Calls f(const ProcessEntry&) for each entry of a table process_table() filled.
template <class F>
void for_each_process(const std::vector<uint8_t>& buf, F&& f) {
    if (buf.size() < sizeof(ProcessEntry)) return;
    size_t off = 0;
    for (;;) {
        const auto* e = reinterpret_cast<const ProcessEntry*>(buf.data() + off);
        f(*e);
        if (e->NextEntryOffset == 0) break;
        off += e->NextEntryOffset;
        if (off + sizeof(ProcessEntry) > buf.size()) break;
    }
}

// A process's command line. Needs only PROCESS_QUERY_LIMITED_INFORMATION (no memory read).
bool command_line(HANDLE process, std::wstring& out);

// A process's I/O priority (IO_PRIORITY_HINT: 0 very low, 1 low, 2 normal, 3 high).
bool io_priority(HANDLE process, ULONG& out);

// Sets it. Returns the NTSTATUS: 0 on success. Needs PROCESS_SET_INFORMATION.
long set_io_priority(HANDLE process, ULONG level);

// A thread's suspend count (ThreadSuspendCount, Windows 8.1 and later). Needs
// THREAD_QUERY_LIMITED_INFORMATION.
bool suspend_count(HANDLE thread, ULONG& out);

// Suspends or resumes every thread of a process (NtSuspendProcess, NtResumeProcess). Returns the
// NTSTATUS: 0 on success. Needs PROCESS_SUSPEND_RESUME. Suspends count (T9): each raises every
// thread's count by one and takes one resume to undo, so the only caller is freeze.cpp, which
// keeps the ledger that makes it once each (D20).
long suspend_process(HANDLE process);
long resume_process(HANDLE process);

// The exact test: every thread of the entry either waits for the reason Suspended or has a suspend
// count of at least one. It opens only a thread the scheduler's view does not already settle, so
// it usually costs nothing; it is for one process (a run request's), never for the whole table.
bool held_suspended(const ProcessEntry& e, const uint8_t* end);

void selftest(Checks& c);

}  // namespace headroom::nt
