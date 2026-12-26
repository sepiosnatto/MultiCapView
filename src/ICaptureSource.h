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

    // 取れなくなった（ウィンドウが閉じた・モニターが外れた・デバイスが
    // 抜かれた等）ら true。ウィンドウ / 画面全体は GraphicsCaptureItem.Closed
    // と対象の生存確認（HWND の再利用はプロセス ID の照合で弾く）、
    // デバイスは EC_DEVICE_LOST 等で検知する。
    // true になったソースは App が待機へ移す（設定を保って繋ぎ直す）。
    // 一度 true になったら、そのソースでは戻らない（開き直しは新しいソースで）。
    virtual bool IsClosed() const noexcept = 0;

    // 映像のアスペクト比（幅 / 高さ）。最初のフレームまでは推定値。
    virtual float ContentAspect() const = 0;

    // テクスチャの中身が上下逆（ボトムアップ）か。true のソース（DirectShow の
    // RGB32 が下から上に並ぶキャプチャデバイス）は、App が UV の V を反転して描く。
    // CPU 側で行を逆順に詰め直すコピーを避けるための仕組み。
    virtual bool FlipVertical() const noexcept { return false; }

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
