// MultiCapView (MCV) - 1 つのウィンドウのキャプチャ実装
#include "CaptureSource.h"

#include <cstdarg>
#include <cstdio>

using namespace winrt;

namespace mcv {

namespace {

// フレームプールのバッファ数。最小の 2 だと、アプリが 1 枚保持している間に
// キャプチャ側がもう 1 枚を使うと空きが無くなり、D3D のコンテキストロックを
// 介した循環待ちで固まることがあったため、余裕を持たせる。
constexpr int kFramePoolBufferCount = 4;

// フレームがこの時間来なければ、セッションが止まっているとみなす（ミリ秒）。
constexpr uint64_t kStallThresholdMs = 3000;
// 作り直し間隔の上限（ミリ秒）。静止画のウィンドウは正常でもフレームが来ないため、
// 連続で作り直す場合は間隔を伸ばして、無駄な作り直しを抑える。
constexpr uint64_t kRestartMaxDelayMs = 30000;

// VS の「出力」ウィンドウにだけ出る簡易ログ。通常の表示は邪魔しない。
void DebugLog(wchar_t const* format, ...) {
    wchar_t buffer[512]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);

    ::OutputDebugStringW(L"[MCV] ");
    ::OutputDebugStringW(buffer);
    ::OutputDebugStringW(L"\n");
}

std::wstring DescribeError(winrt::hresult_error const& error) {
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08X", static_cast<unsigned int>(error.code().value));
    std::wstring text = error.message().c_str();
    text += L" (";
    text += code;
    text += L")";
    return text;
}

// IDirect3DSurface（WinRT）から ID3D11Texture2D（D3D11）を取り出す。
// IDirect3DDxgiInterfaceAccess は WinRT のサーフェスが実装している COM インターフェースで、
// IDirect3DSurface からは QueryInterface でそのまま取得できる（try_as が QueryInterface を行う）。
// 失敗しても例外にはせず nullptr を返し、呼び出し側でログに出す。
com_ptr<ID3D11Texture2D> GetTextureFromSurface(wgdd::IDirect3DSurface const& surface) {
    com_ptr<ID3D11Texture2D> texture;
    if (!surface) {
        return texture;
    }

    auto access = surface.try_as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    if (!access) {
        return texture;
    }

    if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()))) {
        texture = nullptr;
    }
    return texture;
}

// 1 回の FrameArrived で取り切るフレーム数の上限。
// プールのバッファ数（4）より十分大きく取ってあるので通常は当たらない。
// 生産側が異常に速い場合にコールバックが戻らなくなるのを防ぐための保険で、
// 取り残したぶんは後続の FrameArrived が拾う。
constexpr int kMaxDrainFrames = 32;

// コールバックの入場管理（RAII）。先に実行中カウンタを増やしてから
// 「受け付け中かつ世代が一致するか」を見るのが要点で、この順序なら
// 停止側（受け付け停止 → カウンタが 0 になるのを待つ）と競合しても、
// どちらかが必ず相手を見て、this へ触るコールバックが残らない。
struct CallbackScope {
    std::shared_ptr<CaptureCallbackGate> gate;
    bool entered = false;

    CallbackScope(std::shared_ptr<CaptureCallbackGate> value, uint64_t generation) noexcept
        : gate(std::move(value)) {
        gate->active.fetch_add(1, std::memory_order_acq_rel);
        entered = gate->accepting.load(std::memory_order_acquire) &&
            gate->generation.load(std::memory_order_acquire) == generation;
    }
    ~CallbackScope() {
        gate->active.fetch_sub(1, std::memory_order_acq_rel);
    }
    bool Entered() const noexcept { return entered; }
    CallbackScope(CallbackScope const&) = delete;
    CallbackScope& operator=(CallbackScope const&) = delete;
};

} // namespace

CaptureSource::~CaptureSource() {
    Stop();
}

