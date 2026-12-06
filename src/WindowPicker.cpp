// MultiCapView (MCV) - キャプチャできるウィンドウの列挙と選択メニュー実装
#include "WindowPicker.h"

namespace mcv {

namespace {

constexpr UINT kMenuItemBase = 3000;
constexpr size_t kMaxMenuEntries = 150;

struct EnumContext {
    std::vector<WindowEntry>* out = nullptr;
    HWND exclude = nullptr;
    DWORD ownProcessId = 0;
};

std::wstring GetProcessName(DWORD processId) {
    std::wstring name;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        return name;
    }
    wchar_t path[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(_countof(path));
    if (QueryFullProcessImageNameW(process, 0, path, &size) && size > 0) {
        std::wstring full(path, size);
        const size_t slash = full.find_last_of(L"\\/");
        name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    }
    CloseHandle(process);
    return name;
}

bool IsShellWindow(wchar_t const* className) {
    return lstrcmpW(className, L"Progman") == 0 ||
           lstrcmpW(className, L"WorkerW") == 0 ||
           lstrcmpW(className, L"Shell_TrayWnd") == 0 ||
           lstrcmpW(className, L"Shell_SecondaryTrayWnd") == 0 ||
           lstrcmpW(className, L"Windows.UI.Core.CoreWindow") == 0;
}

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* context = reinterpret_cast<EnumContext*>(lParam);
    if (!context) {
        return TRUE;
    }
    if (hwnd == context->exclude) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE; // 非表示・最小化中はキャプチャできない
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == 0 || processId == context->ownProcessId) {
        return TRUE; // 自分自身のウィンドウは除外
    }

    const int titleLength = GetWindowTextLengthW(hwnd);
    if (titleLength <= 0) {
        return TRUE; // タイトルの無いウィンドウ（不可視のヘルパーなど）は除外
    }

    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE; // 別の仮想デスクトップや UWP の休止中のウィンドウ
    }

    const LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }

    wchar_t className[256]{};
    GetClassNameW(hwnd, className, static_cast<int>(_countof(className)));
    if (IsShellWindow(className)) {
        return TRUE;
    }

    RECT rect{};
    if (!GetWindowRect(hwnd, &rect)) {
        return TRUE;
    }
    if ((rect.right - rect.left) < 16 || (rect.bottom - rect.top) < 16) {
        return TRUE;
    }

    WindowEntry entry;
    entry.hwnd = hwnd;
    entry.title.resize(static_cast<size_t>(titleLength) + 1);
    const int copied = GetWindowTextW(hwnd, entry.title.data(), titleLength + 1);
    if (copied <= 0) {
        return TRUE;
    }
    entry.title.resize(static_cast<size_t>(copied));
    entry.processName = GetProcessName(processId);

    context->out->push_back(std::move(entry));
    return TRUE;
}

std::wstring EscapeForMenu(std::wstring const& text) {
    std::wstring escaped;
    escaped.reserve(text.size() + 8);
    for (wchar_t ch : text) {
        if (ch == L'&') {
            escaped.append(L"&&"); // メニューのアクセラレータ記号をエスケープ
        } else if (ch == L'\t') {
            escaped.push_back(L' ');
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

std::wstring Truncate(std::wstring const& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength - 1) + L"…";
}

} // namespace

std::wstring ProcessImageName(DWORD processId) {
    return GetProcessName(processId);
}

std::vector<WindowEntry> EnumerateCapturableWindows(HWND exclude) {
    std::vector<WindowEntry> windows;
    EnumContext context;
    context.out = &windows;
    context.exclude = exclude;
    context.ownProcessId = GetCurrentProcessId();

    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&context));
    return windows;
}

size_t ShowWindowPickerMenu(HWND owner, std::vector<WindowEntry> const& windows) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return kNoWindow;
    }

    AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"キャプチャするウィンドウを選択");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (windows.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"（追加できるウィンドウがありません）");
    } else {
        const size_t count = (std::min)(windows.size(), kMaxMenuEntries);
        for (size_t i = 0; i < count; ++i) {
            const WindowEntry& entry = windows[i];
            std::wstring label = Truncate(entry.title, 52);
            label = EscapeForMenu(label);
            if (!entry.processName.empty()) {
                label += L"  —  ";
                label += EscapeForMenu(Truncate(entry.processName, 28));
            }
            AppendMenuW(menu, MF_STRING, kMenuItemBase + static_cast<UINT>(i), label.c_str());
        }
    }

    POINT cursor{};
    GetCursorPos(&cursor);

    const UINT command = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        cursor.x,
        cursor.y,
        owner,
        nullptr);

    DestroyMenu(menu);

    if (command < kMenuItemBase) {
        return kNoWindow;
    }
    const size_t index = static_cast<size_t>(command - kMenuItemBase);
    if (index >= windows.size() || index >= kMaxMenuEntries) {
        return kNoWindow;
    }
    return index;
}

} // namespace mcv
