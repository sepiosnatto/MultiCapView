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

// FrameArrived / Closed コールバックの寿命を守る共有状態。
// コールバックのラムダは this だけでなくこのゲートの shared_ptr も持ち、
// 「いまの世代で受け付け中か」を確認してからでないと this に触らない。
// Stop / 作り直し側は先に受け付けを止めて世代を進め、実行中のコールバックが
// 0 になるのを待ってからメンバを破棄・差し替える。これで、解除直後に
// 遅れて届いたコールバックや、作り直し前の古いプールからのコールバックが
// 解放済み・差し替え済みの状態へ触る窓が閉じる（ゲート自体はラムダが
// shared_ptr で生かしておくので、CaptureSource の破棄後でも安全に弾ける）。
struct CaptureCallbackGate {
    std::atomic<bool> accepting{ false };
    std::atomic<uint64_t> generation{ 0 };
    std::atomic<int> active{ 0 }; // 実行中（入場済み）のコールバックの数
};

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
    // キャプチャ対象が閉じられた（GraphicsCaptureItem.Closed）。
    // ここでは IsClosed() を立てるだけにし、Stop は呼ばない
    // （Stop は実行中コールバックの完了を待つので、自分で呼ぶと待ち合いになる。
    // 実際の後始末は App が IsClosed() を見て Stop する）。
    void OnItemClosed();

    // コールバックの受け付け開始 / 停止。Arm は新しい世代番号を返し、
    // ラムダはその番号を持って入場する。Disarm で世代を進めると、
    // 解除済みの古いラムダは（作り直しで受け付けを再開した後でも）弾かれる。
    uint64_t ArmCallbacks();
    void DisarmCallbacks();
    // セッションとプールの後始末（Stop と作り直しで共通）。
    // 順序は「受け付け停止 → ハンドラ解除 → セッション / プールを閉じる →
    // 実行中コールバックの完了待ち」で統一する。完了待ちに上限は設けない
    // （途中で諦めると解放済みアクセスの窓が開くため。待つ間はロックを
    // 持たないので、コールバック側が進めなくなることはない）。
    void TeardownCaptureSession();
    void WaitForCallbackIdle();

    // 対象ウィンドウが「開始時と同じウィンドウ」として生きているか。
    // IsWindow だけでは、閉じた直後に HWND が別プロセスのウィンドウへ
    // 再利用された場合に生きていると誤認するので、プロセス ID まで照合する
    // （同じプロセス内での再利用はこれでは見分けられない。その場合は
    // GraphicsCaptureItem.Closed が閉じたことを知らせる）。
    bool IsTargetWindowAlive() const noexcept;
    // 対象モニターがまだ存在するか（切断されると GetMonitorInfo が失敗する）。
    bool IsTargetMonitorAlive() const noexcept;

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
    winrt::event_token m_itemClosedToken{};
    bool m_itemClosedRegistered = false;

    // コールバックの寿命管理（CaptureCallbackGate の説明を参照）。
    std::shared_ptr<CaptureCallbackGate> m_callbackGate = std::make_shared<CaptureCallbackGate>();
    // FrameArrived コールバック同士を直列化する。フリースレッドのプールでは
    // コールバックが並行して走りうるため、直列化しないと「古いフレームを
    // 取ったコールバックが後から m_pending を上書きする」順序逆転が起きる。
    std::mutex m_frameMutex;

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
    // 対象が閉じられた・モニターが外れた等で、もう映像が取れない状態。
    // GraphicsCaptureItem.Closed、フレーム受信時の対象確認、ウォッチドッグの
    // 対象確認のどれかで立つ。App は IsClosed() を見て待機へ移す。
    std::atomic<bool> m_closed{ false };
};

} // namespace mcv