void CaptureSource::Prepare(
    wgdd::IDirect3DDevice const& rtDevice,
    ID3D11Device* d3dDevice,
    std::wstring title) {
    // 前回の開始が途中で失敗した場合も含め、残っているセッションや
    // ハンドラがあれば先に片付ける（古い世代のコールバックを残さない）。
    if (m_framePool || m_item || m_callbackGate->accepting.load()) {
        Stop();
    }

    m_rtDevice = rtDevice;
    m_d3dDevice = d3dDevice;
    m_target = nullptr;
    m_monitor = nullptr;
    m_processId = 0;
    m_title = std::move(title);
    m_closed.store(false);
    m_stopped.store(false);
    m_recreateRequested.store(false);
    m_recreateAttempts = 0;
    m_nextRecreateAttemptTick = 0;
    m_lastFrameTick.store(0);
    m_sessionRestarts.store(0);
    m_nextRestartTick = 0;
    m_restartAttempts = 0;
    m_arrivedAtLastRestart = 0;
}

void CaptureSource::Start(
    wgdd::IDirect3DDevice const& rtDevice,
    ID3D11Device* d3dDevice,
    HWND target,
    std::wstring title,
    bool showCursor) {
    if (!rtDevice || !d3dDevice || !target) {
        throw hresult_error(E_INVALIDARG, L"キャプチャの初期化引数が不正です。");
    }

    Prepare(rtDevice, d3dDevice, std::move(title));
    m_cursorVisible.store(showCursor);
    m_target = target;
    GetWindowThreadProcessId(target, &m_processId);

    // HWND から GraphicsCaptureItem を作る（Win32 用の interop）。
    auto interop = get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    check_hresult(interop->CreateForWindow(
        target,
        guid_of<wgc::GraphicsCaptureItem>(),
        put_abi(m_item)));

    BeginCaptureItem();
}

void CaptureSource::StartMonitor(
    wgdd::IDirect3DDevice const& rtDevice,
    ID3D11Device* d3dDevice,
    HMONITOR monitor,
    std::wstring title,
    bool showCursor) {
    if (!rtDevice || !d3dDevice || monitor == nullptr) {
        throw hresult_error(E_INVALIDARG, L"画面全体キャプチャの初期化引数が不正です。");
    }

    Prepare(rtDevice, d3dDevice, std::move(title));
    m_cursorVisible.store(showCursor);
    m_monitor = monitor;

    // HMONITOR から GraphicsCaptureItem を作る（モニター全体のキャプチャ）。
    auto interop = get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    check_hresult(interop->CreateForMonitor(
        monitor,
        guid_of<wgc::GraphicsCaptureItem>(),
        put_abi(m_item)));

    BeginCaptureItem();
}

void CaptureSource::BeginCaptureItem() {
    const auto itemSize = m_item.Size();
    if (itemSize.Width <= 0 || itemSize.Height <= 0) {
        throw hresult_error(E_INVALIDARG, L"対象のサイズが 0 です。");
    }

    // コールバックの受け付けを開始し、まず対象の終了（Closed）を購読する。
    // プールを作る前に登録しておくことで、準備中に閉じられても取りこぼさない。
    // ラムダは this のほかにゲートと世代を持ち、入場確認を通ったときだけ
    // this に触る（解除後に遅れて届いた呼び出しはゲートで弾かれる）。
    const uint64_t generation = ArmCallbacks();
    const std::shared_ptr<CaptureCallbackGate> gate = m_callbackGate;
    m_itemClosedToken = m_item.Closed(
        [this, gate, generation](
            wgc::GraphicsCaptureItem const&,
            winrt::Windows::Foundation::IInspectable const&) {
            CallbackScope scope(gate, generation);
            if (scope.Entered()) {
                OnItemClosed();
            }
        });
    m_itemClosedRegistered = true;

    // 登録より前に既に閉じられていた場合は Closed が来ないことがあるので、
    // 対象の生存もここで一度確認しておく（App が待機へ移せるように）。
    if ((m_target && !IsTargetWindowAlive()) || (m_monitor && !IsTargetMonitorAlive())) {
        m_closed.store(true);
    }
    m_poolWidth.store(itemSize.Width);
    m_poolHeight.store(itemSize.Height);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_aspect = static_cast<float>(itemSize.Width) / static_cast<float>(itemSize.Height);
    }

    // フリースレッドのフレームプール。フレームは専用スレッドに届くので、
    // 描画スレッドとは mutex で受け渡す。
    m_framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        m_rtDevice,
        wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        kFramePoolBufferCount,
        itemSize);

    m_session = m_framePool.CreateCaptureSession(m_item);

    // カーソルを映すかどうか（設定できない古い OS では無視する）
    ApplyCursorSetting();

    // Windows 11 22H2 以降はキャプチャ枠（黄色い枠）を消せる。
    // 使えない OS / アクセスが許可されていない場合は例外を無視して枠付きのまま続ける。
    if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
        try {
            m_session.IsBorderRequired(false);
        } catch (...) {
        }
    }

    m_frameArrivedToken = m_framePool.FrameArrived(
        [this, gate, generation](
            wgc::Direct3D11CaptureFramePool const& sender,
            winrt::Windows::Foundation::IInspectable const& args) {
            CallbackScope scope(gate, generation);
            if (scope.Entered()) {
                OnFrameArrived(sender, args);
            }
        });
    m_handlerRegistered = true;

    DebugLog(L"Start: title=\"%s\" pool=%dx%d", m_title.c_str(), itemSize.Width, itemSize.Height);

    m_session.StartCapture();

    // 最初のフレームが来るまでの猶予として、ウォッチドッグの時刻をここから数える。
    m_lastFrameTick.store(GetTickCount64());
}

