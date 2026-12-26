// MultiCapView (MCV) - 映像キャプチャデバイス（DirectShow）の実装
//
// 構成:
//   UI スレッド        … デバイス列挙 / Start（グラフの準備完了まで待つ）/ 描画
//   ワーカースレッド    … COM(MTA) を初期化し、グラフの構築 → Run → 後始末
//   DirectShow のスレッド … SampleGrabber の BufferCB でフレームを受け取り、最新 1 枚を保持
//   描画スレッド        … AcquireLatest で新しいフレームだけを D3D11 の DYNAMIC テクスチャへ Map して書き込む
//
// AmarecTV や qBlank と同じ「キャプチャ → SampleGrabber(RGB32) → NullRenderer」の
// パイプラインで、リファレンスクロックを外してタイムスタンプ待ちを無くしている。
#include "VideoDeviceSource.h"

#include <objbase.h>
// VIDEOINFOHEADER2（FORMAT_VideoInfo2）は dvdmedia.h にある（dshow.h からは入らない）。
#include <dvdmedia.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>

namespace mcv {

namespace {

// VS の「出力」ウィンドウにだけ出る簡易ログ。
void DebugLog(wchar_t const* format, ...) {
    wchar_t buffer[512]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);

    ::OutputDebugStringW(L"[MCV/device] ");
    ::OutputDebugStringW(buffer);
    ::OutputDebugStringW(L"\n");
}

std::wstring EscapeForMenu(std::wstring const& text) {
    std::wstring escaped;
    escaped.reserve(text.size() + 8);
    for (wchar_t ch : text) {
        if (ch == L'&') {
            escaped.append(L"&&"); // メニューのアクセラレータ記号をエスケープ
        } else if (ch == L'\t') {
            escaped.push_back(L' ');
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

std::wstring Truncate(std::wstring const& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength - 1) + L"…";
}

constexpr UINT kMenuItemBase = 5000;
constexpr size_t kMaxMenuEntries = 60;

// 「MJPEG Decompressor」フィルタ（quartz.dll）。MJPG のままでは SampleGrabber（RGB32 要求）に
// 繋がらないので、手動接続の最後の手段としてこのフィルタを挟む。
// 値は uuids.h の CLSID_MjpegDec（strmiids.lib に依存しないよう自前で持つ）。
constexpr GUID kMjpegDecoderClsid = {
    0x301056D0, 0x6DFF, 0x11D2, { 0x9E, 0xEB, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 } };

// キャプチャ pin が実際に流している映像形式（デバイスが SetFormat を丸めた後の本当の形式）。
struct ConnectedSourceFormat {
    bool valid = false;
    GUID subtype = GUID_NULL;
    int width = 0;
    int height = 0;
    unsigned long long fpsMilli = 0;
};

bool ReadConnectedSourceFormat(AM_MEDIA_TYPE const& mediaType, ConnectedSourceFormat& info) {
    BITMAPINFOHEADER const* header = nullptr;
    REFERENCE_TIME averageTimePerFrame = 0;

    if (IsEqualGUID(mediaType.formattype, FORMAT_VideoInfo2)) {
        if (mediaType.pbFormat == nullptr || mediaType.cbFormat < sizeof(VIDEOINFOHEADER2)) {
            return false;
        }
        auto const* videoInfo = reinterpret_cast<VIDEOINFOHEADER2 const*>(mediaType.pbFormat);
        header = &videoInfo->bmiHeader;
        averageTimePerFrame = videoInfo->AvgTimePerFrame;
    } else if (IsEqualGUID(mediaType.formattype, FORMAT_VideoInfo)) {
        if (mediaType.pbFormat == nullptr || mediaType.cbFormat < sizeof(VIDEOINFOHEADER)) {
            return false;
        }
        auto const* videoInfo = reinterpret_cast<VIDEOINFOHEADER const*>(mediaType.pbFormat);
        header = &videoInfo->bmiHeader;
        averageTimePerFrame = videoInfo->AvgTimePerFrame;
    } else {
        return false;
    }

    if (header == nullptr || header->biWidth <= 0 || header->biHeight == 0) {
        return false;
    }

    info.valid = true;
    info.subtype = mediaType.subtype;
    info.width = header->biWidth;
    info.height = (header->biHeight < 0) ? -header->biHeight : header->biHeight;
    info.fpsMilli = (averageTimePerFrame > 0)
        ? (10000000ull * 1000ull / static_cast<unsigned long long>(averageTimePerFrame))
        : 0;
    return true;
}

} // namespace

std::vector<VideoDeviceEntry> EnumerateVideoCaptureDevices() {
    std::vector<VideoDeviceEntry> devices;

    // DirectShow の列挙には COM が要る。UI スレッドは STA で初期化済みのことが多いので、
    // RPC_E_CHANGED_MODE は「初期化済み」として扱い、自分で初期化したときだけ戻す。
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comInit);
    if (FAILED(comInit) && comInit != RPC_E_CHANGED_MODE) {
        DebugLog(L"COM を初期化できませんでした (0x%08X)", static_cast<unsigned int>(comInit));
        return devices;
    }

    std::vector<ds::DeviceInfo> found;
    const HRESULT hr = ds::EnumerateDeviceCategory(CLSID_VideoInputDeviceCategory, found);
    if (FAILED(hr)) {
        DebugLog(L"映像キャプチャデバイスの列挙に失敗しました (0x%08X)", static_cast<unsigned int>(hr));
    }

    devices.reserve(found.size());
    for (ds::DeviceInfo& info : found) {
        VideoDeviceEntry entry;
        entry.friendlyName = info.friendlyName;
        entry.devicePath = info.devicePath;
        entry.displayName = info.displayName;
        if (entry.friendlyName.empty()) {
            entry.friendlyName = L"映像キャプチャデバイス " + std::to_wstring(devices.size() + 1);
        }
        devices.push_back(std::move(entry));
    }

    if (comOwned) {
        CoUninitialize();
    }

    DebugLog(L"接続中の映像キャプチャデバイス: %u 台", static_cast<unsigned int>(devices.size()));
    return devices;
}

size_t ShowVideoDevicePickerMenu(HWND owner, std::vector<VideoDeviceEntry> const& devices) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return kNoVideoDevice;
    }

    AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"追加する映像キャプチャデバイスを選択");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (devices.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"（接続されているデバイスがありません）");
    } else {
        const size_t count = (std::min)(devices.size(), kMaxMenuEntries);
        for (size_t i = 0; i < count; ++i) {
            const std::wstring label = EscapeForMenu(Truncate(devices[i].friendlyName, 60));
            AppendMenuW(menu, MF_STRING, kMenuItemBase + static_cast<UINT>(i), label.c_str());
        }
    }

    POINT cursor{};
    GetCursorPos(&cursor);

    const UINT command = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        cursor.x,
        cursor.y,
        owner,
        nullptr);

    DestroyMenu(menu);

    if (command < kMenuItemBase) {
        return kNoVideoDevice;
    }
    const size_t index = static_cast<size_t>(command - kMenuItemBase);
    if (index >= devices.size() || index >= kMaxMenuEntries) {
        return kNoVideoDevice;
    }
    return index;
}

