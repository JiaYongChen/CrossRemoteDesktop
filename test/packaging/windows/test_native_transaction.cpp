#include "common/Deployment.h"
#include "common/ShellIcons.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <wrl/client.h>

namespace {
using namespace Native;

// The test does not read the machine's installation records. Only the pure
// selection function is used. File operations run inside a unique fixture.
void check(bool ok, int line)
{
    if (!ok) fail(L"Unexpected result at line " + std::to_wstring(line));
}
#define CHECK(test) check(bool(test), __LINE__)

Error failure(auto operation)
{
    try { operation(); }
    catch (const Error& e) { return e; }
    fail(L"An operation that should have been refused succeeded.");
}

void selection()
{
    const std::string hash(64, 'a');
    std::string raw = "UD1|1.0.0|5.0.0.999|" + hash + "|" + hash + "\n";
    for (const auto* component : {
        "F0001|A|UltraDesktop.exe", "F0002|A|uninstall.exe", "F0003|S|UltraDesktopService.exe",
        "F0004|S|UltraDesktopAgent.exe", "F0005|S|UltraDesktopCredentialProvider.dll"
    }) raw += std::string(component) + "|8|" + hash + "\n";
    Record record;
    record.list.assign(raw.begin(), raw.end());
    auto next = Manifest::parse(record.list);
    CHECK(action({}, false, &next) == Page::Install);
    CHECK(action({}, true, &next) == Page::Legacy);
    CHECK(action(record, false, nullptr) == Page::Uninstall);
    CHECK(action(record, false, &next) == Page::Repair);
    failure([&] { action(record, true, &next); });
    failure([] { action({}, false, nullptr); });
    next.full = L"5.0.0.1000";
    CHECK(action(record, false, &next) == Page::Upgrade);
    next.release = L"0.9.9";
    CHECK(failure([&] { action(record, false, &next); }).code == ERROR_PRODUCT_VERSION);
    next.release = L"1.0.1";
    next.full = L"5.0.0.998";
    CHECK(failure([&] { action(record, false, &next); }).code == ERROR_PRODUCT_VERSION);
    next.full = L"5.0.0.999";
    CHECK(action(record, false, &next) == Page::Upgrade);
    record.list.pop_back();
    failure([&] { action(record, false, &next); });
}

Bytes bytes(std::string_view value)
{
    return {reinterpret_cast<const BYTE*>(value.data()), value.size()};
}

Entry put(const wstring& path, std::string_view text)
{
    const auto file = openFile(path, GENERIC_WRITE, 0, CREATE_NEW);
    writeAll(file.get(), bytes(text));
    return {{}, false, {}, static_cast<DWORD>(text.size()), sha(bytes(text))};
}

wstring backup(const wstring& root)
{
    WIN32_FIND_DATAW data{};
    const auto result = FindFirstFileW((root + L"\\ud-*.bak").c_str(), &data);
    CHECK(result != INVALID_HANDLE_VALUE);
    const std::unique_ptr<void, decltype(&FindClose)> search(result, FindClose);
    const wstring name(data.cFileName);
    CHECK(name.size() == 39 && isHex(name.substr(3, 32), 32));
    CHECK(!FindNextFileW(result, &data) && GetLastError() == ERROR_NO_MORE_FILES);
    return root + L"\\" + name;
}

void files(const wstring& root)
{
    const auto original = root + L"\\F0001";
    const auto changed = root + L"\\F0002";
    const auto target = root + L"\\F0003";
    const auto other = root + L"\\F0004";
    const auto unknown = root + L"\\F0005";
    const auto alias = root + L"\\F0006";
    const auto missing = root + L"\\F0007";
    const auto first = put(original, "version1");
    const auto second = put(changed, "version2"); // Same length, distinct hash.
    const auto user = put(unknown, "unmanaged");
    std::vector<wstring> lines;
    const Progress progress{nullptr, false, [&](const wstring& text) { lines.push_back(text); }};
    {
        FileTransaction tx;
        progress.replace(tx, target, original, &first, false, false);
        CHECK(lines.size() == 1 && lines.back() == L"已写入 F0003");
        CHECK(!tx.commit());
        first.verify(target);
    }
    const auto oldId = fileId(openFile(target).get());
    {
        FileTransaction tx;
        CHECK(failure([&] { progress.replace(tx, target, changed, &second, false, false); }).code == ERROR_ALREADY_EXISTS);
        CHECK(lines.size() == 1);
        CHECK(failure([&] { tx.replace(unknown, {}, nullptr, false, false); }).code == ERROR_ALREADY_EXISTS);
        const auto reader = openFile(target); // No delete sharing while the app is in use.
        failure([&] { tx.replace(target, changed, &second, true, false); });
        CHECK(tx.rollback());
        first.verify(target);
    }
    // A damaged second component must undo both a replacement and a fresh copy.
    {
        FileTransaction tx;
        tx.replace(target, changed, &second, true, false);
        second.verify(target);
        const auto saved = backup(root);
        CHECK(fileId(openFile(saved, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE).get()) == oldId);
        CHECK(!MoveFileW(saved.c_str(), alias.c_str()));
        CHECK(!DeleteFileW(saved.c_str()));
        CHECK(failure([&] { progress.replace(tx, other, original, &second, false, false); }).code == ERROR_CRC);
        CHECK(lines.size() == 1);
        CHECK(tx.rollback());
        CHECK(!exists(saved) && !exists(other));
        CHECK(fileId(openFile(target).get()) == oldId);
        first.verify(target);
    }
    {
        FileTransaction tx;
        failure([&] { tx.replace(target, missing, &second, true, false); });
        // Destructor rollback also handles failure after backup but before creation.
    }
    first.verify(target);
    {
        FileTransaction tx;
        tx.replace(target, changed, &second, true, false);
        tx.replace(other, original, &first, true, false); // Repair missing file.
        const auto saved = backup(root);
        CHECK(!tx.commit());
        CHECK(!exists(saved));
        second.verify(target);
        first.verify(other);
    }
    CHECK(CreateHardLinkW(alias.c_str(), other.c_str(), nullptr));
    {
        FileTransaction tx;
        failure([&] { tx.replace(other, {}, nullptr, true, false); });
        failure([&] { tx.replace(other, changed, &second, true, false); });
        CHECK(tx.rollback());
        CHECK(exists(other) && exists(alias));
    }
    CHECK(DeleteFileW(alias.c_str()));
    first.verify(other);
    {
        // A reader (e.g. Explorer) can keep a shared handle to the new file
        // across rollback even when it explicitly permits rename and delete.
        const auto previous = fileId(openFile(target).get());
        FileTransaction tx;
        tx.replace(target, original, &first, true, false);
        const auto saved = backup(root);
        auto reader = openFile(target, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        CHECK(tx.rollback());
        CHECK(fileId(openFile(target).get()) == previous);
        second.verify(target);
        CHECK(hashFile(reader.get(), first.size) == first.hash);
        CHECK(!exists(saved));
        reader.reset();
        WIN32_FIND_DATAW leftover{};
        const auto search = FindFirstFileW((root + L"\\ud-*.tmp").c_str(), &leftover);
        if (search != INVALID_HANDLE_VALUE) FindClose(search);
        CHECK(search == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND);
    }
    {
        // A file created by a failed first install has no backup. Its name
        // must also be reusable immediately while a reader still has it open.
        FileTransaction tx;
        tx.replace(missing, original, &first, false, false);
        auto reader = openFile(missing, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE);
        CHECK(tx.rollback() && !exists(missing));
        const auto later = put(missing, "new owner");
        reader.reset();
        later.verify(missing);
        CHECK(DeleteFileW(missing.c_str()));
    }
    {
        // A reader without delete sharing must keep both the live file and
        // the backup intact. Only the test fixture removes them afterwards.
        FileTransaction tx;
        tx.replace(target, original, &first, true, false);
        const auto saved = backup(root);
        auto reader = openFile(target);
        CHECK(!tx.rollback());
        reader.reset();
        first.verify(target);
        second.verify(saved);
        CHECK(DeleteFileW(target.c_str()));
        CHECK(MoveFileW(saved.c_str(), target.c_str()));
    }
    {
        FileTransaction tx;
        tx.replace(target, {}, nullptr, true, false);
        CHECK(!exists(target));
        CHECK(tx.rollback());
        second.verify(target);
    }
    {
        FileTransaction tx;
        progress.replace(tx, target, {}, nullptr, true, false);
        progress.replace(tx, missing, {}, nullptr, true, false);
        CHECK(lines.size() == 2 && lines.back() == L"已移除 F0003");
        CHECK(!tx.commit());
        CHECK(!exists(target));
        user.verify(unknown);
    }
    // Another process took over the path. Never delete it during rollback.
    {
        FileTransaction tx;
        tx.replace(target, changed, &second, false, false);
        CHECK(MoveFileW(target.c_str(), alias.c_str()));
        const auto intervening = put(target, "other file");
        CHECK(!tx.rollback());
        intervening.verify(target);
        second.verify(alias);
    }
}

void rollbackCleanup(const wstring& root)
{
    Workspace dir(root, true);
    const auto target = dir.root() + L"\\F0001";
    const auto extra = dir.root() + L"\\F0002";
    const auto source = dir.root() + L"\\F0003";
    const auto unrelated = dir.root() + L"\\ud-" + nonce() + L".tmp";
    const auto original = put(target, "original");
    const auto replacement = put(source, "replacement");
    const auto keep = put(unrelated, "other transaction");
    const auto oldId = fileId(openFile(target).get());

    // A transient mapping can prevent marking a detached image for deletion.
    // Retry by the same handle, after all names have already been restored.
    {
        FileTransaction tx;
        tx.replace(target, source, &replacement, true, false);
        DWORD attempts{}, pauses{};
        HANDLE first{};
        bool sameHandle = true;
        const auto result = tx.rollback([&](HANDLE handle) noexcept -> DWORD {
            if (!first) first = handle;
            sameHandle &= first == handle;
            ++attempts;
            if (attempts == 1) return ERROR_USER_MAPPED_FILE;
            if (attempts == 2) return ERROR_ACCESS_DENIED;
            FILE_DISPOSITION_INFO discard{TRUE};
            return SetFileInformationByHandle(handle, FileDispositionInfo, &discard, sizeof(discard))
                ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
        }, [&](DWORD) noexcept { ++pauses; });
        CHECK(result && result.cleanupDetails.empty() && sameHandle && attempts == 3 && pauses == 2);
        CHECK(fileId(openFile(target).get()) == oldId);
        original.verify(target);
    }
    for (const DWORD code : {ERROR_SHARING_VIOLATION, ERROR_INVALID_PARAMETER}) {
        FileTransaction tx;
        tx.replace(target, source, &replacement, true, false);
        tx.replace(extra, source, &replacement, false, false);
        const auto replacedId = fileId(openFile(target).get());
        const auto extraId = fileId(openFile(extra).get());
        DWORD attempts{}, pauses{}, elapsed{};
        const auto result = tx.rollback([&](HANDLE) noexcept {
            ++attempts;
            return code;
        }, [&](DWORD ms) noexcept { ++pauses; elapsed += ms; });
        CHECK(!result && result.restored && result.cleanupError == code);
        CHECK(pauses == (code == ERROR_SHARING_VIOLATION ? 5u : 0u));
        CHECK(attempts == 2 * (1 + pauses) && elapsed <= 700);
        CHECK(fileId(openFile(target).get()) == oldId && !exists(extra));
        original.verify(target);
        CHECK(result.cleanupDetails.find(std::to_wstring(code)) != wstring::npos);
        // Only remove the two detached files belonging to this fixture.
        WIN32_FIND_DATAW data{};
        const auto search = FindFirstFileW((dir.root() + L"\\ud-*.tmp").c_str(), &data);
        CHECK(search != INVALID_HANDLE_VALUE);
        const std::unique_ptr<void, decltype(&FindClose)> guard(search, FindClose);
        unsigned found{};
        do {
            const auto path = dir.root() + L"\\" + data.cFileName;
            if (path == unrelated) continue;
            const auto id = fileId(openFile(path).get());
            CHECK(id == replacedId || id == extraId);
            CHECK(result.cleanupDetails.find(path) != wstring::npos);
            CHECK(DeleteFileW(path.c_str()));
            ++found;
        } while (FindNextFileW(search, &data));
        CHECK(found == 2 && result.cleanupDetails.find(unrelated) == wstring::npos);
        keep.verify(unrelated);
    }
    CHECK(DeleteFileW(unrelated.c_str()));
}

void shortcuts(const wstring& root)
{
    using Microsoft::WRL::ComPtr;
    // Real shell links, but only inert targets and an isolated destination.
    Workspace folder(root, true);
    const auto path = folder.root() + L"\\UltraDesktop.lnk";
    const auto exe = root + L"\\UltraDesktop.exe";
    const auto other = root + L"\\F0008";
    put(exe, "fixture");
    put(other, "unrelated");
    const auto openLink = [] {
        ComPtr<IShellLinkW> link;
        ComPtr<IPersistFile> document;
        CHECK(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))));
        CHECK(SUCCEEDED(link.As(&document)));
        return std::pair(link, document);
    };
    const auto seed = [&](const wstring& program) {
        auto [link, document] = openLink();
        CHECK(SUCCEEDED(link->SetPath(program.c_str())));
        CHECK(SUCCEEDED(link->SetWorkingDirectory(root.c_str())));
        CHECK(SUCCEEDED(link->SetIconLocation(program.c_str(), 0)));
        CHECK(SUCCEEDED(document->Save(path.c_str(), FALSE)));
    };
    const auto verify = [&](const wstring& program, int expected) {
        auto [link, document] = openLink();
        CHECK(SUCCEEDED(document->Load(path.c_str(), STGM_READ)));
        wchar_t target[MAX_PATH]{}, working[MAX_PATH]{}, icon[MAX_PATH]{};
        int index{};
        CHECK(SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) && InstallPath::same(program, target));
        CHECK(SUCCEEDED(link->GetWorkingDirectory(working, MAX_PATH)) && InstallPath::same(root, working));
        CHECK(SUCCEEDED(link->GetIconLocation(icon, MAX_PATH, &index)) && InstallPath::same(program, icon));
        CHECK(index == expected);
    };
    const auto apply = [&](FileTransaction& tx, bool owned, bool wanted) {
        return shortcut(tx, root, folder.root(), root, owned, wanted);
    };
    {
        FileTransaction tx;
        CHECK(apply(tx, false, false) == ShortcutChange::None && !exists(path));
        CHECK(apply(tx, false, true) == ShortcutChange::Created);
        CHECK(!tx.commit());
        verify(exe, -101);
    }
    {
        FileTransaction tx;
        failure([&] { apply(tx, false, true); }); // A matching target alone does not prove ownership.
        CHECK(apply(tx, false, false) == ShortcutChange::None);
        CHECK(!tx.commit());
        verify(exe, -101);
    }
    CHECK(DeleteFileW(path.c_str()));
    seed(exe);
    verify(exe, 0);
    for (bool rollback : {true, false}) {
        FileTransaction tx;
        CHECK(apply(tx, true, true) == ShortcutChange::Updated);
        verify(exe, -101);
        CHECK(rollback ? bool(tx.rollback()) : !tx.commit());
        verify(exe, rollback ? 0 : -101);
    }
    for (bool rollback : {true, false}) {
        FileTransaction tx;
        CHECK(apply(tx, true, false) == ShortcutChange::Removed && !exists(path));
        CHECK(rollback ? bool(tx.rollback()) : !tx.commit());
        CHECK(exists(path) == rollback);
        if (rollback) verify(exe, -101);
    }
    seed(other);
    const auto id = fileId(openFile(path).get());
    {
        FileTransaction tx;
        failure([&] { apply(tx, true, true); });
        CHECK(apply(tx, true, false) == ShortcutChange::None);
        CHECK(!tx.commit());
    }
    CHECK(fileId(openFile(path).get()) == id);
    verify(other, 0);
    CHECK(DeleteFileW(path.c_str()));
    CHECK(DeleteFileW(exe.c_str()));
}

