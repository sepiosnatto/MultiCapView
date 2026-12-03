// MultiCapView (MCV) - メインウィンドウとアプリケーション
#pragma once

#include "Common.h"
#include "Renderer.h"
#include "CaptureSource.h"

namespace mcv {

class App {
public:
    App() = default;
    ~App();

    App(App const&) = delete;
    App& operator=(App const&) = delete;

    bool Initialize(HINSTANCE instance, int showCommand);
    int Run();

private:
    struct SourceItem {
        std::unique_ptr<CaptureSource> capture;
        // キャンバスに対する正規化座標（0.0 - 1.0）。ウィンドウをリサイズしても配置が保たれる。
        float x = 0.05f;
        float y = 0.05f;
        float w = 0.40f;
        float h = 0.40f;
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    bool CreateMainWindow(HINSTANCE instance, int showCommand);
    HMENU BuildMenuBar();
    bool CreateWinRTDevice();

    bool OnCreate();
    void OnSize(int width, int height);
    void OnPaint();
    void OnCommand(UINT commandId);
    void OnKeyDown(WPARAM key);
    void OnMouseMove(POINT const& point);
    void OnMouseLeave();
    void OnLeftButtonDown(POINT const& point);
    void OnLeftButtonUp(POINT const& point);
    void OnRightButtonUp(POINT const& point);
    void OnDestroy();

    void Render();
    void PruneClosedSources();

    void AddSource();
    void ClearSources();
    void RemoveSource(size_t index);
    void ShowCanvasContextMenu(POINT const& point);
    void PlaceNewSource(SourceItem& item);
    void ResetDrag();

    int HitTest(POINT const& point) const;
    int HitTestCorner(int index, POINT const& point) const;
    bool GetSourceBoxPixels(int index, RectF& box) const;
    void ApplyDrag(POINT const& point);
    void UpdateCursor(POINT const& point);

    void UpdateTitle();
    void AdjustSelectionAfterRemoval(size_t removedIndex);

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    Renderer m_renderer;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice m_rtDevice{ nullptr };
    std::vector<SourceItem> m_sources;

    int m_dragIndex = -1;
    int m_dragCorner = -1; // -1: 移動, 0: 左上, 1: 右上, 2: 左下, 3: 右下
    POINT m_dragStart{};
    float m_dragOriginX = 0.0f;
    float m_dragOriginY = 0.0f;
    float m_dragOriginW = 0.0f;
    float m_dragOriginH = 0.0f;

    int m_hoverIndex = -1;
    int m_selectedIndex = -1;
    bool m_running = true;
    bool m_trackingMouseLeave = false;
};

} // namespace mcv
