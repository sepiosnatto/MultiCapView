// MultiCapView (MCV) - 映像キャプチャデバイス（DirectShow）のソース
//
// USB キャプチャボード（ゲーム機の HDMI 取り込みなど）や Web カメラを、
// AmarecTV や qBlank と同じ DirectShow のパイプラインで開いて映像を取り出す。
// 外部ライブラリは使わない（Windows SDK の strmiids / quartz のみ）。
//
//   EnumerateVideoCaptureDevices … CLSID_VideoInputDeviceCategory のデバイスを列挙
//   VideoDeviceSource            … 1 台のデバイスを開き、専用スレッドで最新フレームを保持
//
//  デバイス（IAMStreamConfig で選んだネイティブ形式）
//    → SampleGrabber（RGB32 を要求。色変換が必要なら Color Space Converter を挟む）
//    → NullRenderer
//
// 遅延を減らすための作り:
//   - IMediaFilter::SetSyncSource(nullptr) でリファレンスクロックを外す。レンダラの
//     タイムスタンプ待ち・先読みがゼロになり、届いたフレームがすぐ BufferCB へ来る
//   - ネイティブ形式は 1920x1080 以下で「最大の解像度 → 最大 FPS → 非圧縮優先」で選ぶ
//     （MJPEG はソフトウェアデコードのぶん遅れるので、同条件なら非圧縮を優先）
//   - フレームの受け渡しは「書き込みバッファ ↔ 最新バッファ」のポインタ入れ替えだけにして、
//     コピーは SampleGrabber のバッファ → 書き込みバッファの 1 回で済ませる
//   - DirectShow の RGB32 は biHeight が正のとき下から上に並ぶ。行を逆順に詰め直す
//     コピーはせず、そのままテクスチャへ入れて描画時の UV 反転で戻す（FlipVertical）
#pragma once

#include "DirectShowCommon.h"
#include "ICaptureSource.h"
#include "AudioGraphTap.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <thread>
#include <vector>

namespace mcv {

// 接続中の映像キャプチャデバイス 1 台ぶんの情報。
struct VideoDeviceEntry {
    std::wstring friendlyName; // メニューに出す名前（「USB Video」など）
    std::wstring devicePath;   // デバイスを開くための ID（DevicePath。無ければ DisplayName）
    std::wstring displayName;  // IMoniker::GetDisplayName（一意な名前）
};

// 接続中のすべてのビデオキャプチャデバイスを列挙する。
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
    // Open が返った時点でグラフは実行中（最初のフレームを待っている状態）になっている。
    void Start(std::wstring const& devicePath, std::wstring title);

    // 映像デバイスと録音デバイスを「1 つの同じ DirectShow グラフ」で開いて同時に Run する
    // （AmarecTV と同じ構成）。USB キャプチャボードによっては、映像と音声を別のグラフで
    // 開くと音声エンドポイントが起きず、音声が 1 バイトも届かないため。
    //   audioDevicePath … 録音デバイスの DevicePath（空なら映像だけ）
    //   audioPush       … 受け取った PCM の渡し先（AudioMixer::PushExternalAudio）
    // 音声側の接続に失敗しても映像はそのまま開く（HasSharedAudio() が false になる）。
    void StartWithAudio(
        std::wstring const& devicePath,
        std::wstring title,
        std::wstring const& audioDevicePath,
        AudioPushCallback audioPush,
        WORD audioTargetChannels,
        DWORD audioTargetRate);

    // いま開いているグラフに録音デバイスが同居しているか。
    bool HasSharedAudio() const noexcept { return m_sharedAudio.load(); }

    // 同居している録音デバイスの名前（メニュー表示用。空なら不明）。
    // Start / StartWithAudio が戻ったあとに呼ぶ（グラフ構築中に決まる）。
    std::wstring SharedAudioName() const { return m_audioName; }

    // 音声側の接続に失敗した理由（HasSharedAudio() が false のとき）。
    std::wstring const& LastAudioError() const noexcept { return m_audioError; }

    // このソースが開いている映像デバイスの DevicePath（音声を紐づけて開き直すときに使う）。
    std::wstring const& DevicePath() const noexcept { return m_devicePath; }

    void Stop() override;

    HWND TargetWindow() const noexcept override { return nullptr; } // ウィンドウではない
    DWORD ProcessId() const noexcept override { return 0; }         // 音声は録音デバイス経由（App 側で紐づけ）
    std::wstring const& Title() const noexcept override { return m_title; }
    bool IsClosed() const noexcept override { return m_closed.load(); }

    float ContentAspect() const override;

    // テクスチャへ入れたフレームがボトムアップ（上下逆）か。
    // 描画スレッドが AcquireLatest の直後に読むので、アップロード済みフレームの向きを返す。
    bool FlipVertical() const noexcept override { return m_textureBottomUp; }

    ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) override;