// ---------------------------------------------------------------------------
// SampleGrabber のコールバック
// ---------------------------------------------------------------------------
// DirectShow のストリーミングスレッドから BufferCB が呼ばれる。ここでは重い処理をせず
// （1 枚のコピーだけ）、描画は描画スレッドに任せる。Stop 中に呼ばれても安全なように
// Detach で owner を外せるようにしてある。Detach だけでは「owner を読み取った直後の
// 実行中コールバック」が残るため、実行中カウンタも持ち、CloseGraph が
// Detach の後に完了を待ってから参照を手放す（CaptureSource のゲートと同じ考え方）。
class VideoDeviceSource::GrabberCallback final : public ISampleGrabberCB {
public:
    explicit GrabberCallback(VideoDeviceSource* owner) noexcept
        : m_owner(owner) {}

    GrabberCallback(GrabberCallback const&) = delete;
    GrabberCallback& operator=(GrabberCallback const&) = delete;

    void Detach() noexcept { m_owner.store(nullptr, std::memory_order_release); }

    // 実行中の BufferCB が終わるのを待つ。Detach の後に呼ぶこと
    // （新しい入場は owner が nullptr なので即座に抜ける）。
    void WaitForIdle() noexcept {
        while (m_active.load(std::memory_order_acquire) > 0) {
            Sleep(1);
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, ds::kIidUnknown) || IsEqualGUID(riid, IID_ISampleGrabberCB)) {
            *object = static_cast<ISampleGrabberCB*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(::InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG remaining = ::InterlockedDecrement(&m_refCount);
        if (remaining == 0) {
            delete this;
        }
        return static_cast<ULONG>(remaining);
    }

    // ISampleGrabberCB（SetCallback(cb, 1) なので BufferCB が使われる）
    HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE* buffer, long length) override {
        // 先に実行中カウンタを増やしてから owner を読む。CloseGraph は
        // Detach（owner = nullptr）の後にカウンタが 0 になるのを待つので、
        // owner へ触るコールバックが残ったまま後始末が進むことはない。
        m_active.fetch_add(1, std::memory_order_acq_rel);
        VideoDeviceSource* owner = m_owner.load(std::memory_order_acquire);
        if (owner != nullptr) {
            try {
                owner->OnVideoBuffer(buffer, length);
            } catch (...) {
                // 例外を DirectShow のスレッドへ漏らさない
            }
        }
        m_active.fetch_sub(1, std::memory_order_acq_rel);
        return S_OK;
    }

private:
    ~GrabberCallback() = default;

    std::atomic<VideoDeviceSource*> m_owner;
    std::atomic<int> m_active{ 0 };
    LONG m_refCount = 1;
};

// ---------------------------------------------------------------------------
// VideoDeviceSource
// ---------------------------------------------------------------------------
VideoDeviceSource::~VideoDeviceSource() {
    Stop();
}

void VideoDeviceSource::Start(std::wstring const& devicePath, std::wstring title) {
    Begin(devicePath, std::move(title), std::wstring(), AudioPushCallback(), 2, 48000);
}

void VideoDeviceSource::StartWithAudio(
    std::wstring const& devicePath,
    std::wstring title,
    std::wstring const& audioDevicePath,
    AudioPushCallback audioPush,
    WORD audioTargetChannels,
    DWORD audioTargetRate) {
    Begin(
        devicePath,
        std::move(title),
        audioDevicePath,
        std::move(audioPush),
        audioTargetChannels,
        audioTargetRate);
}

