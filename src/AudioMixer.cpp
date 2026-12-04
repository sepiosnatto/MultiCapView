// MultiCapView (MCV) - ソースごとのアプリ音声の取得とミックス出力
//
// WASAPI のプロセスループバック
//   ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, ...)
//   + AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK
// で「指定したプロセス（とその子プロセス）が鳴らしている音だけ」を取り出し、
// 音声を ON にしたソースぶんを加算ミックスして既定の出力デバイスへ流す。
//
// 録音デバイス（USB キャプチャボードの音声入力など）は DirectShow で取り込む。
//   デバイス(CLSID_AudioInputDeviceCategory) → SampleGrabber(PCM) → NullRenderer
// グラフのリファレンスクロックは既定（システムクロック）のまま使う。外すと録音デバイスが
// サンプルを送らなくなり、BufferCB に 1 バイトも来ない（受信 0.0 KB）ことがある。
//
// 構成:
//   ソースごとのキャプチャスレッド(MTA) … プロセスループバック / DirectShow で音声を取り、float にしてリングへ
//   ミックススレッド(1 本, MTA)     … 既定の出力デバイスを開き、各リングを足し合わせて書き込む
//
// 音声まわりで失敗してもアプリ本体（映像キャプチャ）は止めない。
#include "AudioMixer.h"
#include "DirectShowCommon.h"

#include <objbase.h>
#include <propidl.h>
#include <propsys.h>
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

    // リングの中身に gain（ソースごとの音量 0.0 - 1.0）を掛けて destination に加算する
    // （足りないぶんは 0 のまま）。gain はミックススレッドが毎回読むので、呼び出し側で
    // 音量を変えても次のバッファからすぐ反映される。
    void MixInto(float* destination, size_t frames, size_t channels, float gain = 1.0f) {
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
            destination[i] += m_data[m_read + i] * gain;
        }
        for (size_t i = first; i < take; ++i) {
            destination[i] += m_data[i - first] * gain;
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

// PCM（整数 / float）をミキサー出力の float（インターリーブ）へ変換してリングへ積むための状態。
// レート変換は線形補間で、パケットをまたぐ端数（srcPos）を繰り越す。
// 単独の録音デバイス（InputCapture）と、映像と同じグラフのタップ（ExternalSource）で共有する。
struct PcmConversion {
    bool sourceIsFloat = false;
    WORD sourceChannels = 0;
    DWORD sourceRate = 0;
    WORD sourceBytesPerSample = 2;
    bool needsConvert = false;
    double step = 1.0;   // 出力 1 サンプルあたりに進む入力位置（srcRate / dstRate）
    double srcPos = 0.0; // 次のパケットへ繰り越す端数
    std::vector<float> sourceScratch;
    std::vector<float> convertScratch;
};

// 入力形式と出力形式から、変換の仕方を決める。
void ConfigurePcmConversion(
    PcmConversion& conversion,
    bool isFloat,
    WORD channels,
    DWORD rate,
    WORD bytesPerSample,
    WORD targetChannels,
    DWORD targetRate) {
    conversion.sourceIsFloat = isFloat;
    conversion.sourceChannels = channels;
    conversion.sourceRate = rate;
    conversion.sourceBytesPerSample = bytesPerSample;
    conversion.needsConvert = (channels != targetChannels) || (rate != targetRate);
    conversion.step = (rate > 0 && targetRate > 0)
        ? static_cast<double>(rate) / static_cast<double>(targetRate)
        : 1.0;
    if (conversion.step <= 0.0) {
        conversion.step = 1.0;
    }
    conversion.srcPos = 0.0;
    conversion.sourceScratch.clear();
    conversion.convertScratch.clear();
}

// 入力の PCM を float にして、チャンネル数とサンプリング周波数をミキサーの出力へ合わせる。
void ConvertPcmToFloatRing(
    BYTE const* data,
    size_t frames,
    PcmConversion& conversion,
    WORD targetChannels,
    SampleRing& ring) {
    const size_t srcChannels = static_cast<size_t>(conversion.sourceChannels);
    const size_t dstChannels = static_cast<size_t>(targetChannels);
    if (data == nullptr || srcChannels == 0 || dstChannels == 0 || frames == 0) {
        return;
    }

    const size_t srcSamples = frames * srcChannels;
    if (conversion.sourceScratch.size() < srcSamples) {
        conversion.sourceScratch.resize(srcSamples);
    }

    if (conversion.sourceIsFloat) {
        std::memcpy(conversion.sourceScratch.data(), data, srcSamples * sizeof(float));
    } else if (conversion.sourceBytesPerSample == 1) {
        for (size_t i = 0; i < srcSamples; ++i) {
            conversion.sourceScratch[i] = (static_cast<float>(data[i]) - 128.0f) / 128.0f;
        }
    } else if (conversion.sourceBytesPerSample == 2) {
        const short* source = reinterpret_cast<short const*>(data);
        for (size_t i = 0; i < srcSamples; ++i) {
            conversion.sourceScratch[i] = static_cast<float>(source[i]) / 32768.0f;
        }
    } else if (conversion.sourceBytesPerSample == 3) {
        // 24bit PCM（リトルエンディアン、符号付き）。上位 16bit を残す形で float にする。
        for (size_t i = 0; i < srcSamples; ++i) {
            BYTE const* sample = data + i * 3;
            const int value = static_cast<int>(
                (static_cast<uint32_t>(sample[2]) << 24) |
                (static_cast<uint32_t>(sample[1]) << 16) |
                (static_cast<uint32_t>(sample[0]) << 8));
            conversion.sourceScratch[i] = static_cast<float>(static_cast<double>(value) / 2147483648.0);
        }
    } else if (conversion.sourceBytesPerSample == 4) {
        const int* source = reinterpret_cast<int const*>(data);
        for (size_t i = 0; i < srcSamples; ++i) {
            conversion.sourceScratch[i] = static_cast<float>(static_cast<double>(source[i]) / 2147483648.0);
        }
    } else {
        return;
    }

    if (!conversion.needsConvert) {
        ring.Push(conversion.sourceScratch.data(), srcSamples);
        return;
    }

    // 出力チャンネルごとに、どの入力チャンネルを使うか（足りないぶんは 0 / モノラルは複製）。
    auto sourceChannelFor = [srcChannels](size_t channel) -> size_t {
        if (channel == 0) {
            return 0;
        }
        if (channel == 1) {
            return (srcChannels > 1) ? 1 : 0;
        }
        return (channel < srcChannels) ? channel : 0;
    };

    conversion.convertScratch.clear();
    const size_t capacity = static_cast<size_t>(static_cast<double>(frames) / conversion.step) + 2;
    conversion.convertScratch.reserve(capacity * dstChannels);

    double position = conversion.srcPos;
    while (position < static_cast<double>(frames)) {
        const size_t index0 = static_cast<size_t>(position);
        if (index0 >= frames) {
            break;
        }
        const double fraction = position - static_cast<double>(index0);
        const size_t index1 = (index0 + 1 < frames) ? (index0 + 1) : index0;
        const float blend = static_cast<float>(fraction);
        for (size_t channel = 0; channel < dstChannels; ++channel) {
            const size_t source = sourceChannelFor(channel);
            const float a = conversion.sourceScratch[index0 * srcChannels + source];
            const float b = conversion.sourceScratch[index1 * srcChannels + source];
            conversion.convertScratch.push_back(a + (b - a) * blend);
        }
        position += conversion.step;
    }
    // 次のパケットへ、読み残した位置（端数）を繰り越す。
    conversion.srcPos = position - static_cast<double>(frames);
    if (conversion.srcPos < 0.0) {
        conversion.srcPos = 0.0;
    }

    if (!conversion.convertScratch.empty()) {
        ring.Push(conversion.convertScratch.data(), conversion.convertScratch.size());
    }
}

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

    // ソースごとの音量（0.0 - 1.0）。ミックススレッドが MixInto の gain として読む。
    void SetVolume(float volume) noexcept {
        m_volume.store(std::clamp(volume, 0.0f, 1.0f));
    }
    float Volume() const noexcept { return m_volume.load(); }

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
    std::atomic<float> m_volume{ 1.0f };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    winrt::com_ptr<IAudioClient> m_client;
    winrt::com_ptr<IAudioCaptureClient> m_capture;
    HANDLE m_sampleEvent = nullptr;
    std::vector<float> m_scratch;
};

// 1 本の録音デバイス（USB キャプチャボードの音声入力など）のキャプチャ。
//
// AmarecTV と同じ DirectShow の CLSID_AudioInputDeviceCategory でデバイスを開き、
//   デバイス → SampleGrabber（16bit PCM を要求）→ NullRenderer
// のグラフで音声を受け取る。グラフのリファレンスクロックは既定（システムクロック）のまま残す。
// SetSyncSource(nullptr) でクロックを外すと、録音デバイスによってはサンプルの送出が止まり、
// BufferCB に 1 バイトも来なくなる（受信 0.0 KB）。音声は NullRenderer へ流していて描画待ちが
// 無いので、クロックを残しても遅延は増えない（遅延は接続前のバッファ長の提案で抑える）。
//
// 受け取った形式（16bit PCM が基本。float32 のデバイスもある）は、ミキサーの出力
// フォーマット（出力デバイスと同じチャンネル数・サンプリング周波数の float インターリーブ）
// へ変換して同じリングへ積む（出力側の WASAPI ミキサーはそのまま使える）。
class InputCapture {
public:
    InputCapture(std::wstring devicePath, WAVEFORMATEX const& targetFormat)
        : m_devicePath(std::move(devicePath))
        , m_targetChannels(targetFormat.nChannels)
        , m_targetRate(targetFormat.nSamplesPerSec) {
        // 2 秒ぶん。ミックス側が詰まっても取りこぼしにくいように少し多めに持つ。
        m_ring.Reset(
            static_cast<size_t>(m_targetRate) * static_cast<size_t>(m_targetChannels) * 2);
    }

    ~InputCapture() { Stop(); }

    InputCapture(InputCapture const&) = delete;
    InputCapture& operator=(InputCapture const&) = delete;

    bool Start(DWORD timeoutMs) {
        m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_stopEvent) {
            std::lock_guard<std::mutex> lock(m_initMutex);
            m_error = L"録音デバイス用のイベントを作成できませんでした。";
            return false;
        }

        m_thread = std::thread(&InputCapture::ThreadMain, this);