struct FakeShell {
    struct Trace {
        int resource = 0, nextSlot = 0;
        bool unavailable = false;
        std::vector<ShellImage> images;
        std::vector<std::pair<wstring, ShortcutChange>> events;
    };
    Trace* trace;
    std::optional<ShellImage> lookup(const wstring& path, const wstring& exe)
    {
        if (trace->unavailable) {
            if (path.ends_with(L"uninstall.exe")) fail(L"simulated lookup error");
            return {};
        }
        return ShellImage{exe, path == exe ? trace->resource : -101, GIL_PERINSTANCE, trace->nextSlot++};
    }
    void update(const ShellImage& image) { trace->images.push_back(image); }
    void notify(const wstring& path, ShortcutChange change) { trace->events.emplace_back(path, change); }
};

void shellIcons(const wstring& root)
{
    using Changes = ShellIconChanges<FakeShell>;
    Workspace client(root, true), server(root, true);
    const auto& app = client.root();
    const auto& service = server.root();
    const std::vector<wstring> programs{app + L"\\UltraDesktop.exe", app + L"\\uninstall.exe",
        service + L"\\UltraDesktopService.exe", service + L"\\UltraDesktopAgent.exe", service + L"\\uninstall.exe"};
    struct Cleanup {
        const std::vector<wstring>& paths;
        ~Cleanup() { for (const auto& path : paths) DeleteFileW(path.c_str()); }
    } cleanup{programs};
    CHECK(displayIcon(app) == L"\"" + programs.front() + L"\",-101");
    for (const auto& path : programs) put(path, "H");
    const auto verify = [&](const FakeShell::Trace& trace, ShortcutChange change) {
        CHECK(trace.events.size() == programs.size());
        for (const auto& path : programs)
            CHECK(std::count(trace.events.begin(), trace.events.end(), std::pair(path, change)) == 1);
    };
    const auto source = app + L"\\F0001";
    const auto replacement = put(source, "H5");
    FakeShell::Trace aborted;
    {
        Changes pending{FakeShell{&aborted}};
        pending.prepare(app, service, true, false);
        FileTransaction tx;
        tx.replace(programs.front(), source, &replacement, true, false);
        CHECK(tx.rollback());
    }
    CHECK(aborted.images.empty() && aborted.events.empty());

    // Both sessions capture the old resource before replacement, each in its own image list.
    FakeShell::Trace user, admin;
    user.nextSlot = 30;
    admin.nextSlot = 70;
    Changes parent{FakeShell{&user}}, worker{FakeShell{&admin}};
    parent.prepare(app, service, true, false);
    worker.prepare(app, service, true, false);
    FileTransaction upgrade;
    for (const auto& path : programs) upgrade.replace(path, source, &replacement, true, false);
    CHECK(!upgrade.commit());
    user.resource = admin.resource = -101;
    worker.publish();
    CHECK(user.events.empty());
    parent.publish();
    parent.publish(); // Already published.
    for (const auto* trace : {&user, &admin}) {
        verify(*trace, ShortcutChange::Updated);
        CHECK(trace->images.size() == programs.size());
        int slot = trace == &user ? 30 : 70;
        for (size_t i = 0; i < trace->images.size(); ++i) {
            const auto& image = trace->images[i];
            CHECK(image.resource == 0 && image.slot == slot++ && image.flags == GIL_PERINSTANCE);
            CHECK(image.source == trace->events[i].first);
        }
    }
    FakeShell::Trace missing;
    missing.unavailable = true;
    Changes unavailable{FakeShell{&missing}};
    unavailable.prepare(app, service, true, false);
    unavailable.publish();
    verify(missing, ShortcutChange::Updated);
    CHECK(missing.images.empty());

    FakeShell::Trace removed;
    Changes uninstall{FakeShell{&removed}};
    uninstall.prepare(app, service, true, true);
    for (const auto& path : programs) CHECK(DeleteFileW(path.c_str()));
    removed.unavailable = true;
    uninstall.publish();
    verify(removed, ShortcutChange::Removed);
    CHECK(removed.images.size() == programs.size());

    FakeShell::Trace fresh;
    Changes reinstall{FakeShell{&fresh}};
    reinstall.prepare(app, service, false, false);
    CHECK(fresh.nextSlot == 0);
    FileTransaction fixture;
    for (const auto& path : programs) fixture.replace(path, source, &replacement, false, false);
    reinstall.link(root, app, ShortcutChange::Created);
    reinstall.link(app, app, ShortcutChange::None);
    reinstall.publish();
    CHECK(fresh.images.size() == programs.size() + 1 && fresh.events.size() == programs.size() + 1);
    CHECK(fresh.images.back().source == programs.front() && fresh.images.back().resource == -101);
    CHECK(fresh.events.back().first == root + L"\\UltraDesktop.lnk" && fresh.events.back().second == ShortcutChange::Created);
    fresh.events.pop_back();
    verify(fresh, ShortcutChange::Created);
    CHECK(fixture.rollback());
}

