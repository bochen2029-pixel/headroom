// headroom · autostart.cpp — see autostart.h.
#include "autostart.h"

#define SECURITY_WIN32
#include <objbase.h>
#include <security.h>
#include <taskschd.h>

#include <cstdio>
#include <string>
#include <vector>

namespace headroom {

namespace {

constexpr wchar_t kTask[] = L"headroom";

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (p != nullptr) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
};

struct Bstr {
    BSTR b;
    explicit Bstr(const std::wstring& s) : b(SysAllocStringLen(s.data(), static_cast<UINT>(s.size()))) {}
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    ~Bstr() { SysFreeString(b); }
    operator BSTR() const { return b; }
};

VARIANT none() {
    VARIANT v;
    VariantInit(&v);
    return v;
}

std::wstring exe_dir() {
    std::vector<wchar_t> b(32768);
    const DWORD n = GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size()));
    const std::wstring p(b.data(), n);
    const size_t slash = p.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
}

std::wstring current_user() {
    wchar_t b[512];
    ULONG n = 512;
    return GetUserNameExW(NameSamCompatible, b, &n) ? std::wstring(b, n) : std::wstring();
}

// The scheduler and its root folder. COM is up on the calling thread.
bool connect(Com<ITaskService>& svc, Com<ITaskFolder>& root) {
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&svc)))) return false;
    if (FAILED(svc->Connect(none(), none(), none(), none()))) return false;
    return SUCCEEDED(svc->GetFolder(Bstr(L"\\"), &root));
}

int refused(const char* what, HRESULT hr) {
    const bool denied = hr == E_ACCESSDENIED;
    std::fprintf(stderr, "headroom autostart: %s failed (0x%08lX)%s\n", what, static_cast<unsigned long>(hr),
                 denied ? ": run this from an elevated terminal" : "");
    return denied ? 4 : 2;
}

int turn_on(const std::wstring& name, bool disabled) {
    const std::wstring dir = exe_dir(), target = dir + L"\\headroomw.exe", user = current_user();
    if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::fprintf(stderr, "headroom autostart: %s is not there; build it first (build.bat)\n", utf8(target).c_str());
        return 2;
    }
    Com<ITaskService> svc;
    Com<ITaskFolder> root;
    if (!connect(svc, root)) {
        std::fprintf(stderr, "headroom autostart: the Task Scheduler does not answer\n");
        return 2;
    }
    Com<ITaskDefinition> def;
    HRESULT hr = svc->NewTask(0, &def);
    const char* at = "making the task";
    const auto step = [&](const char* what, HRESULT h) {
        if (SUCCEEDED(hr) && FAILED(h)) {
            hr = h;
            at = what;
        }
    };
    Com<IRegistrationInfo> info;
    Com<IPrincipal> who;
    Com<ITaskSettings> settings;
    Com<ITriggerCollection> triggers;
    Com<ITrigger> trigger;
    Com<ILogonTrigger> logon;
    Com<IActionCollection> actions;
    Com<IAction> action;
    Com<IExecAction> run;
    Com<IRegisteredTask> registered;
    if (SUCCEEDED(hr)) {
        step("its description", def->get_RegistrationInfo(&info));
        if (info.p != nullptr) {
            step("its description", info->put_Author(Bstr(L"headroom")));
            step("its description", info->put_Description(Bstr(
                L"Starts headroom, the foreground-first resource governor, at logon. Made by `headroom autostart on`; "
                L"`headroom autostart off` removes it.")));
        }
        step("its principal", def->get_Principal(&who));
        if (who.p != nullptr) {
            step("its principal", who->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN));
            step("its run level", who->put_RunLevel(TASK_RUNLEVEL_HIGHEST));
            if (!user.empty()) step("its user", who->put_UserId(Bstr(user)));
        }
        step("its settings", def->get_Settings(&settings));
        if (settings.p != nullptr) {
            step("its settings", settings->put_Enabled(disabled ? VARIANT_FALSE : VARIANT_TRUE));
            step("its settings", settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE));
            step("its settings", settings->put_StopIfGoingOnBatteries(VARIANT_FALSE));
            step("its time limit", settings->put_ExecutionTimeLimit(Bstr(L"PT0S")));  // none: a governor runs all day
            step("its settings", settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW));
            step("its priority", settings->put_Priority(4));  // Normal class, normal I/O and memory priority
            step("its restart", settings->put_RestartInterval(Bstr(L"PT1M")));
            step("its restart", settings->put_RestartCount(3));
        }
        step("its trigger", def->get_Triggers(&triggers));
        if (triggers.p != nullptr) step("its trigger", triggers->Create(TASK_TRIGGER_LOGON, &trigger));
        if (trigger.p != nullptr) step("its trigger", trigger->QueryInterface(IID_PPV_ARGS(&logon)));
        if (logon.p != nullptr) {
            if (!user.empty()) step("its trigger", logon->put_UserId(Bstr(user)));
            step("its trigger", logon->put_Delay(Bstr(L"PT5S")));  // the shell first
        }
        step("its action", def->get_Actions(&actions));
        if (actions.p != nullptr) step("its action", actions->Create(TASK_ACTION_EXEC, &action));
        if (action.p != nullptr) step("its action", action->QueryInterface(IID_PPV_ARGS(&run)));
        if (run.p != nullptr) {
            step("its action", run->put_Path(Bstr(target)));
            step("its action", run->put_Arguments(Bstr(L"daemon")));
            step("its action", run->put_WorkingDirectory(Bstr(dir)));
        }
    }
    if (SUCCEEDED(hr))
        step("registering it", root->RegisterTaskDefinition(Bstr(name), def.p, TASK_CREATE_OR_UPDATE, none(), none(),
                                                            TASK_LOGON_INTERACTIVE_TOKEN, none(), &registered));
    if (FAILED(hr)) return refused(at, hr);
    std::printf("autostart is %s: the scheduled task \"%s\" starts \"%s\" daemon at your logon, with the highest run level.\n"
                "It takes effect at the next logon; `headroom autostart off` removes it. Whether the daemon also demotes what it\n"
                "did not start is `act` in the config (`headroom config`).\n",
                disabled ? "registered but disabled" : "on", utf8(name).c_str(), utf8(target).c_str());
    return 0;
}

