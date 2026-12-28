#pragma once

// Private core helper: scoped COM + Media Foundation initialization for worker
// threads (media analysis cache, timeline export). Tolerates RPC_E_CHANGED_MODE
// (the thread already runs COM in another apartment) exactly like the v0.7
// preview scrub decoder, so MF objects still work from UI/STA threads.
// Not part of the public mortalsc API; include after <windows.h>.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>

namespace mortalsc {

class ScopedMfInit {
public:
    ScopedMfInit() {
        comHr_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comInited_ = SUCCEEDED(comHr_);
        if (!comInited_ && comHr_ != RPC_E_CHANGED_MODE) {
            // COM unusable on this thread: do not start MF either.
            mfHr_ = E_FAIL;
            return;
        }
        mfHr_ = MFStartup(MF_VERSION);
        mfStarted_ = SUCCEEDED(mfHr_);
    }

    ~ScopedMfInit() {
        if (mfStarted_) {
            MFShutdown();
        }
        if (comInited_) {
            CoUninitialize();
        }
    }

    ScopedMfInit(const ScopedMfInit&) = delete;
    ScopedMfInit& operator=(const ScopedMfInit&) = delete;

    // True when COM is usable on this thread (freshly initialized or already
    // initialized in a different apartment).
    bool ComOk() const noexcept { return comInited_ || comHr_ == RPC_E_CHANGED_MODE; }
    HRESULT ComHresult() const noexcept { return comHr_; }
    bool MfStarted() const noexcept { return mfStarted_; }
    // HRESULT returned by MFStartup (E_FAIL when COM could not be initialized).
    HRESULT MfHresult() const noexcept { return mfHr_; }

private:
    HRESULT comHr_ = E_PENDING;
    HRESULT mfHr_ = E_PENDING;
    bool comInited_ = false;
    bool mfStarted_ = false;
};

} // namespace mortalsc