void CaptureSource::SetCursorVisible(bool visible) noexcept {
    m_cursorVisible.store(visible);
    ApplyCursorSetting();
}

void CaptureSource::ApplyCursorSetting() noexcept {
    if (!m_session) {
        return; // まだ開始していない（Start の中で呼ばれる）
    }

    // IsCursorCaptureEnabled を持たない古い Windows 10 では、プロパティを呼ばずに諦める。
    // プロパティがあっても例外になることがあるので、どちらも握りつぶして従来どおりにする。
    try {
        if (!winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
            return;
        }
        m_session.IsCursorCaptureEnabled(m_cursorVisible.load());
    } catch (...) {
    }
}

uint64_t CaptureSource::ArmCallbacks() {
    // 世代を進めてから受け付けを開始する。古い世代のラムダは、
    // 受け付け再開後も世代不一致で弾かれる。
    const uint64_t generation = m_callbackGate->generation.fetch_add(1) + 1;
    m_callbackGate->accepting.store(true);
    return generation;
}

void CaptureSource::DisarmCallbacks() {
    m_callbackGate->accepting.store(false);
    m_callbackGate->generation.fetch_add(1);
}

void CaptureSource::TeardownCaptureSession() {
    // 順序が要点: 先に受け付けを止めて新規入場を断ち、ハンドラを解除し、
    // セッションとプールを閉じてから、実行中のコールバックの完了を待つ。
    // この間ロック（m_mutex / m_frameMutex）は持たない。
    DisarmCallbacks();

    if (m_framePool && m_handlerRegistered) {
        try {
            m_framePool.FrameArrived(m_frameArrivedToken);
        } catch (...) {
        }
        m_handlerRegistered = false;
    }
    if (m_item && m_itemClosedRegistered) {
        try {
            m_item.Closed(m_itemClosedToken);
        } catch (...) {
        }
        m_itemClosedRegistered = false;
    }
    if (m_session) {
        try {
            m_session.Close();
        } catch (...) {
        }
        m_session = nullptr;
    }
    if (m_framePool) {
        try {
            m_framePool.Close();
        } catch (...) {
        }
        m_framePool = nullptr;
    }

    WaitForCallbackIdle();
}

bool CaptureSource::IsTargetWindowAlive() const noexcept {
    if (!m_target || !IsWindow(m_target)) {
        return false;
    }
    if (m_processId == 0) {
        return true; // 開始時にプロセス ID が取れなかった場合は照合できない
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(m_target, &processId);
    return processId == m_processId;
}

bool CaptureSource::IsTargetMonitorAlive() const noexcept {
    if (!m_monitor) {
        return false;
    }
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    return GetMonitorInfoW(m_monitor, &info) != FALSE;
}

void CaptureSource::OnItemClosed() {
    // 対象のウィンドウが閉じられた／モニターが外れた。
    // ここでは印を付けるだけにして、後始末は App の PruneClosedSources に任せる。
    if (!m_closed.exchange(true)) {
        DebugLog(L"キャプチャ対象が閉じられました: title=\"%s\"", m_title.c_str());
    }
}

void CaptureSource::Stop() {
    if (m_stopped.exchange(true)) {
        return; // すでに停止済み
    }

    TeardownCaptureSession();

    wgc::Direct3D11CaptureFrame frameToClose{ nullptr };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        frameToClose = m_pending;
        m_pending = nullptr;
        m_pendingTaken = false;
        m_srv = nullptr;
        m_texture = nullptr;
        m_texFormat = DXGI_FORMAT_UNKNOWN;
        m_texWidth = 0;
        m_texHeight = 0;
        m_pendingContentWidth = 0;
        m_pendingContentHeight = 0;
    }
    if (frameToClose) {
        try {
            frameToClose.Close();
        } catch (...) {
        }
    }

    m_recreateRequested.store(false);
    m_recreateAttempts = 0;
    m_nextRecreateAttemptTick = 0;
    m_nextRestartTick = 0;
    m_restartAttempts = 0;
    m_arrivedAtLastRestart = 0;

    m_session = nullptr;
    m_framePool = nullptr;
    m_item = nullptr;
    m_target = nullptr;
    m_monitor = nullptr;
    m_processId = 0;
    m_d3dDevice = nullptr;
}

