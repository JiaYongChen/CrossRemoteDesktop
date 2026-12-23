#include "common/ServicePolicy.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace Native;
using namespace Native::ServicePolicy;

const wstring fixed = LR"(C:\Program Files\UltraDesktop-Service)";
const ServiceInput fresh{LR"(E:\Program Files\UltraDesktop)", fixed, wstring(48, L'1'), wstring(64, L'2'),
                         wstring(64, L'3'), wstring(64, L'4'), L"5.0.0.1065", L"1.0.0", {}, false, false};

Registration installed()
{
    return {true, installedPreview(fresh), wstring(64, L'9'), image(fresh), L"LocalSystem", SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
            SERVICE_RUNNING, approved(fresh)};
}

// In-memory adapter only. No SCM, filesystem, registry or IPC calls.
struct Mock {
    ServiceInput input = fresh;
    Registration state;
    bool held{}, unhealthy{}, busy{}, failRemoval{}, startedUnderLock{};
    bool developmentGrant{}, pendingMove{}, releasing{}, committedUnderLock{};
    wstring survivingFile;
    unsigned changes{}, previewWrites{};
    char failAt{};
    explicit Mock(bool previous = false, bool uninstall = false)
    {
        input.managed = previous;
        input.uninstall = uninstall;
        if (previous) state = installed();
    }
    Registration snapshot() const { return state; }
    void verifyRemnant(const wstring& path, bool deployed) const
    {
        if (developmentGrant) fail(L"development", ERROR_ALREADY_EXISTS);
        if (pendingMove) fail(L"pending", ERROR_BUSY);
        checkRetiredFiles(input, path.substr(0, path.rfind(L'\\')), deployed,
                          [&](const wstring& file) { return InstallPath::same(file, survivingFile); });
    }
    void setStart(DWORD mode) { ++changes; state.start = mode; }
    void stop()
    {
        ++changes;
        state.state = SERVICE_STOPPED;
        if (failAt == 'G') state.grantDigest.assign(64, L'a');
    }
    void lock()
    {
        if (busy || held) fail(L"busy", ERROR_BUSY);
        held = true;
    }
    void prepareUnlock()
    {
        if (!held || failAt == 'u') fail(L"marker", ERROR_INVALID_STATE);
        releasing = true;
    }
    void unlock() { held = releasing = false; }
    void create()
    {
        state.service = true;
        state.image = image(input);
        state.account = L"LocalSystem";
        state.type = SERVICE_WIN32_OWN_PROCESS;
        state.state = SERVICE_STOPPED;
        state.start = SERVICE_DISABLED;
    }
    void approve(const Approval& approval) { state.approval = approval; }
    struct Batch {
        Mock& owner;
        Preview pending = owner.state.preview;
        bool hasClass = pending.com.has_value();
        Preview current() const { return pending; }
        void step(char which) const { if (owner.failAt == which) fail(L"interrupted", ERROR_ACCESS_DENIED); }
        void removeProvider() { step('P'); pending.provider = false; }
        void removeServer() { step('S'); pending.com.reset(); }
        void removeClass() { step('C'); hasClass = false; }
        void addClass() { step('c'); hasClass = true; }
        void addServer(const ComServer& server) { step('s'); pending.com = server; }
        void replaceServer(const ComServer& server)
        {
            pending.com->path = server.path;
            step('r');
            pending.com->model = server.model;
        }
        void addProvider() { step('p'); pending.provider = true; }
        void commit()
        {
            owner.committedUnderLock = owner.held && owner.releasing;
            step('X');
            if (hasClass != pending.com.has_value()) fail(L"partial CLSID");
            if (owner.state.preview != pending) {
                owner.state.preview = pending;
                ++owner.previewWrites;
            }
        }
    };
    void provide(Preview from, Preview to)
    {
        Batch batch{*this};
        updatePreview(batch, from, to);
    }
    void start(bool probe)
    {
        if (!state.service || state.start == SERVICE_DISABLED) fail(L"disabled");
        state.state = SERVICE_RUNNING;
        if (probe) {
            startedUnderLock = held;
            if (unhealthy) fail(L"unhealthy", ERROR_NOT_READY);
        } else if (held) fail(L"update lock still held");
    }
    wstring currentGrant() const { return state.grantDigest; }
    void remove(const wstring* expected)
    {
        const auto saved = currentGrant();
        if (expected) {
            checkGrant(*expected, currentGrant());
            state.grantDigest.clear();
        }
        if (failRemoval) {
            if (failAt == 'R') state.grantDigest.assign(64, L'b');
            if (expected && !expected->empty()) {
                checkGrant({}, currentGrant());
                state.grantDigest = saved;
            }
            fail(L"cannot remove", ERROR_ACCESS_DENIED);
        }
        const auto preview = state.preview;
        state = {};
        state.preview = preview;
        if (!expected) state.grantDigest = saved;
    }
};

