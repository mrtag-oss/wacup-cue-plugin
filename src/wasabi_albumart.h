#pragma once

// Minimal binary-compatible Wasabi Dispatchable / waServiceFactory / svc_albumArtProvider
// host bridge verified against WACUP x86 and x64 (Winamp.dll & System\metadata.w5s).

#include "../sdk/Winamp/wa_ipc.h"

#include <windows.h>
#include <guiddef.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace albumart {

#ifndef _WIN64
#define WASABI_THISCALL __attribute__((thiscall))
#else
#define WASABI_THISCALL
#endif

// Wasabi Dispatchable: vtable slot 0 MUST be _dispatch (no virtual destructor!).
struct WasabiDispatchable {
    virtual int WASABI_THISCALL _dispatch(int msg, void* retval, void** params, int nparam) = 0;
};

struct WasabiApiService : public WasabiDispatchable {
    int RegisterService(void* factory) {
        int ret = 0;
        void* params[1] = {&factory};
        _dispatch(10, &ret, params, 1);
        return ret;
    }
    int DeregisterService(void* factory) {
        int ret = 0;
        void* params[1] = {&factory};
        _dispatch(20, &ret, params, 1);
        return ret;
    }
    size_t GetNumServices(uint32_t svc_type) {
        size_t ret = 0;
        void* params[1] = {&svc_type};
        _dispatch(30, &ret, params, 1);
        return ret;
    }
    WasabiDispatchable* EnumService(uint32_t svc_type, size_t n) {
        WasabiDispatchable* ret = nullptr;
        void* params[2] = {&svc_type, &n};
        _dispatch(40, &ret, params, 2);
        return ret;
    }
    WasabiDispatchable* GetServiceByGuid(GUID guid) {
        WasabiDispatchable* ret = nullptr;
        void* params[1] = {&guid};
        _dispatch(50, &ret, params, 1);
        return ret;
    }
};

struct WasabiApiMemMgr : public WasabiDispatchable {
    void* SysMalloc(size_t size) {
        void* ret = nullptr;
        void* params[1] = {&size};
        if (_dispatch(0, &ret, params, 1)) return ret;
        return nullptr;
    }
    void SysFree(void* ptr) {
        void* params[1] = {&ptr};
        _dispatch(10, nullptr, params, 1);
    }
};

constexpr uint32_t kWaSvcAlbumArtProvider = 0x00616170u; // 'paa' (WaSvc::ALBUMARTPROVIDER)
constexpr int kAlbumArtProviderTypeEmbedded = 0;
constexpr int kAlbumArtSuccess = 0;
constexpr int kAlbumArtFailure = 1;

// Verified in both x86 and x64 WACUP Winamp.dll:
// {000CF46E-4DF6-4A43-BBE7-40E7A3EA02ED}
inline GUID GetMemMgrApiServiceGuid() {
    static const GUID kGuid = {
        0x000cf46e, 0x4df6, 0x4a43, {0xbb, 0xe7, 0x40, 0xe7, 0xa3, 0xea, 0x02, 0xed}
    };
    return kGuid;
}

class WasabiAlbumArtHost {
public:
    using IsMineFn = bool (*)(const wchar_t* filename);
    using GetArtFn = bool (*)(const wchar_t* filename,
                              const wchar_t* type,
                              std::vector<uint8_t>& out_bytes,
                              std::wstring& out_ext);

    WasabiAlbumArtHost(const GUID& guid, const char* service_name, IsMineFn is_mine, GetArtFn get_art)
        : provider_(this, is_mine, get_art),
          factory_(this, guid, service_name, &provider_) {}

