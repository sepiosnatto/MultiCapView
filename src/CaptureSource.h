// MultiCapView (MCV) - 1 つのウィンドウのキャプチャ
// Windows.Graphics.Capture でウィンドウの映像を取得し、D3D11 テクスチャとして
// 描画スレッドに渡す。フレームの受け取りはキャプチャ専用スレッドで行うため、
// フレームの受け渡しは mutex で保護している。
#pragma once

#include "Common.h"

namespace mcv {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;
namespace wgdx = winrt::Windows::Graphics::DirectX;

class CaptureSource {
public:
    CaptureSource() = default;
    ~CaptureSource();

    CaptureSource(CaptureSource const&) = delete;
    CaptureSource& operator=(CaptureSource const&) = delete;

    // 失敗すると winrt::hresult_error を投げる。
    void Start(wgdd::IDirect3DDevice const& rtDevice, ID3D11Device* d3dDevice, HWND target, std::wstring title);
    void Stop();

    HWND TargetWindow() const noexcept { return m_target; }
    std::wstring const& Title() const noexcept { return m_title; }
    bool IsClosed() const noexcept { return m_closed.load(); }

    // キャプチャした映像のアスペクト比（幅 / 高さ）。最初のフレームまではウィンドウサイズから推定。
    float ContentAspect() const;

    // 描画スレッドから毎フレーム呼ぶ。最新フレームを内部テクスチャへコピーし、その SRV を返す。
    // まだフレームが来ていなければ nullptr。
    ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device);

private:
    void OnFrameArrived(wgc::Direct3D11CaptureFramePool const& pool, winrt::Windows::Foundation::IInspectable const& args);
    void ClosePendingFrameLocked();

    wgc::GraphicsCaptureItem m_item{ nullptr };
    wgc::Direct3D11CaptureFramePool m_framePool{ nullptr };
    wgc::GraphicsCaptureSession m_session{ nullptr };
    wgdd::IDirect3DDevice m_rtDevice{ nullptr };
    ID3D11Device* m_d3dDevice = nullptr; // Renderer が所有。ここでは所有しない。

    HWND m_target = nullptr;
    std::wstring m_title;
    winrt::event_token m_frameArrivedToken{};
    bool m_handlerRegistered = false;
    int m_poolWidth = 0;
    int m_poolHeight = 0;

    mutable std::mutex m_mutex;
    wgc::Direct3D11CaptureFrame m_pending{ nullptr };
    winrt::com_ptr<ID3D11Texture2D> m_texture;
    winrt::com_ptr<ID3D11ShaderResourceView> m_srv;
    DXGI_FORMAT m_texFormat = DXGI_FORMAT_UNKNOWN;
    int m_texWidth = 0;
    int m_texHeight = 0;
    float m_aspect = 1.0f;

    std::atomic<bool> m_stopped{ false };
    std::atomic<bool> m_closed{ false };
};

} // namespace mcv