void VideoDeviceSource::Begin(
    std::wstring const& devicePath,
    std::wstring title,
    std::wstring const& audioDevicePath,
    AudioPushCallback audioPush,
    WORD audioTargetChannels,
    DWORD audioTargetRate) {
    if (devicePath.empty()) {
        throw winrt::hresult_error(E_INVALIDARG, L"キャプチャデバイスの指定が空です。");
    }
    if (m_thread.joinable()) {
        Stop();
    }

    m_devicePath = devicePath;
    m_title = std::move(title);
    m_sourceName.clear();
    m_audioDevicePath = audioDevicePath;
    m_audioPush = std::move(audioPush);
    m_audioTargetChannels = (audioTargetChannels > 0) ? audioTargetChannels : 2;
    m_audioTargetRate = (audioTargetRate > 0) ? audioTargetRate : 48000;
    m_audioName.clear();
    m_audioError.clear();
    m_sharedAudio.store(false);
    m_stopped.store(false);
    m_closed.store(false);
    m_framesRead.store(0);
    m_copyFailures.store(0);
    m_acquireCalls = 0;
    m_stride = 0;
    m_bottomUp = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeBuffer.reset();
        m_readyBuffer.reset();
        m_renderBuffer.reset();
        m_spareBuffer.reset();
        m_frameWidth = 0;
        m_frameHeight = 0;
        m_frameSerial = 0;
        m_uploadedSerial = 0;
        m_aspect = 16.0f / 9.0f;
        m_srv = nullptr;
        m_texture = nullptr;
        m_texWidth = 0;
        m_texHeight = 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_initMutex);
        m_initDone = false;
        m_initResult = E_FAIL;
        m_initMessage.clear();
    }

    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent) {
        throw winrt::hresult_error(
            HRESULT_FROM_WIN32(GetLastError()), L"キャプチャ用のイベントを作成できませんでした。");
    }

    try {
        m_thread = std::thread([this] { WorkerThread(); });
    } catch (...) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
        throw;
    }

    HRESULT result = E_FAIL;
    std::wstring message;
    {
        std::unique_lock<std::mutex> lock(m_initMutex);
        // デバイスのオープンは 1〜3 秒かかることがある。
        const bool ready = m_initCv.wait_for(lock, std::chrono::seconds(10), [this] { return m_initDone; });
        if (!ready) {
            lock.unlock();
            m_stopped.store(true);
            SetEvent(m_stopEvent);
            if (m_thread.joinable()) {
                m_thread.join();
            }
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
            throw winrt::hresult_error(E_FAIL, L"映像キャプチャデバイスの初期化がタイムアウトしました。");
        }
        result = m_initResult;
        message = m_initMessage;
    }

    if (FAILED(result)) {
        m_stopped.store(true);
        if (m_stopEvent) {
            SetEvent(m_stopEvent);
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_stopEvent) {
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
        }
        // 失敗は「閉じた」ではなく、呼び出し側への例外で伝える。
        m_closed.store(false);
        throw winrt::hresult_error(result, winrt::hstring{ message.c_str() });
    }
}

void VideoDeviceSource::Stop() {
    if (m_stopped.exchange(true)) {
        // すでに停止済み（Start の失敗処理で止めた場合もここに来る）
        if (m_thread.joinable()) {
            m_thread.join();
        }
        return;
    }

    if (m_stopEvent) {
        SetEvent(m_stopEvent); // ワーカースレッドがグラフを止めて後始末する
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeBuffer.reset();
        m_readyBuffer.reset();
        m_renderBuffer.reset();
        m_spareBuffer.reset();
        m_frameWidth = 0;
        m_frameHeight = 0;
        m_frameSerial = 0;
        m_uploadedSerial = 0;
        m_srv = nullptr;
        m_texture = nullptr;
        m_texWidth = 0;
        m_texHeight = 0;
    }
    m_stride = 0;
    m_bottomUp = false;

    DebugLog(
        L"停止: 受信 %llu / コピー失敗 %llu",
        static_cast<unsigned long long>(m_framesRead.load()),
        static_cast<unsigned long long>(m_copyFailures.load()));
}

void VideoDeviceSource::WorkerThread() {
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comInit);

    HRESULT openResult = E_FAIL;
    try {
        openResult = OpenDevice();
    } catch (winrt::hresult_error const& error) {
        openResult = error.code().value;
        m_initMessage = error.message().c_str();
    } catch (...) {
        openResult = E_FAIL;
    }

    if (FAILED(openResult)) {
        CloseGraph();
        PublishInit(
            openResult,
            m_initMessage.empty() ? std::wstring(L"映像キャプチャデバイスを開けませんでした。") : m_initMessage);
        if (!m_stopped.load()) {
            m_closed.store(true);
        }
        if (comOwned) {
            CoUninitialize();
        }
        return;
    }

    HRESULT runResult = E_FAIL;
    if (m_control) {
        runResult = m_control->Run();
    }
    if (FAILED(runResult) || !m_control) {
        CloseGraph();
        PublishInit(
            FAILED(runResult) ? runResult : E_FAIL,
            L"キャプチャの再生（Run）を開始できませんでした。他のアプリがデバイスを使っていないか確認してください。");
        if (!m_stopped.load()) {
            m_closed.store(true);
        }
        if (comOwned) {
            CoUninitialize();
        }
        return;
    }

    PublishInit(S_OK, std::wstring());

    while (!m_stopped.load(std::memory_order_acquire) && !m_closed.load(std::memory_order_acquire)) {
        const DWORD waitResult = WaitForSingleObject(m_stopEvent, 50);
        if (waitResult == WAIT_FAILED) {
            break;
        }
        if (waitResult == WAIT_OBJECT_0) {
            break; // Stop
        }
        PumpGraphEvents();
    }

    CloseGraph();
    if (!m_stopped.load()) {
        m_closed.store(true); // デバイスが外れた等で止まった
    }

    DebugLog(
        L"終了: 受信 %llu / コピー失敗 %llu",
        static_cast<unsigned long long>(m_framesRead.load()),
        static_cast<unsigned long long>(m_copyFailures.load()));

    if (comOwned) {
        CoUninitialize();
    }
}

void VideoDeviceSource::PublishInit(HRESULT result, std::wstring message) {
    {
        std::lock_guard<std::mutex> lock(m_initMutex);
        m_initResult = result;
        m_initMessage = std::move(message);
        m_initDone = true;
    }
    m_initCv.notify_all();
}