        std::unique_lock<std::mutex> lock(m_initMutex);
        const bool signalled = m_initCv.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this] { return m_ready.load(); });
        if (!signalled) {
            m_stop.store(true);
            SetEvent(m_stopEvent);
            lock.unlock();
            if (m_thread.joinable()) {
                m_thread.join();
            }
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
            std::lock_guard<std::mutex> guard(m_initMutex);
            if (m_error.empty()) {
                m_error = L"録音デバイスの開始がタイムアウトしました。";
            }
            return false;
        }
        return m_running.load();
    }

    void Stop() {
        if (!m_thread.joinable()) {
            m_running.store(false);
            if (m_stopEvent) {
                CloseHandle(m_stopEvent);
                m_stopEvent = nullptr;
            }
            return;
        }
        m_stop.store(true);
        if (m_stopEvent) {
            SetEvent(m_stopEvent);
        }
        m_thread.join();
        m_running.store(false);
        if (m_stopEvent) {
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
        }
    }

    bool IsRunning() const noexcept { return m_running.load(); }
    std::wstring const& Error() const noexcept { return m_error; }
    SampleRing& Ring() noexcept { return m_ring; }

    // ソースごとの音量（0.0 - 1.0）。ミックススレッドが MixInto の gain として読む。
    void SetVolume(float volume) noexcept {
        m_volume.store(std::clamp(volume, 0.0f, 1.0f));
    }
    float Volume() const noexcept { return m_volume.load(); }

    // ------------------------------------------------------------------
    // 映像と同じ DirectShow グラフに同居するモード
    // ------------------------------------------------------------------
    // graph（映像側の IGraphBuilder）に
    //   録音デバイス → SampleGrabber（PCM）→ NullRenderer
    // を追加して接続する。Run / Stop は呼び出し側（映像側）が行う。
    // 受け取った PCM は SetPushCallback で渡したコールバックへそのまま流す。
    HRESULT AttachGraph(IGraphBuilder* graph, std::wstring& errorText) {
        if (graph == nullptr) {
            errorText = L"グラフが指定されていません";
            return E_INVALIDARG;
        }
        if (m_thread.joinable()) {
            errorText = L"この録音デバイスはすでに単独のグラフで開いています";
            return E_UNEXPECTED;
        }

        m_externalMode = true;
        m_running.store(false);
        // 映像側と同じグラフを指す（参照を 1 つ持つ。単独モードのように自分で作ったグラフではない）
        m_graph = nullptr;
        graph->AddRef();
        m_graph.attach(graph);

        const HRESULT hr = OpenGraph();
        if (FAILED(hr)) {
            errorText = m_openMessage.empty()
                ? (L"この録音デバイスを映像のグラフに接続できませんでした（" + FormatHresult(hr) + L"）")
                : (m_openMessage + L"（" + FormatHresult(hr) + L"）");
            // グラフは止めずに、このタップが追加したフィルタとコールバックだけを外す。
            // （CloseGraph は同居モードでは IMediaControl::Stop を呼ばない）
            // 未接続のフィルタを残すと、映像のグラフの Run に影響することがあるので取り除く。
            if (m_graph) {
                if (m_grabberFilter) {
                    m_graph->RemoveFilter(m_grabberFilter.get());
                }
                if (m_nullRenderer) {
                    m_graph->RemoveFilter(m_nullRenderer.get());
                }
                if (m_sourceFilter) {
                    m_graph->RemoveFilter(m_sourceFilter.get());
                }
            }
            CloseGraph();
            m_externalMode = false;
            return hr;
        }
        errorText.clear();
        return S_OK;
    }

    void SetPushCallback(AudioPushCallback callback) { m_push = std::move(callback); }

    // グラフを止めたあとに呼ぶ（この時点で映像側の IMediaControl は Stop 済み）。
    // コールバックを外すので、以降は PCM が来ない。
    void DetachGraph() {
        if (!m_externalMode) {
            return;
        }
        CloseGraph();
        m_externalMode = false;
    }

    std::wstring const& SourceName() const noexcept { return m_sourceName; }
    unsigned long long BytesReceived() const noexcept { return m_bytesReceived.load(); }

