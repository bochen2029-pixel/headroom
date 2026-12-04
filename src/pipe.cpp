// headroom · pipe.cpp — see pipe.h.
#include "pipe.h"

#include <sddl.h>

#include <vector>

#include "flatjson.h"
#include "state.h"

namespace headroom {

namespace {

// "D:P(A;;GA;;;<this user's SID>)": that user, full access; nobody else; nothing inherited.
bool user_only_descriptor(PSECURITY_DESCRIPTOR& out) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    std::vector<uint8_t> buf(len);
    const bool ok = len != 0 && GetTokenInformation(tok, TokenUser, buf.data(), len, &len);
    CloseHandle(tok);
    if (!ok) return false;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &sid)) return false;
    const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &out, nullptr) != FALSE;
}

bool read_line(HANDLE h, std::string& out, size_t limit) {
    out.clear();
    char c = 0;
    DWORD got = 0;
    while (out.size() < limit) {
        if (!ReadFile(h, &c, 1, &got, nullptr) || got == 0) return false;
        if (c == '\n') return true;
        out += c;
    }
    return false;
}

bool write_all(HANDLE h, const std::string& s) {
    DWORD put = 0;
    return WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &put, nullptr) && put == s.size();
}

}  // namespace

HANDLE PipeServer::create_instance(bool first) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd_;
    sa.bInheritHandle = FALSE;
    return CreateNamedPipeW(name_.c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, &sa);
}

bool PipeServer::start(Handler h, std::string& err) {
    if (running_) return true;
    handler_ = std::move(h);
    name_ = pipe_name();
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!user_only_descriptor(sd)) {
        err = "could not build the pipe's security descriptor";
        return false;
    }
    sd_ = sd;
    const HANDLE first = create_instance(true);
    if (first == INVALID_HANDLE_VALUE) {
        err = "the pipe name is taken or cannot be created (error " + std::to_string(GetLastError()) + ")";
        LocalFree(sd_);
        sd_ = nullptr;
        return false;
    }
    stop_ = false;
    thread_ = std::thread([this, first] { loop(first); });
    running_ = true;
    return true;
}

void PipeServer::loop(HANDLE p) {
    for (;;) {
        const bool connected = ConnectNamedPipe(p, nullptr) != FALSE || GetLastError() == ERROR_PIPE_CONNECTED;
        if (stop_) {
            DisconnectNamedPipe(p);
            CloseHandle(p);
            return;
        }
        // The next instance listens before this one is served, so a caller never finds no pipe.
        const HANDLE next = create_instance(false);
        if (connected) {
            std::string req;
            io_begin(p);
            const bool asked = read_line(p, req, 65536);
            io_end();
            if (asked) {
                ULONG client = 0;
                GetNamedPipeClientProcessId(p, &client);
                const std::string answer = handler_(req, client) + "\n";  // never interrupted: only the I/O around it is
                io_begin(p);
                write_all(p, answer);
                FlushFileBuffers(p);  // waits for the client to read: the place a silent client holds this thread
                io_end();
            }
        }
        DisconnectNamedPipe(p);
        CloseHandle(p);
        if (next == INVALID_HANDLE_VALUE) return;
        p = next;
    }
}

void PipeServer::io_begin(HANDLE p) {
    std::lock_guard<std::mutex> g(io_mu_);
    io_handle_ = p;
    io_since_ = GetTickCount64();
}

void PipeServer::io_end() {
    std::lock_guard<std::mutex> g(io_mu_);
    io_handle_ = nullptr;
    io_since_ = 0;
}

// Under the lock the serving thread cannot leave its I/O and close the handle, so what is
// cancelled is that instance's I/O and nothing else's.
void PipeServer::unstick(DWORD older_than_ms) {
    std::lock_guard<std::mutex> g(io_mu_);
    if (io_handle_ == nullptr || GetTickCount64() - io_since_ < older_than_ms) return;
    CancelIoEx(io_handle_, nullptr);
}

void PipeServer::stop() {
    if (!running_) return;
    stop_ = true;
    // Unblock ConnectNamedPipe with a connection of our own.
    const HANDLE h = CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (thread_.joinable()) thread_.join();
    if (sd_ != nullptr) {
        LocalFree(sd_);
        sd_ = nullptr;
    }
    running_ = false;
}