HRESULT VideoDeviceSource::FailOpen(HRESULT result, std::wstring message) {
    DebugLog(L"%s (0x%08X)", message.c_str(), static_cast<unsigned int>(result));
    m_initMessage = std::move(message);
    return FAILED(result) ? result : E_FAIL;
}

HRESULT VideoDeviceSource::OpenDevice() {
    // 1) デバイス（moniker）を開く
    winrt::com_ptr<IMoniker> moniker;
    std::wstring friendlyName;
    HRESULT hr = ds::FindDeviceMoniker(CLSID_VideoInputDeviceCategory, m_devicePath, moniker, friendlyName);
    if (FAILED(hr)) {
        return FailOpen(
            hr,
            L"映像キャプチャデバイスが見つかりませんでした。接続と、他のアプリが使っていないかを確認してください。");
    }
    m_sourceName = friendlyName.empty() ? m_title : friendlyName;

    hr = moniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, m_sourceFilter.put_void());
    if (FAILED(hr) || !m_sourceFilter) {
        return FailOpen(
            FAILED(hr) ? hr : E_NOINTERFACE,
            L"映像キャプチャデバイスを開けませんでした（他のアプリが使用中の可能性があります）。");
    }

    // 2) グラフとキャプチャグラフビルダー
    hr = CoCreateInstance(
        CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_IGraphBuilder, m_graph.put_void());
    if (FAILED(hr) || !m_graph) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"DirectShow のフィルタグラフを作成できませんでした。");
    }

    hr = CoCreateInstance(
        CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_ICaptureGraphBuilder2, m_builder.put_void());
    if (FAILED(hr) || !m_builder) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"キャプチャグラフビルダーを作成できませんでした。");
    }

    hr = m_builder->SetFiltergraph(m_graph.get());
    if (FAILED(hr)) {
        return FailOpen(hr, L"フィルタグラフをキャプチャグラフビルダーに設定できませんでした。");
    }

    hr = m_graph->AddFilter(m_sourceFilter.get(), L"MCV Capture");
    if (FAILED(hr)) {
        return FailOpen(hr, L"キャプチャデバイスをグラフへ追加できませんでした。");
    }

    // 3) ネイティブの解像度・FPS・形式を選ぶ（失敗してもデバイスの既定で続ける）
    winrt::com_ptr<IPin> capturePin;
    HRESULT pinResult = ds::FindCapturePin(
        m_builder.get(), m_sourceFilter.get(), &PIN_CATEGORY_CAPTURE, MEDIATYPE_Video, capturePin);
    if (FAILED(pinResult) || !capturePin) {
        pinResult = ds::FindCapturePin(
            m_builder.get(), m_sourceFilter.get(), nullptr, MEDIATYPE_Video, capturePin);
    }
    if (FAILED(pinResult) || !capturePin) {
        return FailOpen(E_FAIL, L"このデバイスに映像の出力ピンがありません。");
    }

    GUID sourceSubtype = GUID_NULL;
    int sourceWidth = 0;
    int sourceHeight = 0;
    unsigned long long sourceFpsMilli = 0;
    const HRESULT formatResult =
        ds::ConfigureVideoFormat(capturePin.get(), sourceSubtype, sourceWidth, sourceHeight, sourceFpsMilli);
    if (FAILED(formatResult)) {
        DebugLog(
            L"ネイティブ形式を設定できませんでした (0x%08X)。デバイスの既定の形式で開きます。",
            static_cast<unsigned int>(formatResult));
    } else if (formatResult == S_FALSE) {
        DebugLog(L"設定できるネイティブ形式が見つかりませんでした。デバイスの既定の形式で開きます。");
    }

    // 4) SampleGrabber（RGB32 を要求）と NullRenderer
    hr = CoCreateInstance(
        CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, m_grabberFilter.put_void());
    if (FAILED(hr) || !m_grabberFilter) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"SampleGrabber を作成できませんでした。");
    }

    hr = m_grabberFilter->QueryInterface(IID_ISampleGrabber, m_grabber.put_void());
    if (FAILED(hr) || !m_grabber) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"SampleGrabber のインターフェースを取得できませんでした。");
    }

    // 出力は RGB32（メモリ上は BGRA32）に固定。サイズは接続後に実際の形式を読む。
    AM_MEDIA_TYPE grabberType{};
    grabberType.majortype = MEDIATYPE_Video;
    grabberType.subtype = MEDIASUBTYPE_RGB32;
    grabberType.formattype = GUID_NULL; // サイズは問わない
    if (FAILED(m_grabber->SetMediaType(&grabberType))) {
        return FailOpen(E_FAIL, L"SampleGrabber を RGB32 に設定できませんでした。");
    }
    m_grabber->SetBufferSamples(FALSE); // 最新のバッファを BufferCB で直接受け取る
    m_grabber->SetOneShot(FALSE);

    hr = m_graph->AddFilter(m_grabberFilter.get(), L"MCV Sample Grabber");
    if (FAILED(hr)) {
        return FailOpen(hr, L"SampleGrabber をグラフへ追加できませんでした。");
    }

    hr = CoCreateInstance(
        CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, m_nullRenderer.put_void());
    if (FAILED(hr) || !m_nullRenderer) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"NullRenderer を作成できませんでした。");
    }

    hr = m_graph->AddFilter(m_nullRenderer.get(), L"MCV Null Renderer");
    if (FAILED(hr)) {
        return FailOpen(hr, L"NullRenderer をグラフへ追加できませんでした。");
    }

    // 5) コールバック（参照カウント 1 を m_callback が持ち、SetCallback がさらに 1 つ持つ）
    auto* callback = new (std::nothrow) GrabberCallback(this);
    if (callback == nullptr) {
        return FailOpen(E_OUTOFMEMORY, L"コールバック用のメモリを確保できませんでした。");
    }
    m_callback.attach(callback);
    m_callbackRaw = callback;
    hr = m_grabber->SetCallback(callback, 1); // 1 = BufferCB
    if (FAILED(hr)) {
        return FailOpen(hr, L"SampleGrabber にコールバックを設定できませんでした。");
    }

    // 6) 接続（キャプチャピン → SampleGrabber → NullRenderer）
    hr = ConnectGrabber(capturePin.get());
    if (FAILED(hr)) {
        return FailOpen(hr, L"キャプチャした映像を SampleGrabber へ接続できませんでした。");
    }

    // 6.5) 実際に流れている入力形式（デバイスは SetFormat を丸めることがあるので、
    //      要求した形式ではなく「本当に流れている形式」をログに出す）
    ConnectedSourceFormat connected;
    {
        AM_MEDIA_TYPE sourceType{};
        if (SUCCEEDED(capturePin->ConnectionMediaType(&sourceType))) {
            ReadConnectedSourceFormat(sourceType, connected);
            ds::FreeMediaTypeBlock(sourceType);
        }
    }
    if (connected.valid) {
        DebugLog(
            L"接続後の入力形式: %s %dx%d / %.3f fps",
            ds::VideoSubtypeName(connected.subtype),
            connected.width,
            connected.height,
            static_cast<double>(connected.fpsMilli) / 1000.0);
        if (formatResult == S_OK &&
            (!IsEqualGUID(connected.subtype, sourceSubtype) ||
             connected.width != sourceWidth ||
             connected.height != sourceHeight ||
             (connected.fpsMilli != 0 && sourceFpsMilli != 0 &&
              connected.fpsMilli + 1000ull < sourceFpsMilli))) {
            DebugLog(
                L"注意: 要求した形式（%s %dx%d / %.3f fps）と実際に流れている形式が異なります",
                ds::VideoSubtypeName(sourceSubtype),
                sourceWidth,
                sourceHeight,
                static_cast<double>(sourceFpsMilli) / 1000.0);
        }
    }

    // 7) 実際に届く形式（RGB32 の幅・高さ・行のバイト数・上下の向き）
    AM_MEDIA_TYPE connectedType{};
    hr = m_grabber->GetConnectedMediaType(&connectedType);
    if (FAILED(hr)) {
        return FailOpen(hr, L"SampleGrabber に届く映像の形式を取得できませんでした。");
    }

    int width = 0;
    int height = 0;
    int stride = 0;
    bool bottomUp = false;
    const HRESULT describeResult = ds::DescribeRgb32Format(connectedType, width, height, stride, bottomUp);
    ds::FreeMediaTypeBlock(connectedType);
    if (FAILED(describeResult) || width <= 0 || height <= 0) {
        return FailOpen(
            FAILED(describeResult) ? describeResult : E_FAIL,
            L"SampleGrabber の映像形式（RGB32）を解釈できませんでした。");
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_frameWidth = width;
        m_frameHeight = height;
        m_aspect = static_cast<float>(width) / static_cast<float>(height);
        m_stride = stride;
        m_bottomUp = bottomUp;
        m_writeBuffer.reset();
        m_readyBuffer.reset();
        m_renderBuffer.reset();
        m_spareBuffer.reset();
        m_frameSerial = 0;
        m_uploadedSerial = 0;
    }

    // 7.5) 録音デバイスを「同じグラフ」に同居させる（AmarecTV と同じ 1 つの IGraphBuilder）。
    //      映像と音声を 1 回の m_control->Run() で同時に開始する。USB キャプチャボードによっては、
    //      映像と音声を別のグラフで開くと音声エンドポイントが起きず、音声が 1 バイトも届かない。
    bool audioAttached = false;
    if (!m_audioDevicePath.empty()) {
        m_audioTap = std::make_unique<AudioGraphTap>(
            m_audioDevicePath, m_audioTargetChannels, m_audioTargetRate);
        m_audioTap->SetPushCallback(m_audioPush);
        std::wstring audioError;
        const HRESULT audioResult = m_audioTap->Attach(m_graph.get(), audioError);
        if (FAILED(audioResult)) {
            m_audioError = audioError;
            m_audioTap.reset();
            DebugLog(
                L"録音デバイスを同じグラフに接続できませんでした: %s (0x%08X)。映像だけで続けます。",
                audioError.c_str(),
                static_cast<unsigned int>(audioResult));
        } else {
            audioAttached = true;
            m_audioName = m_audioTap->DeviceName();
            DebugLog(
                L"録音デバイスを同じグラフに接続しました: %s",
                m_audioName.empty() ? m_audioDevicePath.c_str() : m_audioName.c_str());
        }
    }
    m_sharedAudio.store(audioAttached);

    // 8) リファレンスクロック
    //    映像だけなら外す（タイムスタンプ待ち・先読みをゼロにして低遅延にする）。
    //    ただし音声を同じグラフに同居させたときは外さない。録音デバイス（USB オーディオなど）は
    //    SetSyncSource(nullptr) でクロックを外すとサンプルの送出を止め、BufferCB に 1 バイトも
    //    来なくなることがある（別グラフで開いていたときに実機で「受信 0.0 KB」になった原因）。
    //    音声も映像も NullRenderer 終端で描画待ちが無いので、クロックを残しても遅延は増えない。
    bool clockRemoved = false;
    if (!audioAttached) {
        const HRESULT clockResult = ds::DisableGraphClock(m_graph.get());
        clockRemoved = SUCCEEDED(clockResult);
        if (FAILED(clockResult)) {
            DebugLog(L"リファレンスクロックを外せませんでした (0x%08X)", static_cast<unsigned int>(clockResult));
        }
    } else {
        DebugLog(L"音声を同居させているため、リファレンスクロックは既定（システムクロック）のままにします");
    }

    // 9) 再生制御とイベント（デバイスが抜けたことを知るため）
    hr = m_graph->QueryInterface(IID_IMediaControl, m_control.put_void());
    if (FAILED(hr) || !m_control) {
        return FailOpen(FAILED(hr) ? hr : E_NOINTERFACE, L"グラフの制御（IMediaControl）を取得できませんでした。");
    }
    hr = m_graph->QueryInterface(IID_IMediaEvent, m_event.put_void());
    if (FAILED(hr) || !m_event) {
        DebugLog(L"IMediaEvent を取得できませんでした (0x%08X)", static_cast<unsigned int>(hr));
        m_event = nullptr;
    }

    // 選んだネイティブ形式と、実際に受け取る RGB32 の形式をログに出す。
    if (connected.valid) {
        // 上で「接続後の入力形式」として出しているので、ここでは繰り返さない。
    } else if (formatResult == S_OK) {
        DebugLog(
            L"入力形式: %s %dx%d / %llu.%03llu fps",
            ds::VideoSubtypeName(sourceSubtype),
            sourceWidth,
            sourceHeight,
            static_cast<unsigned long long>(sourceFpsMilli / 1000),
            static_cast<unsigned long long>(sourceFpsMilli % 1000));
    }
    DebugLog(
        L"開始: \"%s\" 映像 %dx%d（行 %d バイト / %s）RGB32 / リファレンスクロック %s / 音声 %s",
        m_sourceName.c_str(),
        width,
        height,
        stride,
        bottomUp ? L"ボトムアップ" : L"トップダウン",
        clockRemoved ? L"なし" : (audioAttached ? L"あり（音声同居のため既定のまま）" : L"あり（外せませんでした）"),
        audioAttached ? L"同じグラフ" : L"なし");

    return S_OK;
}

