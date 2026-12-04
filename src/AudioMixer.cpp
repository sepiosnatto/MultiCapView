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

// PKEY_Device_FriendlyName（{a45c254e-df1c-4efd-8020-67d146a850e0}, pid 14）の自前定義。
// functiondiscoverykeys_devpkey.h の PKEY_Device_FriendlyName は INITGUID を定義しないと
// 実体が無くリンクエラーになりやすいので、同じ値の PROPERTYKEY をここで持っておく
// （PROPERTYKEY は 16 バイトの GUID + DWORD だけで、追加のライブラリは要らない）。
const PROPERTYKEY kPkeyDeviceFriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };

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

// IMMDevice のフレンドリ名（「デジタル オーディオ インターフェイス (USB ...)」など）を取る。
std::wstring ReadDeviceFriendlyName(IMMDevice* device) {
    std::wstring name;
    if (!device) {
        return name;
    }
    winrt::com_ptr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.put())) || !store) {
        return name;
    }
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
        name = value.pwszVal;
    }
    PropVariantClear(&value);
    return name;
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

// 1 本の録音デバイス（USB キャプチャボードの音声入力など）のキャプチャ。
// WASAPI の共有モード（排他にしない）で、イベント駆動・20ms バッファで低遅延に読む。
// 取得した音声は、ミキサーの出力フォーマット（出力デバイスと同じチャンネル数・
// サンプリング周波数の float インターリーブ）へ変換して同じリングへ積む。
class InputCapture {
public:
    InputCapture(std::wstring endpointId, WAVEFORMATEX const& targetFormat)
        : m_endpointId(std::move(endpointId))
        , m_targetChannels(targetFormat.nChannels)
        , m_targetRate(targetFormat.nSamplesPerSec)
        , m_targetFormat(targetFormat) {
        // 2 秒ぶん。ミックス側が詰まっても取りこぼしにくいように少し多めに持つ。
        m_ring.Reset(
            static_cast<size_t>(m_targetRate) * static_cast<size_t>(m_targetChannels) * 2);
    }

    ~InputCapture() { Stop(); }

    InputCapture(InputCapture const&) = delete;
    InputCapture& operator=(InputCapture const&) = delete;

