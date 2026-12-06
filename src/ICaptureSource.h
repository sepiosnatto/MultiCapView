// MultiCapView (MCV) - キャンバスに並べる「ソース」の共通インターフェース
//
// ソースは 3 種類ある。
//   - CaptureSource     … ウィンドウ / 画面全体（Windows.Graphics.Capture）
//   - VideoDeviceSource … 映像キャプチャデバイス（DirectShow。ゲーム機の USB キャプチャボード・Web カメラなど）
//   - TextSource        … 字幕（Direct2D + DirectWrite で描いたアルファ付きの文字）
// App はこのインターフェースだけを通してどれも同じように扱う（描画・移動・リサイズ・
// トリミング・補間モードはソースの種類を区別しない）。
#pragma once

#include "Common.h"

namespace mcv {

class ICaptureSource {
public:
    ICaptureSource() = default;
    virtual ~ICaptureSource() = default;

    ICaptureSource(ICaptureSource const&) = delete;
    ICaptureSource& operator=(ICaptureSource const&) = delete;

    virtual void Stop() = 0;

    // ウィンドウのソースなら対象の HWND。デバイスのソースは nullptr。
    virtual HWND TargetWindow() const noexcept = 0;

    // 音声（WASAPI プロセスループバック）に使うプロセス ID。デバイスのソースは 0。
    virtual DWORD ProcessId() const noexcept = 0;

    virtual std::wstring const& Title() const noexcept = 0;

    // 取れなくなった（ウィンドウが閉じた・デバイスが抜かれた等）ら true。
    // true になったソースは App がキャンバスから取り除く。
    virtual bool IsClosed() const noexcept = 0;

    // 映像のアスペクト比（幅 / 高さ）。最初のフレームまでは推定値。
    virtual float ContentAspect() const = 0;

    // テクスチャがアルファ付き（プリマルチプライド）か。
    // true のソース（字幕）は、Renderer が ONE / INV_SRC_ALPHA のブレンドで重ねる。
    virtual bool HasAlpha() const noexcept { return false; }

    // マウスカーソルの表示 / 非表示を切り替えられるソースか（ウィンドウ・画面全体だけ true）。
    // 対応しないソースは既定のまま（何もしない）。
    virtual bool SupportsCursorToggle() const noexcept { return false; }
    virtual bool IsCursorVisible() const noexcept { return false; }
    // 実行中でも切り替えられる（次のフレームから反映される）。
    virtual void SetCursorVisible(bool /*visible*/) noexcept {}

    // 描画スレッドから毎フレーム呼ぶ。最新フレームを内部テクスチャへコピーし、その SRV を返す。
    // まだフレームが来ていなければ nullptr。
    virtual ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) = 0;
};

} // namespace mcv