HRESULT VideoDeviceSource::ConnectGrabber(IPin* capturePin) {
    // 1) CaptureGraphBuilder に任せる（MJPG のデコーダや色変換も必要に応じて入る）
    HRESULT hr = m_builder->RenderStream(
        &PIN_CATEGORY_CAPTURE,
        &MEDIATYPE_Video,
        m_sourceFilter.get(),
        m_grabberFilter.get(),
        m_nullRenderer.get());
    if (SUCCEEDED(hr)) {
        return S_OK;
    }
    const HRESULT captureResult = hr;
    DebugLog(L"キャプチャピンの RenderStream に失敗 (0x%08X)", static_cast<unsigned int>(hr));

    // 2) プレビューピンしか無いデバイス向け
    hr = m_builder->RenderStream(
        &PIN_CATEGORY_PREVIEW,
        &MEDIATYPE_Video,
        m_sourceFilter.get(),
        m_grabberFilter.get(),
        m_nullRenderer.get());
    if (SUCCEEDED(hr)) {
        return S_OK;
    }
    DebugLog(L"プレビューピンの RenderStream に失敗 (0x%08X)", static_cast<unsigned int>(hr));

    // 3) 手動でつなぐ: NullRenderer → （直結 → 色変換を挟む）
    winrt::com_ptr<IPin> grabberInput;
    winrt::com_ptr<IPin> grabberOutput;
    winrt::com_ptr<IPin> nullInput;
    if (FAILED(ds::FindPinByDirection(m_grabberFilter.get(), PINDIR_INPUT, 0, grabberInput)) ||
        FAILED(ds::FindPinByDirection(m_grabberFilter.get(), PINDIR_OUTPUT, 0, grabberOutput)) ||
        FAILED(ds::FindPinByDirection(m_nullRenderer.get(), PINDIR_INPUT, 0, nullInput))) {
        return captureResult;
    }

    hr = m_graph->Connect(grabberOutput.get(), nullInput.get());
    if (FAILED(hr) && hr != VFW_E_ALREADY_CONNECTED) {
        DebugLog(L"SampleGrabber → NullRenderer を接続できません (0x%08X)", static_cast<unsigned int>(hr));
        return hr;
    }

    hr = m_graph->Connect(capturePin, grabberInput.get());
    if (SUCCEEDED(hr)) {
        return S_OK;
    }
    const HRESULT directResult = hr;

    // 色変換（YUY2 / NV12 / RGB24 → RGB32）を挟んで再挑戦
    winrt::com_ptr<IBaseFilter> converter;
    if (SUCCEEDED(CoCreateInstance(
            ds::kColorSpaceConverterClsid, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, converter.put_void())) &&
        converter) {
        if (SUCCEEDED(m_graph->AddFilter(converter.get(), L"MCV Color Space Converter"))) {
            winrt::com_ptr<IPin> converterInput;
            winrt::com_ptr<IPin> converterOutput;
            if (SUCCEEDED(ds::FindPinByDirection(converter.get(), PINDIR_INPUT, 0, converterInput)) &&
                SUCCEEDED(ds::FindPinByDirection(converter.get(), PINDIR_OUTPUT, 0, converterOutput)) &&
                SUCCEEDED(m_graph->Connect(capturePin, converterInput.get())) &&
                SUCCEEDED(m_graph->Connect(converterOutput.get(), grabberInput.get()))) {
                DebugLog(L"色変換フィルタ（Color Space Converter）を挟んで接続しました");
                return S_OK;
            }
        }
        m_graph->RemoveFilter(converter.get());
    }

    // 4) MJPEG デコーダを挟んで再挑戦（MJPG を選んだときに、色変換だけでは繋がらないデバイス向け）。
    //    RenderStream（1）は自動で入れてくれるが、手動接続の経路でも MJPG を開けるようにしておく。
    winrt::com_ptr<IBaseFilter> decoder;
    if (SUCCEEDED(CoCreateInstance(
            kMjpegDecoderClsid, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, decoder.put_void())) &&
        decoder) {
        if (SUCCEEDED(m_graph->AddFilter(decoder.get(), L"MCV MJPEG Decompressor"))) {
            winrt::com_ptr<IPin> decoderInput;
            winrt::com_ptr<IPin> decoderOutput;
            if (SUCCEEDED(ds::FindPinByDirection(decoder.get(), PINDIR_INPUT, 0, decoderInput)) &&
                SUCCEEDED(ds::FindPinByDirection(decoder.get(), PINDIR_OUTPUT, 0, decoderOutput)) &&
                SUCCEEDED(m_graph->Connect(capturePin, decoderInput.get())) &&
                SUCCEEDED(m_graph->Connect(decoderOutput.get(), grabberInput.get()))) {
                DebugLog(L"MJPEG デコーダ（MJPEG Decompressor）を挟んで接続しました");
                return S_OK;
            }
        }
        m_graph->RemoveFilter(decoder.get());
    }

    return directResult;
}

