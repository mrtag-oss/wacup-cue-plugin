#pragma once

// Minimal binary-compatible Wasabi Dispatchable / waServiceFactory / svc_albumArtProvider
// host bridge verified against WACUP x86 and x64 (Winamp.dll & System\metadata.w5s).

#include "../sdk/Winamp/wa_ipc.h"

#include <windows.h>
#include <guiddef.h>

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
          factory_(guid, service_name, &provider_) {}

    // Idempotent: registers our svc_albumArtProvider with WACUP's Wasabi api_service.
    bool Register(HWND hwnd_winamp, void* service_hint) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (registered_) return true;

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

        // Acquire api_memmgr so buffers returned by GetAlbumArtData are allocated from Winamp's heap
        // and safely freed by metadata.w5s via Winamp!729 (sysFree).
        WasabiDispatchable* mm_factory = svc->GetServiceByGuid(GetMemMgrApiServiceGuid());
        if (!mm_factory) return false;

        WasabiApiMemMgr* mm = nullptr;
        {
            int global_lock = 1;
            void* params[1] = {&global_lock};
            if (!mm_factory->_dispatch(300, &mm, params, 1) || !mm) {
                return false;
            }
        }

        service_ = svc;
        memmgr_factory_ = mm_factory;
        memmgr_ = mm;

        svc->RegisterService(&factory_);
        registered_ = true;
        return true;
    }

    // Deregisters cleanly before DLL unload (Quit()).
    void Shutdown() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!registered_) return;
        registered_ = false;

        if (service_) {
            service_->DeregisterService(&factory_);
        }
        if (memmgr_factory_ && memmgr_) {
            void* ifc = memmgr_;
            void* params[1] = {&ifc};
            int dummy = 0;
            memmgr_factory_->_dispatch(310, &dummy, params, 1);
        }
        memmgr_ = nullptr;
        memmgr_factory_ = nullptr;
        service_ = nullptr;
    }

    bool IsRegistered() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return registered_;
    }

    // Exposed for unit testing raw Wasabi dispatch ABI.
    WasabiDispatchable* GetFactoryForTest() { return &factory_; }
    WasabiDispatchable* GetProviderForTest() { return &provider_; }
    void SetMemMgrForTest(WasabiApiMemMgr* mm) { memmgr_ = mm; }

private:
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
                    if (nparam >= 1 && params && params[0] && is_mine_) {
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
                    if (!s_reentrant && nparam >= 5 && params &&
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
        FactoryImpl(const GUID& guid, const char* name, ProviderImpl* provider)
            : guid_(guid), name_(name), provider_(provider) {}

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
                    if (retval) *reinterpret_cast<void**>(retval) = provider_;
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
        GUID guid_;
        const char* name_;
        ProviderImpl* provider_;
    };

    mutable std::mutex mtx_;
    bool registered_ = false;
    WasabiApiService* service_ = nullptr;
    WasabiDispatchable* memmgr_factory_ = nullptr;
    WasabiApiMemMgr* memmgr_ = nullptr;
    ProviderImpl provider_;
    FactoryImpl factory_;
};

} // namespace albumart
