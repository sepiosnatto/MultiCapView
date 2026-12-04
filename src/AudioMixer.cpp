// MultiCapView (MCV) - ソースごとのアプリ音声の取得とミックス出力
//
// WASAPI のプロセスループバック
//   ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, ...)
//   + AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK
// で「指定したプロセス（とその子プロセス）が鳴らしている音だけ」を取り出し、
// 音声を ON にしたソースぶんを加算ミックスして既定の出力デバイスへ流す。
//
// 構成:
//   ソースごとのキャプチャスレッド(MTA) … プロセスループバックを開き、パケットを float にしてリングへ
//   ミックススレッド(1 本, MTA)     … 既定の出力デバイスを開き、各リングを足し合わせて書き込む
//
// 音声まわりで失敗してもアプリ本体（映像キャプチャ）は止めない。
#include "AudioMixer.h"

#include <objbase.h>
#include <propidl.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <thread>

namespace mcv {

namespace {

// WAVEFORMATEXTENSIBLE の SubFormat（KSDATAFORMAT_SUBTYPE_*）を独自に持つ。
// ksmedia.h の定数はリンクライブラリに依存するので、GUID をここで定義しておく。
const GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
const GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

// VS の「出力」ウィンドウにだけ出る簡易ログ。
void AudioLog(wchar_t const* format, ...) {
    wchar_t buffer[512]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);

    ::OutputDebugStringW(L"[MCV/audio] ");
    ::OutputDebugStringW(buffer);
    ::OutputDebugStringW(L"\n");
}

std::wstring FormatHresult(HRESULT hr) {
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08X", static_cast<unsigned int>(hr));

    std::wstring result = code;
    wchar_t* message = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_ALLOCATE_BUFFER,
        nullptr,
        static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&message),
        0,
        nullptr);
    if (length != 0 && message) {
        std::wstring text(message, length);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) {
            text.pop_back();
        }
        if (!text.empty()) {
            result += L": ";
            result += text;
        }
    }
    if (message) {
        LocalFree(message);
    }
    return result;
}

// float のリングバッファ（1 本のキャプチャ = 1 つのリング）。
// 溢れたら古いほうを捨てて、遅延が伸び続けないようにする。
class SampleRing {
public:
    void Reset(size_t capacityFloats) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_data.assign((std::max)(capacityFloats, static_cast<size_t>(4096)), 0.0f);
        m_read = 0;
        m_count = 0;
    }

    void Push(float const* source, size_t count) {
        if (!source || count == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        const size_t capacity = m_data.size();
        if (capacity == 0) {
            return;
        }
        if (count > capacity) {
            source += (count - capacity);
            count = capacity;
            m_read = 0;
            m_count = 0;
        }
        if (m_count + count > capacity) {
            const size_t drop = m_count + count - capacity;
            m_read = (m_read + drop) % capacity;
            m_count -= drop;
        }
        const size_t write = (m_read + m_count) % capacity;
        const size_t first = (std::min)(count, capacity - write);
        std::memcpy(&m_data[write], source, first * sizeof(float));
        if (count > first) {
            std::memcpy(&m_data[0], source + first, (count - first) * sizeof(float));
        }
        m_count += count;
    }

    // リングの中身を destination に加算する（足りないぶんは 0 のまま）。
    void MixInto(float* destination, size_t frames, size_t channels) {
        if (!destination || frames == 0 || channels == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_count == 0) {
            return;
        }
        const size_t capacity = m_data.size();
        const size_t wanted = frames * channels;
        size_t take = (std::min)(m_count, wanted);
        take -= take % channels;
        if (take == 0) {
            return;
        }
        const size_t first = (std::min)(take, capacity - m_read);
        for (size_t i = 0; i < first; ++i) {
            destination[i] += m_data[m_read + i];
        }
        for (size_t i = first; i < take; ++i) {
            destination[i] += m_data[i - first];
        }
        m_read = (m_read + take) % capacity;
        m_count -= take;
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_read = 0;
        m_count = 0;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<float> m_data;
    size_t m_read = 0;
    size_t m_count = 0;
};

// IActivateAudioInterfaceCompletionHandler の実装。
// ActivateAudioInterfaceAsync は MTA のスレッドプールからこのコールバックを呼ぶので、
// イベントを立てるだけにして、結果の取り出しは待っているスレッド側で行う。
class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    ActivationHandler() = default;
    ActivationHandler(ActivationHandler const&) = delete;
    ActivationHandler& operator=(ActivationHandler const&) = delete;

    bool IsValid() const noexcept { return m_completed != nullptr; }

    bool Wait(DWORD milliseconds) const noexcept {
        if (!m_completed) {
            return false;
        }
        return WaitForSingleObject(m_completed, milliseconds) == WAIT_OBJECT_0;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) {
            return E_POINTER;
        }
        // IAgileObject を名乗っておくと、MTA 内での呼び出しでマーシャリングが要らない。
        static const GUID kAgileObject = { 0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 } };
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IActivateAudioInterfaceCompletionHandler) ||
            riid == kAgileObject) {
            *object = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG remaining = InterlockedDecrement(&m_refCount);
        if (remaining == 0) {
            delete this;
        }
        return static_cast<ULONG>(remaining);
    }

    // IActivateAudioInterfaceCompletionHandler
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        if (m_completed) {
            SetEvent(m_completed);
        }
        return S_OK;
    }