bool rejects(auto action, DWORD expected = 0)
{
    try { action(); }
    catch (const Error& error) { return !expected || expected == error.code; }
    return false;
}

bool blockedBeforeChanges(Mock machine)
{
    Transaction tx;
    const auto initial = machine.state;
    if (!rejects([&] { tx.prepare(machine, fixed); })) return false;
    tx.stopNew(machine);
    tx.rollback(machine);
    return machine.changes == 0 && !machine.held && machine.state == initial;
}

#define CHECK(condition) do { if (!(condition)) { std::cerr << "failed at " << __LINE__ << '\n'; return 1; } } while (false)
int testPreviewRepair()
{
    const wstring legacy = LR"(C:\Program Files\UltraDesktop Unattended)";
    const wstring former = LR"(C:\Program Files\UltraDesktop)";
    const Preview orphan{ComServer{previewDll(legacy), L"apartment"}, true};
    for (const auto& root : {legacy, former, fresh.app, fixed}) {
        Mock m;
        m.state.preview = {ComServer{previewDll(root), L"apartment"}, root != former};
        const auto untouched = m.state.preview;
        std::vector<wstring> details;
        m.input.log = [&](const wstring& line) { details.push_back(line); };
        Transaction tx;
        tx.prepare(m, fixed);
        if (root == fixed) m.survivingFile = previewDll(fixed); // staged by us
        tx.apply(m);
        CHECK(m.state.preview == untouched && m.previewWrites == 0 && m.startedUnderLock);
        tx.commit(m);
        CHECK(m.state.preview == installedPreview(fresh) && m.previewWrites == 1 && !m.held);
        CHECK(m.committedUnderLock);
        CHECK(details.back() == L"已修复旧版登录预览组件注册");
    }
    for (const auto* name : {L"\\UltraDesktopCredentialProvider.dll", L"\\UltraDesktopCredentialProvider.dll.pending",
                             L"\\UltraDesktopService.exe", L"\\UltraDesktopAgent.exe", L"\\.update.lock"}) {
        Mock m;
        m.state.preview = orphan;
        m.survivingFile = legacy + name;
        CHECK(blockedBeforeChanges(m));
    }
    for (const auto* root : {LR"(C:\Program Files\UltraDesktop Development)", LR"(D:\Other\UltraDesktop)",
                             LR"(C:\Program Files\UltraDesktop\..\UltraDesktop)", LR"(\\host\share)"}) {
        Mock m;
        m.state.preview = Preview{ComServer{previewDll(root), L"Apartment"}, true};
        CHECK(blockedBeforeChanges(m));
    }
    for (const char reason : {'s', 'g', 'd', 'q', 'a', 'n', 'm', 'f', 't'}) {
        Mock m(reason == 's');
        m.state.preview = orphan;
        if (reason == 'g') m.state.grantDigest.assign(64, L'4');
        if (reason == 'd') m.developmentGrant = true;
        if (reason == 'q') m.pendingMove = true;
        if (reason == 'a') m.state.preview = {ComServer{previewDll(fresh.app), L"Apartment"}, false};
        if (reason == 'n') {
            m.input.app = LR"(E:\Custom)";
            m.state.preview.com->path = previewDll(m.input.app);
        }
        if (reason == 'm') m.state.preview.com->model = L"Both";
        if (reason == 'f') {
            m.survivingFile = previewDll(fixed);
            m.state.preview = installedPreview(fresh);
        }
        if (reason == 't') m.state.preview.com->path += L".other";
        CHECK(blockedBeforeChanges(m));
    }
    for (const bool wrongPath : {true, false}) {
        Mock m;
        m.state.preview = orphan;
        if (wrongPath) m.state.preview.com->path = LR"(E:\Unknown.dll)";
        else m.state.preview.com->model = L"Free";
        Transaction tx;
        try { tx.prepare(m, fixed); return 1; }
        catch (const Error& e) {
            CHECK(e.code == ERROR_INVALID_DATA);
            CHECK(e.message.find(wrongPath ? L"注册路径" : L"线程模型") != wstring::npos);
            CHECK(e.message.find(m.state.preview.com->path) != wstring::npos);
        }
    }
    for (const char change : {'p', 'm', 'f', 'a'}) {
        Mock m;
        m.state.preview = orphan;
        Transaction tx;
        tx.prepare(m, fixed);
        if (change == 'p') m.state.preview.com->path = previewDll(former);
        if (change == 'm') m.state.preview.com->model = L"Apartment";
        if (change == 'f') m.survivingFile = previewDll(legacy);
        if (change == 'a') m.state.grantDigest.assign(64, L'5');
        const auto other = m.state;
        CHECK(rejects([&] { tx.apply(m); }));
        tx.rollback(m);
        CHECK(m.state == other && !m.held && !m.previewWrites);
    }
    for (bool pending : {false, true}) {
        Mock m;
        m.state.preview = installedPreview(fresh);
        Transaction tx;
        tx.prepare(m, fixed);
        if (pending) {
            m.survivingFile = previewDll(fixed) + L".pending";
            CHECK(rejects([&] { tx.apply(m); }, ERROR_BUSY));
            tx.rollback(m);
        } else {
            tx.apply(m);
            tx.commit(m);
        }
        CHECK(!m.held && !m.previewWrites && m.state.preview == installedPreview(fresh));
    }
    for (const char step : {'h', 'r', 'X', 'p', 'f', 'g', 'a', 'u', 'c'}) {
        Mock m;
        m.state.preview = orphan;
        if (step == 'c') m.state.preview.provider = false;
        const auto initial = m.state.preview;
        Transaction tx;
        tx.prepare(m, fixed);
        if (step == 'h') {
            m.unhealthy = true;
            CHECK(rejects([&] { tx.apply(m); }, ERROR_NOT_READY));
        } else {
            tx.apply(m);
            if (step == 'r' || step == 'X') m.failAt = step; // partial write or KTM commit
            if (step == 'c') m.failAt = 'p'; // missing provider cannot be created
            if (step == 'u') m.failAt = 'u'; // cannot prepare marker deletion
            if (step == 'p') m.state.preview.com->path = previewDll(former);
            if (step == 'f') m.survivingFile = previewDll(legacy);
            if (step == 'g') m.state.grantDigest.assign(64, L'7');
            if (step != 'a') CHECK(rejects([&] { tx.commit(m); }));
            // 'a' models failure writing the application record before commit.
        }
        CHECK(m.held);
        if (step == 'X') CHECK(m.committedUnderLock);
        const auto preview = m.state.preview;
        const auto grant = m.state.grantDigest;
        tx.rollback(m);
        CHECK(!m.state.service && !m.held && !m.previewWrites);
        CHECK(m.state.preview == preview && m.state.grantDigest == grant);
        if (step != 'p') CHECK(m.state.preview == initial);
    }
    return 0;
}