float CaptureSource::ContentAspect() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_aspect > 0.0f) {
        return m_aspect;
    }
    return 1.0f;
}

void CaptureSource::WaitForCallbackIdle() {
    // 上限なしで待つ。途中で諦めると、実行中のコールバックが破棄済みの
    // メンバへ触る窓が開いてしまうため。コールバック側の仕事は
    // フレームの受け渡しだけで、こちらはロックを持たずに待つので、
    // 通常はすぐ終わる。長引いた場合だけ切り分け用にログを出す。
    const uint64_t startedTick = GetTickCount64();
    uint64_t nextLogTick = startedTick + 1000;
    while (m_callbackGate->active.load(std::memory_order_acquire) > 0) {
        Sleep(1);
        const uint64_t now = GetTickCount64();
        if (now >= nextLogTick) {
            DebugLog(
                L"コールバックの完了待ちが長引いています (%llu ms): title=\"%s\"",
                static_cast<unsigned long long>(now - startedTick),
                m_title.c_str());
            nextLogTick = now + 1000;
        }
    }
}

void CaptureSource::OnFrameArrived(wgc::Direct3D11CaptureFramePool const& pool, winrt::Windows::Foundation::IInspectable const&) {
    // 入場確認（ゲート）はラムダ側で済んでいる。
    // WinRT のイベントハンドラーから例外が外へ出るとプロセスごと落ちるので、ここで必ず受け止める。
    try {
        ProcessFrame(pool);
    } catch (hresult_error const& error) {
        const uint64_t failures = m_textureFailures.fetch_add(1) + 1;
        if (failures <= 3 || (failures % 120) == 0) {
            DebugLog(L"FrameArrived で例外: %s", DescribeError(error).c_str());
        }
    } catch (...) {
        DebugLog(L"FrameArrived で不明な例外");
    }
}