private:
    // SampleGrabber のコールバック。InputCapture のメンバ関数の中（OpenGraph / CloseGraph）で
    // new・保持・Detach するため、使う前に完全型にしておく。
    // BufferCB だけは InputCapture が完全型になってから外側で定義する（owner->... を呼ぶため）。
    class GrabberCallback final : public ISampleGrabberCB {
    public:
        explicit GrabberCallback(InputCapture* owner) noexcept
            : m_owner(owner) {}

        void Detach() noexcept { m_owner.store(nullptr, std::memory_order_release); }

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

        HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return S_OK; }

        HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE* buffer, long length) override;

    private:
        ~GrabberCallback() = default;

        std::atomic<InputCapture*> m_owner;
        LONG m_refCount = 1;
    };

    void ThreadMain() {
        const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comOwned = SUCCEEDED(comInit);

        if (FAILED(comInit) && comInit != RPC_E_CHANGED_MODE) {
            PublishReady(L"録音デバイス用の COM を初期化できませんでした（" + FormatHresult(comInit) + L"）");
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        const HRESULT hr = OpenGraph();
        if (FAILED(hr)) {
            CloseGraph();
            PublishReady(m_openMessage.empty()
                    ? (L"この録音デバイスを開けませんでした（" + FormatHresult(hr) + L"）")
                    : (m_openMessage + L"（" + FormatHresult(hr) + L"）"));
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        const HRESULT runResult = m_control ? m_control->Run() : E_FAIL;
        if (FAILED(runResult)) {
            CloseGraph();
            PublishReady(L"録音デバイスの再生（Run）を開始できませんでした（" + FormatHresult(runResult) + L"）");
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        // Run 直後の実際のグラフ状態（Paused / Stopped のまま止まっていないか）。
        // 「受信 0.0 KB」の切り分け用で、挙動には影響しない。
        if (m_control) {
            FILTER_STATE graphState = State_Stopped;
            const HRESULT stateResult = m_control->GetState(200, reinterpret_cast<OAFilterState*>(&graphState));
            AudioLog(
                L"録音デバイスのグラフ状態（Run 直後）: %s（GetState=%s）",
                FilterStateName(graphState),
                FormatHresult(stateResult).c_str());
        }

        AudioLog(
            L"録音デバイスのキャプチャ開始: %s, %u ch / %lu Hz / %u bit → %u ch / %lu Hz%s",
            m_sourceName.empty() ? m_devicePath.c_str() : m_sourceName.c_str(),
            static_cast<unsigned>(m_conv.sourceChannels),
            static_cast<unsigned long>(m_conv.sourceRate),
            static_cast<unsigned>(m_conv.sourceBytesPerSample) * 8u,
            static_cast<unsigned>(m_targetChannels),
            static_cast<unsigned long>(m_targetRate),
            m_conv.needsConvert ? L"（変換あり）" : L"");

        m_running.store(true);
        PublishReady(std::wstring());

        // 起動から 1 秒経っても音声データが届かないとき、その旨を 1 回だけログに出す
        // （グラフは動いているのに 0 バイトのまま、という状態を早く気付けるように）。
        const auto runStartedAt = std::chrono::steady_clock::now();
        bool warnedNoData = false;

        while (!m_stop.load() && !m_closed.load()) {
            const DWORD waitResult = WaitForSingleObject(m_stopEvent, 50);
            if (waitResult == WAIT_FAILED) {
                break;
            }
            if (waitResult == WAIT_OBJECT_0) {
                break;
            }
            if (!warnedNoData) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - runStartedAt);
                if (elapsed.count() >= 1000 && m_bytesReceived.load() == 0) {
                    warnedNoData = true;
                    AudioLog(
                        L"録音デバイスから起動後 1 秒たっても音声データが届きません（受信 0.0 KB のまま）。"
                        L"グラフ状態・入力ミキサー・音声形式のログを確認してください。");
                }
            }
            PumpGraphEvents();
        }

        m_running.store(false);
        CloseGraph();
        m_ring.Clear();
        AudioLog(
            L"録音デバイスのキャプチャ終了: %s（受信 %.1f KB）",
            m_devicePath.c_str(),
            static_cast<double>(m_bytesReceived.load()) / 1024.0);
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

    HRESULT Fail(HRESULT hr, std::wstring message) {
        AudioLog(L"%s（%s）", message.c_str(), FormatHresult(hr).c_str());
        m_openMessage = std::move(message);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // ------------------------------------------------------------------
    // 録音デバイスの入力まわりの診断（AmarecTV では音が出るのに、このアプリでは
    // 「受信 0.0 KB」になる現象の切り分け用。挙動は変えず、状態をログに出すだけ）
    // ------------------------------------------------------------------

    // ピンの名前（PIN_INFO.achName）。取れないときは「(名前なし)」。
    static std::wstring PinDisplayName(IPin* pin) {
        if (pin == nullptr) {
            return L"(ピンなし)";
        }
        PIN_INFO info{};
        std::wstring name;
        if (SUCCEEDED(pin->QueryPinInfo(&info))) {
            name = info.achName;
            if (info.pFilter != nullptr) {
                info.pFilter->Release();
            }
        }
        if (name.empty()) {
            name = L"(名前なし)";
        }
        return name;
    }

    // 音声形式 1 つをログ用の 1 行にする。
    static std::wstring FormatDescription(WAVEFORMATEX const& format) {
        wchar_t const* tag = L"PCM";
        if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            tag = L"float";
        } else if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            tag = L"extensible";
        }
        wchar_t buffer[128]{};
        swprintf_s(
            buffer,
            L"%u ch / %lu Hz / %u bit（%s, %lu bytes/秒）",
            static_cast<unsigned>(format.nChannels),
            static_cast<unsigned long>(format.nSamplesPerSec),
            static_cast<unsigned>(format.wBitsPerSample),
            tag,
            static_cast<unsigned long>(format.nAvgBytesPerSec));
        return buffer;
    }

    // 音声形式の生データ（AM_MEDIA_TYPE::pbFormat）が非圧縮 PCM かを調べる。
    //   WAVE_FORMAT_PCM / WAVE_FORMAT_IEEE_FLOAT、または WAVE_FORMAT_EXTENSIBLE で
    //   SubFormat が PCM / IEEE_FLOAT のものを PCM とみなす。
    //   PCM なら true を返し、float かどうかとサンプル幅（bit）を返す。
    //   SubFormat（WAVEFORMATEXTENSIBLE の 18 バイト目以降）を読むため、10〜18 バイトではなく
    //   pbFormat の生データを丸ごと受け取る。
    static bool ReadPcmInfo(std::vector<BYTE> const& block, bool& isFloat, WORD& bits) {
        isFloat = false;
        bits = 0;
        if (block.size() < sizeof(WAVEFORMATEX)) {
            return false;
        }
        auto const* format = reinterpret_cast<WAVEFORMATEX const*>(block.data());
        bits = format->wBitsPerSample;
        if (bits == 0 && format->nChannels != 0) {
            bits = static_cast<WORD>((format->nBlockAlign / format->nChannels) * 8);
        }
        if (format->wFormatTag == WAVE_FORMAT_PCM) {
            return true;
        }
        if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            isFloat = true;
            return true;
        }
        if (format->wFormatTag != WAVE_FORMAT_EXTENSIBLE) {
            return false;
        }
        constexpr WORD kExtendedExtraBytes = 22;
        if (format->cbSize < kExtendedExtraBytes || block.size() < sizeof(WAVEFORMATEXTENSIBLE)) {
            return false;
        }
        auto const* extended = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(block.data());
        if (IsEqualGUID(extended->SubFormat, kSubtypeIeeeFloat) != 0) {
            isFloat = true;
            return true;
        }
        return IsEqualGUID(extended->SubFormat, kSubtypePcm) != 0;
    }

    // 2 つの音声形式が同じか（SetFormat で形式が変わったかを言うため）。
    static bool IsSameAudioFormat(WAVEFORMATEX const& a, WAVEFORMATEX const& b) {
        return a.wFormatTag == b.wFormatTag &&
            a.nChannels == b.nChannels &&
            a.nSamplesPerSec == b.nSamplesPerSec &&
            a.wBitsPerSample == b.wBitsPerSample;
    }

    // FILTER_STATE を読める名前にする。
    static wchar_t const* FilterStateName(FILTER_STATE state) {
        switch (state) {
        case State_Running: return L"Running（再生中）";
        case State_Paused: return L"Paused（一時停止）";
        case State_Stopped: return L"Stopped（停止）";
        default: break;
        }
        return L"不明";
    }

    // IAMCrossbar の PhysicalConnectorType（PhysConn_*）を読める名前にする。
    static std::wstring PhysicalConnectorName(long type) {
        switch (static_cast<int>(type)) {
        case PhysConn_Audio_Tuner: return L"オーディオ チューナー";
        case PhysConn_Audio_Line: return L"オーディオ ライン入力";
        case PhysConn_Audio_Mic: return L"オーディオ マイク入力";
        case PhysConn_Audio_AESDigital: return L"オーディオ AES/EBU";
        case PhysConn_Audio_SPDIFDigital: return L"オーディオ S/PDIF";
        case PhysConn_Audio_AUX: return L"オーディオ AUX";
        case PhysConn_Audio_USB: return L"オーディオ USB";
        case PhysConn_Audio_AudioDecoder: return L"オーディオ デコーダー出力";
        case PhysConn_Video_Tuner: return L"映像 チューナー";
        case PhysConn_Video_Composite: return L"映像 コンポジット";
        case PhysConn_Video_SVideo: return L"映像 S 端子";
        case PhysConn_Video_USB: return L"映像 USB";
        default: break;
        }
        wchar_t buffer[32]{};
        swprintf_s(buffer, L"種類 %ld", type);
        return buffer;
    }

    // IAMAudioInputMixer 1 つ分の状態を読み、有効化（put_Enable(TRUE)）と
    // ミックスレベル 1.0 を設定して、前後の状態と結果をログに出す。
    // デバイスによっては実装されていないメソッドもあり、失敗しても投げずにログだけ残す。
    void EnableOneMixer(IAMAudioInputMixer* mixer, wchar_t const* target) {
        if (mixer == nullptr) {
            return;
        }

        BOOL enabledBefore = FALSE;
        const HRESULT getEnableResult = mixer->get_Enable(&enabledBefore);
        double levelBefore = 0.0;
        const HRESULT getLevelResult = mixer->get_MixLevel(&levelBefore);
        const HRESULT enableResult = mixer->put_Enable(TRUE);

        // put_MixLevel は、レベルが 0（完全なミュート）のときだけ呼ぶ。
        // すでに 1.0 のデバイスに呼ぶと AUDIOSES.DLL から E_INVALIDARG (0x80070057) が
        // 返ることがあり、ログがエラーで埋まるだけで意味が無いため。
        HRESULT levelResult = S_FALSE;
        bool levelAdjusted = false;
        if (SUCCEEDED(getLevelResult) && levelBefore <= 0.0) {
            levelResult = mixer->put_MixLevel(1.0);
            levelAdjusted = true;
        }

        wchar_t enabledText[16]{};
        if (FAILED(getEnableResult)) {
            swprintf_s(enabledText, L"不明");
        } else {
            swprintf_s(enabledText, enabledBefore ? L"はい" : L"いいえ");
        }
        wchar_t levelText[32]{};
        if (FAILED(getLevelResult)) {
            swprintf_s(levelText, L"不明");
        } else {
            swprintf_s(levelText, L"%.2f", levelBefore);
        }

        AudioLog(
            L"録音デバイスの入力ミキサー（%s）: 元は 有効=%s / レベル=%s → put_Enable(TRUE)=%s / %s",
            target,
            enabledText,
            levelText,
            FormatHresult(enableResult).c_str(),
            levelAdjusted
                ? (std::wstring(L"put_MixLevel(1.0)=") + FormatHresult(levelResult)).c_str()
                : L"put_MixLevel は省略（レベルが 0 ではないため）");
    }

    // 録音デバイスの入力ピン（とフィルタ本体）が持つ IAMAudioInputMixer を有効にする。
    //
    // アナログ系の録音デバイスは、入力ピンが既定で無効・ミックスレベル 0 のことがあり、
    // そのまま繋ぐとグラフは動いても音声が 1 バイトも来ない（受信 0.0 KB）ことがある。
    // AmarecTV はこの有効化まで行っているため同じデバイスでも音が出る、という切り分けのため。
    // IAMAudioInputMixer を持たないデバイス（USB Audio Class など）は、そのまま続行する。
    // あわせて、ピンの一覧（名前・方向・持っているインターフェース）も 1 行ずつログに出す。
    void EnableAudioInputPins(IBaseFilter* sourceFilter) {
        if (sourceFilter == nullptr) {
            return;
        }

        winrt::com_ptr<IEnumPins> enumPins;
        HRESULT hr = sourceFilter->EnumPins(enumPins.put());
        if (FAILED(hr) || !enumPins) {
            AudioLog(L"録音デバイスのピンを列挙できませんでした（%s）", FormatHresult(hr).c_str());
            return;
        }

        int pinIndex = 0;
        int inputPinCount = 0;
        int mixerPinCount = 0;
        winrt::com_ptr<IPin> pin;
        while (enumPins->Next(1, pin.put(), nullptr) == S_OK) {
            PIN_DIRECTION direction = PINDIR_OUTPUT;
            const HRESULT directionResult = pin->QueryDirection(&direction);
            const bool isInput = SUCCEEDED(directionResult) && direction == PINDIR_INPUT;
            if (isInput) {
                ++inputPinCount;
            }
            const std::wstring pinName = PinDisplayName(pin.get());

            winrt::com_ptr<IAMStreamConfig> streamConfig;
            const bool hasStreamConfig =
                SUCCEEDED(pin->QueryInterface(IID_IAMStreamConfig, streamConfig.put_void())) && streamConfig;
            winrt::com_ptr<IAMAudioInputMixer> pinMixer;
            const HRESULT pinMixerResult = pin->QueryInterface(IID_IAMAudioInputMixer, pinMixer.put_void());
            const bool hasPinMixer = SUCCEEDED(pinMixerResult) && pinMixer;

            AudioLog(
                L"録音デバイスのピン[%d]: 「%s」 %s%s%s",
                pinIndex,
                pinName.c_str(),
                isInput ? L"入力" : L"出力",
                hasStreamConfig ? L" / IAMStreamConfig" : L"",
                hasPinMixer ? L" / IAMAudioInputMixer" : L"");

            // 入力ピンのミキサーを有効にする（出力ピンのは触らない）。
            if (isInput && hasPinMixer) {
                EnableOneMixer(pinMixer.get(), pinName.c_str());
                ++mixerPinCount;
            }

            pin = nullptr; // 次のピンのために解放する
            ++pinIndex;
        }

        // フィルタ本体のミキサー（複数の入力をまとめた全体の設定）。
        winrt::com_ptr<IAMAudioInputMixer> filterMixer;
        if (SUCCEEDED(sourceFilter->QueryInterface(IID_IAMAudioInputMixer, filterMixer.put_void())) && filterMixer) {
            EnableOneMixer(filterMixer.get(), L"フィルタ本体");
        } else {
            AudioLog(L"録音デバイスのフィルタ本体に IAMAudioInputMixer はありません。");
        }

        AudioLog(
            L"録音デバイスの入力ミキサー: 入力ピン %d 本 / うち IAMAudioInputMixer を有効化したもの %d 本",
            inputPinCount,
            mixerPinCount);
    }

    // 上流に IAMCrossbar（入力の切替）があれば、どの入力がどの出力に繋がっているかをログに出す。
    // アナログ系のキャプチャは、この切替が入っていないと音声が来ないことがある。
    void LogCrossbarRouting() {
        if (!m_sourceFilter) {
            return;
        }

        // フィルタ本体が持っている場合 → 上流のフィルタから探す場合、の順に見る
        // （FindInterface(LOOK_UPSTREAM_ONLY) は「フィルタ自身」は探さないため）。
        winrt::com_ptr<IAMCrossbar> crossbar;
        HRESULT hr = m_sourceFilter->QueryInterface(IID_IAMCrossbar, crossbar.put_void());
        if (FAILED(hr) || !crossbar) {
            crossbar = nullptr;
            hr = m_builder
                ? m_builder->FindInterface(
                    &LOOK_UPSTREAM_ONLY, nullptr, m_sourceFilter.get(), IID_IAMCrossbar, crossbar.put_void())
                : E_NOINTERFACE;
        }
        if (FAILED(hr) || !crossbar) {
            AudioLog(L"録音デバイスに IAMCrossbar（入力の切替）はありません（%s）", FormatHresult(hr).c_str());
            return;
        }

        long outputCount = 0;
        long inputCount = 0;
        hr = crossbar->get_PinCounts(&outputCount, &inputCount);
        if (FAILED(hr)) {
            AudioLog(L"録音デバイスの IAMCrossbar のピン数を取得できませんでした（%s）", FormatHresult(hr).c_str());
            return;
        }

        AudioLog(L"録音デバイスに IAMCrossbar があります（出力 %ld / 入力 %ld）", outputCount, inputCount);
        for (long outputIndex = 0; outputIndex < outputCount; ++outputIndex) {
            long outputRelated = -1;
            long outputType = 0;
            crossbar->get_CrossbarPinInfo(FALSE, outputIndex, &outputRelated, &outputType);

            long routedInput = -1;
            const HRESULT routeResult = crossbar->get_IsRoutedTo(outputIndex, &routedInput);

            std::wstring line = L"録音デバイスの IAMCrossbar 出力 " + std::to_wstring(outputIndex) +
                L"（" + PhysicalConnectorName(outputType) + L"）";
            if (SUCCEEDED(routeResult) && routedInput >= 0) {
                long inputRelated = -1;
                long inputType = 0;
                crossbar->get_CrossbarPinInfo(TRUE, routedInput, &inputRelated, &inputType);
                line += L" ← 入力 " + std::to_wstring(routedInput) +
                    L"（" + PhysicalConnectorName(inputType) + L"）";
            } else {
                line += L" ← どの入力にも繋がっていません（" + FormatHresult(routeResult) + L"）";
            }
            AudioLog(L"%s", line.c_str());
        }
    }

    // グラフ（デバイス → SampleGrabber → NullRenderer）を組み立てる。
    // 単独モード（Start）と、映像と同じグラフに同居するモード（AttachGraph）の両方で使う。
    HRESULT OpenGraph() {
        // 1) デバイス
        winrt::com_ptr<IMoniker> moniker;
        std::wstring friendlyName;
        HRESULT hr = ds::FindDeviceMoniker(CLSID_AudioInputDeviceCategory, m_devicePath, moniker, friendlyName);
        if (FAILED(hr)) {
            return Fail(hr, L"録音デバイスが見つかりませんでした。USB を抜き差ししたときは選び直してください。");
        }
        m_sourceName = friendlyName;

        hr = moniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, m_sourceFilter.put_void());
        if (FAILED(hr) || !m_sourceFilter) {
            return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"録音デバイスを開けませんでした");
        }

        // 2) グラフ
        //   同居モードでは m_graph に映像側のグラフが入っている（AttachGraph が渡している）。
        //   その場合は作らずに、そのグラフへフィルタを追加する。
        if (!m_graph) {
            hr = CoCreateInstance(
                CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_IGraphBuilder, m_graph.put_void());
            if (FAILED(hr) || !m_graph) {
                return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"DirectShow のフィルタグラフを作成できませんでした");
            }
        }
        hr = CoCreateInstance(
            CLSID_CaptureGraphBuilder2,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_ICaptureGraphBuilder2,
            m_builder.put_void());
        if (FAILED(hr) || !m_builder) {
            return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"キャプチャグラフビルダーを作成できませんでした");
        }
        hr = m_builder->SetFiltergraph(m_graph.get());
        if (FAILED(hr)) {
            return Fail(hr, L"フィルタグラフをキャプチャグラフビルダーに設定できませんでした");
        }
        hr = m_graph->AddFilter(m_sourceFilter.get(), L"MCV Audio Capture");
        if (FAILED(hr)) {
            return Fail(hr, L"録音デバイスをグラフへ追加できませんでした");
        }

        // 3) 出力ピン
        winrt::com_ptr<IPin> capturePin;
        hr = ds::FindCapturePin(
            m_builder.get(), m_sourceFilter.get(), &PIN_CATEGORY_CAPTURE, MEDIATYPE_Audio, capturePin);
        if (FAILED(hr) || !capturePin) {
            hr = ds::FindCapturePin(
                m_builder.get(), m_sourceFilter.get(), nullptr, MEDIATYPE_Audio, capturePin);
        }
        if (FAILED(hr) || !capturePin) {
            return Fail(E_FAIL, L"この録音デバイスに音声の出力ピンがありません");
        }

        // 3.5) 録音デバイスの入力ピン（IAMAudioInputMixer）を有効にする。
        //      入力が無効・ミックスレベル 0 のままだと、グラフは動いても音声が 0 バイトのままになる。
        //      あわせてピン一覧と上流の IAMCrossbar のルーティングをログに出す。
        EnableAudioInputPins(m_sourceFilter.get());
        LogCrossbarRouting();

        // 4) 音声形式を決める。AmarecTV と同じ 96000 Hz / 16bit / 2ch が候補にあればそれを要求し、
        //    無いデバイス（普通のマイクなど）は既定の形式が使えるならそのまま使う。
        //    変える必要があるときだけ 16bit PCM（出力に近いレート・チャンネル）を要求する。
        const bool formatSet = SelectAndSetAudioFormat(capturePin.get(), m_targetRate, m_targetChannels, m_chosenFormat);
        if (!formatSet) {
            AudioLog(L"録音デバイスに 16bit PCM を要求できませんでした。デバイスの既定の形式で受け取ります。");
        }

        // 5) SampleGrabber と NullRenderer
        hr = CoCreateInstance(
            CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, m_grabberFilter.put_void());
        if (FAILED(hr) || !m_grabberFilter) {
            return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"SampleGrabber を作成できませんでした");
        }
        hr = m_grabberFilter->QueryInterface(IID_ISampleGrabber, m_grabber.put_void());
        if (FAILED(hr) || !m_grabber) {
            return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"SampleGrabber のインターフェースを取得できませんでした");
        }
        m_grabber->SetBufferSamples(FALSE); // 最新のバッファを BufferCB で直接受け取る
        m_grabber->SetOneShot(FALSE);

        if (formatSet) {
            AM_MEDIA_TYPE audioType{};
            audioType.majortype = MEDIATYPE_Audio;
            audioType.subtype = MEDIASUBTYPE_PCM;
            audioType.formattype = FORMAT_WaveFormatEx;
            audioType.cbFormat = sizeof(WAVEFORMATEX);
            audioType.pbFormat = reinterpret_cast<BYTE*>(&m_chosenFormat);
            if (FAILED(m_grabber->SetMediaType(&audioType))) {
                AudioLog(L"SampleGrabber に音声形式を指定できませんでした。");
            }
        }

        hr = m_graph->AddFilter(m_grabberFilter.get(), L"MCV Audio Sample Grabber");
        if (FAILED(hr)) {
            return Fail(hr, L"SampleGrabber をグラフへ追加できませんでした");
        }

        hr = CoCreateInstance(
            CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, m_nullRenderer.put_void());
        if (FAILED(hr) || !m_nullRenderer) {
            return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"NullRenderer を作成できませんでした");
        }
        hr = m_graph->AddFilter(m_nullRenderer.get(), L"MCV Null Renderer");
        if (FAILED(hr)) {
            return Fail(hr, L"NullRenderer をグラフへ追加できませんでした");
        }

        // 6) バッファ長を小さめ（20ms 程度）に提案する。接続の前に行う。
        //    SampleGrabber の既定は 500ms 前後と大きく、そのまま繋ぐと音声が遅れて聞こえる。
        //    提案できないデバイスは既定のままで構わないので、失敗しても続行する。
        SuggestCaptureBufferSize(capturePin.get());

        // 7) 接続
        hr = ConnectGraph(capturePin.get());
        if (FAILED(hr)) {
            return Fail(hr, L"録音デバイスの音声を SampleGrabber へ接続できませんでした");
        }
        AudioLog(
            L"録音デバイスの接続ルート: %s",
            m_connectRoute.empty() ? L"不明" : m_connectRoute.c_str());

        // 8) コールバック（参照カウント 1 を m_callback が持ち、SetCallback がさらに 1 つ持つ）
        auto* callback = new (std::nothrow) GrabberCallback(this);
        if (callback == nullptr) {
            return Fail(E_OUTOFMEMORY, L"コールバック用のメモリを確保できませんでした");
        }
        m_callback.attach(callback);
        m_callbackRaw = callback;
        hr = m_grabber->SetCallback(callback, 1); // 1 = BufferCB
        if (FAILED(hr)) {
            return Fail(hr, L"SampleGrabber にコールバックを設定できませんでした");
        }

        // 9) 実際に届く音声の形式
        AM_MEDIA_TYPE connectedType{};
        hr = m_grabber->GetConnectedMediaType(&connectedType);
        if (FAILED(hr)) {
            return Fail(hr, L"SampleGrabber に届く音声の形式を取得できませんでした");
        }
        const HRESULT formatResult = ReadConnectedFormat(connectedType);
        ds::FreeMediaTypeBlock(connectedType);
        if (FAILED(formatResult)) {
            return Fail(
                formatResult,
                m_openMessage.empty() ? std::wstring(L"この録音デバイスの音声形式には対応していません")
                                      : m_openMessage);
        }

        // 10) リファレンスクロックは外さない（既定のシステムクロックのまま使う）。
        //     DirectShow の録音デバイス（USB オーディオなど）は、SetSyncSource(nullptr) で
        //     クロックを外すとサンプルの送出が止まり、BufferCB に 1 バイトも来ないことがある
        //     （実機で「受信 0.0 KB」になった原因）。音声は NullRenderer に流していて映像の
        //     ような描画待ちが無いので、既定のクロックでも遅延は増えない。
        //     音声の遅延は、上の 6) のバッファ長の提案で抑える。
        //     ※同居モードでは、映像側（VideoDeviceSource）もこの理由でクロックを外さない。

        // 11) 再生制御とイベント
        //     同居モードではグラフの再生（Run）とイベントの処理は映像側が行うので、
        //     ここでは取得しない（m_control->Stop() で映像まで止めてしまわないように）。
        if (!m_externalMode) {
            hr = m_graph->QueryInterface(IID_IMediaControl, m_control.put_void());
            if (FAILED(hr) || !m_control) {
                return Fail(FAILED(hr) ? hr : E_NOINTERFACE, L"グラフの制御（IMediaControl）を取得できませんでした");
            }
            hr = m_graph->QueryInterface(IID_IMediaEvent, m_event.put_void());
            if (FAILED(hr) || !m_event) {
                m_event = nullptr;
            }
        }

        return S_OK;
    }

    // デバイス → SampleGrabber → NullRenderer をつなぐ。
    // 形式を指定したことでつながらないデバイス向けに、形式指定を外して作り直す段も用意する。
    HRESULT ConnectGraph(IPin* capturePin) {
        HRESULT hr = m_builder->RenderStream(
            &PIN_CATEGORY_CAPTURE,
            &MEDIATYPE_Audio,
            m_sourceFilter.get(),
            m_grabberFilter.get(),
            m_nullRenderer.get());
        if (SUCCEEDED(hr)) {
            m_connectRoute = L"RenderStream（カテゴリ PIN_CATEGORY_CAPTURE 指定）";
            return S_OK;
        }
        AudioLog(L"RenderStream に失敗（%s）。手動で接続します。", FormatHresult(hr).c_str());

        hr = ConnectManually(capturePin);
        if (SUCCEEDED(hr)) {
            m_connectRoute = L"ConnectManually（デバイス → SampleGrabber → NullRenderer を手動接続）";
            return S_OK;
        }
        AudioLog(L"手動接続にも失敗（%s）。形式の指定を外して再挑戦します。", FormatHresult(hr).c_str());

        // 形式を問わず受け取って、こちら側で変換する（SampleGrabber の指定を外して再挑戦）。
        AM_MEDIA_TYPE wildcard{};
        wildcard.majortype = MEDIATYPE_Audio;
        wildcard.subtype = GUID_NULL;
        wildcard.formattype = GUID_NULL;
        if (SUCCEEDED(m_grabber->SetMediaType(&wildcard))) {
            AudioLog(L"SampleGrabber の形式指定を外して再挑戦します。");
            hr = m_builder->RenderStream(
                &PIN_CATEGORY_CAPTURE,
                &MEDIATYPE_Audio,
                m_sourceFilter.get(),
                m_grabberFilter.get(),
                m_nullRenderer.get());
            if (SUCCEEDED(hr)) {
                m_connectRoute = L"RenderStream（SampleGrabber の形式指定なし）";
                return S_OK;
            }
            hr = ConnectManually(capturePin);
            if (SUCCEEDED(hr)) {
                m_connectRoute = L"ConnectManually（SampleGrabber の形式指定なし）";
                return S_OK;
            }
        } else {
            AudioLog(L"SampleGrabber の形式指定を外せませんでした。");
        }

        return hr;
    }

    HRESULT ConnectManually(IPin* capturePin) {
        winrt::com_ptr<IPin> grabberInput;
        winrt::com_ptr<IPin> grabberOutput;
        winrt::com_ptr<IPin> nullInput;
        if (FAILED(ds::FindPinByDirection(m_grabberFilter.get(), PINDIR_INPUT, 0, grabberInput)) ||
            FAILED(ds::FindPinByDirection(m_grabberFilter.get(), PINDIR_OUTPUT, 0, grabberOutput)) ||
            FAILED(ds::FindPinByDirection(m_nullRenderer.get(), PINDIR_INPUT, 0, nullInput))) {
            return E_FAIL;
        }

        HRESULT hr = m_graph->Connect(grabberOutput.get(), nullInput.get());
        if (FAILED(hr) && hr != VFW_E_ALREADY_CONNECTED) {
            return hr;
        }
        return m_graph->Connect(capturePin, grabberInput.get());
    }

    // SampleGrabber が受け取る形式（WAVEFORMATEX）を読み、変換の設定を覚える。
    HRESULT ReadConnectedFormat(AM_MEDIA_TYPE const& mediaType) {
        if (!IsEqualGUID(mediaType.formattype, FORMAT_WaveFormatEx) ||
            mediaType.pbFormat == nullptr ||
            mediaType.cbFormat < sizeof(WAVEFORMATEX)) {
            return VFW_E_INVALIDMEDIATYPE;
        }
        auto const* format = reinterpret_cast<WAVEFORMATEX const*>(mediaType.pbFormat);
        if (format->nChannels == 0 || format->nSamplesPerSec == 0) {
            return VFW_E_INVALIDMEDIATYPE;
        }

        bool isFloat = (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            constexpr WORD kExtendedExtraBytes = 22;
            if (format->cbSize >= kExtendedExtraBytes) {
                auto const* extended = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(format);
                isFloat = IsEqualGUID(extended->SubFormat, kSubtypeIeeeFloat) != 0;
                if (!isFloat && !IsEqualGUID(extended->SubFormat, kSubtypePcm)) {
                    isFloat = (format->wBitsPerSample == 32);
                }
            } else {
                isFloat = (format->wBitsPerSample == 32);
            }
        }

        WORD bits = format->wBitsPerSample;
        if (bits == 0 && format->nChannels != 0) {
            bits = static_cast<WORD>((format->nBlockAlign / format->nChannels) * 8);
        }

        if (isFloat && bits != 32) {
            m_openMessage = L"この録音デバイスの音声形式（float32 以外）には対応していません";
            return E_FAIL;
        }
        if (!isFloat && bits != 8 && bits != 16 && bits != 24 && bits != 32) {
            m_openMessage = L"この録音デバイスの音声形式（" + std::to_wstring(bits) + L" bit）には対応していません";
            return E_FAIL;
        }

        ConfigurePcmConversion(
            m_conv,
            isFloat,
            format->nChannels,
            format->nSamplesPerSec,
            static_cast<WORD>(bits / 8),
            m_targetChannels,
            m_targetRate);
        return S_OK;
    }

    void CloseGraph() {
        if (m_grabber) {
            m_grabber->SetCallback(nullptr, 1);
        }
        if (m_callbackRaw != nullptr) {
            m_callbackRaw->Detach();
            m_callbackRaw = nullptr;
        }
        // 同居モードのグラフ（映像側が持っている）は、ここでは止めない。
        // Stop すると映像まで止まってしまう。
        if (m_control && !m_externalMode) {
            m_control->Stop();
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

    void PumpGraphEvents() {
        if (!m_event) {
            return;
        }
        long code = 0;
        LONG_PTR parameter1 = 0;
        LONG_PTR parameter2 = 0;
        while (m_event->GetEvent(&code, &parameter1, &parameter2, 0) == S_OK) {
            if (code == EC_DEVICE_LOST) {
                if (parameter2 == 0) {
                    AudioLog(L"録音デバイスが外れました（EC_DEVICE_LOST）");
                    m_closed.store(true);
                }
            } else if (code == EC_ERRORABORT || code == EC_USERABORT) {
                AudioLog(L"録音デバイスのグラフが中止されました（code=0x%08X）", static_cast<unsigned int>(code));
                m_closed.store(true);
            }
            m_event->FreeEventParams(code, parameter1, parameter2);
        }
    }

    // 録音デバイスの音声形式を決める。
    //   AmarecTV と同じ 96000 Hz / 16bit / 2ch が候補にあるデバイスは、96000 Hz を SetFormat で要求する。
    //   （MiraBox 系の USB キャプチャは 96000 Hz でないと音声が届かないことがある）
    //   96000 Hz が無いデバイス（普通のマイクなど）は、従来どおり「既定の形式が使えるならそのまま」
    //   「使えないときだけ 16bit PCM（出力に近いレート）を要求する」。
    //   成功したら chosen に使う形式が入る。
    bool SelectAndSetAudioFormat(IPin* pin, DWORD preferredRate, WORD preferredChannels, WAVEFORMATEX& chosen) {
        if (!pin) {
            return false;
        }

        // 形式を「変えたかどうか」を後でログに出すため、指定前の形式（ピンが名乗っている既定）を読む。
        // あわせて、既定の形式がそのまま使える PCM かどうかの判定にも使うため、生データごと読む。
        WAVEFORMATEX before{};
        std::vector<BYTE> beforeBlock;
        const bool hasBefore = ReadPreferredFormatBlock(pin, beforeBlock);
        bool defaultIsFloat = false;
        WORD defaultBits = 0;
        bool defaultUsable = false;
        if (hasBefore) {
            std::memcpy(&before, beforeBlock.data(), sizeof(WAVEFORMATEX));
            AudioLog(L"録音デバイスの指定前の音声形式: %s", FormatDescription(before).c_str());

            if (ReadPcmInfo(beforeBlock, defaultIsFloat, defaultBits) &&
                before.nChannels >= 1 && before.nChannels <= 2 &&
                before.nSamplesPerSec >= 8000u && before.nSamplesPerSec <= 192000u &&
                before.nBlockAlign != 0 && before.nAvgBytesPerSec != 0) {
                // 変換側（ReadConnectedFormat）が扱えるサンプル幅は 8/16/24/32bit の整数と 32bit float。
                defaultUsable = defaultIsFloat
                    ? (defaultBits == 32)
                    : (defaultBits == 8 || defaultBits == 16 || defaultBits == 24 || defaultBits == 32);
            }
        } else {
            AudioLog(L"録音デバイスの指定前の音声形式（GetFormat）を取得できませんでした。");
        }

        // 既定の形式のまま使う（デバイスには何も要求しない）。
        auto keepDefaultFormat = [&]() {
            chosen = before;
            if (chosen.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                // 拡張部分は持ち回らないので、等価な基本形式（PCM / float）に直して渡す。
                chosen.wFormatTag = defaultIsFloat ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
                chosen.cbSize = 0;
            }
            AudioLog(
                L"録音デバイスの指定前の形式がすでに有効なため SetFormat を省略: %s",
                FormatDescription(chosen).c_str());
            return true;
        };

        winrt::com_ptr<IAMStreamConfig> config;
        if (FAILED(pin->QueryInterface(IID_IAMStreamConfig, config.put_void())) || !config) {
            AudioLog(L"録音デバイスの出力ピンに IAMStreamConfig がありません（形式は指定せず既定で使います）。");
            return defaultUsable ? keepDefaultFormat() : false;
        }
        int capabilityCount = 0;
        int capabilitySize = 0;
        if (FAILED(config->GetNumberOfCapabilities(&capabilityCount, &capabilitySize)) || capabilityCount <= 0) {
            AudioLog(L"録音デバイスの音声形式の候補（GetNumberOfCapabilities）を取得できませんでした。");
            return defaultUsable ? keepDefaultFormat() : false;
        }
        AudioLog(L"録音デバイスの音声形式の候補: %d 個", capabilityCount);

        // IAMStreamConfig::GetStreamCaps(index, AM_MEDIA_TYPE**, BYTE*)
        //   第 2 引数に AM_MEDIA_TYPE*（中身と pbFormat は CoTaskMemAlloc）、
        //   第 3 引数には AUDIO_STREAM_CONFIG_CAPS を書き込むバッファを渡す。
        std::vector<BYTE> streamCaps(
            (std::max)(static_cast<size_t>(capabilitySize > 0 ? capabilitySize : 0), sizeof(AUDIO_STREAM_CONFIG_CAPS)), 0);

        int bestIndex = -1;
        int bestScore = -1;
        int best96kIndex = -1;
        int best96kScore = -1;
        for (int index = 0; index < capabilityCount; ++index) {
            AM_MEDIA_TYPE* mediaType = nullptr;
            if (FAILED(config->GetStreamCaps(index, &mediaType, streamCaps.data())) || mediaType == nullptr) {
                if (mediaType != nullptr) {
                    ds::FreeMediaTypeBlock(*mediaType);
                    CoTaskMemFree(mediaType);
                }
                continue;
            }
            if (IsEqualGUID(mediaType->formattype, FORMAT_WaveFormatEx) &&
                mediaType->pbFormat != nullptr &&
                mediaType->cbFormat >= sizeof(WAVEFORMATEX)) {
                WAVEFORMATEX const* format = reinterpret_cast<WAVEFORMATEX const*>(mediaType->pbFormat);
                if (IsPcm16(format)) {
                    const int score = AudioFormatScore(*format, preferredRate, preferredChannels);
                    AudioLog(L"音声形式の候補[%d]: %s（%d 点）", index, FormatDescription(*format).c_str(), score);
                    if (score > bestScore) {
                        bestScore = score;
                        bestIndex = index;
                    }
                    // 96000 Hz は 2ch（できれば出力と同じチャンネル数）のものだけを優先候補にする。
                    // （モノラルの 96000 Hz しか無いデバイスは、ステレオの既定形式をそのまま使う）
                    if (format->nSamplesPerSec == 96000u &&
                        (format->nChannels == preferredChannels || format->nChannels == 2) &&
                        score > best96kScore) {
                        best96kScore = score;
                        best96kIndex = index;
                    }
                }
            }
            ds::FreeMediaTypeBlock(*mediaType);
            CoTaskMemFree(mediaType);
        }

        // 1) AmarecTV と同じ 96000 Hz（16bit / 2ch）が候補にあれば、それを優先して設定する。
        //    （44100 Hz のままだと音声が 1 バイトも届かない USB キャプチャがある）
        if (best96kIndex >= 0) {
            if (ApplyAudioFormat(pin, config.get(), best96kIndex, streamCaps, before, hasBefore, chosen)) {
                return true;
            }
            AudioLog(L"録音デバイスに 96000 Hz の形式を設定できませんでした。別の形式を試します。");
        }

        // 2) 96000 Hz が無い（設定できない）デバイスは、既定の形式が使えるならそのまま使う。
        //    MS2109 / MiraBox 系は SetFormat でレートを変えると無音になることがあるので、
        //    既定が PCM なら触らない。44100 → 48000 の変換は AudioMixer 側で行える。
        if (defaultUsable) {
            return keepDefaultFormat();
        }
        if (hasBefore) {
            AudioLog(
                L"録音デバイスの指定前の形式はそのまま使えないため、16bit PCM を要求します（既定 %u bit / %lu Hz）。",
                static_cast<unsigned>(defaultBits),
                static_cast<unsigned long>(before.nSamplesPerSec));
        }

        // 3) 既定の形式が使えないデバイスだけ、16bit PCM（できれば 48000 Hz / 2ch）を要求する。
        if (bestIndex < 0) {
            AudioLog(L"録音デバイスの形式候補に 16bit PCM がありませんでした。");
            return false;
        }
        return ApplyAudioFormat(pin, config.get(), bestIndex, streamCaps, before, hasBefore, chosen);
    }

    // 音声形式の点数。96000 Hz を最優先にし、次に出力フォーマットに近いレート、
    // 次にチャンネル数を優先する（AmarecTV と同じ 96000 Hz / 16bit / 2ch で開くため）。
    static int AudioFormatScore(WAVEFORMATEX const& format, DWORD preferredRate, WORD preferredChannels) {
        int rateScore = 1;
        if (format.nSamplesPerSec == 96000u) {
            rateScore = 40;
        } else if (format.nSamplesPerSec == preferredRate) {
            rateScore = 20;
        } else if (format.nSamplesPerSec == 48000u) {
            rateScore = 12;
        } else if (format.nSamplesPerSec == 44100u) {
            rateScore = 6;
        }

        int channelScore = 1;
        if (format.nChannels == preferredChannels) {
            channelScore = 8;
        } else if (format.nChannels == 2) {
            channelScore = 4;
        }
        return rateScore * 100 + channelScore;
    }

    // 候補（GetStreamCaps の index）の形式を SetFormat し、受け入れた形式を chosen に入れる。
    bool ApplyAudioFormat(
        IPin* pin,
        IAMStreamConfig* config,
        int index,
        std::vector<BYTE>& streamCaps,
        WAVEFORMATEX const& before,
        bool hasBefore,
        WAVEFORMATEX& chosen) {
        AM_MEDIA_TYPE* mediaType = nullptr;
        if (FAILED(config->GetStreamCaps(index, &mediaType, streamCaps.data())) || mediaType == nullptr) {
            return false;
        }

        WAVEFORMATEX requested{};
        bool applied = false;
        if (mediaType->pbFormat != nullptr && mediaType->cbFormat >= sizeof(WAVEFORMATEX)) {
            requested = *reinterpret_cast<WAVEFORMATEX const*>(mediaType->pbFormat);
            if (SUCCEEDED(config->SetFormat(mediaType))) {
                chosen = requested;
                applied = true;
            }
        }
        ds::FreeMediaTypeBlock(*mediaType);
        CoTaskMemFree(mediaType);
        if (!applied) {
            return false;
        }

        AudioLog(
            L"録音デバイスの音声形式を設定: %s（指定前の形式から%s）",
            FormatDescription(chosen).c_str(),
            (hasBefore && IsSameAudioFormat(before, chosen)) ? L"変更なし" : L"変更あり");

        // 参考: SetFormat 直後にピンが名乗る形式（要求と違う形式に丸められるデバイスがある）。
        WAVEFORMATEX afterSet{};
        if (ReadPreferredFormat(pin, afterSet) && !IsSameAudioFormat(chosen, afterSet)) {
            AudioLog(
                L"録音デバイスの SetFormat 直後の形式: %s（要求した形式と異なります）",
                FormatDescription(afterSet).c_str());
        }
        return true;
    }

    // 16bit PCM（WAVE_FORMAT_PCM / WAVE_FORMAT_EXTENSIBLE + PCM）か。
    static bool IsPcm16(WAVEFORMATEX const* format) {
        if (!format) {
            return false;
        }
        const WORD bits = format->wBitsPerSample;
        if (format->wFormatTag == WAVE_FORMAT_PCM) {
            return bits == 16;
        }
        if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            constexpr WORD kExtendedExtraBytes = 22;
            if (format->cbSize < kExtendedExtraBytes) {
                return false;
            }
            auto const* extended = reinterpret_cast<WAVEFORMATEXTENSIBLE const*>(format);
            return IsEqualGUID(extended->SubFormat, kSubtypePcm) != 0 && bits == 16;
        }
        return false;
    }

    // pin が今名乗っている音声形式（形式を指定する前の既定）の生データ（AM_MEDIA_TYPE::pbFormat）を読む。
    // WAVE_FORMATEXTENSIBLE の SubFormat まで見たいので、WAVEFORMATEX の 18 バイトだけでなく全部をコピーする。
    static bool ReadPreferredFormatBlock(IPin* pin, std::vector<BYTE>& block) {
        block.clear();
        if (pin == nullptr) {
            return false;
        }
        winrt::com_ptr<IAMStreamConfig> config;
        if (FAILED(pin->QueryInterface(IID_IAMStreamConfig, config.put_void())) || !config) {
            return false;
        }
        AM_MEDIA_TYPE* mediaType = nullptr;
        if (FAILED(config->GetFormat(&mediaType)) || mediaType == nullptr) {
            return false;
        }

        bool ok = false;
        if (IsEqualGUID(mediaType->formattype, FORMAT_WaveFormatEx) &&
            mediaType->pbFormat != nullptr &&
            mediaType->cbFormat >= sizeof(WAVEFORMATEX)) {
            block.assign(mediaType->pbFormat, mediaType->pbFormat + mediaType->cbFormat);
            ok = true;
        }
        ds::FreeMediaTypeBlock(*mediaType);
        CoTaskMemFree(mediaType);
        return ok;
    }

    // pin が今名乗っている音声形式（形式を指定する前の既定）を読む。
    static bool ReadPreferredFormat(IPin* pin, WAVEFORMATEX& format) {
        std::vector<BYTE> block;
        if (!ReadPreferredFormatBlock(pin, block)) {
            return false;
        }
        std::memcpy(&format, block.data(), sizeof(WAVEFORMATEX));
        return true;
    }

    // デバイスの出力 pin に、20ms ぶん程度の小さめのバッファを提案する（接続の前に呼ぶ）。
    // SampleGrabber の既定のバッファは 500ms 前後と大きく、そのまま繋ぐと音声が遅れて聞こえる。
    // 提案を受け付けないデバイスは既定のままで構わないので、失敗してもログだけ残して続行する。
    void SuggestCaptureBufferSize(IPin* capturePin) {
        if (capturePin == nullptr) {
            return;
        }

        DWORD bytesPerSecond = m_chosenFormat.nAvgBytesPerSec;
        WORD blockAlign = m_chosenFormat.nBlockAlign;
        if (bytesPerSecond == 0 || blockAlign == 0) {
            // 形式を指定できなかった（formatSet が false）ときは、デバイスの既定の形式から取る。
            WAVEFORMATEX preferred{};
            if (!ReadPreferredFormat(capturePin, preferred)) {
                return;
            }
            bytesPerSecond = preferred.nAvgBytesPerSec;
            blockAlign = preferred.nBlockAlign;
        }
        if (bytesPerSecond == 0) {
            return;
        }

        // 20ms ぶん（最低 1024 バイト）。ブロック境界に揃える。
        DWORD target = bytesPerSecond / 50;
        if (target < 1024) {
            target = 1024;
        }
        if (blockAlign > 1) {
            target = ((target + blockAlign - 1) / blockAlign) * blockAlign;
        }

        winrt::com_ptr<IAMBufferNegotiation> negotiation;
        HRESULT hr = capturePin->QueryInterface(IID_IAMBufferNegotiation, negotiation.put_void());
        if (FAILED(hr) || !negotiation) {
            // pin ではなくフィルタ本体が持っているデバイスもあるので、そちらにも聞く。
            negotiation = nullptr;
            hr = m_sourceFilter ? m_sourceFilter->QueryInterface(IID_IAMBufferNegotiation, negotiation.put_void())
                                : E_NOINTERFACE;
        }
        if (FAILED(hr) || !negotiation) {
            return; // 交渉できないデバイスは既定のバッファで繋ぐ
        }

        ALLOCATOR_PROPERTIES properties{};
        properties.cBuffers = 4;
        properties.cbBuffer = static_cast<long>(target);
        properties.cbAlign = static_cast<long>(blockAlign > 0 ? blockAlign : 1);
        properties.cbPrefix = 0;
        hr = negotiation->SuggestAllocatorProperties(&properties);
        if (FAILED(hr)) {
            AudioLog(
                L"録音デバイスにバッファ長を提案できませんでした（%s）。既定のバッファで続行します。",
                FormatHresult(hr).c_str());
            return;
        }

        ALLOCATOR_PROPERTIES actual{};
        if (SUCCEEDED(negotiation->GetAllocatorProperties(&actual))) {
            const double milliseconds = bytesPerSecond > 0
                ? (static_cast<double>(actual.cbBuffer) * 1000.0) / static_cast<double>(bytesPerSecond)
                : 0.0;
            AudioLog(
                L"録音デバイスのバッファ: %ld バイト × %ld 個（約 %.0f ms）",
                actual.cbBuffer,
                actual.cBuffers,
                milliseconds);
        }
    }

    // BufferCB（DirectShow のストリーミングスレッド）から呼ばれる。
    void OnAudioBuffer(BYTE const* data, long length) {
        if (data == nullptr || length <= 0) {
            return;
        }
        const uint64_t previousBytes = m_bytesReceived.fetch_add(static_cast<uint64_t>(length));
        if (previousBytes == 0) {
            // デバイスから音声が届き始めたことを、停止する前でもログで確かめられるようにする
            // （「受信 0.0 KB」の切り分け用）。
            AudioLog(L"録音デバイスから最初の音声データを受信しました（%ld バイト）", length);
        }

        // 映像と同じグラフに同居している場合は、変換・ミックスを AudioMixer 側に任せる。
        // （受け取った PCM をそのまま、接続時に決まった形式と一緒に渡す）
        if (m_externalMode) {
            if (m_push) {
                try {
                    m_push(
                        data,
                        length,
                        m_conv.sourceRate,
                        m_conv.sourceChannels,
                        static_cast<WORD>(m_conv.sourceBytesPerSample) * 8u,
                        m_conv.sourceIsFloat);
                } catch (...) {
                    // 呼び出し先の例外を DirectShow のスレッドへ漏らさない
                }
            }
            return;
        }

        const size_t frameBytes =
            static_cast<size_t>(m_conv.sourceChannels) * static_cast<size_t>(m_conv.sourceBytesPerSample);
        if (frameBytes == 0) {
            return;
        }
        const size_t frames = static_cast<size_t>(length) / frameBytes;
        if (frames == 0) {
            return;
        }
        ConvertAndPush(data, frames);
    }

    // 入力の PCM を float にして、チャンネル数とサンプリング周波数をミキサーの出力へ合わせる。
    // 変換の本体は ConvertPcmToFloatRing（映像と同じグラフのタップと共用）。
    void ConvertAndPush(BYTE const* data, size_t frames) {
        ConvertPcmToFloatRing(data, frames, m_conv, m_targetChannels, m_ring);
    }

    std::wstring m_devicePath;
    std::wstring m_sourceName;
    std::wstring m_openMessage;
    std::wstring m_connectRoute; // ConnectGraph がどのルートで繋がったか（ログ用）
    WORD m_targetChannels = 2;
    DWORD m_targetRate = 48000;
    WAVEFORMATEX m_chosenFormat{};

    SampleRing m_ring;
    std::thread m_thread;
    HANDLE m_stopEvent = nullptr;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_ready{ false };
    std::atomic<bool> m_closed{ false };
    std::atomic<float> m_volume{ 1.0f };
    std::atomic<uint64_t> m_bytesReceived{ 0 };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    // DirectShow のグラフ（ワーカースレッドだけが触る）
    winrt::com_ptr<IGraphBuilder> m_graph;
    winrt::com_ptr<ICaptureGraphBuilder2> m_builder;
    winrt::com_ptr<IMediaControl> m_control;
    winrt::com_ptr<IMediaEvent> m_event;
    winrt::com_ptr<IBaseFilter> m_sourceFilter;
    winrt::com_ptr<IBaseFilter> m_grabberFilter;
    winrt::com_ptr<ISampleGrabber> m_grabber;
    winrt::com_ptr<IBaseFilter> m_nullRenderer;
    winrt::com_ptr<ISampleGrabberCB> m_callback;
    GrabberCallback* m_callbackRaw = nullptr;

    // 受け取る音声の形式（接続後に決まる）と、ミキサー出力への変換の状態
    PcmConversion m_conv;

    // 映像と同じグラフに同居しているモード（AttachGraph）のとき true。
    // このモードでは専用スレッドを立てず、グラフの Run / Stop は映像側が行う。
    bool m_externalMode = false;
    AudioPushCallback m_push; // 受け取った PCM の渡し先（AudioMixer::PushExternalAudio）
};

