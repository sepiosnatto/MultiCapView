// MultiCapView (MCV) - Direct3D 11 レンダラー
// 1 枚のスワップチェーンに、キャプチャしたテクスチャを矩形に描画する。
#pragma once

#include "Common.h"

namespace mcv {

// スケーリング（拡大・縮小）時の補間モード。
// 前の 2 つはサンプラーのフィルタで切り替え、後ろの 3 つはピクセルシェーダーで実装する。
enum class ScaleMode {
    NearestNeighbor, // ドット絵向け（POINT サンプラー）
    Bilinear,        // 標準・軽量（LINEAR サンプラー、既定）
    Bicubic,         // Catmull-Rom 4x4
    Lanczos3,        // Lanczos-3 6x6
    NisSharpen,      // NIS / CAS 風のエッジ適応シャープニング
};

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

    // GPU デバイスが失われたか（ドライバのリセット・GPU の取り外し等）。
    // Present / ResizeBuffers の失敗、または BeginFrame での
    // GetDeviceRemovedReason で検知し、一度立ったら戻らない
    // （失われたデバイスは復活しないため。Initialize し直すと消える）。
    // 立っている間 BeginFrame は false を返し、EndFrame は Present せずに
    // 理由の HRESULT を返す。App 側はこれを見て、通知の表示や
    // デバイスの作り直し（Shutdown → Initialize → ソースの開き直し）を行う。
    bool IsDeviceRemoved() const noexcept { return m_deviceRemoved; }
    // 失われた理由（DXGI_ERROR_DEVICE_REMOVED 等）。失われていなければ S_OK。
    HRESULT DeviceRemovedReason() const noexcept { return m_deviceRemovedReason; }

    bool BeginFrame(float r, float g, float b, float a);
    // uv はテクスチャに対する正規化矩形（0.0 - 1.0）。トリミング（クロップ）に使う。
    void DrawTexture(
        ID3D11ShaderResourceView* srv,
        RectF const& dest,
        RectF const& uv = RectF{ 0.0f, 0.0f, 1.0f, 1.0f });
    // アルファ付き（プリマルチプライド）のテクスチャを、下のソースに透かして描く。
    // 字幕ソースに使う（ブレンドを ONE / INV_SRC_ALPHA に切り替える）。
    void DrawTextureAlpha(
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

    // スケーリングの補間モード（DrawTexture の描画にすぐ反映される）
    void SetScaleMode(ScaleMode mode) noexcept { m_scaleMode = mode; }
    ScaleMode GetScaleMode() const noexcept { return m_scaleMode; }

private:
    bool CreateDeviceAndSwapChain(HWND hwnd, UINT width, UINT height);
    bool CreatePipeline();
    bool CreateRenderTarget();
    void ReleaseRenderTarget();
    // HRESULT がデバイス消失系なら印を付けて true を返す。
    // 理由は GetDeviceRemovedReason で取り直す（Present の戻り値より正確なため）。
    bool NotePossibleDeviceRemoval(HRESULT hr) noexcept;

    void UpdateRectConstant(RectF const& dest, RectF const& uv);
    void UpdateColorConstant(float const color[4]);
    // DrawTexture / DrawTextureAlpha の共通部分。alpha = true でプリマルチプライドのブレンド。
    void DrawTextureInternal(
        ID3D11ShaderResourceView* srv,
        RectF const& dest,
        RectF const& uv,
        bool alpha);

    winrt::com_ptr<ID3D11Device> m_device;
    winrt::com_ptr<ID3D11DeviceContext> m_context;
    winrt::com_ptr<IDXGISwapChain1> m_swapChain;
    winrt::com_ptr<ID3D11RenderTargetView> m_rtv;

    winrt::com_ptr<ID3D11VertexShader> m_vs;
    winrt::com_ptr<ID3D11PixelShader> m_psTexture;
    winrt::com_ptr<ID3D11PixelShader> m_psTextureAlpha; // 字幕（アルファ付き）用
    winrt::com_ptr<ID3D11PixelShader> m_psSolid;
    // 高品質スケーリング用（コンパイルに失敗したものは nullptr のまま = バイリニアで描く）
    winrt::com_ptr<ID3D11PixelShader> m_psBicubic;
    winrt::com_ptr<ID3D11PixelShader> m_psLanczos3;
    winrt::com_ptr<ID3D11PixelShader> m_psNisSharpen;
    winrt::com_ptr<ID3D11Buffer> m_rectCB;
    winrt::com_ptr<ID3D11Buffer> m_colorCB;
    winrt::com_ptr<ID3D11SamplerState> m_samplerLinear;
    winrt::com_ptr<ID3D11SamplerState> m_samplerPoint;
    winrt::com_ptr<ID3D11BlendState> m_blend;
    // プリマルチプライドのアルファ用（SrcBlend = ONE / DestBlend = INV_SRC_ALPHA）
    winrt::com_ptr<ID3D11BlendState> m_blendPremultiplied;
    winrt::com_ptr<ID3D11RasterizerState> m_raster;

    UINT m_width = 0;
    UINT m_height = 0;
    ScaleMode m_scaleMode = ScaleMode::Bilinear;
    bool m_deviceRemoved = false;
    HRESULT m_deviceRemovedReason = S_OK;
};

} // namespace mcv