void directories(const wstring& root)
{
    const auto folder = root + L"\\subdirectory";
    const auto keep = folder + L"\\keep.txt";
    CHECK(CreateDirectoryW(folder.c_str(), nullptr));
    {
        FileTransaction tx;
        failure([&] { tx.replace(folder, {}, nullptr, true, false); });
        CHECK(tx.rollback() && exists(folder));
    }
    const auto unknown = put(keep, "user owned");
    {
        Directories dirs;
        CHECK(dirs.hold(folder, Policy::Desktop, false));
        dirs.close(true, true);
        unknown.verify(keep);
    }
    CHECK(DeleteFileW(keep.c_str()));
    {
        Directories dirs;
        CHECK(dirs.hold(folder, Policy::Desktop, false));
        dirs.close(true); // Maintenance retains even empty directories.
        CHECK(exists(folder));
    }
    {
        Directories dirs;
        CHECK(dirs.hold(folder, Policy::Desktop, false));
        dirs.close(true, true);
        CHECK(!exists(folder));
        CHECK(exists(root));
    }
}

struct Job {
    std::string calls;
    char interrupt{}, rollbackFailure{};
    FileRollback recovery;
    void step(char c)
    {
        calls.push_back(c);
        if (c == interrupt) fail(L"simulation", ERROR_DISK_FULL);
        if (c == rollbackFailure) fail(L"rollback", ERROR_ACCESS_DENIED);
    }
    void prepare() { step('P'); }
    void files() { step('F'); }
    void apply() { step('A'); }
    void registerApp() { step('R'); }
    void commit() { step('C'); }
    void stopNew() { step('S'); }
    void restoreRegistration() { step('U'); }
    FileRollback restoreFiles() { step('B'); return recovery; }
    void rollback() { step('O'); }
};

