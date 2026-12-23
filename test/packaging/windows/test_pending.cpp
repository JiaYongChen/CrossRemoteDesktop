#include "common/Pending.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <string>

namespace {
using namespace Native;
namespace Queue = Native::Pending::Detail;

const wstring testRoot = LR"(C:\Program Files\UltraDesktop-Service)";
const wstring testProvider = testRoot + L"\\UltraDesktopCredentialProvider.dll";
const wstring testStaged = testProvider + L".pending";
const wstring testSource = L"\\??\\" + testStaged;
const wstring testTarget = L"\\??\\" + testProvider;
const wstring testOther = LR"(\??\D:\another\UltraDesktopCredentialProvider.dll)";

wstring pair(const wstring& from, const wstring& to)
{
    return from + L'\0' + to + L'\0';
}
const wstring testExpected = pair(testSource, L"!" + testTarget);

void check(bool ok, int line)
{
    if (!ok) fail(L"Unexpected result at line " + std::to_wstring(line));
}
#define CHECK(condition) check(bool(condition), __LINE__)

void fails(DWORD code, auto operation)
{
    try { operation(); }
    catch (const Error& e) {
        CHECK(e.code == code);
        CHECK(!e.message.empty());
        return;
    }
    fail(L"Expected a queue failure.");
}

// No registry or reboot API is used by these tests.
struct QueueValues {
    std::array<wstring, 2> values{};
    DWORD type = REG_MULTI_SZ;
    LSTATUS error{};
    LSTATUS operator()(const wchar_t* key, DWORD* kind, void* data, DWORD* bytes) const
    {
        if (error) return error;
        const wstring_view name(key);
        const bool second = name == L"PendingFileRenameOperations2";
        CHECK(second || name == L"PendingFileRenameOperations");
        const auto& value = values[second ? 1 : 0];
        if (value.empty()) return ERROR_FILE_NOT_FOUND;
        *kind = type;
        const auto size = static_cast<DWORD>(value.size() * sizeof(wchar_t));
        if (data) {
            if (*bytes < size) return ERROR_MORE_DATA;
            std::copy(value.begin(), value.end(), static_cast<wchar_t*>(data));
        }
        *bytes = size;
        return ERROR_SUCCESS;
    }
};

void parse()
{
    Queue::validatePath(testProvider, testRoot);
    fails(ERROR_INVALID_NAME, [] { Queue::validatePath(testStaged, testRoot); });
    fails(ERROR_INVALID_NAME, [] { Queue::validatePath(testProvider, L""); });
    fails(ERROR_INVALID_NAME, [] { Queue::validatePath(testOther, testRoot); });
    QueueValues mock;
    Queue::verify(testProvider, false, mock);
    fails(ERROR_INVALID_DATA, [&] { Queue::verify(testProvider, true, mock); });
    const auto unrelated = pair(testOther, {}) + pair(testOther + L".pending", L"!" + testOther);
    for (auto& queue : mock.values) {
        queue = unrelated + L'\0';
        Queue::verify(testProvider, false, mock);
        queue = unrelated + testExpected + pair(testOther, {}) + L'\0';
        Queue::verify(testProvider, true, mock);
        fails(ERROR_BUSY, [&] { Queue::verify(testProvider, false, mock); });
        queue = testExpected;
        queue[4] = L'c';
        Queue::verify(testProvider, true, mock);
        for (const auto& conflict : {
                 pair(testTarget, {}), pair(testSource, {}), pair(testSource, testTarget), pair(testSource, L"!" + testOther),
                 pair(testOther, L"!" + testSource), pair(testOther, L"!" + testTarget), pair(testTarget, testOther),
                 pair(testOther, testProvider), pair(testStaged, {}), pair(L"\\\\?\\" + testStaged, {}),
                 testExpected + testExpected, testExpected + pair(testOther, L"!" + testSource)}) {
            queue = unrelated + conflict;
            fails(ERROR_BUSY, [&] { Queue::verify(testProvider, false, mock); });
            fails(ERROR_BUSY, [&] { Queue::verify(testProvider, true, mock); });
        }
        for (const auto& malformed : {testOther, testOther + L'\0', pair({}, testOther), unrelated + L'\0' + testExpected,
                                      testExpected.substr(0, testExpected.size() - 1)}) {
            queue = malformed;
            fails(ERROR_INVALID_DATA, [&] { Queue::verify(testProvider, true, mock); });
        }
        queue.clear();
    }
    mock.values = {testExpected, testExpected};
    fails(ERROR_BUSY, [&] { Queue::verify(testProvider, true, mock); });
    mock.values = {testExpected, pair(testTarget, {})};
    fails(ERROR_BUSY, [&] { Queue::verify(testProvider, true, mock); });
    mock.type = REG_SZ;
    fails(ERROR_INVALID_DATA, [&] { Queue::verify(testProvider, false, mock); });
    mock.error = ERROR_ACCESS_DENIED;
    fails(ERROR_ACCESS_DENIED, [&] { Queue::verify(testProvider, false, mock); });
    for (const DWORD length : {0u, 3u, 1024u * 1024u + 2u}) {
        const auto badSize = [length](const wchar_t*, DWORD* type, void*, DWORD* bytes) {
            *type = REG_MULTI_SZ;
            *bytes = length;
            return ERROR_SUCCESS;
        };
        fails(ERROR_INVALID_DATA, [&] { Queue::verify(testProvider, false, badSize); });
    }
    const auto changed = [](const wchar_t*, DWORD* type, void* data, DWORD* bytes) {
        *type = REG_MULTI_SZ;
        *bytes = data ? 2 : 4;
        return ERROR_SUCCESS;
    };
    fails(ERROR_BUSY, [&] { Queue::verify(testProvider, false, changed); });
}

void schedule()
{
    QueueValues mock;
    int moves{};
    const auto move = [&](const wstring& from, const wstring& to, DWORD flags) {
        CHECK(from == testStaged && to == testProvider);
        CHECK(flags == (MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING));
        ++moves;
        return ERROR_SUCCESS;
    };
    mock.values[0] = pair(testOther, {});
    Queue::verify(testProvider, false, mock);
    mock.values[1] = testExpected; // Conflict added between prepare and commit.
    fails(ERROR_BUSY, [&] { Queue::enqueue(testProvider, mock, move); });
    CHECK(!moves);
    mock.values[1].clear();
    fails(ERROR_SHARING_VIOLATION, [&] {
        Queue::enqueue(testProvider, mock, [](const auto&, const auto&, DWORD) { return ERROR_SHARING_VIOLATION; });
    });
    fails(ERROR_INVALID_DATA, [&] { Queue::enqueue(testProvider, mock, move); });
    CHECK(moves == 1); // Success from MoveFileEx alone is insufficient.
    fails(ERROR_BUSY, [&] {
        Queue::enqueue(testProvider, mock, [&](const auto& from, const auto& to, DWORD flags) {
            mock.values[1] = testExpected + pair(testTarget, {});
            return move(from, to, flags);
        });
    });
    CHECK(moves == 2 && mock.values[1] == testExpected + pair(testTarget, {}));
    mock.values[1].clear();
    Queue::enqueue(testProvider, mock, [&](const auto& from, const auto& to, DWORD flags) {
        mock.values[1] = testExpected + L'\0';
        return move(from, to, flags);
    });
    CHECK(moves == 3 && mock.values[0] == pair(testOther, {}));
    mock.values[1].clear();
    fails(ERROR_ACCESS_DENIED, [&] {
        Queue::enqueue(testProvider, mock, [&](const auto&, const auto&, DWORD) {
            mock.values[1] = testExpected;
            mock.error = ERROR_ACCESS_DENIED;
            return ERROR_SUCCESS;
        });
    });
    CHECK(mock.values[1] == testExpected);
}
} // namespace

int main()
{
    try {
        parse();
        schedule();
        return 0;
    } catch (const Native::Error& error) {
        std::wcerr << error.message << L" (" << error.code << L")\n";
        return 1;
    }
}
