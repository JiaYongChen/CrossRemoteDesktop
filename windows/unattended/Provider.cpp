// 仅在系统登录/解锁场景枚举。没有待处理的服务授权时不提供凭据。
#include "LocalProtocol.h"
#include "SignInWindow.h"

#include <credentialprovider.h>
#include <ntsecapi.h>
#include <shlwapi.h>
#include <wincred.h>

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

HRESULT package(ULONG& id) {
    HANDLE lsa{};
    if (LsaConnectUntrusted(&lsa)) return E_FAIL;
    char name[] = "Negotiate";
    LSA_STRING lookup{sizeof(name) - 1, sizeof(name), name};
    auto result = LsaLookupAuthenticationPackage(lsa, &lookup, &id);
    LsaDeregisterLogonProcess(lsa);
    return result ? E_FAIL : S_OK;
}

HRESULT pack(Reply& reply, CREDENTIAL_PROVIDER_USAGE_SCENARIO usage,
             CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION& serialized) {
    if (FAILED(package(serialized.ulAuthenticationPackage))) return E_FAIL;
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD length = ARRAYSIZE(computer);
    if (!GetComputerNameW(computer, &length)) return E_FAIL;
    wchar_t protectedPassword[1024]{};
    DWORD size = ARRAYSIZE(protectedPassword);
    CRED_PROTECTION_TYPE protection{};
    if (!CredProtectW(TRUE, reply.secret.password, static_cast<DWORD>(wcslen(reply.secret.password) + 1),
                      protectedPassword, &size, &protection)) {
        SecureZeroMemory(protectedPassword, sizeof(protectedPassword));
        return E_FAIL;
    }
    const auto total = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON)
        + (wcslen(computer) + wcslen(reply.account) + wcslen(protectedPassword)) * sizeof(wchar_t);
    auto* memory = static_cast<BYTE*>(CoTaskMemAlloc(total));
    if (!memory) {
        SecureZeroMemory(protectedPassword, sizeof(protectedPassword));
        return E_OUTOFMEMORY;
    }
    ZeroMemory(memory, total);
    auto* buffer = reinterpret_cast<KERB_INTERACTIVE_UNLOCK_LOGON*>(memory);
    auto& logon = buffer->Logon;
    logon.MessageType = usage == CPUS_UNLOCK_WORKSTATION ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    size_t offset = sizeof(*buffer);
    auto copy = [&](UNICODE_STRING& target, const wchar_t* text) {
        target.Length = target.MaximumLength = static_cast<USHORT>(wcslen(text) * sizeof(wchar_t));
        target.Buffer = reinterpret_cast<PWSTR>(offset);
        CopyMemory(memory + offset, text, target.Length);
        offset += target.Length;
    };
    copy(logon.LogonDomainName, computer);
    copy(logon.UserName, reply.account);
    copy(logon.Password, protectedPassword);
    SecureZeroMemory(protectedPassword, sizeof(protectedPassword));
    serialized.clsidCredentialProvider = ProviderId;
    serialized.cbSerialization = static_cast<ULONG>(total);
    serialized.rgbSerialization = memory;
    return S_OK;
}

class Credential final : public ICredentialProviderCredential2, private Lifetime {
    CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario;
    std::uint64_t nonce;
    wchar_t sid[192]{};
    bool submitted = false;

