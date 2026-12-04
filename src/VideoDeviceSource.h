// MultiCapView (MCV) - 映像キャプチャデバイス（Media Foundation）のソース
//
// USB キャプチャボード（ゲーム機の HDMI 取り込みなど）や Web カメラを、
// Windows 標準の Media Foundation で直接開いて映像を取り出す。
// 外部ライブラリは使わない（Windows SDK の mfplat / mf / mfreadwrite / mfuuid のみ）。
//
//   EnumerateVideoCaptureDevices … 接続中のデバイスの FriendlyName / SymbolicLink を列挙
//   VideoDeviceSource            … 1 台のデバイスを開き、専用スレッドで最新フレームを保持
//
// Media Foundation のビデオプロセッサに RGB32（メモリ上は BGRA32）へ変換させ、
// 描画スレッドで D3D11 のテクスチャ（DXGI_FORMAT_B8G8R8A8_UNORM）へコピーするので、
// ウィンドウのソースと同じくトリミング・補間モードがそのまま効く。
//
// 遅延を減らすための作り:
//   - ソースリーダーを MF_LOW_LATENCY で開き、Media Foundation 内部の先読みを止める
//   - 非圧縮のネイティブ形式（YUY2 / NV12 / RGB32 など）を、同じ解像度・FPS なら
//     圧縮形式（MJPEG など）より優先して選ぶ（ソフトウェアデコードの遅れを避ける）
//   - フレームの受け渡しは「書き込みバッファ ↔ 最新バッファ」のポインタ入れ替えだけにして、
//     コピーはサンプル → 書き込みバッファの 1 回で済ませる
#pragma once

#include "ICaptureSource.h"

// Media Foundation の型（IMFMediaSource / IMFSourceReader / IMFSample など）を
// 完全型としてこのヘッダー内で使うため、ここで明示的にインクルードする。
// メンバに winrt::com_ptr<IMFSourceReader> を持つと、このヘッダーを読むすべての
// 翻訳単位で com_ptr の解放処理（unconditional_release_ref）が実体化されるので、
// 前方宣言だけだと C2027（認識できない型）になる。
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace mcv {

// 接続中の映像キャプチャデバイス 1 台ぶんの情報。
struct VideoDeviceEntry {
    std::wstring friendlyName; // メニューに出す名前（「USB Video」など）
    std::wstring symbolicLink; // デバイスを開くための一意な ID
};

// Media Foundation を初期化して、接続中の全ビデオキャプチャデバイスを列挙する。
// 失敗・0 台のときは空の配列を返す（理由は OutputDebugStringW に出す）。
std::vector<VideoDeviceEntry> EnumerateVideoCaptureDevices();

// カーソル位置にデバイス選択メニューを出す。選ばれた添字を返す。キャンセル時は kNoVideoDevice。
inline constexpr size_t kNoVideoDevice = static_cast<size_t>(-1);
size_t ShowVideoDevicePickerMenu(HWND owner, std::vector<VideoDeviceEntry> const& devices);

class VideoDeviceSource final : public ICaptureSource {
public:
    VideoDeviceSource() = default;
    ~VideoDeviceSource() override;

    // 失敗すると winrt::hresult_error を投げる（呼び出し側がメッセージを出す）。
    // Open が返った時点で最初のフレームを待っている状態になっている。
    void Start(std::wstring const& symbolicLink, std::wstring title);

    void Stop() override;

    HWND TargetWindow() const noexcept override { return nullptr; } // ウィンドウではない
    DWORD ProcessId() const noexcept override { return 0; }         // 音声は録音デバイス経由（App 側で紐づけ）
    std::wstring const& Title() const noexcept override { return m_title; }
    bool IsClosed() const noexcept override { return m_closed.load(); }

    float ContentAspect() const override;

    ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) override;

private:
    // 1 枚ぶんのフレーム（密に詰めた BGRA = 幅 * 4 バイト × 高さ）。
    // 読み取りスレッドと描画スレッドは shared_ptr を入れ替えるだけで受け渡すので、
    // ピクセルのコピーは「サンプル → 書き込みバッファ」の 1 回だけになる。
    struct FrameBuffer {
        std::vector<uint8_t> pixels;
        int width = 0;
        int height = 0;
        uint64_t serial = 0; // 新しいフレームほど大きい（0 は「まだ何も入っていない」）
    };

    // デバイスを開き、ネイティブのメディアタイプを選んで RGB32 出力に設定する。
    // Media Foundation の初期化（MFStartup）もここで行う。
    HRESULT OpenDevice();
    void ReleaseReader();

    // 読み取りスレッド本体。ReadSample をループして最新フレームを更新する。
    void ReadLoopThread();
    void ReadLoop();

    // サンプル 1 個を、ストライドを詰めた BGRA の書き込みバッファへコピーし、
    // 完了したら最新バッファと入れ替える（ポインタの入れ替えだけ）。
    bool CopyFrameFromSample(IMFSample* sample, int width, int height);

    // CURRENTMEDIATYPECHANGED のときに、実際の出力サイズを取り直す。
    void UpdateFrameSizeFromReader();

    std::wstring m_symbolicLink;
    std::wstring m_title;

    winrt::com_ptr<IMFMediaSource> m_mediaSource;
    winrt::com_ptr<IMFSourceReader> m_reader;
    std::mutex m_readerMutex; // m_reader / m_mediaSource は Stop の Flush と読み取りスレッドで共有

    std::thread m_thread;
    HANDLE m_stopEvent = nullptr;

    bool m_mfStarted = false; // MFStartup したか（Start / Stop は UI スレッドだけが触る）

    mutable std::mutex m_mutex;
    // ダブルバッファ（ポインタスワップ方式）。
    //   m_writeBuffer  … 読み取りスレッド専用。ここに 1 回だけ書き込む
    //   m_readyBuffer  … m_mutex で守る。最新フレーム（書き込み完了後にスワップで入る）
    //   m_renderBuffer … 描画スレッド専用。ロックの外でアップロードするフレーム
    //   m_spareBuffer  … 使い終わったバッファを戻しておく場所（毎フレームの確保を避ける）
    std::shared_ptr<FrameBuffer> m_writeBuffer;
    std::shared_ptr<FrameBuffer> m_readyBuffer;
    std::shared_ptr<FrameBuffer> m_renderBuffer;
    std::shared_ptr<FrameBuffer> m_spareBuffer;
    int m_frameWidth = 0;
    int m_frameHeight = 0;
    uint64_t m_frameSerial = 0;    // 新しいフレームが来るたびに 1 増える（m_mutex で守る）
    uint64_t m_uploadedSerial = 0; // テクスチャへ書き込んだフレームの番号（描画スレッド専用）
    float m_aspect = 16.0f / 9.0f;

    winrt::com_ptr<ID3D11Texture2D> m_texture;
    winrt::com_ptr<ID3D11ShaderResourceView> m_srv;
    int m_texWidth = 0;
    int m_texHeight = 0;

    std::atomic<bool> m_stopped{ false };
    std::atomic<bool> m_closed{ false };

    // 切り分け用のカウンタ（OutputDebugStringW に出す）
    std::atomic<uint64_t> m_framesRead{ 0 };
    std::atomic<uint64_t> m_readFailures{ 0 };
    std::atomic<uint64_t> m_copyFailures{ 0 };
    uint64_t m_acquireCalls = 0; // 描画スレッドだけが触る
};

} // namespace mcv