private:
    ~ActivationHandler() {
        if (m_completed) {
            CloseHandle(m_completed);
        }
    }

    LONG m_refCount = 1;
    HANDLE m_completed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
};

// 1 プロセスぶんのキャプチャ。専用スレッドで WASAPI を回し、float にしてリングへ積む。
class ProcessCapture {
public:
    ProcessCapture(DWORD processId, WAVEFORMATEX const& format)
        : m_processId(processId)
        , m_format(format)
        , m_channels(format.nChannels)
        , m_sampleRate(format.nSamplesPerSec) {
        // 2 秒ぶん。ミックス側が詰まっても取りこぼしにくいように少し多めに持つ。
        m_ring.Reset(static_cast<size_t>(m_sampleRate) * static_cast<size_t>(m_channels) * 2);
    }

    ~ProcessCapture() { Stop(); }

    ProcessCapture(ProcessCapture const&) = delete;
    ProcessCapture& operator=(ProcessCapture const&) = delete;

    bool Start(DWORD timeoutMs) {
        m_thread = std::thread(&ProcessCapture::ThreadMain, this);

        std::unique_lock<std::mutex> lock(m_initMutex);
        const bool signalled = m_initCv.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this] { return m_ready.load(); });
        if (!signalled) {
            m_stop.store(true);
            lock.unlock();
            if (m_thread.joinable()) {
                m_thread.join();
            }
            std::lock_guard<std::mutex> guard(m_initMutex);
            if (m_error.empty()) {
                m_error = L"音声キャプチャの開始がタイムアウトしました。";
            }
            return false;
        }
        return m_running.load();
    }

    void Stop() {
        if (!m_thread.joinable()) {
            m_running.store(false);
            return;
        }
        m_stop.store(true);
        m_thread.join();
        m_running.store(false);
    }

    bool IsRunning() const noexcept { return m_running.load(); }
    std::wstring const& Error() const noexcept { return m_error; }
    SampleRing& Ring() noexcept { return m_ring; }