void CaptureSource::ProcessFrame(wgc::Direct3D11CaptureFramePool const& pool) {
    if (m_stopped.load() || m_closed.load()) {
        return;
    }
    if (m_target && !IsTargetWindowAlive()) {
        m_closed.store(true); // キャプチャ元のウィンドウが閉じられた（HWND 再利用も含む）
        return;
    }

    // コールバック同士を直列化する。フリースレッドのプールでは並行して
    // 走りうるため、直列化しないと古いフレームが後から m_pending を
    // 上書きする順序逆転が起きる。描画スレッドはこのロックを取らないので、
    // フレームの受け渡し（m_mutex）やコピーを止めることはない。
    std::unique_lock<std::mutex> frameLock(m_frameMutex);

    // 閉じるフレームは集めておき、ロックを手放してから閉じる。
    // Close は GraphicsCapture の内部で待たされることがあるため、
    // ロックを持ったまま呼ぶと後続のコールバックや描画側と待ち合いになる。
    std::vector<wgc::Direct3D11CaptureFrame> framesToClose;

    // プールに溜まっているフレームを最新まで取り切る。1 枚だけ取ると、
    // 描画が一瞬詰まったときに古い絵が数フレームぶん残ってしまう。
    // TryGetNextFrame は古い順に返すので、最後に取れたものが最新になる。
    // 途中のフレームは閉じてプールへ返す（Close はロックの外でまとめて行う）。
    wgc::Direct3D11CaptureFrame frame{ nullptr };
    int contentWidth = 0;
    int contentHeight = 0;
    uint64_t arrived = m_framesArrived.load();
    for (int drained = 0; drained < kMaxDrainFrames; ++drained) {
        wgc::Direct3D11CaptureFrame next{ nullptr };
        try {
            next = pool.TryGetNextFrame();
        } catch (hresult_error const& error) {
            if (arrived <= 3 || (arrived % 300) == 0) {
                DebugLog(L"TryGetNextFrame 失敗: %s", DescribeError(error).c_str());
            }
            break;
        }
        if (!next) {
            break; // 取り切った
        }
        arrived = m_framesArrived.fetch_add(1) + 1;

        const auto contentSize = next.ContentSize();
        if (contentSize.Width <= 0 || contentSize.Height <= 0) {
            framesToClose.push_back(next);
            continue;
        }

        if (frame) {
            framesToClose.push_back(frame); // 最新ではないので返却する
        }
        frame = next;
        contentWidth = contentSize.Width;
        contentHeight = contentSize.Height;
    }
    if (!frame) {
        frameLock.unlock();
        for (auto& stale : framesToClose) {
            try {
                stale.Close();
            } catch (...) {
            }
        }
        return;
    }

    const int poolWidth = m_poolWidth.load();
    const int poolHeight = m_poolHeight.load();
    const bool sizeMismatch = (contentWidth != poolWidth || contentHeight != poolHeight);

    if (sizeMismatch) {
        // ここ（GraphicsCapture.dll のコールバックスレッド）で Recreate を呼ぶと失敗する。
        // 「作り直しの依頼」を立てるだけにして、実際の Recreate は描画スレッドで行う。
        // フレーム自体は捨てずに使い、実際にコピーできる範囲だけを描く。
        m_recreateWidth.store(contentWidth);
        m_recreateHeight.store(contentHeight);
        m_recreateRequested.store(true);

        if (m_recreateFailures.load() == 0 && (arrived <= 3 || (arrived % 300) == 0)) {
            DebugLog(
                L"映像サイズ %dx%d がプール %dx%d と不一致。描画スレッドで Recreate を依頼します。",
                contentWidth, contentHeight, poolWidth, poolHeight);
        }
    }

    // ロックの中では差し替えだけを行い、フレームの Close はロックの外で行う。
    bool dropNewFrame = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopped.load() || m_closed.load()) {
            dropNewFrame = true;
        } else {
            if (!m_pendingTaken && m_pending) {
                framesToClose.push_back(m_pending); // 描画されなかった古いフレームを返却
            }
            // 取り出し中（コピー中）のフレームはここでは閉じない。
            // コピーが終わったときに FinishTakenFrame が閉じる。
            m_pending = frame;
            m_pendingTaken = false;
            m_pendingContentWidth = contentWidth;
            m_pendingContentHeight = contentHeight;
            m_aspect = static_cast<float>(contentWidth) / static_cast<float>(contentHeight);
        }
    }
    if (dropNewFrame) {
        framesToClose.push_back(frame);
    } else {
        // ウォッチドッグ用に、最後にフレームを受け取った時刻を記録する。
        m_lastFrameTick.store(GetTickCount64());
    }

    frameLock.unlock();
    for (auto& stale : framesToClose) {
        try {
            stale.Close();
        } catch (...) {
        }
    }
}