// SampleGrabber のコールバック本体（DirectShow のストリーミングスレッドから呼ばれる）。
HRESULT STDMETHODCALLTYPE InputCapture::GrabberCallback::BufferCB(double, BYTE* buffer, long length) {
    InputCapture* owner = m_owner.load(std::memory_order_acquire);
    if (owner == nullptr) {
        return S_OK;
    }
    try {
        owner->OnAudioBuffer(buffer, length);
    } catch (...) {
        // 例外を DirectShow のスレッドへ漏らさない
    }
    return S_OK;
}

// 接続中の録音デバイス（DirectShow の CLSID_AudioInputDeviceCategory）を列挙する。
// AmarecTV などと同じ一覧になるので、キャプチャボードの音声を選び間違えにくい。
std::vector<AudioInputDeviceEntry> ListActiveCaptureEndpoints() {
    std::vector<AudioInputDeviceEntry> devices;

    std::vector<ds::DeviceInfo> found;
    const HRESULT hr = ds::EnumerateDeviceCategory(CLSID_AudioInputDeviceCategory, found);
    if (FAILED(hr)) {
        AudioLog(L"録音デバイスの列挙に失敗しました（%s）", FormatHresult(hr).c_str());
    }

    devices.reserve(found.size());
    for (ds::DeviceInfo& info : found) {
        AudioInputDeviceEntry entry;
        entry.id = info.devicePath.empty() ? info.displayName : info.devicePath;
        entry.friendlyName = info.friendlyName;
        if (entry.friendlyName.empty()) {
            entry.friendlyName = L"録音デバイス " + std::to_wstring(devices.size() + 1);
        }
        if (!entry.id.empty()) {
            devices.push_back(std::move(entry));
        }
    }

    return devices;
}

} // namespace

