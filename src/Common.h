// MultiCapView (MCV) - 共通ヘッダー
// Windows ヘッダーと C++/WinRT のヘッダーを 1 か所にまとめる。
#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h> // ID3D11Multithread（Windows.Graphics.Capture のフリースレッド利用に必要）
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <dwmapi.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

// Win32（HWND / IDXGIDevice）と Windows.Graphics.Capture をつなぐ interop ヘッダー
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

namespace mcv {

// ピクセル単位の矩形（スクリーン座標ではなくクライアント座標）
struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float Width() const noexcept { return right - left; }
    float Height() const noexcept { return bottom - top; }
};

inline RectF MakeRect(float left, float top, float right, float bottom) noexcept {
    return RectF{ left, top, right, bottom };
}

// 与えられた矩形の中に、指定アスペクト比（幅 / 高さ）で収まる最大の矩形を返す（letterbox）。
inline RectF FitInside(RectF const& box, float aspect) noexcept {
    const float boxW = box.Width();
    const float boxH = box.Height();
    if (aspect <= 0.0f || boxW <= 0.0f || boxH <= 0.0f) {
        return box;
    }
    float w = 0.0f;
    float h = 0.0f;
    if (boxW / boxH > aspect) {
        h = boxH;
        w = boxH * aspect;
    } else {
        w = boxW;
        h = boxW / aspect;
    }
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    return MakeRect(cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f);
}

} // namespace mcv
