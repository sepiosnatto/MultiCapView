// MultiCapView (MCV) - 1 つのウィンドウ / モニター（画面全体）のキャプチャ
// Windows.Graphics.Capture でウィンドウの映像を取得し、D3D11 テクスチャとして
// 描画スレッドに渡す。フレームの受け取りはキャプチャ専用スレッドで行うため、
// フレームの受け渡しは mutex で保護している。
#pragma once

#include "Common.h"
#include "ICaptureSource.h"

namespace mcv {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;
namespace wgdx = winrt::Windows::Graphics::DirectX;

class CaptureSource final : public ICaptureSource {
public:
    CaptureSource() = default;
    ~CaptureSource() override;

    CaptureSource(CaptureSource const&) = delete;
    CaptureSource& operator=(CaptureSource const&) = delete;

    // 失敗すると winrt::hresult_error を投げる。
    // showCursor … 開始時からマウスカーソルを映像に含めるか（既定は含めない）。
    void Start(
        wgdd::IDirect3DDevice const& rtDevice,
        ID3D11Device* d3dDevice,
        HWND target,
        std::wstring title,
        bool showCursor = false);
    // モニター全体（画面全体）のキャプチャを始める。ウィンドウと同じ仕組み（WGC / D3D11）を
    // そのまま使うので、Recreate やフレームのコピーも共通の道筋で動く。
    // 失敗すると winrt::hresult_error を投げる。
    void StartMonitor(
        wgdd::IDirect3DDevice const& rtDevice,
        ID3D11Device* d3dDevice,
        HMONITOR monitor,
        std::wstring title,
        bool showCursor = false);
    void Stop() override;

    HWND TargetWindow() const noexcept override { return m_target; }
    // 画面全体（モニター）のソースなら対象の HMONITOR。ウィンドウのソースは nullptr。
    HMONITOR TargetMonitor() const noexcept { return m_monitor; }
    DWORD ProcessId() const noexcept override { return m_processId; }
    std::wstring const& Title() const noexcept override { return m_title; }
    bool IsClosed() const noexcept override { return m_closed.load(); }

    // キャプチャした映像のアスペクト比（幅 / 高さ）。最初のフレームまではウィンドウサイズから推定。
    float ContentAspect() const override;

    // マウスカーソルを映像に含めるか。実行中でも切り替えられる
    // （設定できない古い OS では何も起きない）。
    bool SupportsCursorToggle() const noexcept override { return true; }
    bool IsCursorVisible() const noexcept override { return m_cursorVisible.load(); }
    void SetCursorVisible(bool visible) noexcept override;

    // 描画スレッドから毎フレーム呼ぶ。最新フレームを内部テクスチャへコピーし、その SRV を返す。
    // まだフレームが来ていなければ nullptr。
    ID3D11ShaderResourceView* AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) override;

private:
    // Start / StartMonitor の共通部分（キャプチャアイテムを作ったあとの準備）。
    void BeginCaptureItem();
    // キャプチャアイテムを作る前の初期化（Start と StartMonitor で共通）。
    void Prepare(wgdd::IDirect3DDevice const& rtDevice, ID3D11Device* d3dDevice, std::wstring title);

    // いまの m_cursorVisible を GraphicsCaptureSession に反映する。
    // セッションが無い・古い OS で設定できない・例外が出たときは何もしない。
    void ApplyCursorSetting() noexcept;

    void OnFrameArrived(wgc::Direct3D11CaptureFramePool const& pool, winrt::Windows::Foundation::IInspectable const& args);
    void ProcessFrame(wgc::Direct3D11CaptureFramePool const& pool);
    void WaitForCallbackIdle();

    // 描画スレッドから呼ぶ。受け取ったフレームを自前のテクスチャへコピーして SRV を返す。
    // m_pending の取り出しは短いロックで済ませ、D3D のコピーはロックの外で行う
    // （コピーがドライバ側で待たされても、フレームの受け渡しが止まらないように）。
    ID3D11ShaderResourceView* CopyPendingFrame(ID3D11DeviceContext* context, ID3D11Device* device);
    // CopyPendingFrame が取り出したフレームの後片付け。
    // m_pending がまだ同じフレームなら閉じて空にし、差し替わっていたら古い方だけを閉じる。
    void FinishTakenFrame(wgc::Direct3D11CaptureFrame const& frame);

