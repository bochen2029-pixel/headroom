// headroom · pipe.h — the daemon's named pipe: one JSON line in, one JSON line out (spec §13.1).
//
// Only the user who runs the daemon may open it (a DACL with that user's SID and nothing else),
// remote clients are refused, and the server takes the first instance of the name so nobody can
// squat it. Every request is untrusted input (invariant 5): the handler validates it.
// A client never waits long: if the daemon does not answer within the timeout, the caller fails
// open (invariant 6).
#pragma once
#include "util.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace headroom {

class PipeServer {
public:
    using Handler = std::function<std::string(const std::string& request, DWORD client_pid)>;
    PipeServer() = default;
    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;
    ~PipeServer() { stop(); }

    bool start(Handler h, std::string& err);  // false if the name is taken or the pipe cannot be made
    void stop();

    // One thread serves one client at a time. A client that sends its request and then stops (one
    // that was suspended between its request and its read, say) would hold that thread in its
    // read, or in the flush after its answer, for good, and with it every later caller. Called
    // from another thread: if the serving thread has been in client I/O for longer than
    // `older_than_ms`, that I/O is cancelled and the client is dropped. The handler is never
    // interrupted, and no other handle's I/O can be hit.
    void unstick(DWORD older_than_ms);

private:
    HANDLE create_instance(bool first);
    void loop(HANDLE first);
    void io_begin(HANDLE p);
    void io_end();
    std::mutex io_mu_;
    HANDLE io_handle_ = nullptr;  // the pipe instance the serving thread is reading from or writing to; null outside that
    ULONGLONG io_since_ = 0;
    Handler handler_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::wstring name_;
    void* sd_ = nullptr;  // PSECURITY_DESCRIPTOR, freed with LocalFree
    bool running_ = false;
};

enum class Call { Ok, NoServer, Failed };

// Sends one request line and reads one reply line (without its newline).
Call pipe_call(const std::string& request, std::string& reply, DWORD timeout_ms = 2000);

void selftest_pipe(Checks& c);

}  // namespace headroom