int turn_off(const std::wstring& name) {
    Com<ITaskService> svc;
    Com<ITaskFolder> root;
    if (!connect(svc, root)) {
        std::fprintf(stderr, "headroom autostart: the Task Scheduler does not answer\n");
        return 2;
    }
    const HRESULT hr = root->DeleteTask(Bstr(name), 0);
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        std::printf("autostart was already off: there is no scheduled task \"%s\"\n", utf8(name).c_str());
        return 0;
    }
    if (FAILED(hr)) return refused("removing the task", hr);
    std::printf("autostart is off: the scheduled task \"%s\" is removed. A daemon that is running keeps running;\n"
                "`headroom daemon --stop` ends it.\n",
                utf8(name).c_str());
    return 0;
}

int show(const std::wstring& name) {
    Com<ITaskService> svc;
    Com<ITaskFolder> root;
    if (!connect(svc, root)) {
        std::fprintf(stderr, "headroom autostart: the Task Scheduler does not answer\n");
        return 2;
    }
    Com<IRegisteredTask> task;
    if (FAILED(root->GetTask(Bstr(name), &task)) || task.p == nullptr) {
        std::printf("autostart is off: there is no scheduled task \"%s\"\n", utf8(name).c_str());
        return 0;
    }
    TASK_STATE state = TASK_STATE_UNKNOWN;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    LONG last = 0;
    task->get_State(&state);
    task->get_Enabled(&enabled);
    task->get_LastTaskResult(&last);
    std::wstring path, args;
    Com<ITaskDefinition> def;
    Com<IActionCollection> actions;
    Com<IAction> action;
    Com<IExecAction> run;
    if (SUCCEEDED(task->get_Definition(&def)) && SUCCEEDED(def->get_Actions(&actions)) && SUCCEEDED(actions->get_Item(1, &action)) &&
        SUCCEEDED(action->QueryInterface(IID_PPV_ARGS(&run)))) {
        BSTR b = nullptr;
        if (SUCCEEDED(run->get_Path(&b)) && b != nullptr) path = b;
        SysFreeString(b);
        b = nullptr;
        if (SUCCEEDED(run->get_Arguments(&b)) && b != nullptr) args = b;
        SysFreeString(b);
    }
    static const char* const states[] = {"unknown", "disabled", "queued", "ready", "running"};
    std::printf("autostart is %s: the scheduled task \"%s\" (%s) starts \"%s\" %s at your logon; last result 0x%08lX\n",
                enabled != VARIANT_FALSE ? "on" : "registered but disabled", utf8(name).c_str(),
                state >= 0 && state <= 4 ? states[state] : "unknown", utf8(path).c_str(), utf8(args).c_str(),
                static_cast<unsigned long>(last));
    return 0;
}

}  // namespace

int cmd_autostart(int argc, char** argv) {
    std::string verb;
    std::wstring name = kTask;
    bool disabled = false, bad = argc < 3;
    for (int i = 2; i < argc && !bad; ++i) {
        const std::string a = argv[i];
        if (a == "--name" && i + 1 < argc)
            name = wide(argv[++i]);
        else if (a == "--disabled")
            disabled = true;
        else if (verb.empty() && (a == "on" || a == "off" || a == "status"))
            verb = a;
        else
            bad = true;
    }
    if (bad || verb.empty() || name.empty()) {
        std::fputs("usage: headroom autostart on | off | status [--name TASK] [--disabled]\n"
                   "  on      register a scheduled task that starts `headroomw.exe daemon` at your logon, with the\n"
                   "          highest run level. Only this command creates it; `off` removes it.\n"
                   "  status  whether it is registered, and what it starts.\n"
                   "  --name and --disabled are for tests: another task name, registered but never run.\n",
                   stderr);
        return 1;
    }
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const int rc = verb == "on" ? turn_on(name, disabled) : verb == "off" ? turn_off(name) : show(name);
    if (SUCCEEDED(com)) CoUninitialize();
    return rc;
}

void selftest_autostart(Checks& c) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        Com<ITaskService> svc;
        Com<ITaskFolder> root;
        check(c, connect(svc, root), "autostart: the Task Scheduler answers (asked only; nothing is registered by the selftest)");
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace headroom