std::vector<AudioInputDeviceEntry> EnumerateAudioInputDevices() {
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comInit);
    if (FAILED(comInit) && comInit != RPC_E_CHANGED_MODE) {
        AudioLog(
            L"録音デバイスの列挙: COM を初期化できませんでした（%s）",
            FormatHresult(comInit).c_str());
        return std::vector<AudioInputDeviceEntry>();
    }

    std::vector<AudioInputDeviceEntry> devices = ListActiveCaptureEndpoints();
    if (comOwned) {
        CoUninitialize();
    }

    AudioLog(L"接続中の録音デバイス: %u 台", static_cast<unsigned>(devices.size()));
    return devices;
}

// ---------------------------------------------------------------------------
// AudioGraphTap（映像と同じ DirectShow グラフに録音デバイスを同居させる）
// ---------------------------------------------------------------------------
// 中身は InputCapture の「同居モード」をそのまま使う。単独の録音デバイスと同じ
// デバイスの開き方・入力ミキサーの有効化・96000 Hz 優先の形式選び・20ms のバッファ提案を
// 共有できる。受け取った PCM はコールバック（AudioMixer::PushExternalAudio）へ流す。
struct AudioGraphTap::Impl {
    std::wstring devicePath;
    WORD targetChannels = 2;
    DWORD targetRate = 48000;
    AudioPushCallback push;
    std::unique_ptr<InputCapture> capture;