void VideoDeviceSource::CloseGraph() {
    // 同居している録音デバイスのコールバックを先に外す（グラフを止める前）。
    // これ以降 PushExternalAudio は呼ばれない。
    if (m_audioTap) {
        m_audioTap->Detach();
        m_audioTap.reset();
    }
    m_sharedAudio.store(false);

    if (m_grabber) {
        m_grabber->SetCallback(nullptr, 1); // これ以上コールバックを呼ばせない
    }
    if (m_callbackRaw != nullptr) {
        m_callbackRaw->Detach(); // 実行中でも owner へは触らせない
    }
    if (m_control) {
        m_control->Stop(); // ストリーミングスレッドが止まるまで待つ
    }
    if (m_callbackRaw != nullptr) {
        // 参照を手放す前に、実行中の BufferCB が終わるのを待つ。
        m_callbackRaw->WaitForIdle();
        m_callbackRaw = nullptr;
    }

    m_callback = nullptr;
    m_grabber = nullptr;
    m_grabberFilter = nullptr;
    m_nullRenderer = nullptr;
    m_sourceFilter = nullptr;
    m_event = nullptr;
    m_control = nullptr;
    m_builder = nullptr;
    m_graph = nullptr;
}

void VideoDeviceSource::PumpGraphEvents() {
    if (!m_event) {
        return;
    }

    long code = 0;
    LONG_PTR parameter1 = 0;
    LONG_PTR parameter2 = 0;
    while (m_event->GetEvent(&code, &parameter1, &parameter2, 0) == S_OK) {
        if (code == EC_DEVICE_LOST) {
            if (parameter2 == 0) { // 0 = 外れた（TRUE は挿し直された）
                DebugLog(L"デバイスが外れました（EC_DEVICE_LOST）");
                m_closed.store(true);
            }
        } else if (code == EC_ERRORABORT || code == EC_USERABORT) {
            DebugLog(L"グラフが中止されました（code=0x%08X）", static_cast<unsigned int>(code));
            m_closed.store(true);
        }
        m_event->FreeEventParams(code, parameter1, parameter2);
    }
}