    // プールのサイズが実際の映像サイズと合っていないときに Recreate する。
    // Recreate はフレームプールを作ったのと同じスレッド（＝描画スレッド）から呼ぶ必要があるため、
    // FrameArrived のコールバックスレッドでは「依頼を立てる」だけにして、ここ（描画スレッド）で実行する。
    void HandleRecreateRequest();

    // フレーム受信の停止検知と復帰（描画スレッドから呼ぶ）。
    // WGC のセッションは、対象の全画面化などで表示経路が切り替わると、
    // エラーを出さないままフレーム供給だけが止まり、二度と復帰しないことがある。
    // 受信が一定時間止まったらセッションを作り直して復帰を試みる。
    void HandleStallWatchdog();
    // セッションとプールだけを作り直す。対象（ウィンドウ／モニター）と
    // 最後にコピーしたテクスチャ（m_srv）は残すので、作り直しの間も直前の絵が出続ける。
    void RestartCaptureSession();

    wgc::GraphicsCaptureItem m_item{ nullptr };
    wgc::Direct3D11CaptureFramePool m_framePool{ nullptr };
    wgc::GraphicsCaptureSession m_session{ nullptr };
    wgdd::IDirect3DDevice m_rtDevice{ nullptr };
    ID3D11Device* m_d3dDevice = nullptr; // Renderer が所有。ここでは所有しない。

    HWND m_target = nullptr;
    HMONITOR m_monitor = nullptr; // 画面全体のソースのときの対象（ウィンドウのときは nullptr）
    // マウスカーソルを映像に含めるか。UI スレッドから切り替えるので atomic。
    std::atomic<bool> m_cursorVisible{ false };
    DWORD m_processId = 0;
    std::wstring m_title;
    winrt::event_token m_frameArrivedToken{};
    bool m_handlerRegistered = false;

    // フレームプールのサーフェスサイズ。コールバックスレッドからも読むので atomic。
    std::atomic<int> m_poolWidth{ 0 };
    std::atomic<int> m_poolHeight{ 0 };

    // FrameArrived 側から描画スレッドへ渡す「作り直し依頼」。
    std::atomic<bool> m_recreateRequested{ false };
    std::atomic<int> m_recreateWidth{ 0 };
    std::atomic<int> m_recreateHeight{ 0 };

    mutable std::mutex m_mutex;
    wgc::Direct3D11CaptureFrame m_pending{ nullptr };
    // m_pending を描画スレッドが取り出してコピー中かどうか。
    // コピー中のフレームは ProcessFrame 側で閉じない（閉じるのは FinishTakenFrame）。
    bool m_pendingTaken = false;
    int m_pendingContentWidth = 0;
    int m_pendingContentHeight = 0;
    winrt::com_ptr<ID3D11Texture2D> m_texture;
    winrt::com_ptr<ID3D11ShaderResourceView> m_srv;
    DXGI_FORMAT m_texFormat = DXGI_FORMAT_UNKNOWN;
    int m_texWidth = 0;
    int m_texHeight = 0;
    float m_aspect = 1.0f;

    // 描画スレッドだけが触る再作成の状態（失敗時のバックオフ用）。
    uint64_t m_nextRecreateAttemptTick = 0;
    int m_recreateAttempts = 0;

    // フレーム受信の停止検知（ウォッチドッグ）用。
    // 最後にフレームを受け取った時刻（GetTickCount64）。コールバックスレッドが書く。
    std::atomic<uint64_t> m_lastFrameTick{ 0 };
    std::atomic<uint64_t> m_sessionRestarts{ 0 };
    // 描画スレッドだけが触る作り直しの状態（連続作り直し時のバックオフ用）。
    uint64_t m_nextRestartTick = 0;
    int m_restartAttempts = 0;
    uint64_t m_arrivedAtLastRestart = 0;

    // 切り分け用のカウンタ（OutputDebugStringW に出す）。
    std::atomic<uint64_t> m_framesArrived{ 0 };
    std::atomic<uint64_t> m_framesCopied{ 0 };
    std::atomic<uint64_t> m_textureFailures{ 0 };
    std::atomic<uint64_t> m_recreateFailures{ 0 };

    // 描画スレッドだけが触る定期ログ用カウンタ
    uint64_t m_acquireCalls = 0;

    std::atomic<bool> m_stopped{ false };
    std::atomic<bool> m_closed{ false };

    // 実行中の FrameArrived コールバックの数。Stop 時にこれが 0 になるのを待ってから破棄する。
    std::atomic<int> m_callbacksActive{ 0 };
};

} // namespace mcv