    HRESULT Attach(IGraphBuilder* graph, std::wstring& errorText) {
        if (!capture) {
            // InputCapture はミキサー出力の形式で作る（音声形式の候補選び・変換の目安）。
            WAVEFORMATEX target{};
            target.wFormatTag = WAVE_FORMAT_PCM;
            target.nChannels = targetChannels;
            target.nSamplesPerSec = targetRate;
            target.wBitsPerSample = 16;
            target.nBlockAlign = static_cast<WORD>(targetChannels * 2);
            target.nAvgBytesPerSec = targetRate * target.nBlockAlign;
            target.cbSize = 0;
            capture = std::make_unique<InputCapture>(devicePath, target);
        }
        capture->SetPushCallback(push);
        const HRESULT result = capture->AttachGraph(graph, errorText);
        if (FAILED(result)) {
            capture.reset();
            return result;
        }
        AudioLog(
            L"録音デバイスを映像と同じグラフに接続しました: %s（要求 %u ch / %lu Hz）",
            capture->SourceName().empty() ? devicePath.c_str() : capture->SourceName().c_str(),
            static_cast<unsigned>(targetChannels),
            static_cast<unsigned long>(targetRate));
        return S_OK;
    }

    void Detach() {
        if (!capture) {
            return;
        }
        const unsigned long long bytes = capture->BytesReceived();
        capture->DetachGraph();
        capture.reset();
        AudioLog(
            L"録音デバイスを映像のグラフから外しました（受信 %.1f KB）",
            static_cast<double>(bytes) / 1024.0);
    }
};

