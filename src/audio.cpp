// headroom · audio.cpp — see audio.h. Lifted from spikes/t08_focus.cpp.
#include "audio.h"

#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <algorithm>

namespace headroom {

bool Audio::start() {
    if (enumerator_ != nullptr) return true;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    com_ = SUCCEEDED(hr);  // S_FALSE (already initialised) also needs its CoUninitialize
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return false;
    enumerator_ = en;
    return true;
}

void Audio::stop() {
    if (enumerator_ != nullptr) {
        static_cast<IMMDeviceEnumerator*>(enumerator_)->Release();
        enumerator_ = nullptr;
    }
    if (com_) {
        CoUninitialize();
        com_ = false;
    }
}

bool Audio::active_pids(std::vector<DWORD>& out) {
    out.clear();
    auto* en = static_cast<IMMDeviceEnumerator*>(enumerator_);
    if (en == nullptr) return false;
    IMMDeviceCollection* devs = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &devs))) return false;
    UINT n = 0;
    devs->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(devs->Item(i, &d))) continue;
        IAudioSessionManager2* m = nullptr;
        if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&m)))) {
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(m->GetSessionEnumerator(&se))) {
                int count = 0;
                se->GetCount(&count);
                for (int j = 0; j < count; ++j) {
                    IAudioSessionControl* sc = nullptr;
                    if (FAILED(se->GetSession(j, &sc))) continue;
                    IAudioSessionControl2* sc2 = nullptr;
                    if (SUCCEEDED(sc->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&sc2)))) {
                        AudioSessionState st = AudioSessionStateInactive;
                        DWORD pid = 0;
                        if (sc2->IsSystemSoundsSession() != S_OK && SUCCEEDED(sc2->GetState(&st)) &&
                            st == AudioSessionStateActive && sc2->GetProcessId(&pid) == S_OK && pid != 0)
                            out.push_back(pid);
                        sc2->Release();
                    }
                    sc->Release();
                }
                se->Release();
            }
            m->Release();
        }
        d->Release();
    }
    devs->Release();
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return true;
}

void selftest_audio(Checks& c) {
    Audio a;
    const bool started = a.start();
    check(c, started, "audio: the endpoint enumerator starts");
    std::vector<DWORD> pids;
    check(c, started && a.active_pids(pids), "audio: the active sessions read (their number depends on the moment)");
    a.stop();
}

}  // namespace headroom
