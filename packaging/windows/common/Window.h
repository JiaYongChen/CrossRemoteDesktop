#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

namespace Native {

enum class Page { Install, Legacy, Upgrade, Repair, Uninstall };

struct Selection {
    std::wstring path;
    bool shortcut = true;
    bool purge = false;
};

// Only detail() and progress() may be called from the maintenance thread.
class Window {
public:
    explicit Window(HINSTANCE instance, Page initial = Page::Install);
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    [[nodiscard]] bool choose(Page page, Selection& selection);
    void hide();
    void begin(ULONGLONG start = GetTickCount64());
    void stopClock();
    DWORD perform(const std::function<DWORD()>& action);
    void detail(const std::wstring& line);
    void progress(const std::wstring& text, int percent);
    bool finish(bool uninstall, bool reboot, bool canLaunch = true, const std::wstring& logPath = {});
    void failure(const std::wstring& logPath = {});
    ULONGLONG startTime() const { return started; }
    const std::wstring& history() const { return lines; }
    bool detailsVisible() const { return expanded; }
    void resume(ULONGLONG start, const std::wstring& text, bool showDetails);
    void expectReport(DWORD pid, const std::wstring& token);
    bool sendReport(HWND receiver, const std::wstring& token) const;
#ifdef UD_WINDOW_TEST
    void setCopyHandlerForTest(void (*handler)(const std::wstring&)) { copyHandler = handler; }
#endif
    [[nodiscard]] HWND handle() const { return dialog; }

private:
    enum class Stage { Options, Progress, Finish };
    static INT_PTR CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void layout(UINT dpi, const RECT* suggested = nullptr);
    void show(HWND focus);
    bool wait();
    bool confirm();
    void browse();
    void updateClock();
    void showDetails(bool open);
    void renderLines();
    void copyAll();
    void openLog();
    void post(const std::wstring& text, int percent);
    void drain();
    bool receiveReport(HWND sender, const COPYDATASTRUCT& packet);

    HWND dialog{};
    HFONT normal{}, bold{};
    DPI_AWARENESS_CONTEXT previousDpi{};
    Stage stage = Stage::Options;
    Page page = Page::Install;
    Selection pending;
    bool launch = false;
    bool waiting = false;
    bool accepted = false;
    struct Update { std::wstring text; int percent; };
    const DWORD owner = GetCurrentThreadId();
    std::mutex guard;
    std::vector<Update> queue;
    std::wstring lines, logFile;
    ULONGLONG started{}, elapsed{};
    bool timing{}, expanded{};
    DWORD reportPid{};
    std::wstring reportToken;
#ifdef UD_WINDOW_TEST
    void (*copyHandler)(const std::wstring&){};
#endif
};

} // namespace Native
