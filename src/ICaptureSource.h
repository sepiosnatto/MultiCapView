// MultiCapView (MCV) - キャンバスに並べる「ソース」の共通インターフェース
//
// ソースは 2 種類ある。
//   - CaptureSource     … ウィンドウ（Windows.Graphics.Capture）
//   - VideoDeviceSource … 映像キャプチャデバイス（Media Foundation。ゲーム機の USB キャプチャボード・Web カメラなど）
// App はこのインターフェースだけを通して両方を同じように扱う（描画・移動・リサイズ・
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

    // 描画スレッドから毎フレーム呼ぶ。最新フレームを内部テクスチャへコピーし、その SRV を返す。
    // まだフレームが来ていなければ nullptr。
    virtual ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) = 0;
};

} // namespace mcv