    bool Start(DWORD timeoutMs) {
        m_thread = std::thread(&InputCapture::ThreadMain, this);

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
                m_error = L"録音デバイスの開始がタイムアウトしました。";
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
            PublishReady(L"録音デバイス用の COM を初期化できませんでした（" + FormatHresult(comInit) + L"）");
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        const HRESULT hr = InitializeStream();
        if (FAILED(hr)) {
            PublishReady(L"この録音デバイスを開けませんでした（" + FormatHresult(hr) + L"）");
            ReleaseStream();
            if (comOwned) {
                CoUninitialize();
            }
            return;
        }

        AudioLog(
            L"録音デバイスのキャプチャ開始: %s, %u ch / %lu Hz → %u ch / %lu Hz（%s）",
            m_endpointId.c_str(),
            static_cast<unsigned>(m_sourceChannels),
            static_cast<unsigned long>(m_sourceRate),
            static_cast<unsigned>(m_targetChannels),
            static_cast<unsigned long>(m_targetRate),
            m_converted ? L"エンジン変換" : L"自前変換");

        m_running.store(true);
        PublishReady(std::wstring());

        CaptureLoop();

        m_running.store(false);
        ReleaseStream();
        AudioLog(L"録音デバイスのキャプチャ終了: %s", m_endpointId.c_str());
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

    // ミキサーの出力フォーマット（16bit PCM・出力デバイスと同じチャンネル数/レート）で
    // 共有モードに開く。エンジン側の変換（AUTOCONVERTPCM）を受け付けるデバイスは
    // こちらだけで済む（一番簡単で低遅延）。
    HRESULT InitializeStream() {
        winrt::com_ptr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            enumerator.put_void());
        if (FAILED(hr) || !enumerator) {
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        hr = enumerator->GetDevice(m_endpointId.c_str(), m_device.put());
        if (FAILED(hr) || !m_device) {
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, m_client.put_void());
        if (FAILED(hr) || !m_client) {
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        WAVEFORMATEX target = m_targetFormat;
        hr = m_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            200000, // 20ms（小さめのバッファで低遅延に）
            0,
            &target,
            nullptr);

        m_converted = SUCCEEDED(hr);
        if (FAILED(hr)) {
            // 変換を受け付けないデバイス向けのフォールバック:
            // デバイスのミックスフォーマットで開いて、こちら側で変換する。
            AudioLog(
                L"録音デバイスは指定フォーマットで開けませんでした（%s）。ミックスフォーマットで開きます。",
                FormatHresult(hr).c_str());
            hr = InitializeWithDeviceFormat();
            if (FAILED(hr)) {
                return hr;
            }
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

    // デバイスのミックスフォーマット（float32 / 16bit PCM）で開き、変換の設定を覚えておく。
    HRESULT InitializeWithDeviceFormat() {
        WAVEFORMATEX* mixFormat = nullptr;
        HRESULT hr = m_client->GetMixFormat(&mixFormat);
        if (FAILED(hr) || !mixFormat) {
            if (mixFormat) {
                CoTaskMemFree(mixFormat);
            }
            return FAILED(hr) ? hr : E_FAIL;
        }

        const WORD tag = mixFormat->wFormatTag;
        const WORD channels = mixFormat->nChannels;
        const DWORD rate = mixFormat->nSamplesPerSec;
        const WORD bits = mixFormat->wBitsPerSample;

        bool isFloat = (tag == WAVE_FORMAT_IEEE_FLOAT);
        if (tag == WAVE_FORMAT_EXTENSIBLE) {
            constexpr WORD kExtendedExtraBytes = 22;
            if (mixFormat->cbSize >= kExtendedExtraBytes) {
                const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat);
                isFloat = IsEqualGUID(extended->SubFormat, kSubtypeIeeeFloat) != 0;
                if (!isFloat && !IsEqualGUID(extended->SubFormat, kSubtypePcm)) {
                    isFloat = (bits == 32);
                }
            } else {
                isFloat = (bits == 32);
            }
        }

        const bool supported = (channels > 0) && (rate > 0) &&
            ((isFloat && bits == 32) || (!isFloat && bits == 16));
        if (!supported) {
            CoTaskMemFree(mixFormat);
            AudioLog(
                L"録音デバイスのミックスフォーマット（%u bit, %u ch, %lu Hz）には対応していません。",
                static_cast<unsigned>(bits),
                static_cast<unsigned>(channels),
                static_cast<unsigned long>(rate));
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }

        hr = m_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            200000, // 20ms
            0,
            mixFormat,
            nullptr);
        CoTaskMemFree(mixFormat);
        if (FAILED(hr)) {
            return hr;
        }

        m_sourceIsFloat = isFloat;
        m_sourceChannels = channels;
        m_sourceRate = rate;
        m_needsConvert =
            (m_sourceChannels != m_targetChannels) || (m_sourceRate != m_targetRate);
        m_step = (m_sourceRate > 0 && m_targetRate > 0)
            ? static_cast<double>(m_sourceRate) / static_cast<double>(m_targetRate)
            : 1.0;
        if (m_step <= 0.0) {
            m_step = 1.0;
        }
        m_srcPos = 0.0;
        return S_OK;
    }

    void ReleaseStream() {
        if (m_client) {
            m_client->Stop();
        }
        m_capture = nullptr;
        m_client = nullptr;
        m_device = nullptr;
        if (m_sampleEvent) {
            CloseHandle(m_sampleEvent);
            m_sampleEvent = nullptr;
        }
        m_ring.Clear();
    }

    void CaptureLoop() {
        while (!m_stop.load()) {
            const DWORD waitResult = WaitForSingleObject(m_sampleEvent, 20);
            if (waitResult == WAIT_FAILED) {
                AudioLog(L"録音デバイスの待機に失敗: %s", m_endpointId.c_str());
                return;
            }
            if (waitResult == WAIT_OBJECT_0) {
                DrainPackets();
            }
        }
    }

    void DrainPackets() {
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
                if (m_converted) {
                    // エンジン側で 16bit PCM・出力フォーマットに変換済み。
                    const size_t sampleCount =
                        static_cast<size_t>(frames) * static_cast<size_t>(m_targetChannels);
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
                } else {
                    ConvertAndPush(data, frames, flags);
                }
            }

            m_capture->ReleaseBuffer(frames);
        }
    }

    // ミックスフォーマット（float32 / 16bit PCM）→ ミキサーの出力フォーマット。
    // チャンネル数（モノラルは複製、多い場合は先頭から）とサンプリング周波数（線形補間）を変換する。
    void ConvertAndPush(BYTE const* data, UINT32 frames, DWORD flags) {
        if (!data || frames == 0) {
            return;
        }

        const size_t srcChannels = static_cast<size_t>(m_sourceChannels);
        const size_t dstChannels = static_cast<size_t>(m_targetChannels);
        const size_t srcSamples = static_cast<size_t>(frames) * srcChannels;

        if (m_sourceScratch.size() < srcSamples) {
            m_sourceScratch.resize(srcSamples);
        }
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            std::fill(
                m_sourceScratch.begin(),
                m_sourceScratch.begin() + static_cast<std::ptrdiff_t>(srcSamples),
                0.0f);
        } else if (m_sourceIsFloat) {
            std::memcpy(m_sourceScratch.data(), data, srcSamples * sizeof(float));
        } else {
            const short* source = reinterpret_cast<const short*>(data);
            for (size_t i = 0; i < srcSamples; ++i) {
                m_sourceScratch[i] = static_cast<float>(source[i]) / 32768.0f;
            }
        }

        if (!m_needsConvert) {
            m_ring.Push(m_sourceScratch.data(), srcSamples);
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

        m_convertScratch.clear();
        const size_t capacity = static_cast<size_t>(static_cast<double>(frames) / m_step) + 2;
        m_convertScratch.reserve(capacity * dstChannels);

        double position = m_srcPos;
        while (position < static_cast<double>(frames)) {
            const size_t index0 = static_cast<size_t>(position);
            if (index0 >= static_cast<size_t>(frames)) {
                break;
            }
            const double fraction = position - static_cast<double>(index0);
            const size_t index1 = (index0 + 1 < static_cast<size_t>(frames)) ? (index0 + 1) : index0;
            const float blend = static_cast<float>(fraction);
            for (size_t channel = 0; channel < dstChannels; ++channel) {
                const size_t source = sourceChannelFor(channel);
                const float a = m_sourceScratch[index0 * srcChannels + source];
                const float b = m_sourceScratch[index1 * srcChannels + source];
                m_convertScratch.push_back(a + (b - a) * blend);
            }
            position += m_step;
        }
        // 次のパケットへ、読み残した位置（端数）を繰り越す。
        m_srcPos = position - static_cast<double>(frames);
        if (m_srcPos < 0.0) {
            m_srcPos = 0.0;
        }

        if (!m_convertScratch.empty()) {
            m_ring.Push(m_convertScratch.data(), m_convertScratch.size());
        }
    }

    std::wstring m_endpointId;
    WORD m_targetChannels = 2;
    DWORD m_targetRate = 48000;
    WAVEFORMATEX m_targetFormat{};

    SampleRing m_ring;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_ready{ false };
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    std::wstring m_error;

    winrt::com_ptr<IMMDevice> m_device;
    winrt::com_ptr<IAudioClient> m_client;
    winrt::com_ptr<IAudioCaptureClient> m_capture;
    HANDLE m_sampleEvent = nullptr;
    std::vector<float> m_scratch;

    // フォールバック（自前変換）用の設定
    bool m_converted = true;      // エンジン側で変換してもらえたか
    bool m_sourceIsFloat = true;  // 開いたフォーマットが float32 か
    WORD m_sourceChannels = 2;
    DWORD m_sourceRate = 48000;
    bool m_needsConvert = false;
    double m_step = 1.0; // 入力 1 サンプルあたりに進む入力位置（srcRate / dstRate）
    double m_srcPos = 0.0;
    std::vector<float> m_sourceScratch;
    std::vector<float> m_convertScratch;
};