private:
    // SampleGrabber の BufferCB を受け取るコールバック（GrabberCallback の実体は .cpp）。
    // これを作ることで、DirectShow のストリーミングスレッドから直接フレームを受け取れる。
    class GrabberCallback;

    // 1 枚ぶんのフレーム（密に詰めた BGRA = 幅 * 4 バイト × 高さ）。
    // ストリーミングスレッドと描画スレッドは shared_ptr を入れ替えるだけで受け渡すので、
    // ピクセルのコピーは「SampleGrabber のバッファ → 書き込みバッファ」の 1 回だけになる。
    struct FrameBuffer {
        std::vector<uint8_t> pixels;
        int width = 0;
        int height = 0;
        uint64_t serial = 0; // 新しいフレームほど大きい（0 は「まだ何も入っていない」）
        bool bottomUp = false; // pixels が下から上に並んでいるか（描画時の UV 反転用）
    };

    // ワーカースレッド（COM を MTA で初期化し、グラフの構築 → 実行 → 後始末までを担う）。
    void WorkerThread();

    // Start / StartWithAudio の共通処理。音声は空なら映像だけを開く。
    void Begin(
        std::wstring const& devicePath,
        std::wstring title,
        std::wstring const& audioDevicePath,
        AudioPushCallback audioPush,
        WORD audioTargetChannels,
        DWORD audioTargetRate);

    // デバイスを開き、形式を選んでグラフ（SampleGrabber まで）を組み立てる。
    HRESULT OpenDevice();
    HRESULT ConnectGrabber(IPin* capturePin);
    void CloseGraph();
    void PumpGraphEvents();

    // BufferCB から呼ばれる。1 枚を書き込みバッファへ詰めて、最新バッファと入れ替える。
    void OnVideoBuffer(BYTE const* buffer, long length);

    void PublishInit(HRESULT result, std::wstring message);
    HRESULT FailOpen(HRESULT result, std::wstring message);

    std::wstring m_devicePath;
    std::wstring m_title;
    std::wstring m_sourceName; // デバイスの FriendlyName（ログ用）

    // --- 同じグラフに同居させる録音デバイス（ワーカースレッドだけが触る） ---
    std::wstring m_audioDevicePath;      // 空なら映像だけ
    AudioPushCallback m_audioPush;       // 受け取った PCM の渡し先
    WORD m_audioTargetChannels = 2;      // ミキサー出力の形式（音声形式の候補選びに使う）
    DWORD m_audioTargetRate = 48000;
    std::unique_ptr<AudioGraphTap> m_audioTap;
    std::atomic<bool> m_sharedAudio{ false };
    std::wstring m_audioName;  // 同居している録音デバイスの FriendlyName（ログ・表示用）
    std::wstring m_audioError; // 音声側の接続に失敗した理由（Start から戻る前に決まる）

    // --- DirectShow グラフ（ワーカースレッドだけが触る） ---
    winrt::com_ptr<IGraphBuilder> m_graph;
    winrt::com_ptr<ICaptureGraphBuilder2> m_builder;
    winrt::com_ptr<IMediaControl> m_control;
    winrt::com_ptr<IMediaEvent> m_event;
    winrt::com_ptr<IBaseFilter> m_sourceFilter;
    winrt::com_ptr<IBaseFilter> m_grabberFilter;
    winrt::com_ptr<ISampleGrabber> m_grabber;
    winrt::com_ptr<IBaseFilter> m_nullRenderer;
    winrt::com_ptr<ISampleGrabberCB> m_callback; // コールバックを生かしておく参照
    GrabberCallback* m_callbackRaw = nullptr;    // Detach 用（Stop 中に呼ばれても安全にする）

    std::thread m_thread;
    HANDLE m_stopEvent = nullptr;

    // Start がグラフの準備完了（または失敗）を待つための受け渡し。
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    bool m_initDone = false;
    HRESULT m_initResult = E_FAIL;
    std::wstring m_initMessage;

    // 入力フレームの並び（ワーカースレッドがグラフ構築時に決める。実行中は変わらない）
    int m_stride = 0;
    std::atomic<bool> m_bottomUp{ false };

    mutable std::mutex m_mutex;
    // ダブルバッファ（ポインタスワップ方式）。
    //   m_writeBuffer  … ストリーミングスレッド専用。ここに 1 回だけ書き込む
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
    // テクスチャに入っているフレームの向き（描画スレッド専用。FlipVertical が返す）。
    bool m_textureBottomUp = false;

    std::atomic<bool> m_stopped{ false };
    std::atomic<bool> m_closed{ false };

    // 切り分け用のカウンタ（OutputDebugStringW に出す）
    std::atomic<uint64_t> m_framesRead{ 0 };
    std::atomic<uint64_t> m_copyFailures{ 0 };
    uint64_t m_acquireCalls = 0; // 描画スレッドだけが触る
};

} // namespace mcv