void VideoDeviceSource::OnVideoBuffer(BYTE const* buffer, long length) {
    if (buffer == nullptr || length <= 0) {
        return;
    }

    int width = 0;
    int height = 0;
    int stride = 0;
    bool bottomUp = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        width = m_frameWidth;
        height = m_frameHeight;
        stride = m_stride;
        bottomUp = m_bottomUp.load();
    }
    if (width <= 0 || height <= 0) {
        return;
    }

    const size_t available = static_cast<size_t>(length);
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    if (available < rowBytes * static_cast<size_t>(height)) {
        m_copyFailures.fetch_add(1);
        return;
    }

    // 1 行あたりのバイト数。基本はメディアタイプ（biSizeImage）から求めた値を使い、
    // バッファ長と合わないときだけバッファ長から計算し直す。
    size_t pitch = (stride > 0) ? static_cast<size_t>(stride) : rowBytes;
    if (pitch < rowBytes || pitch * static_cast<size_t>(height) > available) {
        const size_t bufferPitch = available / static_cast<size_t>(height);
        if (bufferPitch >= rowBytes) {
            pitch = bufferPitch;
        }
    }
    if (pitch < rowBytes || (static_cast<size_t>(height) - 1u) * pitch + rowBytes > available) {
        m_copyFailures.fetch_add(1);
        return;
    }

    // 読み取り専用の書き込みバッファを使い回す（毎フレームの確保を避ける）。
    if (!m_writeBuffer) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_spareBuffer) {
                std::swap(m_writeBuffer, m_spareBuffer);
            }
        }
        if (!m_writeBuffer) {
            m_writeBuffer = std::make_shared<FrameBuffer>();
        }
    }

    const size_t needed = rowBytes * static_cast<size_t>(height);
    if (m_writeBuffer->pixels.size() != needed) {
        m_writeBuffer->pixels.assign(needed, 0);
    }
    uint8_t* destination = m_writeBuffer->pixels.data();

    // DirectShow の RGB32 は biHeight が正のとき下から上に並ぶ（ボトムアップ）。
    // 行を逆順に詰め直すと行ごとの memcpy になって遅いので、並びはそのまま写し、
    // 向きは FrameBuffer に持たせて描画時の UV 反転で戻す（FlipVertical）。
    if (pitch == rowBytes) {
        std::memcpy(destination, buffer, needed);
    } else {
        for (int y = 0; y < height; ++y) {
            const BYTE* sourceRow = buffer + pitch * static_cast<size_t>(y);
            std::memcpy(destination + rowBytes * static_cast<size_t>(y), sourceRow, rowBytes);
        }
    }

    {
        // 書き込みが終わったバッファを、mutex の中で最新バッファとポインタごと入れ替える。
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeBuffer->width = width;
        m_writeBuffer->height = height;
        m_writeBuffer->serial = ++m_frameSerial;
        m_writeBuffer->bottomUp = bottomUp;
        std::swap(m_writeBuffer, m_readyBuffer);
    }
    m_framesRead.fetch_add(1);
}