    void failed(Command reason = Command::Failed) const {
        Request request;
        request.command = reason;
        request.nonce = nonce;
        Reply reply;
        Unattended::exchange(request, reply);
    }
public:
    Credential(CREDENTIAL_PROVIDER_USAGE_SCENARIO usage, const Reply& info)
        : scenario(usage), nonce(info.nonce) { wcscpy_s(sid, info.sid); }

    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != __uuidof(ICredentialProviderCredential)
            && iid != __uuidof(ICredentialProviderCredential2)) return E_NOINTERFACE;
        *out = static_cast<ICredentialProviderCredential2*>(this);
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return add(); }
    IFACEMETHODIMP_(ULONG) Release() override { return drop(); }
    IFACEMETHODIMP GetUserSid(PWSTR* out) override { return SHStrDupW(sid, out); }
    IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents*) override { return S_OK; }
    IFACEMETHODIMP UnAdvise() override { return S_OK; }
    IFACEMETHODIMP SetSelected(BOOL* automatic) override { *automatic = FALSE; return S_OK; }
    IFACEMETHODIMP SetDeselected() override { return S_OK; }
    IFACEMETHODIMP GetFieldState(DWORD index, CREDENTIAL_PROVIDER_FIELD_STATE* state,
                                 CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* interactive) override {
        if (index) return E_INVALIDARG;
        *state = CPFS_DISPLAY_IN_SELECTED_TILE;
        *interactive = CPFIS_NONE;
        return S_OK;
    }
    IFACEMETHODIMP GetStringValue(DWORD index, PWSTR* text) override {
        return index ? E_INVALIDARG : SHStrDupW(L"UltraDesktop", text);
    }
    IFACEMETHODIMP GetBitmapValue(DWORD,HBITMAP*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCheckboxValue(DWORD,BOOL*,PWSTR*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetSubmitButtonValue(DWORD,DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueCount(DWORD,DWORD*,DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueAt(DWORD,DWORD,PWSTR*) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetStringValue(DWORD,PCWSTR) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetCheckboxValue(DWORD,BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD,DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }

    IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* result,
        CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* serialized, PWSTR* text,
        CREDENTIAL_PROVIDER_STATUS_ICON* icon) override {
        if (text) *text = nullptr;
        if (icon) *icon = CPSI_NONE;
        *serialized = {};
        *result = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        if (submitted) return S_OK;
        submitted = true;
        Request request;
        request.command = Command::Redeem;
        request.nonce = nonce;
        Reply reply;
        if (!Unattended::exchange(request, reply) || reply.error || reply.nonce != nonce
            || wcscmp(sid, reply.sid)) return S_OK;
        HRESULT hr = pack(reply, scenario, *serialized);
        if (FAILED(hr)) { failed(); return hr; }
        *result = CPGSR_RETURN_CREDENTIAL_FINISHED;
        return S_OK;
    }
    IFACEMETHODIMP ReportResult(NTSTATUS status, NTSTATUS substatus, PWSTR* text,
                                CREDENTIAL_PROVIDER_STATUS_ICON* icon) override {
        if (text) *text = nullptr;
        if (icon) *icon = CPSI_NONE;
        if (submitted) {
            if (status < 0) failed(loginFailure(static_cast<DWORD>(status), static_cast<DWORD>(substatus)));
            else if (status == 0) {
                Request request;
                request.command = Command::Succeeded;
                request.nonce = nonce;
                Reply reply;
                Unattended::exchange(request, reply);
            }
        }
        return S_OK;
    }
};

class Provider final : public ICredentialProvider, public ICredentialProviderSetUserArray, private Lifetime {
    CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario = CPUS_INVALID;
    ICredentialProviderEvents* events = nullptr;
    UINT_PTR context{};
    HWND window{};
    Reply available;
    bool enumerated = false;
    bool drawing = false;
    SignInWindow preview;

    // Timer on the advising apartment keeps COM callbacks on their owning thread.
    static void CALLBACK tick(HWND hwnd, UINT, UINT_PTR, DWORD) {
        auto* self = reinterpret_cast<Provider*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self || !self->events || self->drawing) return;
        self->AddRef();
        const auto old = self->available.nonce;
        self->refresh(true);
        if (old != self->available.nonce && self->events)
            self->events->CredentialsChanged(self->context);
        self->Release();
    }

    void refresh(bool periodic = false) {
        Request request;
        request.command = Command::Query;
        if (periodic && events && (scenario == CPUS_LOGON || scenario == CPUS_UNLOCK_WORKSTATION))
            request.nonce = PreviewQuery;
        Reply info;
        const bool received = Unattended::exchange(request, info, 200);
        if (received && request.nonce == PreviewQuery && info.error == ERROR_MORE_DATA && info.nonce) {
            drawing = true;
            preview.publish(info.nonce);
            drawing = false;
        }
        if (!received || info.error) info = {};
        if (available.nonce != info.nonce) enumerated = false;
        available = info;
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
    IFACEMETHODIMP Advise(ICredentialProviderEvents* callback, UINT_PTR cookie) override {
        UnAdvise();
        if (!callback) return E_POINTER;
        window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                 nullptr, nullptr, nullptr);
        if (!window) return E_FAIL;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        if (!SetTimer(window, 1, 750, tick)) { UnAdvise(); return E_FAIL; }
        context = cookie;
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
    IFACEMETHODIMP GetFieldDescriptorCount(DWORD* count) override { *count = 1; return S_OK; }
    IFACEMETHODIMP GetFieldDescriptorAt(DWORD index, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** out) override {
        *out = nullptr;
        if (index) return E_INVALIDARG;
        auto* field = static_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(
            CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
        if (!field) return E_OUTOFMEMORY;
        *field = {};
        field->cpft = CPFT_LARGE_TEXT;
        HRESULT hr = SHStrDupW(L"UltraDesktop", &field->pszLabel);
        if (FAILED(hr)) { CoTaskMemFree(field); return hr; }
        *out = field;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialCount(DWORD* count, DWORD* selected, BOOL* automatic) override {
        *count = 0;
        *selected = CREDENTIAL_PROVIDER_NO_DEFAULT;
        *automatic = FALSE;
        if (scenario == CPUS_INVALID) return S_OK;
        refresh();
        if (available.nonce) {
            *count = 1;
            *selected = 0;
            *automatic = !enumerated;
            enumerated = true;
        }
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialAt(DWORD index, ICredentialProviderCredential** credential) override {
        *credential = nullptr;
        if (index || !available.nonce || scenario == CPUS_INVALID) return E_INVALIDARG;
        *credential = new(std::nothrow) Credential(scenario, available);
        return *credential ? S_OK : E_OUTOFMEMORY;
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