struct AudioMixer::Impl {
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_ready{ false };
    std::atomic<bool> m_started{ false };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    // m_captures / m_inputCaptures / m_refs / m_idToRef / フォーマットはこの mutex で守る。
    mutable std::mutex m_mutex;
    // ウィンドウ（プロセス）の音声（プロセスループバック）
    std::map<DWORD, std::shared_ptr<ProcessCapture>> m_captures;
    std::map<DWORD, int> m_refs;
    // キャプチャデバイスの音声（録音デバイス）。キーはエンドポイント ID。
    std::map<std::wstring, std::shared_ptr<InputCapture>> m_inputCaptures;
    std::map<std::wstring, int> m_inputRefs;

    // 映像と同じ DirectShow グラフの録音デバイス（AudioGraphTap）から PushExternalAudio で
    // 流し込まれる PCM。キーは CreateExternalSource が返した ID。
    struct ExternalSource {
        std::wstring label;
        std::atomic<bool> muted{ true }; // 作った直後はミュート（音は出さない）
        std::atomic<float> volume{ 1.0f }; // ソースごとの音量（0.0 - 1.0）
        SampleRing ring;
        PcmConversion conversion;
        bool configured = false;       // 変換の設定をしたか（プッシュするスレッドだけが触る）
        std::atomic<uint64_t> bytesReceived{ 0 };
    };
    std::map<uint64_t, std::shared_ptr<ExternalSource>> m_externalSources;

    // AddSource / AddInputSource / CreateExternalSource が返した ID → どのキャプチャか
    struct SourceRef {
        bool isInput = false;
        bool isExternal = false;
        DWORD processId = 0;
        std::wstring endpointId;
    };
    std::map<uint64_t, SourceRef> m_idToRef;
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
    uint64_t AddInputSource(std::wstring const& endpointId, std::wstring& errorText);
    uint64_t CreateExternalSource(std::wstring const& label, std::wstring& errorText);
    bool PushExternalAudio(
        uint64_t sourceId,
        BYTE const* data,
        long length,
        DWORD sampleRate,
        WORD channels,
        WORD bitsPerSample,
        bool isFloat);
    void SetExternalSourceMuted(uint64_t id, bool muted);
    // ソース（WASAPI / 録音デバイス / 同じグラフの受け口）の音量を 0.0 - 1.0 で設定する。
    void SetSourceVolume(uint64_t id, float volume);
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
    std::map<std::wstring, std::shared_ptr<InputCapture>> inputCaptures;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        captures.swap(m_captures);
        inputCaptures.swap(m_inputCaptures);
        m_externalSources.clear();
        m_refs.clear();
        m_inputRefs.clear();
        m_idToRef.clear();
    }
    for (auto& entry : captures) {
        if (entry.second) {
            entry.second->Stop();
        }
    }
    for (auto& entry : inputCaptures) {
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
                    entry.second->Ring().MixInto(
                        mix.data(), static_cast<size_t>(available), channels, entry.second->Volume());
                }
            }
            // 録音デバイス（キャプチャボードの音声など）も同じミックスに加算する。
            for (auto& entry : m_inputCaptures) {
                if (entry.second) {
                    entry.second->Ring().MixInto(
                        mix.data(), static_cast<size_t>(available), channels, entry.second->Volume());
                }
            }
            // 映像と同じグラフの録音デバイス（AudioGraphTap → PushExternalAudio）
            for (auto& entry : m_externalSources) {
                if (entry.second) {
                    entry.second->ring.MixInto(
                        mix.data(),
                        static_cast<size_t>(available),
                        channels,
                        entry.second->volume.load());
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
            SourceRef ref;
            ref.isInput = false;
            ref.processId = processId;
            m_idToRef[id] = ref;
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
        SourceRef ref;
        ref.isInput = false;
        ref.processId = processId;
        m_idToRef[id] = ref;
        return id;
    }

    m_captures[processId] = capture;
    m_refs[processId] = 1;
    const uint64_t id = m_nextId++;
    SourceRef ref;
    ref.isInput = false;
    ref.processId = processId;
    m_idToRef[id] = ref;
    return id;
}

uint64_t AudioMixer::Impl::AddInputSource(std::wstring const& endpointId, std::wstring& errorText) {
    if (!m_started.load()) {
        std::lock_guard<std::mutex> lock(m_initMutex);
        errorText = m_error.empty() ? L"音声出力が初期化されていません。" : m_error;
        return 0;
    }
    if (endpointId.empty()) {
        errorText = L"録音デバイスが指定されていません。";
        return 0;
    }

    // 同じ録音デバイスを複数のソースで使っても、キャプチャは 1 本を共有する。
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto existing = m_inputCaptures.find(endpointId);
        if (existing != m_inputCaptures.end()) {
            m_inputRefs[endpointId] += 1;
            const uint64_t id = m_nextId++;
            SourceRef ref;
            ref.isInput = true;
            ref.endpointId = endpointId;
            m_idToRef[id] = ref;
            return id;
        }
    }

    WAVEFORMATEX format{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        format = CaptureFormat();
    }

    auto capture = std::make_shared<InputCapture>(endpointId, format);
    if (!capture->Start(5000)) {
        errorText = capture->Error();
        if (errorText.empty()) {
            errorText = L"この録音デバイスの音声を取得できませんでした。";
        }
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto existing = m_inputCaptures.find(endpointId);
    if (existing != m_inputCaptures.end()) {
        m_inputRefs[endpointId] += 1;
        const uint64_t id = m_nextId++;
        SourceRef ref;
        ref.isInput = true;
        ref.endpointId = endpointId;
        m_idToRef[id] = ref;
        return id;
    }

    m_inputCaptures[endpointId] = capture;
    m_inputRefs[endpointId] = 1;
    const uint64_t id = m_nextId++;
    SourceRef ref;
    ref.isInput = true;
    ref.endpointId = endpointId;
    m_idToRef[id] = ref;
    return id;
}