void CaptureSource::HandleRecreateRequest() {
    if (!m_recreateRequested.load() || m_stopped.load() || m_closed.load()) {
        return;
    }
    if (!m_framePool || !m_rtDevice) {
        return;
    }

    const uint64_t now = GetTickCount64();
    if (now < m_nextRecreateAttemptTick) {
        return; // 失敗直後は少し待ってから再試行する
    }

    const int width = m_recreateWidth.load();
    const int height = m_recreateHeight.load();
    if (width <= 0 || height <= 0) {
        m_recreateRequested.store(false);
        return;
    }

    try {
        m_framePool.Recreate(
            m_rtDevice,
            wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            kFramePoolBufferCount,
            ::winrt::Windows::Graphics::SizeInt32{ width, height });

        m_poolWidth.store(width);
        m_poolHeight.store(height);
        m_recreateRequested.store(false);
        m_recreateAttempts = 0;
        m_nextRecreateAttemptTick = 0;
        DebugLog(L"Recreate 成功: pool=%dx%d", width, height);
    } catch (hresult_error const& error) {
        const uint64_t failures = m_recreateFailures.fetch_add(1) + 1;
        ++m_recreateAttempts;

        // 連続で失敗しても毎フレーム呼び続けないよう、試行回数に応じて間隔を空ける（最大 2 秒）。
        uint64_t delay = 100;
        for (int i = 1; i < m_recreateAttempts && delay < 2000; ++i) {
            delay *= 2;
        }
        m_nextRecreateAttemptTick = now + (std::min)(delay, static_cast<uint64_t>(2000));

        if (failures <= 5 || (failures % 20) == 0) {
            DebugLog(
                L"Recreate 失敗 (%llu 回目, %dx%d): %s",
                static_cast<unsigned long long>(failures),
                width,
                height,
                DescribeError(error).c_str());
        }
    } catch (...) {
        ++m_recreateAttempts;
        m_nextRecreateAttemptTick = now + 500;
        DebugLog(L"Recreate 失敗 (不明な例外)");
    }
}

void CaptureSource::HandleStallWatchdog() {
    if (m_stopped.load() || m_closed.load()) {
        return; // 閉じられた対象は作り直さない（App が待機へ移す）
    }
    if (m_target) {
        if (!IsTargetWindowAlive()) {
            // 閉じられた、または HWND が別プロセスへ再利用された。
            // 作り直すと別ウィンドウを映してしまうので、閉じた扱いにする。
            m_closed.store(true);
            return;
        }
    } else if (m_monitor) {
        if (!IsTargetMonitorAlive()) {
            m_closed.store(true); // モニターが外れた
            return;
        }
    } else {
        return; // 対象が無い（開始前・停止後）
    }

    const uint64_t now = GetTickCount64();

    if (m_target && IsIconic(m_target)) {
        // 最小化中はフレームが来ないのが正常。復帰した直後に誤検知しないよう、
        // 最小化の間は「最後の受信時刻」を進め続ける。
        m_lastFrameTick.store(now);
        return;
    }

    // フレームが十分な数流れたら、連続作り直しのバックオフを解除する。
    // （作り直しの直後に届く初回フレームだけでは解除しない。静止画の
    // ウィンドウでも初回フレームは届くため、それで解除すると間隔が伸びない。）
    if (m_framesArrived.load() >= m_arrivedAtLastRestart + 30) {
        m_restartAttempts = 0;
    }

    if (now < m_nextRestartTick) {
        return;
    }
    const uint64_t last = m_lastFrameTick.load();
    if (last == 0 || now - last < kStallThresholdMs) {
        return;
    }

    // 一定時間フレームが来ていない。セッションが静かに死んでいる可能性がある。
    ++m_restartAttempts;
    uint64_t delay = kStallThresholdMs;
    for (int i = 1; i < m_restartAttempts && delay < kRestartMaxDelayMs; ++i) {
        delay *= 2;
    }
    m_nextRestartTick = now + (std::min)(delay, kRestartMaxDelayMs);
    m_arrivedAtLastRestart = m_framesArrived.load();

    try {
        RestartCaptureSession();
        m_sessionRestarts.fetch_add(1);
        DebugLog(
            L"フレーム停止を検知したためキャプチャを作り直しました (%d 回目): title=\"%s\"",
            m_restartAttempts,
            m_title.c_str());
    } catch (hresult_error const& error) {
        DebugLog(L"キャプチャの作り直しに失敗: %s", DescribeError(error).c_str());
        if ((m_target && !IsTargetWindowAlive()) || (m_monitor && !IsTargetMonitorAlive())) {
            m_closed.store(true);
        }
    } catch (...) {
        DebugLog(L"キャプチャの作り直しに失敗 (不明な例外)");
    }
}