int run()
{
    CHECK(testPreviewRepair() == 0);
    for (const auto mutate : {
        +[](Mock& m) { m.input.managed = false; },
        +[](Mock& m) { m.input.root = L"E:\\Data"; },
        +[](Mock& m) { m.input.app = fixed; },
        +[](Mock& m) { m.input.directoryId.assign(48, L'0'); },
        +[](Mock& m) { m.input.directoryId.assign(48, L'5'); },
        +[](Mock& m) { m.input.frontendHash.clear(); },
        +[](Mock& m) { m.input.releaseVersion = L"0.9.9"; },
        +[](Mock& m) { m.input.fullVersion = L"5.0.0.999"; },
        +[](Mock& m) { m.state.approval.kind = L"Development"; },
        +[](Mock& m) { m.state.approval.migrate = 1; },
        +[](Mock& m) { m.state.account = L"User"; },
        +[](Mock& m) { m.state.image += L" --foreign"; },
        +[](Mock& m) { m.state.type = SERVICE_WIN32_SHARE_PROCESS; },
        +[](Mock& m) { m.state.state = SERVICE_START_PENDING; },
        +[](Mock& m) { m.state.start = SERVICE_SYSTEM_START; },
        +[](Mock& m) { m.input.previousProviderHash = fresh.providerHash; },
        +[](Mock& m) { m.input.previousProviderHash = wstring(64, L'c'); },
        +[](Mock& m) { m.input.previousProviderHash = fresh.providerHash; m.input.providerHash.assign(64, L'c');
                       m.input.contract.assign(64, L'd'); }
    }) {
        Mock m(true);
        mutate(m);
        CHECK(blockedBeforeChanges(m));
    }
    for (const auto change : {'g', 'c', 'p'}) {
        Mock m;
        if (change == 'g') m.state.grantDigest.assign(64, L'8');
        if (change == 'c') m.state.preview.com = installedPreview(fresh).com;
        if (change == 'p') m.state.preview.provider = true;
        CHECK(blockedBeforeChanges(m));
    }
    {
        Mock m;
        Transaction tx;
        CHECK(rejects([&] { tx.commit(m); }));
        tx.prepare(m, fixed);
        m.state.preview.provider = true; // Another owner appeared during file staging.
        CHECK(rejects([&] { tx.apply(m); }));
        tx.rollback(m);
        CHECK(m.state.preview.provider && !m.state.service && !m.held);
    }
    for (bool previous : {false, true}) {
        for (bool unhealthy : {false, true}) {
            Mock m(previous);
            std::vector<wstring> details;
            m.input.log = [&](const wstring& line) { details.push_back(line); };
            m.unhealthy = unhealthy;
            const auto old = m.state;
            Transaction tx;
            tx.prepare(m, fixed);
            std::vector<wstring> expected;
            if (previous) expected.emplace_back(L"已停止无人值守服务");
            CHECK(details == expected);
            if (!previous) expected.emplace_back(L"已注册无人值守服务");
            expected.emplace_back(L"已配置无人值守服务");
            if (!previous) expected.emplace_back(L"已注册登录预览组件");
            if (previous) CHECK(m.state.state == SERVICE_STOPPED && m.state.start == SERVICE_DISABLED);
            if (unhealthy) {
                CHECK(rejects([&] { tx.apply(m); }, ERROR_NOT_READY));
                CHECK(details == expected); // Do not claim health before the probe succeeds.
                CHECK(m.held && m.startedUnderLock);
                tx.stopNew(m);
                expected.emplace_back(L"新服务已停止");
                CHECK(m.state.state == SERVICE_STOPPED);
                tx.rollback(m);
                if (previous) expected.emplace_back(L"已恢复原服务的运行状态");
                CHECK(m.state == old && !m.held);
            } else {
                tx.apply(m);
                expected.emplace_back(L"无人值守服务已启动，健康检查通过");
                CHECK(m.held && m.startedUnderLock);
                tx.commit(m);
                tx.rollback(m); // Once committed, stale cleanup cannot undo the installation.
                auto want = installed();
                if (!previous) want.grantDigest.clear();
                CHECK(m.state == want && !m.held);
            }
            CHECK(details == expected);
        }
    }
    {
        Mock m(true);
        m.input.log = [](const wstring&) { throw 1; };
        Transaction tx;
        tx.prepare(m, fixed);
        tx.apply(m);
        tx.commit(m);
        CHECK(m.state == installed() && !m.held);
    }
    {
        Mock m(true);
        m.state.start = SERVICE_DEMAND_START;
        m.state.state = SERVICE_STOPPED;
        m.busy = true;
        const auto old = m.state;
        Transaction tx;
        tx.prepare(m, fixed);
        CHECK(rejects([&] { tx.apply(m); }, ERROR_BUSY));
        tx.rollback(m);
        CHECK(m.state == old && !m.held);
    }
    for (bool undo : {false, true}) {
        Mock m(true);
        Transaction tx;
        m.input.fullVersion = L"5.0.1.1066";
        m.input.previousProviderHash = fresh.providerHash;
        m.input.providerHash = wstring(64, L'b');
        tx.prepare(m, fixed);
        tx.apply(m);
        CHECK(m.held && m.state.approval.providerBuild == fresh.contract + L":" + m.input.providerHash + L":" + fresh.providerHash);
        if (undo) {
            tx.stopNew(m);
            tx.rollback(m);
            CHECK(m.state == installed());
        } else {
            tx.commit(m);
            CHECK(m.state.approval.fullVersion == m.input.fullVersion && !m.state.grantDigest.empty());
        }
        CHECK(!m.held);
    }
    for (bool undo : {false, true}) {
        Mock m(true, true);
        std::vector<wstring> details;
        m.input.log = [&](const wstring& line) { details.push_back(line); };
        Transaction tx;
        tx.prepare(m, fixed);
        tx.apply(m);
        std::vector<wstring> expected{L"已停止无人值守服务", L"已注销登录预览组件"};
        CHECK(details == expected);
        CHECK(m.state.start == SERVICE_DISABLED && m.state.preview == Preview{} && !m.state.grantDigest.empty());
        if (undo) {
            m.failRemoval = true;
            CHECK(rejects([&] { tx.commit(m); }, ERROR_ACCESS_DENIED));
            tx.rollback(m);
            expected.emplace_back(L"已恢复原服务的运行状态");
            CHECK(m.state == installed());
        } else {
            tx.commit(m);
            expected.emplace_back(L"已注销无人值守服务");
            expected.emplace_back(L"已撤销无人值守授权");
            CHECK(!m.state.service && m.state.grantDigest.empty());
        }
        CHECK(details == expected);
    }
    for (const auto step : {'c', 's', 'p', 'P', 'S', 'C', 'X'}) {
        const bool remove = step < 'a';
        Mock m(remove, remove);
        m.failAt = step;
        const auto old = m.state;
        Transaction tx;
        tx.prepare(m, fixed);
        CHECK(rejects([&] { tx.apply(m); }, ERROR_ACCESS_DENIED));
        tx.rollback(m);
        CHECK(m.state == old && !m.held && m.previewWrites == 0);
    }
    {
        Mock m(true);
        m.unhealthy = true;
        Transaction tx;
        tx.prepare(m, fixed);
        CHECK(rejects([&] { tx.apply(m); }, ERROR_NOT_READY));
        tx.rollback(m);
        CHECK(m.previewWrites == 0); // No changes to pre-existing, complete registration.
    }
    {
        Mock m(true);
        m.state.preview.provider = false;
        Transaction tx;
        tx.prepare(m, fixed);
        tx.apply(m);
        CHECK(m.state.preview.provider);
        tx.stopNew(m);
        tx.rollback(m);
        CHECK(m.state.preview.com && !m.state.preview.provider && m.previewWrites == 2);
    }
    {
        Mock m(true, true);
        Transaction tx;
        tx.prepare(m, fixed);
        tx.apply(m);
        m.state.preview.com = installedPreview(fresh).com; // Another registration appeared after our removal.
        CHECK(rejects([&] { tx.rollback(m); }, ERROR_INVALID_STATE));
        CHECK(m.state.preview.com && !m.state.preview.provider && m.previewWrites == 1);
    }
    for (const char stage : {'G', 'A', 'D', 'N', 'R'}) {
        Mock m(true, true);
        m.failAt = stage;
        if (stage == 'N') m.state.grantDigest.clear();
        Transaction tx;
        const auto other = wstring(64, stage == 'R' ? L'b' : L'a');
        if (stage == 'G') {
            CHECK(rejects([&] { tx.prepare(m, fixed); }, ERROR_INVALID_STATE));
        } else {
            tx.prepare(m, fixed);
            if (stage == 'A') {
                m.state.grantDigest = other;
                CHECK(rejects([&] { tx.apply(m); }));
            } else {
                tx.apply(m);
                if (stage == 'R') m.failRemoval = true;
                else m.state.grantDigest = other;
                CHECK(rejects([&] { tx.commit(m); }, ERROR_INVALID_STATE));
            }
        }
        tx.rollback(m);
        auto expected = installed();
        expected.grantDigest = other;
        CHECK(m.state == expected);
    }
    Unattended::Reply reply;
    const auto check = [&] { checkHealth(reply, fresh.fullVersion); };
    CHECK(rejects(check, ERROR_INVALID_DATA));
    reply.nonce = 0x5544483100000000ULL | Unattended::ProtocolVersion;
    reply.error = ERROR_SUCCESS;
    constexpr char serviceVersion[] = "5.0.0";
    std::copy_n(serviceVersion, sizeof(serviceVersion), reply.server);
    check();
    reply.error = ERROR_NOT_READY;
    CHECK(rejects(check, ERROR_NOT_READY));
    reply.server[4] = '1';
    CHECK(rejects(check, ERROR_REVISION_MISMATCH));
    reply.server[4] = '0';
    reply.server[31] = 1;
    CHECK(rejects(check, ERROR_REVISION_MISMATCH));
    return 0;
}
} // namespace

int main()
{
    try { return run(); }
    catch (const Native::Error& error) { std::wcerr << error.message << L'\n'; return 1; }
}