    // Idempotent: registers our svc_albumArtProvider with WACUP's Wasabi api_service.
    bool Register(HWND hwnd_winamp, void* service_hint) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (registered_) return true;
        }

        // Resolve api_service outside mtx_ to avoid SendMessageW-under-lock deadlocks.
        WasabiApiService* svc = nullptr;
        if (reinterpret_cast<uintptr_t>(service_hint) > 0x10000u) {
            svc = reinterpret_cast<WasabiApiService*>(service_hint);
        } else if (hwnd_winamp && IsWindow(hwnd_winamp)) {
            LRESULT res = SendMessageW(hwnd_winamp, WM_WA_IPC, 0, IPC_GET_API_SERVICE);
            if (static_cast<uintptr_t>(res) > 0x10000u) {
                svc = reinterpret_cast<WasabiApiService*>(res);
            }
        }
        if (!svc) return false;

        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (registered_) return true;
            if (registering_) return false;
            registering_ = true;
        }

        // Acquire api_memmgr outside mtx_ so buffers returned by GetAlbumArtData are allocated
        // from Winamp's heap and safely freed by metadata.w5s via Winamp!729 (sysFree).
        WasabiDispatchable* mm_factory = svc->GetServiceByGuid(GetMemMgrApiServiceGuid());
        WasabiApiMemMgr* mm = nullptr;
        if (mm_factory) {
            int global_lock = 1;
            void* params[1] = {&global_lock};
            if (!mm_factory->_dispatch(300, &mm, params, 1)) {
                mm = nullptr;
            }
        }
        if (!mm_factory || !mm) {
            std::lock_guard<std::mutex> lock(mtx_);
            registering_ = false;
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mtx_);
            service_ = svc;
            memmgr_factory_ = mm_factory;
            memmgr_ = mm;
            accepting_.store(true, std::memory_order_release);
            registered_ = true;
        }

        // Register outside mtx_ to avoid ABBA lock-order inversion with Wasabi internal locks.
        svc->RegisterService(&factory_);

        bool cancelled_mid_register = false;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            registering_ = false;
            cancelled_mid_register = !registered_;
        }
        if (cancelled_mid_register) {
            svc->DeregisterService(&factory_);
            return false;
        }
        return true;
    }

    // Deregisters cleanly before DLL unload (Quit()), draining any in-flight worker calls first.
    void Shutdown() {
        WasabiApiService* svc = nullptr;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            accepting_.store(false, std::memory_order_release);
            if (!registered_) return;
            registered_ = false;
            svc = service_;
        }

        std::atomic_thread_fence(std::memory_order_seq_cst);

        // Deregister outside drain_mtx_ and mtx_ to avoid ABBA deadlock with Wasabi internal locks.
        if (svc) {
            svc->DeregisterService(&factory_);
        }

        {
            std::unique_lock<std::mutex> drain_lock(drain_mtx_);
            drain_cv_.wait(drain_lock, [this]() {
                return active_calls_.load(std::memory_order_acquire) == 0;
            });
        }

        WasabiDispatchable* mm_factory = nullptr;
        WasabiApiMemMgr* mm = nullptr;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!registered_) {
                mm_factory = memmgr_factory_;
                mm = memmgr_;
                memmgr_ = nullptr;
                memmgr_factory_ = nullptr;
                service_ = nullptr;
            }
        }

        if (mm_factory && mm) {
            void* ifc = mm;
            void* params[1] = {&ifc};
            int dummy = 0;
            mm_factory->_dispatch(310, &dummy, params, 1);
        }
    }

    bool IsRegistered() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return registered_;
    }

    bool IsAccepting() const {
        return accepting_.load(std::memory_order_acquire);
    }

    // Exposed for unit testing raw Wasabi dispatch ABI.
    WasabiDispatchable* GetFactoryForTest() { return &factory_; }
    WasabiDispatchable* GetProviderForTest() { return &provider_; }
    void SetMemMgrForTest(WasabiApiMemMgr* mm) {
        std::lock_guard<std::mutex> lock(mtx_);
        memmgr_ = mm;
        accepting_.store(true, std::memory_order_release);
    }