void CaptureSource::RestartCaptureSession() {
    // 描画スレッドから呼ぶ。セッションとプールだけを破棄して作り直す。
    // Stop と違い、対象や最後にコピーしたテクスチャは残す。
    // 後始末の順序は Stop と共通（TeardownCaptureSession）。
    // 世代が進むので、旧プールから遅れて届くコールバックは弾かれる。
    TeardownCaptureSession();

    // 旧プールのフレームはもう使えないので pending を空にする（Close はロックの外）。
    wgc::Direct3D11CaptureFrame frameToClose{ nullptr };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        frameToClose = m_pending;
        m_pending = nullptr;
        m_pendingTaken = false;
        m_pendingContentWidth = 0;
        m_pendingContentHeight = 0;
    }
    if (frameToClose) {
        try {
            frameToClose.Close();
        } catch (...) {
        }
    }

    m_recreateRequested.store(false);
    m_recreateAttempts = 0;
    m_nextRecreateAttemptTick = 0;

    // アイテムから作り直す（アイテム側が古くなっている可能性もあるため）。
    // 作り直しの直前にも対象を照合する。HWND が再利用されていたら
    // 別ウィンドウを映してしまうので、閉じた扱いにして失敗させる。
    if ((m_target && !IsTargetWindowAlive()) || (m_monitor && !IsTargetMonitorAlive())) {
        m_closed.store(true);
        throw hresult_error(E_HANDLE, L"キャプチャ対象が閉じられています。");
    }
    auto interop = get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    if (m_target) {
        check_hresult(interop->CreateForWindow(
            m_target,
            guid_of<wgc::GraphicsCaptureItem>(),
            put_abi(m_item)));
    } else {
        check_hresult(interop->CreateForMonitor(
            m_monitor,
            guid_of<wgc::GraphicsCaptureItem>(),
            put_abi(m_item)));
    }

    BeginCaptureItem();
}

void CaptureSource::FinishTakenFrame(wgc::Direct3D11CaptureFrame const& frame) {
    // ここでも Close はロックの外で行う（ProcessFrame と同じ理由）。
    wgc::Direct3D11CaptureFrame frameToClose{ nullptr };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending == frame) {
            frameToClose = m_pending;
            m_pending = nullptr;
            m_pendingTaken = false;
        }
    }
    if (frameToClose) {
        try {
            frameToClose.Close();
        } catch (...) {
        }
        return;
    }
    // 既に新しいフレームへ差し替わっていたら、取り出した古いフレームだけを閉じる
    // （m_pending 側は次回の AcquireLatest で処理する）。
    try {
        frame.Close();
    } catch (...) {
    }
}

