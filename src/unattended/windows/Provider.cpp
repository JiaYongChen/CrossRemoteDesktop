// 仅提供系统登录窗口的只读预览。无登录磁贴、密码传递或自动提交。
#include "LocalProtocol.h"
#include "SignInWindow.h"

#include <credentialprovider.h>

#include <atomic>
#include <new>

namespace {
using namespace Unattended;
constexpr CLSID ProviderId{0xe2b0b0f2, 0xb052, 0x47f9, {0xb0,0x38,0xf4,0x6f,0xb0,0x63,0xa1,0xb9}};
std::atomic<long> objects{};

class Lifetime {
protected:
    Lifetime() { ++objects; }
    virtual ~Lifetime() { --objects; }
    ULONG add() { return ++refs; }
    ULONG drop() {
        const ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
private:
    std::atomic<ULONG> refs{1};
};

class Provider final : public ICredentialProvider, public ICredentialProviderSetUserArray, private Lifetime {
    CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario = CPUS_INVALID;
    ICredentialProviderEvents* events = nullptr;
    HWND window{};
    bool drawing = false;
    SignInWindow preview;

    // Timer on the advising apartment keeps COM callbacks on their owning thread.
    static void CALLBACK tick(HWND hwnd, UINT, UINT_PTR, DWORD) {
        auto* self = reinterpret_cast<Provider*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self || !self->events || self->drawing) return;
        self->AddRef();
        self->drawing = true;
        self->refresh();
        self->drawing = false;
        self->Release();
    }

    void refresh() {
        if (scenario != CPUS_LOGON && scenario != CPUS_UNLOCK_WORKSTATION) return;
        Request request;
        request.command = Command::Query;
        request.nonce = PreviewQuery;
        Reply info;
        if (Unattended::exchange(request, info, 200) && info.error == ERROR_MORE_DATA && info.nonce)
            preview.publish(info.nonce);
    }
public:
    ~Provider() override { UnAdvise(); }
    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(ICredentialProvider))
            *out = static_cast<ICredentialProvider*>(this);
        else if (iid == __uuidof(ICredentialProviderSetUserArray))
            *out = static_cast<ICredentialProviderSetUserArray*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return add(); }
    IFACEMETHODIMP_(ULONG) Release() override { return drop(); }
    IFACEMETHODIMP SetUserArray(ICredentialProviderUserArray*) override { return S_OK; }
    IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO usage, DWORD) override {
        preview.end();
        scenario = CPUS_INVALID;
        if (usage != CPUS_LOGON && usage != CPUS_UNLOCK_WORKSTATION) return E_NOTIMPL;
        scenario = usage;
        return S_OK;
    }
    IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override {
        return E_NOTIMPL;
    }
    IFACEMETHODIMP Advise(ICredentialProviderEvents* callback, UINT_PTR) override {
        UnAdvise();
        if (!callback) return E_POINTER;
        window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                 nullptr, nullptr, nullptr);
        if (!window) return E_FAIL;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        if (!SetTimer(window, 1, 750, tick)) { UnAdvise(); return E_FAIL; }
        preview.begin();
        events = callback;
        events->AddRef();
        return S_OK;
    }
    IFACEMETHODIMP UnAdvise() override {
        preview.end();
        if (window) {
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            KillTimer(window, 1);
            DestroyWindow(window);
            window = nullptr;
        }
        if (events) { auto* old = events; events = nullptr; old->Release(); }
        return S_OK;
    }
    IFACEMETHODIMP GetFieldDescriptorCount(DWORD* count) override {
        if (!count) return E_POINTER;
        *count = 0;
        return S_OK;
    }
    IFACEMETHODIMP GetFieldDescriptorAt(DWORD, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return E_INVALIDARG;
    }
    IFACEMETHODIMP GetCredentialCount(DWORD* count, DWORD* selected, BOOL* automatic) override {
        if (!count || !selected || !automatic) return E_POINTER;
        *count = 0;
        *selected = CREDENTIAL_PROVIDER_NO_DEFAULT;
        *automatic = FALSE;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialAt(DWORD, ICredentialProviderCredential** credential) override {
        if (!credential) return E_POINTER;
        *credential = nullptr;
        return E_INVALIDARG;
    }
};

class Factory final : public IClassFactory, private Lifetime {
public:
    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IClassFactory) return E_NOINTERFACE;
        *out = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return add(); }
    IFACEMETHODIMP_(ULONG) Release() override { return drop(); }
    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock) ++objects; else --objects;
        return S_OK;
    }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** out) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* provider = new(std::nothrow) Provider();
        if (!provider) return E_OUTOFMEMORY;
        HRESULT hr = provider->QueryInterface(iid, out);
        provider->Release();
        return hr;
    }
};
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out) {
    if (clsid != ProviderId) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new(std::nothrow) Factory();
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(iid, out);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() { return objects.load() ? S_FALSE : S_OK; }