private:
    class ScopedActiveCall {
    public:
        explicit ScopedActiveCall(WasabiAlbumArtHost* host) : host_(host) {
            if (!host_) return;
            host_->active_calls_.fetch_add(1, std::memory_order_acq_rel);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (host_->accepting_.load(std::memory_order_acquire)) {
                accepted_ = true;
            } else {
                Release();
            }
        }
        ~ScopedActiveCall() {
            Release();
        }
        ScopedActiveCall(const ScopedActiveCall&) = delete;
        ScopedActiveCall& operator=(const ScopedActiveCall&) = delete;

        bool Accepted() const { return accepted_; }

    private:
        void Release() {
            if (!host_) return;
            WasabiAlbumArtHost* h = host_;
            host_ = nullptr;
            if (h->active_calls_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(h->drain_mtx_);
                h->drain_cv_.notify_all();
            }
        }

        WasabiAlbumArtHost* host_ = nullptr;
        bool accepted_ = false;
    };

    void* AllocViaMemMgr(size_t bytes) const {
        if (!memmgr_ || bytes == 0) return nullptr;
        return memmgr_->SysMalloc(bytes);
    }

    class ProviderImpl final : public WasabiDispatchable {
    public:
        ProviderImpl(WasabiAlbumArtHost* host, IsMineFn is_mine, GetArtFn get_art)
            : host_(host), is_mine_(is_mine), get_art_(get_art) {}

        int WASABI_THISCALL _dispatch(int msg, void* retval, void** params, int nparam) override {
            switch (msg) {
                case 0: // ProviderType() -> int
                    if (retval) *reinterpret_cast<int*>(retval) = kAlbumArtProviderTypeEmbedded;
                    return 1;

                case 20: { // IsMine(const wchar_t* filename) -> bool (uint8_t)
                    bool mine = false;
                    ScopedActiveCall call_guard(host_);
                    if (call_guard.Accepted() && nparam >= 1 && params && params[0] && is_mine_) {
                        const wchar_t* fn = *reinterpret_cast<const wchar_t* const*>(params[0]);
                        if (fn && fn[0]) {
                            mine = is_mine_(fn);
                        }
                    }
                    if (retval) *reinterpret_cast<uint8_t*>(retval) = mine ? 1u : 0u;
                    return 1;
                }

                case 10: { // GetAlbumArtData(filename, type, bits, len, mimeType) -> int (0=success, 1=fail)
                    int status = kAlbumArtFailure;
                    static thread_local bool s_reentrant = false;
                    ScopedActiveCall call_guard(host_);
                    if (call_guard.Accepted() && !s_reentrant && nparam >= 5 && params &&
                        params[0] && params[2] && params[3] && get_art_) {
                        struct ReentrancyGuard {
                            bool& flag;
                            explicit ReentrancyGuard(bool& f) : flag(f) { flag = true; }
                            ~ReentrancyGuard() { flag = false; }
                        } guard(s_reentrant);

                        const wchar_t* fn = *reinterpret_cast<const wchar_t* const*>(params[0]);
                        const wchar_t* type = params[1] ? *reinterpret_cast<const wchar_t* const*>(params[1]) : nullptr;
                        void** out_bits = *reinterpret_cast<void***>(params[2]);
                        size_t* out_len = *reinterpret_cast<size_t**>(params[3]);
                        wchar_t** out_mime = params[4] ? *reinterpret_cast<wchar_t***>(params[4]) : nullptr;

                        const bool wants_cover =
                            (!type || !type[0] || _wcsicmp(type, L"cover") == 0 || _wcsicmp(type, L"front") == 0);

                        if (wants_cover && fn && fn[0] && out_bits && out_len) {
                            *out_bits = nullptr;
                            *out_len = 0;
                            if (out_mime) *out_mime = nullptr;

                            std::vector<uint8_t> bytes;
                            std::wstring ext;
                            if (get_art_(fn, type, bytes, ext) && !bytes.empty()) {
                                void* mem = host_->AllocViaMemMgr(bytes.size());
                                if (mem) {
                                    std::memcpy(mem, bytes.data(), bytes.size());
                                    *out_bits = mem;
                                    *out_len = bytes.size();
                                    if (out_mime && !ext.empty()) {
                                        size_t mbytes = (ext.size() + 1) * sizeof(wchar_t);
                                        wchar_t* mbuf = static_cast<wchar_t*>(host_->AllocViaMemMgr(mbytes));
                                        if (mbuf) {
                                            std::memcpy(mbuf, ext.c_str(), mbytes);
                                            *out_mime = mbuf;
                                        }
                                    }
                                    status = kAlbumArtSuccess;
                                }
                            }
                        }
                    }
                    if (retval) *reinterpret_cast<int*>(retval) = status;
                    return 1;
                }

                case 30: // SetAlbumArtData -> failure (read-only)
                case 40: // DeleteAlbumArt -> failure (read-only)
                    if (retval) *reinterpret_cast<int*>(retval) = kAlbumArtFailure;
                    return 1;

                default:
                    return 0;
            }
        }

    private:
        WasabiAlbumArtHost* host_;
        IsMineFn is_mine_;
        GetArtFn get_art_;
    };

    class FactoryImpl final : public WasabiDispatchable {
    public:
        FactoryImpl(WasabiAlbumArtHost* host, const GUID& guid, const char* name, ProviderImpl* provider)
            : host_(host), guid_(guid), name_(name), provider_(provider) {}

        int WASABI_THISCALL _dispatch(int msg, void* retval, void** /*params*/, int /*nparam*/) override {
            switch (msg) {
                case 100: // getServiceType() -> FOURCC
                    if (retval) *reinterpret_cast<uint32_t*>(retval) = kWaSvcAlbumArtProvider;
                    return 1;
                case 200: // getServiceName() -> const char*
                    if (retval) *reinterpret_cast<const char**>(retval) = name_;
                    return 1;
                case 210: // getGuid() -> GUID
                    if (retval) *reinterpret_cast<GUID*>(retval) = guid_;
                    return 1;
                case 300: // getInterface(int global_lock = 1) -> void*
                    if (retval) {
                        *reinterpret_cast<void**>(retval) =
                            (host_ && host_->IsAccepting()) ? static_cast<void*>(provider_) : nullptr;
                    }
                    return 1;
                case 310: // releaseInterface(void* ifc) -> int
                    if (retval) *reinterpret_cast<int*>(retval) = 1;
                    return 1;
                case 400: // getTestString() -> const char*
                    if (retval) *reinterpret_cast<const char**>(retval) = nullptr;
                    return 1;
                case 500: // serviceNotify(msg, p1, p2) -> int
                    if (retval) *reinterpret_cast<int*>(retval) = 1;
                    return 1;
                case 600: // supportNonLockingGetInterface() -> int
                    if (retval) *reinterpret_cast<int*>(retval) = 1;
                    return 1;
                case 700: // getServiceId() -> int
                    if (retval) *reinterpret_cast<int*>(retval) = 0;
                    return 1;
                default:
                    return 0;
            }
        }

    private:
        WasabiAlbumArtHost* host_;
        GUID guid_;
        const char* name_;
        ProviderImpl* provider_;
    };

    mutable std::mutex mtx_;
    std::atomic<bool> accepting_{false};
    std::atomic<int> active_calls_{0};
    std::mutex drain_mtx_;
    std::condition_variable drain_cv_;
    bool registered_ = false;
    bool registering_ = false;
    WasabiApiService* service_ = nullptr;
    WasabiDispatchable* memmgr_factory_ = nullptr;
    WasabiApiMemMgr* memmgr_ = nullptr;
    ProviderImpl provider_;
    FactoryImpl factory_;
};

} // namespace albumart