ID3D11ShaderResourceView* CaptureSource::CopyPendingFrame(ID3D11DeviceContext* context, ID3D11Device* device) {
    // m_pending は短いロックで取り出すだけにする。D3D のコピー
    // （CopySubresourceRegion）はロックの外で行う。
    // 以前はコピーの間ずっとロックを持っていたため、コピーがドライバ側の
    // コンテキストロック待ちになると、フレームの受け渡し（ProcessFrame）も
    // プールのバッファ返却も止まって循環待ちになっていた。
    wgc::Direct3D11CaptureFrame frame{ nullptr };
    int pendingContentWidth = 0;
    int pendingContentHeight = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        frame = m_pending;
        pendingContentWidth = m_pendingContentWidth;
        pendingContentHeight = m_pendingContentHeight;
        if (frame) {
            m_pendingTaken = true;
        }
    }
    if (!frame) {
        return m_srv.get();
    }

    auto frameTexture = GetTextureFromSurface(frame.Surface());
    if (!frameTexture) {
        const uint64_t failures = m_textureFailures.fetch_add(1) + 1;
        if (failures <= 3 || (failures % 120) == 0) {
            DebugLog(L"フレームのサーフェスから D3D11 テクスチャを取得できません (%llu 回目)",
                static_cast<unsigned long long>(failures));
        }
        FinishTakenFrame(frame);
        return m_srv.get();
    }

    D3D11_TEXTURE2D_DESC desc{};
    frameTexture->GetDesc(&desc);

    const int frameWidth = static_cast<int>(desc.Width);
    const int frameHeight = static_cast<int>(desc.Height);

    // 映像サイズ（ContentSize）とプールのサーフェスサイズがずれていても、
    // 実際に存在する範囲だけをコピーして描く。
    int copyWidth = pendingContentWidth > 0 ? pendingContentWidth : frameWidth;
    int copyHeight = pendingContentHeight > 0 ? pendingContentHeight : frameHeight;
    copyWidth = (std::min)(copyWidth, frameWidth);
    copyHeight = (std::min)(copyHeight, frameHeight);

    if (copyWidth <= 0 || copyHeight <= 0) {
        FinishTakenFrame(frame);
        return m_srv.get();
    }

    const bool needNewTexture =
        !m_texture ||
        m_texWidth != copyWidth ||
        m_texHeight != copyHeight ||
        m_texFormat != desc.Format;

    if (needNewTexture) {
        m_srv = nullptr;
        m_texture = nullptr;

        D3D11_TEXTURE2D_DESC copyDesc{};
        copyDesc.Width = static_cast<UINT>(copyWidth);
        copyDesc.Height = static_cast<UINT>(copyHeight);
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = desc.Format;
        copyDesc.SampleDesc.Count = 1;
        copyDesc.SampleDesc.Quality = 0;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        copyDesc.CPUAccessFlags = 0;
        copyDesc.MiscFlags = 0;

        if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, m_texture.put()))) {
            m_texture = nullptr;
            const uint64_t failures = m_textureFailures.fetch_add(1) + 1;
            if (failures <= 3 || (failures % 120) == 0) {
                DebugLog(L"CreateTexture2D 失敗 (%dx%d, %llu 回目)",
                    copyWidth, copyHeight, static_cast<unsigned long long>(failures));
            }
        } else {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = copyDesc.Format;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            srvDesc.Texture2D.MostDetailedMip = 0;
            if (FAILED(device->CreateShaderResourceView(m_texture.get(), &srvDesc, m_srv.put()))) {
                m_srv = nullptr;
                m_texture = nullptr;
                DebugLog(L"CreateShaderResourceView 失敗");
            } else {
                m_texWidth = copyWidth;
                m_texHeight = copyHeight;
                m_texFormat = copyDesc.Format;
            }
        }
    }

    if (m_texture) {
        // フレームのテクスチャは Close すると無効になるので、自前のテクスチャへ複製する。
        // ContentSize のぶんだけ（プールのサーフェスが大きい場合に備えて範囲指定で）コピーする。
        const D3D11_BOX sourceBox{
            0,
            0,
            0,
            static_cast<UINT>(copyWidth),
            static_cast<UINT>(copyHeight),
            1,
        };
        context->CopySubresourceRegion(
            m_texture.get(),
            0,
            0,
            0,
            0,
            frameTexture.get(),
            0,
            &sourceBox);

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_aspect = static_cast<float>(copyWidth) / static_cast<float>(copyHeight);
        }
        m_framesCopied.fetch_add(1, std::memory_order_relaxed);
    }

    FinishTakenFrame(frame);
    return m_srv.get();
}

ID3D11ShaderResourceView* CaptureSource::AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) {
    if (!context || !device) {
        return nullptr;
    }

    ID3D11ShaderResourceView* result = nullptr;
    try {
        result = CopyPendingFrame(context, device);
    } catch (hresult_error const& error) {
        const uint64_t failures = m_textureFailures.fetch_add(1) + 1;
        if (failures <= 3 || (failures % 120) == 0) {
            DebugLog(L"フレームのコピーで例外: %s", DescribeError(error).c_str());
        }
        result = m_srv.get();
    } catch (...) {
        result = m_srv.get();
    }

    // プールの作り直しは描画スレッド（このスレッド）で行う。
    HandleRecreateRequest();

    // フレーム受信が止まっていたら、セッションの作り直しで復帰を試みる。
    HandleStallWatchdog();

    // 約 5 秒ごと（60fps なら 300 呼び出し）に状況を 1 行だけ出しておく。
    // 「映像が出ない」ときの切り分けは、この 1 行で受信・コピーのどこで止まっているかが分かる。
    ++m_acquireCalls;
    if ((m_acquireCalls % 300) == 0) {
        DebugLog(
            L"状態: 受信 %llu / コピー %llu / テクスチャ失敗 %llu / Recreate 失敗 %llu / 再起動 %llu / pool=%dx%d",
            static_cast<unsigned long long>(m_framesArrived.load()),
            static_cast<unsigned long long>(m_framesCopied.load()),
            static_cast<unsigned long long>(m_textureFailures.load()),
            static_cast<unsigned long long>(m_recreateFailures.load()),
            static_cast<unsigned long long>(m_sessionRestarts.load()),
            m_poolWidth.load(),
            m_poolHeight.load());
    }

    return result;
}

} // namespace mcv
