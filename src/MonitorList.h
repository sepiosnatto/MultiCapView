// MultiCapView (MCV) - 接続しているモニター（画面全体）の列挙
//
// 「画面全体」ソースの取り込み対象を選ぶための一覧を作る。解像度とプライマリ判定を
// 付けた分かりやすい名前（例: 「ディスプレイ 1 (1920x1080) [主]」）にする。
#pragma once

#include "Common.h"

namespace mcv {

struct MonitorEntry {
    HMONITOR monitor = nullptr;
    RECT bounds{};      // デスクトップ座標の矩形（プライマリの左上が (0,0) とは限らない）
    int width = 0;      // bounds の幅（ピクセル）
    int height = 0;     // bounds の高さ（ピクセル）
    bool primary = false;
    std::wstring deviceName;  // \\.\DISPLAY1 など（MONITORINFOEXW の szDevice）
    std::wstring displayName; // モニターの型番（取れなければ空）
    std::wstring label;       // メニュー／コンボに出す名前
};

// 接続しているモニターを EnumDisplayMonitors の順で返す。
// 解像度はデスクトップ座標（DPI スケール前の仮想画面座標）の値。
std::vector<MonitorEntry> EnumerateMonitors();

} // namespace mcv