// 接続中の録音デバイス（eCapture / ACTIVE）を列挙する。
std::vector<AudioInputDeviceEntry> ListActiveCaptureEndpoints() {
    std::vector<AudioInputDeviceEntry> devices;

    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        enumerator.put_void());
    if (FAILED(hr) || !enumerator) {
        AudioLog(L"録音デバイスの列挙: デバイス列挙子を作れませんでした（%s）", FormatHresult(hr).c_str());
        return devices;
    }

    winrt::com_ptr<IMMDeviceCollection> collection;
    hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, collection.put());
    if (FAILED(hr) || !collection) {
        AudioLog(L"録音デバイスの列挙に失敗しました（%s）", FormatHresult(hr).c_str());
        return devices;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return devices;
    }

    for (UINT i = 0; i < count; ++i) {
        winrt::com_ptr<IMMDevice> device;
        if (FAILED(collection->Item(i, device.put())) || !device) {
            continue;
        }
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id)) || id == nullptr) {
            continue;
        }
        AudioInputDeviceEntry entry;
        entry.id = id;
        CoTaskMemFree(id);

        entry.friendlyName = ReadDeviceFriendlyName(device.get());
        if (entry.friendlyName.empty()) {
            entry.friendlyName = L"録音デバイス " + std::to_wstring(i + 1);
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
    // AddSource / AddInputSource が返した ID → どちらのキャプチャか
    struct SourceRef {
        bool isInput = false;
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
                    entry.second->Ring().MixInto(mix.data(), static_cast<size_t>(available), channels);
                }
            }
            // 録音デバイス（キャプチャボードの音声など）も同じミックスに加算する。
            for (auto& entry : m_inputCaptures) {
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

        if (ref.isInput) {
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

} // namespace mcv
