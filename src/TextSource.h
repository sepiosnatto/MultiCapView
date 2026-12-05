// MultiCapView (MCV) - 字幕（字幕少女風の透過文字）ソース
//
// DirectWrite で文字の輪郭（グリフのパス）を作り、Direct2D で
//   背景（半透明の帯）→ 縁取り → 文字本体
// の順に描いて、アルファ付き（プリマルチプライド）の D3D11 テクスチャにする。
// 文字や設定が変わったときだけテクスチャを作り直し、あとはそれを描画するだけ。
#pragma once

#include "Common.h"
#include "ICaptureSource.h"

#include <d2d1_1.h>
#include <dwrite.h>

namespace mcv {

// 字幕ソースの設定（ソースプロパティ画面から編集する）。
struct TextSettings {
    // 複数行対応（\n で改行）。初期値は動作確認用のサンプル。
    std::wstring text = L"字幕テスト\n好きな文字を出せます";
    std::wstring fontFamily = L"Meiryo";
    float fontSize = 48.0f; // 16 - 160（DIP = ピクセル）
    bool bold = true;
    bool italic = false;
    int alignment = 1; // 0: 左揃え, 1: 中央揃え, 2: 右揃え
    float textColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    float outlineWidth = 4.0f; // 0 - 16（0 で縁取りなし）
    float outlineColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    // アルファ 0 で完全透過（文字と縁取りだけ）。
    float backgroundColor[4] = { 0.0f, 0.0f, 0.0f, 0.45f };
};

class TextSource final : public ICaptureSource {
public:
    TextSource() = default;
    ~TextSource() override;

    TextSource(TextSource const&) = delete;
    TextSource& operator=(TextSource const&) = delete;

    // テクスチャを作る。device は Renderer が所有するもので、ここでは所有しない。
    // 作れなかったら false（メッセージは呼び出し側で出す）。
    bool Start(ID3D11Device* device, TextSettings const& settings);
    // 設定を差し替えて、その場でテクスチャを作り直す（描画フレームの外から呼ぶ）。
    void UpdateSettings(TextSettings const& settings);
    TextSettings const& Settings() const noexcept { return m_settings; }

    void Stop() override;

    HWND TargetWindow() const noexcept override { return nullptr; }
    DWORD ProcessId() const noexcept override { return 0; }
    std::wstring const& Title() const noexcept override { return m_title; }
    bool IsClosed() const noexcept override { return false; }
    // 字幕はアルファ付き（プリマルチプライド）のテクスチャ。Renderer はこれを
    // ONE / INV_SRC_ALPHA のブレンドで描く。
    bool HasAlpha() const noexcept override { return true; }

    float ContentAspect() const override;

    // 作ったテクスチャの SRV を返す（設定が変わって作り直しが必要なら、ここで作る）。
    ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) override;

private:
    // 文字をテクスチャへ描き直す。device が nullptr なら何もしない。
    bool Rebuild(ID3D11Device* device);

    TextSettings m_settings;
    std::wstring m_title = L"字幕";
    ID3D11Device* m_device = nullptr; // Renderer が所有。ここでは所有しない。

    winrt::com_ptr<ID2D1Factory1> m_d2dFactory;
    winrt::com_ptr<IDWriteFactory> m_dwriteFactory;

    winrt::com_ptr<ID3D11Texture2D> m_texture;
    winrt::com_ptr<ID3D11ShaderResourceView> m_srv;
    int m_textureWidth = 0;
    int m_textureHeight = 0;
    float m_aspect = 4.0f;
    // 作り直しの依頼（Start / UpdateSettings が立て、AcquireLatest が拾う）。
    bool m_dirty = true;
};

} // namespace mcv