private:
    void ThreadMain() {
        const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comOwned = SUCCEEDED(comInit);

        if (FAILED(comInit) && comInit != RPC_E_CHANGED_MODE) {
            PublishReady(L"音声キャプチャ用の COM を初期化できませんでした（" + FormatHresult(comInit) + L"）");
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        const HRESULT hr = InitializeStream();
        if (FAILED(hr)) {
            PublishReady(L"このソースの音声を取得できませんでした（" + FormatHresult(hr) + L"）");
            ReleaseStream();
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        AudioLog(L"音声キャプチャ開始: pid=%lu, %u ch / %lu Hz", static_cast<unsigned long>(m_processId),
            static_cast<unsigned>(m_channels), static_cast<unsigned long>(m_sampleRate));

        m_running.store(true);
        PublishReady(std::wstring());

        CaptureLoop();

        m_running.store(false);
        ReleaseStream();
        AudioLog(L"音声キャプチャ終了: pid=%lu", static_cast<unsigned long>(m_processId));
        if (comOwned) {
            CoUninitialize();
        }
    }

    void PublishReady(std::wstring message) {
        {
            std::lock_guard<std::mutex> lock(m_initMutex);
            if (!message.empty()) {
                m_error = std::move(message);
            }
            m_ready.store(true);
        }
        m_initCv.notify_all();
    }

    HRESULT InitializeStream() {
        // 1) プロセスループバックの音声クライアントを有効化する。
        AUDIOCLIENT_ACTIVATION_PARAMS activationParams{};
        activationParams.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        activationParams.ProcessLoopbackParams.TargetProcessId = m_processId;
        activationParams.ProcessLoopbackParams.ProcessLoopbackMode =
            PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activateParams{};
        activateParams.vt = VT_BLOB;
        activateParams.blob.cbSize = sizeof(activationParams);
        activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&activationParams);

        ActivationHandler* handler = new (std::nothrow) ActivationHandler();
        if (!handler || !handler->IsValid()) {
            if (handler) {
                handler->Release();
            }
            return E_OUTOFMEMORY;
        }

        winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> operation;
        HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient),
            &activateParams,
            handler,
            operation.put());
        if (FAILED(hr)) {
            handler->Release();
            return hr;
        }

        // コールバックが来ない場合もあるので、待ち続けない。
        const bool completed = handler->Wait(5000);
        handler->Release();
        if (!completed) {
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        }
        if (!operation) {
            return E_UNEXPECTED;
        }

        HRESULT activateResult = E_FAIL;
        winrt::com_ptr<IUnknown> activated;
        hr = operation->GetActivateResult(&activateResult, activated.put());
        if (FAILED(hr)) {
            return hr;
        }
        if (FAILED(activateResult)) {
            return activateResult;
        }
        if (!activated) {
            return E_NOINTERFACE;
        }

        hr = activated->QueryInterface(__uuidof(IAudioClient), m_client.put_void());
        if (FAILED(hr)) {
            return hr;
        }
        if (!m_client) {
            return E_NOINTERFACE;
        }

        // 2) 共有モードのループバックとして開く。
        //    この仮想デバイスにはミックスフォーマットが無いので、こちらで指定した形式
        //    （16bit PCM）へエンジン側が変換する（AUTOCONVERTPCM）。
        hr = m_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            200000, // 20ms（Microsoft のサンプルと同じ）
            0,
            &m_format,
            nullptr);
        if (FAILED(hr)) {
            return hr;
        }

        m_sampleEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_sampleEvent) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        hr = m_client->SetEventHandle(m_sampleEvent);
        if (FAILED(hr)) {
            return hr;
        }

        hr = m_client->GetService(__uuidof(IAudioCaptureClient), m_capture.put_void());
        if (FAILED(hr)) {
            return hr;
        }

        return m_client->Start();
    }

    void ReleaseStream() {
        if (m_client) {
            m_client->Stop();
        }
        m_capture = nullptr;
        m_client = nullptr;
        if (m_sampleEvent) {
            CloseHandle(m_sampleEvent);
            m_sampleEvent = nullptr;
        }
        m_ring.Clear();
    }

    void CaptureLoop() {
        while (!m_stop.load()) {
            // 音が鳴っていない間はパケットが来ないので、タイムアウト付きで待つ。
            const DWORD waitResult = WaitForSingleObject(m_sampleEvent, 20);
            if (waitResult == WAIT_FAILED) {
                AudioLog(L"音声キャプチャの待機に失敗: pid=%lu", static_cast<unsigned long>(m_processId));
                return;
            }
            if (waitResult == WAIT_OBJECT_0) {
                DrainPackets();
            }
        }
    }

    void DrainPackets() {
        // 仮想デバイス自体はバッファを持たないので、起きたら溜まっているぶんを全部読む。
        for (int guard = 0; guard < 128; ++guard) {
            UINT32 packetFrames = 0;
            if (FAILED(m_capture->GetNextPacketSize(&packetFrames)) || packetFrames == 0) {
                return;
            }

            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(m_capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                return;
            }

            if (frames > 0) {
                const size_t sampleCount = static_cast<size_t>(frames) * static_cast<size_t>(m_channels);
                m_scratch.resize(sampleCount);
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    std::memset(m_scratch.data(), 0, sampleCount * sizeof(float));
                } else {
                    const short* source = reinterpret_cast<const short*>(data);
                    for (size_t i = 0; i < sampleCount; ++i) {
                        m_scratch[i] = static_cast<float>(source[i]) / 32768.0f;
                    }
                }
                m_ring.Push(m_scratch.data(), m_scratch.size());
            }

            m_capture->ReleaseBuffer(frames);
        }
    }

    DWORD m_processId = 0;
    WAVEFORMATEX m_format{};
    WORD m_channels = 2;
    DWORD m_sampleRate = 48000;

    SampleRing m_ring;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_ready{ false };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    winrt::com_ptr<IAudioClient> m_client;
    winrt::com_ptr<IAudioCaptureClient> m_capture;
    HANDLE m_sampleEvent = nullptr;
    std::vector<float> m_scratch;
};

} // namespace