// 映像と同じ DirectShow グラフで動かす録音デバイスの受け口を作る。
// 作った直後はミュート（音は出さない）なので、音声を出すときに SetExternalSourceMuted(id, false)。
uint64_t AudioMixer::Impl::CreateExternalSource(std::wstring const& label, std::wstring& errorText) {
    if (!m_started.load()) {
        std::lock_guard<std::mutex> lock(m_initMutex);
        errorText = m_error.empty() ? L"音声出力が初期化されていません。" : m_error;
        return 0;
    }

    auto source = std::make_shared<ExternalSource>();
    source->label = label;

    std::lock_guard<std::mutex> lock(m_mutex);
    // ほかの録音デバイスと同じく 2 秒ぶん。ミックス側が詰まっても取りこぼしにくいように。
    source->ring.Reset(static_cast<size_t>(m_sampleRate) * static_cast<size_t>(m_channels) * 2);

    const uint64_t id = m_nextId++;
    SourceRef ref;
    ref.isExternal = true;
    m_idToRef[id] = ref;
    m_externalSources[id] = source;

    AudioLog(
        L"録音デバイス（映像と同じグラフ）の受け口を作成: %s（id=%llu / %u ch / %lu Hz / ミュート）",
        label.empty() ? L"(名前なし)" : label.c_str(),
        static_cast<unsigned long long>(id),
        static_cast<unsigned>(m_channels),
        static_cast<unsigned long>(m_sampleRate));
    return id;
}

// 映像と同じグラフの録音デバイスから届いた PCM をミックスへ流し込む。
// 呼び出しは DirectShow のストリーミングスレッド（映像の BufferCB と同じ）。
bool AudioMixer::Impl::PushExternalAudio(
    uint64_t sourceId,
    BYTE const* data,
    long length,
    DWORD sampleRate,
    WORD channels,
    WORD bitsPerSample,
    bool isFloat) {
    if (!m_started.load() || data == nullptr || length <= 0 || channels == 0) {
        return false;
    }

    std::shared_ptr<ExternalSource> source;
    WORD targetChannels = 0;
    DWORD targetRate = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_externalSources.find(sourceId);
        if (it == m_externalSources.end() || !it->second) {
            return false;
        }
        source = it->second;
        targetChannels = m_channels;
        targetRate = m_sampleRate;
    }

    const uint64_t previousBytes = source->bytesReceived.fetch_add(static_cast<uint64_t>(length));
    if (previousBytes == 0) {
        AudioLog(
            L"録音デバイス（映像と同じグラフ）から音声が届きました: %s（%lu Hz / %u ch / %u bit）",
            source->label.empty() ? L"(名前なし)" : source->label.c_str(),
            static_cast<unsigned long>(sampleRate),
            static_cast<unsigned>(channels),
            static_cast<unsigned>(bitsPerSample));
    }

    // ミュート中（音声 OFF）は変換もせず捨てる。ためると、ON にしたときに古い音が鳴る。
    if (source->muted.load()) {
        return true;
    }

    const WORD bytesPerSample = static_cast<WORD>(bitsPerSample / 8u);
    const size_t frameBytes = static_cast<size_t>(channels) * static_cast<size_t>(bytesPerSample);
    if (frameBytes == 0) {
        return false;
    }
    const size_t frames = static_cast<size_t>(length) / frameBytes;
    if (frames == 0) {
        return false;
    }

    PcmConversion& conversion = source->conversion;
    if (!source->configured ||
        conversion.sourceChannels != channels ||
        conversion.sourceRate != sampleRate ||
        conversion.sourceBytesPerSample != bytesPerSample ||
        conversion.sourceIsFloat != isFloat) {
        ConfigurePcmConversion(
            conversion, isFloat, channels, sampleRate, bytesPerSample, targetChannels, targetRate);
        source->configured = true;
        AudioLog(
            L"録音デバイス（映像と同じグラフ）の音声をミックスします: %lu Hz / %u ch / %u bit → %lu Hz / %u ch",
            static_cast<unsigned long>(sampleRate),
            static_cast<unsigned>(channels),
            static_cast<unsigned>(bitsPerSample),
            static_cast<unsigned long>(targetRate),
            static_cast<unsigned>(targetChannels));
    }

    ConvertPcmToFloatRing(data, frames, conversion, targetChannels, source->ring);
    return true;
}

void AudioMixer::Impl::SetExternalSourceMuted(uint64_t id, bool muted) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_externalSources.find(id);
    if (it == m_externalSources.end() || !it->second) {
        return;
    }
    it->second->muted.store(muted);
    if (!muted) {
        // ON にした瞬間に前の残りを鳴らさない（新しい音声から鳴らす）。
        it->second->ring.Clear();
        AudioLog(
            L"録音デバイス（映像と同じグラフ）の音声を出力します: %s",
            it->second->label.empty() ? L"(名前なし)" : it->second->label.c_str());
    }
}

void AudioMixer::Impl::SetSourceVolume(uint64_t id, float volume) {
    const float clamped = std::clamp(volume, 0.0f, 1.0f);
    std::lock_guard<std::mutex> lock(m_mutex);
    auto refIt = m_idToRef.find(id);
    if (refIt == m_idToRef.end()) {
        return;
    }
    const SourceRef& ref = refIt->second;
    if (ref.isExternal) {
        auto it = m_externalSources.find(id);
        if (it != m_externalSources.end() && it->second) {
            it->second->volume.store(clamped);
        }
        return;
    }
    if (ref.isInput) {
        // 同じ録音デバイスを複数のソースで使っているときはキャプチャを共有しているので、
        // 音量もその 1 本ぶん（同じデバイスを使うソース同士で同じ音量）になる。
        auto it = m_inputCaptures.find(ref.endpointId);
        if (it != m_inputCaptures.end() && it->second) {
            it->second->SetVolume(clamped);
        }
        return;
    }
    // ウィンドウ（プロセス）の音声。同じプロセスのウィンドウはキャプチャを共有する。
    auto it = m_captures.find(ref.processId);
    if (it != m_captures.end() && it->second) {
        it->second->SetVolume(clamped);
    }
}

void AudioMixer::Impl::RemoveSource(uint64_t id) {
    std::shared_ptr<ProcessCapture> stoppedProcess;
    std::shared_ptr<InputCapture> stoppedInput;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_idToRef.find(id);
        if (it == m_idToRef.end()) {
            return;
        }
        const SourceRef ref = it->second;
        m_idToRef.erase(it);

        if (ref.isExternal) {
            m_externalSources.erase(id);
        } else if (ref.isInput) {
            auto count = m_inputRefs.find(ref.endpointId);
            if (count != m_inputRefs.end()) {
                count->second -= 1;
                if (count->second <= 0) {
                    m_inputRefs.erase(count);
                    auto capture = m_inputCaptures.find(ref.endpointId);
                    if (capture != m_inputCaptures.end()) {
                        stoppedInput = capture->second;
                        m_inputCaptures.erase(capture);
                    }
                }
            }
        } else {
            auto count = m_refs.find(ref.processId);
            if (count != m_refs.end()) {
                count->second -= 1;
                if (count->second <= 0) {
                    m_refs.erase(count);
                    auto capture = m_captures.find(ref.processId);
                    if (capture != m_captures.end()) {
                        stoppedProcess = capture->second;
                        m_captures.erase(capture);
                    }
                }
            }
        }
    }

    // 停止（join）はロックの外で行い、ミックスを止めない。
    if (stoppedProcess) {
        stoppedProcess->Stop();
    }
    if (stoppedInput) {
        stoppedInput->Stop();
    }
}

void AudioMixer::Impl::RemoveAllSources() {
    std::map<DWORD, std::shared_ptr<ProcessCapture>> captures;
    std::map<std::wstring, std::shared_ptr<InputCapture>> inputCaptures;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        captures.swap(m_captures);
        inputCaptures.swap(m_inputCaptures);
        m_externalSources.clear();
        m_refs.clear();
        m_inputRefs.clear();
        m_idToRef.clear();
    }
    for (auto& entry : captures) {
        if (entry.second) {
            entry.second->Stop();
        }
    }
    for (auto& entry : inputCaptures) {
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
    auto it = m_idToRef.find(id);
    if (it == m_idToRef.end()) {
        return false;
    }
    const SourceRef& ref = it->second;
    if (ref.isExternal) {
        auto source = m_externalSources.find(id);
        return source != m_externalSources.end() && source->second != nullptr;
    }
    if (ref.isInput) {
        auto capture = m_inputCaptures.find(ref.endpointId);
        return capture != m_inputCaptures.end() && capture->second && capture->second->IsRunning();
    }
    auto capture = m_captures.find(ref.processId);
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

uint64_t AudioMixer::AddInputSource(std::wstring const& endpointId, std::wstring& errorText) {
    if (!m_impl) {
        errorText = L"音声出力を初期化できていません。";
        return 0;
    }
    return m_impl->AddInputSource(endpointId, errorText);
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

uint64_t AudioMixer::CreateExternalSource(std::wstring const& label, std::wstring& errorText) {
    if (!m_impl) {
        errorText = L"音声出力を初期化できていません。";
        return 0;
    }
    return m_impl->CreateExternalSource(label, errorText);
}

bool AudioMixer::PushExternalAudio(
    uint64_t sourceId,
    BYTE const* data,
    long length,
    DWORD sampleRate,
    WORD channels,
    WORD bitsPerSample,
    bool isFloat) {
    if (!m_impl) {
        return false;
    }
    return m_impl->PushExternalAudio(sourceId, data, length, sampleRate, channels, bitsPerSample, isFloat);
}

void AudioMixer::SetExternalSourceMuted(uint64_t id, bool muted) {
    if (m_impl) {
        m_impl->SetExternalSourceMuted(id, muted);
    }
}

void AudioMixer::SetSourceVolume(uint64_t id, float volume) {
    if (m_impl) {
        m_impl->SetSourceVolume(id, volume);
    }
}

void AudioMixer::OutputFormat(WORD& channels, DWORD& sampleRate) const {
    channels = 2;
    sampleRate = 48000;
    if (!m_impl) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_impl->m_mutex);
    channels = m_impl->m_channels;
    sampleRate = m_impl->m_sampleRate;
}

// ---------------------------------------------------------------------------
// AudioGraphTap（映像と同じ DirectShow グラフに録音デバイスを同居させる）
// ---------------------------------------------------------------------------
AudioGraphTap::AudioGraphTap(std::wstring devicePath, WORD targetChannels, DWORD targetRate)
    : m_impl(std::make_unique<Impl>()) {
    m_impl->devicePath = std::move(devicePath);
    m_impl->targetChannels = targetChannels;
    m_impl->targetRate = targetRate;
}

AudioGraphTap::~AudioGraphTap() {
    if (m_impl) {
        m_impl->Detach();
    }
}

void AudioGraphTap::SetPushCallback(AudioPushCallback callback) {
    if (m_impl) {
        m_impl->push = std::move(callback);
    }
}

HRESULT AudioGraphTap::Attach(IGraphBuilder* graph, std::wstring& errorText) {
    if (!m_impl) {
        errorText = L"録音デバイスのタップを作成できていません。";
        return E_OUTOFMEMORY;
    }
    return m_impl->Attach(graph, errorText);
}

void AudioGraphTap::Detach() {
    if (m_impl) {
        m_impl->Detach();
    }
}

bool AudioGraphTap::IsAttached() const noexcept {
    return m_impl && m_impl->capture != nullptr;
}

std::wstring const& AudioGraphTap::DeviceName() const noexcept {
    static const std::wstring kEmpty;
    return (m_impl && m_impl->capture) ? m_impl->capture->SourceName() : kEmpty;
}

unsigned long long AudioGraphTap::BytesReceived() const noexcept {
    return (m_impl && m_impl->capture) ? m_impl->capture->BytesReceived() : 0ull;
}

} // namespace mcv
