// MultiCapView (MCV) - Direct3D 11 レンダラー
// 1 枚のスワップチェーンに、キャプチャしたテクスチャを矩形に描画する。
#pragma once

#include "Common.h"

namespace mcv {

class Renderer {
public:
    Renderer() = default;
    ~Renderer();

    Renderer(Renderer const&) = delete;
    Renderer& operator=(Renderer const&) = delete;

    // ウィンドウのクライアント領域サイズでデバイス・スワップチェーン・パイプラインを作る。
    bool Initialize(HWND hwnd);
    void Shutdown();

    // WM_SIZE から呼ぶ。0 サイズ（最小化）は無視する。
    void Resize(UINT width, UINT height);

    bool IsValid() const noexcept { return m_swapChain != nullptr; }
    bool BeginFrame(float r, float g, float b, float a);
    // uv はテクスチャに対する正規化矩形（0.0 - 1.0）。トリミング（クロップ）に使う。
    void DrawTexture(
        ID3D11ShaderResourceView* srv,
        RectF const& dest,
        RectF const& uv = RectF{ 0.0f, 0.0f, 1.0f, 1.0f });
    void DrawSolid(RectF const& dest, float const color[4]);
    // Present の HRESULT を返す（DXGI_STATUS_OCCLUDED は呼び出し側で待つ）。
    HRESULT EndFrame();

    ID3D11Device* Device() const noexcept { return m_device.get(); }
    ID3D11DeviceContext* Context() const noexcept { return m_context.get(); }
    UINT Width() const noexcept { return m_width; }
    UINT Height() const noexcept { return m_height; }

private:
    bool CreateDeviceAndSwapChain(HWND hwnd, UINT width, UINT height);
    bool CreatePipeline();
    bool CreateRenderTarget();
    void ReleaseRenderTarget();

    void UpdateRectConstant(RectF const& dest, RectF const& uv);
    void UpdateColorConstant(float const color[4]);

    winrt::com_ptr<ID3D11Device> m_device;
    winrt::com_ptr<ID3D11DeviceContext> m_context;
    winrt::com_ptr<IDXGISwapChain1> m_swapChain;
    winrt::com_ptr<ID3D11RenderTargetView> m_rtv;

    winrt::com_ptr<ID3D11VertexShader> m_vs;
    winrt::com_ptr<ID3D11PixelShader> m_psTexture;
    winrt::com_ptr<ID3D11PixelShader> m_psSolid;
    winrt::com_ptr<ID3D11Buffer> m_rectCB;
    winrt::com_ptr<ID3D11Buffer> m_colorCB;
    winrt::com_ptr<ID3D11SamplerState> m_sampler;
    winrt::com_ptr<ID3D11BlendState> m_blend;
    winrt::com_ptr<ID3D11RasterizerState> m_raster;

    UINT m_width = 0;
    UINT m_height = 0;
};

} // namespace mcv