struct AudioMixer::Impl {
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_ready{ false };
    std::atomic<bool> m_started{ false };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    // m_captures / m_refs / m_idToPid / フォーマットはこの mutex で守る。
    mutable std::mutex m_mutex;
    std::map<DWORD, std::shared_ptr<ProcessCapture>> m_captures;
    std::map<DWORD, int> m_refs;
    std::map<uint64_t, DWORD> m_idToPid;
    uint64_t m_nextId = 1;

    WORD m_channels = 2;
    DWORD m_sampleRate = 48000;
    bool m_isFloat = true;

    winrt::com_ptr<IAudioClient> m_renderAudioClient;
    winrt::com_ptr<IAudioRenderClient> m_render;
    UINT32 m_bufferFrames = 0;

    bool Start();
    void Stop();

    uint64_t AddSource(DWORD processId, std::wstring& errorText);
    void RemoveSource(uint64_t id);
    void RemoveAllSources();
    bool IsSourceActive(uint64_t id) const;

    void MixerThread();
    HRESULT InitializeRender();
    void MixLoop();
    void PublishReady(std::wstring message);
    WAVEFORMATEX CaptureFormat() const;
};

bool AudioMixer::Impl::Start() {
    if (m_started.load()) {
        return true;
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }

    m_stop.store(false);
    m_ready.store(false);
    {
        std::lock_guard<std::mutex> lock(m_initMutex);
        m_error.clear();
    }

    m_thread = std::thread(&AudioMixer::Impl::MixerThread, this);

    std::unique_lock<std::mutex> lock(m_initMutex);
    const bool signalled = m_initCv.wait_for(
        lock,
        std::chrono::seconds(5),
        [this] { return m_ready.load(); });
    if (!signalled) {
        m_error = L"音声出力の初期化がタイムアウトしました。";
        m_stop.store(true);
        lock.unlock();
        if (m_thread.joinable()) {
            m_thread.join();
        }
        return false;
    }
    return m_started.load();
}

void AudioMixer::Impl::Stop() {
    m_stop.store(true);
    if (m_thread.joinable()) {
        m_thread.join();
    }

    std::map<DWORD, std::shared_ptr<ProcessCapture>> captures;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        captures.swap(m_captures);
        m_refs.clear();
        m_idToPid.clear();
    }
    for (auto& entry : captures) {
        if (entry.second) {
            entry.second->Stop();
        }
    }
    m_started.store(false);
}

void AudioMixer::Impl::PublishReady(std::wstring message) {
    {
        std::lock_guard<std::mutex> lock(m_initMutex);
        if (!message.empty()) {
            m_error = std::move(message);
        }
        m_ready.store(true);
    }
    m_initCv.notify_all();
}

WAVEFORMATEX AudioMixer::Impl::CaptureFormat() const {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = m_channels;
    format.nSamplesPerSec = m_sampleRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = static_cast<WORD>(m_channels * (16 / 8));
    format.nAvgBytesPerSec = m_sampleRate * format.nBlockAlign;
    format.cbSize = 0;
    return format;
}

void AudioMixer::Impl::MixerThread() {
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comInit);

    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);

    const HRESULT hr = InitializeRender();
    if (FAILED(hr)) {
        PublishReady(L"音声の出力デバイスを開けませんでした（" + FormatHresult(hr) + L"）");
        if (mmcss) {
            AvRevertMmThreadCharacteristics(mmcss);
        }
        if (comOwned) {
            CoUninitialize();
        }
        return;
    }

    m_started.store(true);
    PublishReady(std::wstring());

    MixLoop();

    m_started.store(false);
    if (m_renderAudioClient) {
        m_renderAudioClient->Stop();
    }
    m_render = nullptr;
    m_renderAudioClient = nullptr;

    if (mmcss) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    if (comOwned) {
        CoUninitialize();
    }
}