void sequencing()
{
    std::vector<wstring> lines;
    const DetailLog log = [&](const wstring& text) { lines.push_back(text); };
    reportDetail(log, L"已写入", LR"(C:\Private\UltraDesktopService.exe)", true);
    CHECK(lines.size() == 1 && lines.front() == L"已写入服务文件 UltraDesktopService.exe");
    const DetailLog broken = [](const wstring&) { SetLastError(ERROR_ACCESS_DENIED); throw 1; };
    SetLastError(ERROR_DISK_FULL);
    reportDetail(broken, L"测试");
    CHECK(GetLastError() == ERROR_DISK_FULL);
    for (const bool remove : {false, true}) {
        const std::string expected = remove ? "PAFRC" : "PFARC";
        lines.clear();
        Job success;
        transact(success, remove, log);
        CHECK(success.calls == expected && lines.empty());
        Job interrupted;
        interrupted.interrupt = 'C';
        CHECK(failure([&] { transact(interrupted, remove, broken); }).code == ERROR_DISK_FULL);
        CHECK(interrupted.calls == expected + "SUBO");
        for (const char stage : expected) {
            lines.clear();
            Job job;
            job.interrupt = stage;
            const auto error = failure([&] { transact(job, remove, log); });
            CHECK(job.calls == expected.substr(0, expected.find(stage) + 1) + "SUBO");
            CHECK(lines.size() == 2 && lines.front() == (remove ? L"卸载未完成，正在回滚…" : L"安装未完成，正在回滚…"));
            CHECK(lines.back() == L"回滚完成");
            CHECK(error.code == ERROR_DISK_FULL && error.message.find(L"simulation") != wstring::npos);
            CHECK(error.message.find(L"已回滚") != wstring::npos);
        }
        for (const char rollback : {'S', 'U', 'B', 'O', '-'}) {
            lines.clear();
            Job job;
            job.interrupt = 'C';
            job.rollbackFailure = rollback;
            job.recovery.restored = rollback != '-';
            const auto error = failure([&] { transact(job, remove, log); });
            CHECK(lines.size() == 2 && lines.back().starts_with(L"回滚未完成"));
            // Never restart the old service over a partially restored tree.
            CHECK(job.calls == expected + ((rollback == 'B' || rollback == '-') ? "SUB" : "SUBO"));
            CHECK(error.code == ERROR_DISK_FULL && error.message.find(L"回滚未完成") != wstring::npos);
        }
        for (bool restored : {true, false}) {
            lines.clear();
            Job job;
            job.interrupt = 'C';
            job.recovery.restored = restored;
            const wstring path = LR"(E:\Apps\ud-test.tmp)";
            job.recovery.leftover(path, ERROR_USER_MAPPED_FILE);
            const auto error = failure([&] { transact(job, remove, log); });
            CHECK(job.calls == expected + (restored ? "SUBO" : "SUB"));
            CHECK(error.code == ERROR_DISK_FULL && error.message.find(L"simulation") != wstring::npos);
            CHECK(error.message.find(path) != wstring::npos);
            CHECK(error.message.find(std::to_wstring(ERROR_USER_MAPPED_FILE)) != wstring::npos);
            CHECK(lines.size() == 3 && lines[1].find(path) != wstring::npos);
            CHECK(lines.back().starts_with(restored ? L"已恢复原状态" : L"回滚未完成"));
        }
    }
}
} // namespace

int main()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    try {
        selection();
        sequencing();
        wchar_t temp[MAX_PATH]{};
        const auto size = GetTempPathW(MAX_PATH, temp);
        CHECK(size > 3 && size < MAX_PATH && temp[size - 1] == L'\\');
        std::wstring location;
        {
            Native::Workspace sandbox(std::wstring(temp, size - 1), true);
            location = sandbox.root();
            files(location);
            rollbackCleanup(location);
            directories(location);
            shortcuts(location);
            shellIcons(location);
        }
        CHECK(!Native::exists(location));
    } catch (const Native::Error& error) {
        std::wcerr << error.code << L" " << error.message << L'\n';
        CoUninitialize();
        return 1;
    }
    CoUninitialize();
    return 0;
}