Call pipe_call(const std::string& request, std::string& reply, DWORD timeout_ms) {
    reply.clear();
    const std::wstring name = pipe_name();
    // Two callers can both see the one listening instance; the one that loses gets ERROR_PIPE_BUSY
    // and waits for the next, until the timeout. Without that, of several `headroom run` started at
    // the same moment all but one would have run on their own (fail open) with a daemon right there.
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const DWORD left = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
        if (!WaitNamedPipeW(name.c_str(), left == 0 ? 1 : left))
            return GetLastError() == ERROR_FILE_NOT_FOUND ? Call::NoServer : Call::Failed;
        h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return Call::NoServer;
        if (e != ERROR_PIPE_BUSY || GetTickCount64() >= deadline) return Call::Failed;
    }
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // Every transfer is bounded by the timeout: a hung daemon must not hang the caller.
    const auto finish = [&](BOOL started, DWORD& n) -> bool {
        if (!started && GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(ov.hEvent, timeout_ms) != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            GetOverlappedResult(h, &ov, &n, TRUE);
            return false;
        }
        return GetOverlappedResult(h, &ov, &n, FALSE) != FALSE;
    };
    const std::string out = request + "\n";
    DWORD n = 0;
    ResetEvent(ov.hEvent);
    bool ok = finish(WriteFile(h, out.data(), static_cast<DWORD>(out.size()), nullptr, &ov), n) && n == out.size();
    char buf[4096];
    while (ok) {
        ResetEvent(ov.hEvent);
        if (!finish(ReadFile(h, buf, sizeof(buf), nullptr, &ov), n) || n == 0) {
            ok = false;
            break;
        }
        reply.append(buf, n);
        if (reply.back() == '\n') break;
    }
    CloseHandle(ov.hEvent);
    CloseHandle(h);
    if (!ok || reply.empty() || reply.back() != '\n') return Call::Failed;
    reply.pop_back();
    return Call::Ok;
}

void selftest_pipe(Checks& c) {
    wchar_t before[512] = {};
    const DWORD had = GetEnvironmentVariableW(L"HEADROOM_PIPE", before, 512);
    const std::wstring name = L"\\\\.\\pipe\\headroom-selftest-" + std::to_wstring(GetCurrentProcessId());
    SetEnvironmentVariableW(L"HEADROOM_PIPE", name.c_str());

    std::string reply;
    check(c, pipe_call("{}", reply, 200) == Call::NoServer, "pipe: with no server, a call says so at once");
    PipeServer server;
    std::string err;
    const bool started = server.start(
        [](const std::string& req, DWORD client) { return Line().s("echo", req).u("client", client).str(); }, err);
    check(c, started, "pipe: the server starts");
    PipeServer squatter;
    std::string err2;
    check(c, started && !squatter.start([](const std::string&, DWORD) { return std::string("{}"); }, err2),
          "pipe: a second server cannot take the same name");
    const std::string req = Line().s("op", "ping").str();
    Flat f;
    const bool answered = started && pipe_call(req, reply, 2000) == Call::Ok && Flat::parse(reply, f);
    check(c, answered && f.str("echo") == req, "pipe: one line in, one line out");
    check(c, answered && f.u64("client") == GetCurrentProcessId(), "pipe: the server knows the caller's PID");
    // A client that sends its request and then neither reads nor leaves: the serving thread sits in
    // the flush after its answer. Until that is cancelled, the next caller gets no answer.
    const HANDLE mute = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD sent = 0;
    const bool muted = mute != INVALID_HANDLE_VALUE && WriteFile(mute, "x\n", 2, &sent, nullptr) && sent == 2;
    Sleep(300);
    const bool held = muted && pipe_call(req, reply, 400) != Call::Ok;
    server.unstick(100);
    const bool freed = muted && pipe_call(req, reply, 2000) == Call::Ok;
    if (mute != INVALID_HANDLE_VALUE) CloseHandle(mute);
    check(c, held && freed, "pipe: a client that stops mid-call holds the serving thread only until it is unstuck");
    server.stop();
    check(c, pipe_call("{}", reply, 200) == Call::NoServer, "pipe: once stopped, it is gone");
    SetEnvironmentVariableW(L"HEADROOM_PIPE", had > 0 && had < 512 ? before : nullptr);
}

}  // namespace headroom