HRESULT AudioMixer::Impl::InitializeRender() {
    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        enumerator.put_void());
    if (FAILED(hr)) {
        return hr;
    }

    winrt::com_ptr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put());
    if (FAILED(hr)) {
        return hr;
    }

    winrt::com_ptr<IAudioClient> client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void());
    if (FAILED(hr)) {
        return hr;
    }

    WAVEFORMATEX* mixFormat = nullptr;
    hr = client->GetMixFormat(&mixFormat);
    if (FAILED(hr) || !mixFormat) {
        if (mixFormat) {
            CoTaskMemFree(mixFormat);
        }
        return FAILED(hr) ? hr : E_FAIL;
    }

    const WORD channels = mixFormat->nChannels;
    const DWORD sampleRate = mixFormat->nSamplesPerSec;
    const WORD bits = mixFormat->wBitsPerSample;
    const WORD tag = mixFormat->wFormatTag;

    // 共有モードのミックスフォーマットは普通 float32。稀に 16bit PCM のデバイスもあるので、
    // どちらかに限って受け付け、書き込むときの型を切り替える。
    bool isFloat = (tag == WAVE_FORMAT_IEEE_FLOAT);
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        // WAVEFORMATEXTENSIBLE は WAVEFORMATEX の 22 バイト後ろに SubFormat がある
        constexpr WORD kExtendedExtraBytes = 22;
        if (mixFormat->cbSize >= kExtendedExtraBytes) {
            const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat);
            isFloat = IsEqualGUID(extended->SubFormat, kSubtypeIeeeFloat) != 0;
            if (!isFloat && !IsEqualGUID(extended->SubFormat, kSubtypePcm)) {
                isFloat = (bits == 32); // 未知の SubFormat はビット数で推定
            }
        } else {
            isFloat = (bits == 32); // SubFormat が読めないときはビット数で推定
        }
    }

    // 共有モードなので、出力デバイスのミックスフォーマットをそのまま使う。
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 0, 0, mixFormat, nullptr);
    CoTaskMemFree(mixFormat);
    if (FAILED(hr)) {
        return hr;
    }

    if (channels == 0 || sampleRate == 0 || (!isFloat && bits != 16)) {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    hr = client->GetBufferSize(&m_bufferFrames);
    if (FAILED(hr)) {
        return hr;
    }

    hr = client->GetService(__uuidof(IAudioRenderClient), m_render.put_void());
    if (FAILED(hr)) {
        return hr;
    }

    hr = client->Start();
    if (FAILED(hr)) {
        return hr;
    }

    m_renderAudioClient = client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_channels = channels;
        m_sampleRate = sampleRate;
        m_isFloat = isFloat;
    }

    AudioLog(
        L"音声出力を開始: %u ch / %lu Hz / %s / buffer=%lu frames",
        static_cast<unsigned>(channels),
        static_cast<unsigned long>(sampleRate),
        isFloat ? L"float32" : L"int16",
        static_cast<unsigned long>(m_bufferFrames));
    return S_OK;
}

void AudioMixer::Impl::MixLoop() {
    std::vector<float> mix;

    while (!m_stop.load()) {
        UINT32 padding = 0;
        if (FAILED(m_renderAudioClient->GetCurrentPadding(&padding))) {
            AudioLog(L"GetCurrentPadding が失敗しました");
            return;
        }

        UINT32 available = (m_bufferFrames > padding) ? (m_bufferFrames - padding) : 0;
        if (available == 0) {
            Sleep(2);
            continue;
        }
        // 一度に大量に書くと遅延が増えるので、ほどほどに区切る。
        if (available > 4096) {
            available = 4096;
        }

        BYTE* data = nullptr;
        if (FAILED(m_render->GetBuffer(available, &data)) || !data) {
            Sleep(2);
            continue;
        }

        const size_t channels = static_cast<size_t>(m_channels);
        const size_t totalSamples = static_cast<size_t>(available) * channels;
        mix.assign(totalSamples, 0.0f);

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& entry : m_captures) {
                if (entry.second) {
                    entry.second->Ring().MixInto(mix.data(), static_cast<size_t>(available), channels);
                }
            }
        }

        if (m_isFloat) {
            float* out = reinterpret_cast<float*>(data);
            for (size_t i = 0; i < totalSamples; ++i) {
                out[i] = std::clamp(mix[i], -1.0f, 1.0f);
            }
        } else {
            short* out = reinterpret_cast<short*>(data);
            for (size_t i = 0; i < totalSamples; ++i) {
                const float value = std::clamp(mix[i], -1.0f, 1.0f);
                out[i] = static_cast<short>(std::lrint(value * 32767.0f));
            }
        }

        m_render->ReleaseBuffer(available, 0);
    }
}