float VideoDeviceSource::ContentAspect() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return (m_aspect > 0.0f) ? m_aspect : (16.0f / 9.0f);
}

ID3D11ShaderResourceView* VideoDeviceSource::AcquireLatest(
    ID3D11DeviceContext* context,
    ID3D11Device* device) {
    if (!context || !device) {
        return nullptr;
    }

    ID3D11ShaderResourceView* result = nullptr;
    try {
        int width = 0;
        int height = 0;
        // 転送するフレームをローカルに持っておく。ストリーミングスレッドがサイズ変更で
        // m_renderBuffer を捨てても、shared_ptr の参照カウントでバッファは消えない。
        std::shared_ptr<FrameBuffer> frame;
        bool hasNewFrame = false;
        {
            // mutex を持つのは「フレームのポインタを入れ替える」あいだだけにし、
            // 重い転送（Map しての書き込み）はロックの外で行う。
            std::lock_guard<std::mutex> lock(m_mutex);
            width = m_frameWidth;
            height = m_frameHeight;

            if (width > 0 && height > 0 &&
                m_readyBuffer &&
                m_readyBuffer->serial != m_uploadedSerial &&
                m_readyBuffer->width == width &&
                m_readyBuffer->height == height) {
                // 最新フレームを描画側へ。コピーはせず、ポインタを入れ替えるだけ。
                std::swap(m_renderBuffer, m_readyBuffer);
            }

            if (m_texture && (m_texWidth != width || m_texHeight != height)) {
                m_srv = nullptr;
                m_texture = nullptr;
                m_texWidth = 0;
                m_texHeight = 0;
                m_uploadedSerial = 0;
            }

            frame = m_renderBuffer;
            hasNewFrame =
                width > 0 && height > 0 &&
                frame &&
                frame->serial != m_uploadedSerial &&
                frame->width == width &&
                frame->height == height &&
                !frame->pixels.empty();
        }

        if (hasNewFrame) {
            if (!m_texture) {
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = static_cast<UINT>(width);
                desc.Height = static_cast<UINT>(height);
                desc.MipLevels = 1;
                desc.ArraySize = 1;
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.SampleDesc.Quality = 0;
                // DYNAMIC + Map(WRITE_DISCARD) で直接書き込む。DEFAULT +
                // UpdateSubresource だとドライバ側のステージングコピーがもう 1 回入る。
                desc.Usage = D3D11_USAGE_DYNAMIC;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                desc.MiscFlags = 0;

                if (FAILED(device->CreateTexture2D(&desc, nullptr, m_texture.put()))) {
                    m_texture = nullptr;
                    DebugLog(L"CreateTexture2D 失敗 (%dx%d)", width, height);
                } else {
                    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                    srvDesc.Format = desc.Format;
                    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    srvDesc.Texture2D.MostDetailedMip = 0;
                    srvDesc.Texture2D.MipLevels = 1;
                    if (FAILED(device->CreateShaderResourceView(m_texture.get(), &srvDesc, m_srv.put()))) {
                        m_srv = nullptr;
                        m_texture = nullptr;
                        DebugLog(L"CreateShaderResourceView 失敗");
                    } else {
                        m_texWidth = width;
                        m_texHeight = height;
                    }
                }
            }

            // 新しいフレームが来たときだけ転送する（同じフレームなら前回のテクスチャを使い回す）。
            if (m_texture) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const HRESULT mapResult = context->Map(
                    m_texture.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                if (SUCCEEDED(mapResult) && mapped.pData) {
                    const size_t rowBytes = static_cast<size_t>(width) * 4u;
                    auto* destination = static_cast<uint8_t*>(mapped.pData);
                    if (mapped.RowPitch == rowBytes) {
                        std::memcpy(destination, frame->pixels.data(), rowBytes * static_cast<size_t>(height));
                    } else {
                        for (int y = 0; y < height; ++y) {
                            std::memcpy(
                                destination + static_cast<size_t>(mapped.RowPitch) * static_cast<size_t>(y),
                                frame->pixels.data() + rowBytes * static_cast<size_t>(y),
                                rowBytes);
                        }
                    }
                    context->Unmap(m_texture.get(), 0);
                    m_uploadedSerial = frame->serial;
                    m_textureBottomUp = frame->bottomUp;
                } else {
                    // 転送できなかったフレームは捨てる（次フレームで追いつく）。
                    // 向きは前回アップロード分のままにする。
                    DebugLog(L"テクスチャの Map に失敗しました");
                }
            }

            // 転送し終わったバッファは空きに戻す（次フレームの書き込みで使い回す）。
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_renderBuffer == frame) {
                    m_renderBuffer = nullptr;
                }
                if (!m_spareBuffer) {
                    m_spareBuffer = std::move(frame);
                }
            }
        }

        result = m_srv.get();
    } catch (...) {
        result = nullptr;
    }

    ++m_acquireCalls;
    if ((m_acquireCalls % 300) == 0) {
        std::lock_guard<std::mutex> lock(m_mutex);
        DebugLog(
            L"状態: 受信 %llu / コピー失敗 %llu / サイズ %dx%d",
            static_cast<unsigned long long>(m_framesRead.load()),
            static_cast<unsigned long long>(m_copyFailures.load()),
            m_frameWidth,
            m_frameHeight);
    }

    return result;
}

} // namespace mcv
