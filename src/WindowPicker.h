// MultiCapView (MCV) - キャプチャできるウィンドウの列挙と選択メニュー
#pragma once

#include "Common.h"

namespace mcv {

struct WindowEntry {
    HWND hwnd = nullptr;
    std::wstring title;
    std::wstring processName;
};

// デスクトップ上の「キャプチャできそうな」トップレベルウィンドウを Z オーダー順で返す。
// exclude には自分自身のウィンドウを渡す（自分を映すと無限に縮小していくため）。
std::vector<WindowEntry> EnumerateCapturableWindows(HWND exclude);

// プロセス ID から実行ファイル名（拡張子つき。例: notepad.exe）を取る。取れなければ空。
// レイアウトの復元で「どのアプリのウィンドウだったか」を照合するために使う。
std::wstring ProcessImageName(DWORD processId);

// カーソル位置にウィンドウ選択メニューを出す。選ばれた添字を返す。キャンセル時は kNoWindow。
inline constexpr size_t kNoWindow = static_cast<size_t>(-1);
size_t ShowWindowPickerMenu(HWND owner, std::vector<WindowEntry> const& windows);

} // namespace mcv