uint64_t AudioMixer::Impl::AddSource(DWORD processId, std::wstring& errorText) {
    if (!m_started.load()) {
        std::lock_guard<std::mutex> lock(m_initMutex);
        errorText = m_error.empty() ? L"音声出力が初期化されていません。" : m_error;
        return 0;
    }
    if (processId == 0) {
        errorText = L"対象ウィンドウのプロセスが取得できませんでした。";
        return 0;
    }

    // 同じプロセスのウィンドウが複数あってもキャプチャは 1 本を共有する（二重取り込みを防ぐ）。
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto existing = m_captures.find(processId);
        if (existing != m_captures.end()) {
            m_refs[processId] += 1;
            const uint64_t id = m_nextId++;
            m_idToPid[id] = processId;
            return id;
        }
    }

    WAVEFORMATEX format{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        format = CaptureFormat();
    }

    // 有効化には数百 ms〜数秒かかることがあるので、ロックの外で開始する。
    auto capture = std::make_shared<ProcessCapture>(processId, format);
    if (!capture->Start(5000)) {
        errorText = capture->Error();
        if (errorText.empty()) {
            errorText = L"このソースの音声を取得できませんでした。";
        }
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto existing = m_captures.find(processId);
    if (existing != m_captures.end()) {
        m_refs[processId] += 1;
        const uint64_t id = m_nextId++;
        m_idToPid[id] = processId;
        return id;
    }

    m_captures[processId] = capture;
    m_refs[processId] = 1;
    const uint64_t id = m_nextId++;
    m_idToPid[id] = processId;
    return id;
}

void AudioMixer::Impl::RemoveSource(uint64_t id) {
    std::shared_ptr<ProcessCapture> stopped;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_idToPid.find(id);
        if (it == m_idToPid.end()) {
            return;
        }
        const DWORD processId = it->second;
        m_idToPid.erase(it);

        auto ref = m_refs.find(processId);
        if (ref != m_refs.end()) {
            ref->second -= 1;
            if (ref->second <= 0) {
                m_refs.erase(ref);
                auto capture = m_captures.find(processId);
                if (capture != m_captures.end()) {
                    stopped = capture->second;
                    m_captures.erase(capture);
                }
            }
        }
    }

    // 停止（join）はロックの外で行い、ミックスを止めない。
    if (stopped) {
        stopped->Stop();
    }
}

void AudioMixer::Impl::RemoveAllSources() {
    std::map<DWORD, std::shared_ptr<ProcessCapture>> captures;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        captures.swap(m_captures);
        m_refs.clear();
        m_idToPid.clear();
    }
    for (auto& entry : captures) {
        if (entry.second) {
            entry.second->Stop();
        }
    }
}

bool AudioMixer::Impl::IsSourceActive(uint64_t id) const {
    if (!m_started.load()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_idToPid.find(id);
    if (it == m_idToPid.end()) {
        return false;
    }
    auto capture = m_captures.find(it->second);
    return capture != m_captures.end() && capture->second && capture->second->IsRunning();
}

AudioMixer::AudioMixer() : m_impl(std::make_unique<Impl>()) {}

AudioMixer::~AudioMixer() {
    Stop();
}

bool AudioMixer::Start() {
    return m_impl && m_impl->Start();
}

void AudioMixer::Stop() {
    if (m_impl) {
        m_impl->Stop();
    }
}

bool AudioMixer::IsRunning() const {
    return m_impl && m_impl->m_started.load();
}

uint64_t AudioMixer::AddSource(DWORD processId, std::wstring& errorText) {
    if (!m_impl) {
        errorText = L"音声出力を初期化できていません。";
        return 0;
    }
    return m_impl->AddSource(processId, errorText);
}

void AudioMixer::RemoveSource(uint64_t id) {
    if (m_impl) {
        m_impl->RemoveSource(id);
    }
}

void AudioMixer::RemoveAllSources() {
    if (m_impl) {
        m_impl->RemoveAllSources();
    }
}

bool AudioMixer::IsSourceActive(uint64_t id) const {
    return m_impl && m_impl->IsSourceActive(id);
}

std::wstring AudioMixer::LastError() const {
    if (!m_impl) {
        return std::wstring();
    }
    std::lock_guard<std::mutex> lock(m_impl->m_initMutex);
    return m_impl->m_error;
}

} // namespace mcv
