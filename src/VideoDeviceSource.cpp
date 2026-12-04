// MultiCapView (MCV) - 映像キャプチャデバイス（Media Foundation）の実装
//
// 構成:
//   UI スレッド       … デバイス列挙 / Start（デバイスを開いてメディアタイプを決定）/ 描画
//   読み取りスレッド   … ReadSample をループし、最新フレームを CPU バッファへ（mutex 保護）
//   描画スレッド       … AcquireLatest で新しいフレームだけを D3D11 テクスチャへ UpdateSubresource
//
// 映像は MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING で RGB32（BGRA32）に変換させて受け取る。
// ストライド（pitch）はデバイスによって行の詰め方が違うため、IMF2DBuffer の pitch を見て
// 1 行ずつコピーし、pitch が負（下から上）の並びもそのまま正しい向きに詰め直す。
#include "VideoDeviceSource.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <objbase.h> // CoInitializeEx / CoTaskMemFree

#include <cstdarg>
#include <cstdio>
#include <cstring>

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

// Media Foundation は MFStartup / MFShutdown が対になる（呼ぶたびに参照カウント）。
// 列挙のような短い処理では RAII で確実に戻す。
class MfSession {
public:
    MfSession() {
        m_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    }
    ~MfSession() {
        if (SUCCEEDED(m_hr)) {
            MFShutdown();
        }
    }
    MfSession(MfSession const&) = delete;
    MfSession& operator=(MfSession const&) = delete;

    bool Ok() const noexcept { return SUCCEEDED(m_hr); }
    HRESULT Result() const noexcept { return m_hr; }

private:
    HRESULT m_hr = E_FAIL;
};

// デバイスの IMFActivate から 1 本の文字列属性を取り出す（呼び出し側は CoTaskMemFree 不要）。
std::wstring GetAllocatedString(IMFActivate* activate, REFGUID key) {
    std::wstring value;
    if (!activate) {
        return value;
    }
    wchar_t* text = nullptr;
    UINT32 length = 0;
    if (SUCCEEDED(activate->GetAllocatedString(key, &text, &length)) && text != nullptr) {
        value.assign(text, length);
        while (!value.empty() && value.back() == L'\0') {
            value.pop_back();
        }
        CoTaskMemFree(text);
    }
    return value;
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

// ネイティブのサブタイプを「遅延の少なさ」で並べたランク。小さいほど低遅延。
//   0 … そのまま（または 1 回の色変換だけで）読める非圧縮
//   1 … 非圧縮だが色変換が必要（NV12 / YUY2 / UYVY）
//   2 … 圧縮（MJPEG / H.264 など。ソフトウェアデコードのぶん遅れる）
int SubtypeLatencyRank(REFGUID subtype) {
    if (IsEqualGUID(subtype, MFVideoFormat_RGB32) || IsEqualGUID(subtype, MFVideoFormat_ARGB32)) {
        return 0;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_NV12) || IsEqualGUID(subtype, MFVideoFormat_YUY2) ||
        IsEqualGUID(subtype, MFVideoFormat_UYVY)) {
        return 1;
    }
    return 2;
}

// ログ用の短い名前（知らない形式は「その他」）。
wchar_t const* SubtypeName(REFGUID subtype) {
    if (IsEqualGUID(subtype, MFVideoFormat_RGB32)) {
        return L"RGB32";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_ARGB32)) {
        return L"ARGB32";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_NV12)) {
        return L"NV12";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_YUY2)) {
        return L"YUY2";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_UYVY)) {
        return L"UYVY";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_MJPG)) {
        return L"MJPG";
    }
    if (IsEqualGUID(subtype, MFVideoFormat_H264)) {
        return L"H264";
    }
    return L"その他";
}

} // namespace

std::vector<VideoDeviceEntry> EnumerateVideoCaptureDevices() {
    std::vector<VideoDeviceEntry> devices;

    MfSession mf;
    if (!mf.Ok()) {
        DebugLog(L"MFStartup に失敗しました (0x%08X)", static_cast<unsigned int>(mf.Result()));
        return devices;
    }

    winrt::com_ptr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(attributes.put(), 1);
    if (FAILED(hr)) {
        DebugLog(L"MFCreateAttributes に失敗しました (0x%08X)", static_cast<unsigned int>(hr));
        return devices;
    }
    hr = attributes->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(hr)) {
        DebugLog(L"列挙の属性を設定できませんでした (0x%08X)", static_cast<unsigned int>(hr));
        return devices;
    }

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attributes.get(), &activates, &count);
    if (FAILED(hr)) {
        DebugLog(L"MFEnumDeviceSources に失敗しました (0x%08X)", static_cast<unsigned int>(hr));
        return devices;
    }
    if (activates == nullptr) {
        return devices;
    }

    for (UINT32 i = 0; i < count; ++i) {
        IMFActivate* activate = activates[i];
        if (activate == nullptr) {
            continue;
        }

        VideoDeviceEntry entry;
        entry.friendlyName = GetAllocatedString(activate, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        entry.symbolicLink = GetAllocatedString(
            activate,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);

        if (entry.friendlyName.empty()) {
            entry.friendlyName = L"映像キャプチャデバイス " + std::to_wstring(i + 1);
        }
        if (!entry.symbolicLink.empty()) {
            devices.push_back(std::move(entry));
        } else {
            DebugLog(L"SymbolicLink を取得できないデバイスを飛ばしました: %s", entry.friendlyName.c_str());
        }
        activate->Release();
    }
    CoTaskMemFree(activates);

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

VideoDeviceSource::~VideoDeviceSource() {
    Stop();
}

void VideoDeviceSource::Start(std::wstring const& symbolicLink, std::wstring title) {
    if (symbolicLink.empty()) {
        throw winrt::hresult_error(E_INVALIDARG, L"キャプチャデバイスの指定が空です。");
    }
    if (m_thread.joinable()) {
        Stop();
    }

    m_symbolicLink = symbolicLink;
    m_title = std::move(title);
    m_stopped.store(false);
    m_closed.store(false);
    m_framesRead.store(0);
    m_readFailures.store(0);
    m_copyFailures.store(0);
    m_acquireCalls = 0;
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

    m_mfStarted = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
    if (!m_mfStarted) {
        throw winrt::hresult_error(E_FAIL, L"Media Foundation を初期化できませんでした。");
    }

    const HRESULT openResult = OpenDevice();
    if (FAILED(openResult)) {
        ReleaseReader();
        MFShutdown();
        m_mfStarted = false;
        throw winrt::hresult_error(openResult, L"映像キャプチャデバイスを開けませんでした。");
    }

    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent) {
        const HRESULT eventResult = HRESULT_FROM_WIN32(GetLastError());
        ReleaseReader();
        MFShutdown();
        m_mfStarted = false;
        throw winrt::hresult_error(eventResult, L"キャプチャ用のイベントを作成できませんでした。");
    }

    try {
        m_thread = std::thread([this] { ReadLoopThread(); });
    } catch (...) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
        ReleaseReader();
        MFShutdown();
        m_mfStarted = false;
        throw;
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
        SetEvent(m_stopEvent);
    }

    // 読み取りスレッドが ReadSample で待っている場合は、Flush で止める
    // （Flush は別スレッドから呼んでよい。ReadSample のブロックが解ける）。
    winrt::com_ptr<IMFSourceReader> reader;
    {
        std::lock_guard<std::mutex> lock(m_readerMutex);
        reader = m_reader;
    }
    if (reader) {
        const HRESULT flushResult = reader->Flush(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM));
        if (FAILED(flushResult)) {
            DebugLog(L"Flush に失敗しました (0x%08X)", static_cast<unsigned int>(flushResult));
        }
    }

    if (m_thread.joinable()) {
        m_thread.join();
    }

    ReleaseReader();

    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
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

    DebugLog(
        L"停止: 受信 %llu / 読み取り失敗 %llu / コピー失敗 %llu",
        static_cast<unsigned long long>(m_framesRead.load()),
        static_cast<unsigned long long>(m_readFailures.load()),
        static_cast<unsigned long long>(m_copyFailures.load()));
}

void VideoDeviceSource::ReleaseReader() {
    std::lock_guard<std::mutex> lock(m_readerMutex);
    m_reader = nullptr;
    m_mediaSource = nullptr;
}

HRESULT VideoDeviceSource::OpenDevice() {
    winrt::com_ptr<IMFAttributes> sourceAttributes;
    HRESULT hr = MFCreateAttributes(sourceAttributes.put(), 2);
    if (FAILED(hr)) {
        return hr;
    }
    hr = sourceAttributes->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(hr)) {
        return hr;
    }
    hr = sourceAttributes->SetString(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
        m_symbolicLink.c_str());
    if (FAILED(hr)) {
        return hr;
    }

    winrt::com_ptr<IMFMediaSource> mediaSource;
    hr = MFCreateDeviceSource(sourceAttributes.get(), mediaSource.put());
    if (FAILED(hr)) {
        return hr;
    }

    // MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING = TRUE で、
    // YUY2 / NV12 / MJPEG なども RGB32 へ自動変換してもらう。
    winrt::com_ptr<IMFAttributes> readerAttributes;
    hr = MFCreateAttributes(readerAttributes.put(), 4);
    if (FAILED(hr)) {
        return hr;
    }
    readerAttributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    // 使えるならハードウェア変換（MJPEG デコード等）も使う。設定できなくても続行する。
    readerAttributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    // 低遅延モード: Media Foundation 内部の先読み（フレームを溜めて均す動き）を止める。
    // MF_LOW_LATENCY は mfapi.h の DEFINE_GUID で宣言される変数（マクロではない）ので、
    // #ifdef では判定できない。Windows 8 以降の SDK に必ずあり、対応していない
    // デバイスでは単に無視される（失敗しても続行する）。
    const HRESULT lowLatencyResult = readerAttributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    bool lowLatencyEnabled = SUCCEEDED(lowLatencyResult);
    if (FAILED(lowLatencyResult)) {
        DebugLog(
            L"MF_LOW_LATENCY を設定できませんでした (0x%08X)。通常モードで開きます。",
            static_cast<unsigned int>(lowLatencyResult));
    }

    // メディアソース側にも低遅延を伝える（IMFMediaSourceEx を持つソースのみ）。
    if (auto sourceEx = mediaSource.try_as<IMFMediaSourceEx>()) {
        winrt::com_ptr<IMFAttributes> sourceAttributes;
        if (SUCCEEDED(sourceEx->GetSourceAttributes(sourceAttributes.put())) && sourceAttributes) {
            sourceAttributes->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
    }

    winrt::com_ptr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(mediaSource.get(), readerAttributes.get(), reader.put());
    if (FAILED(hr) && lowLatencyEnabled) {
        // 低遅延指定を受け付けないデバイス向け: 指定なしでもう一度試す。
        DebugLog(
            L"低遅延モードでソースリーダーを作れませんでした (0x%08X)。通常モードで試します。",
            static_cast<unsigned int>(hr));
        winrt::com_ptr<IMFAttributes> plainAttributes;
        if (SUCCEEDED(MFCreateAttributes(plainAttributes.put(), 2))) {
            plainAttributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            plainAttributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            hr = MFCreateSourceReaderFromMediaSource(
                mediaSource.get(), plainAttributes.get(), reader.put());
            if (SUCCEEDED(hr)) {
                lowLatencyEnabled = false;
            }
        }
    }
    if (FAILED(hr)) {
        return hr;
    }

    // 念のため、作ったあとのリーダーの属性にも入れておく（失敗しても続行）。
    if (lowLatencyEnabled) {
        winrt::com_ptr<IMFAttributes> readerStore;
        if (SUCCEEDED(reader->GetAttributes(readerStore.put())) && readerStore) {
            readerStore->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
    }

    // ネイティブのメディアタイプを走査し、1920x1080 以下で
    // 「解像度が最大 → 実効 FPS が最大 → 遅延の少ない形式」を選ぶ。
    // 実効 FPS は圧縮形式（MJPEG など）を 0.7 倍で評価するので、同じ解像度・FPS なら
    // 非圧縮（RGB32 / YUY2 / NV12 など）が優先され、非圧縮にすると FPS が大きく落ちる
    // デバイスでは圧縮形式（60fps の MJPEG など）が選ばれる。
    winrt::com_ptr<IMFMediaType> bestType;
    winrt::com_ptr<IMFMediaType> smallestType;
    uint64_t bestArea = 0;
    uint64_t bestScoreFps = 0;
    int bestRank = 99;
    UINT32 bestWidth = 0;
    UINT32 bestHeight = 0;
    uint64_t bestFpsMilli = 0;
    GUID bestSubtype{};
    uint64_t smallestArea = UINT64_MAX;
    uint64_t smallestFps = 0;

    for (DWORD index = 0; index < 512; ++index) {
        winrt::com_ptr<IMFMediaType> type;
        const HRESULT typeResult = reader->GetNativeMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            index,
            type.put());
        if (typeResult == MF_E_NO_MORE_TYPES) {
            break;
        }
        if (FAILED(typeResult) || !type) {
            break;
        }

        GUID majorType{};
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &majorType)) || majorType != MFMediaType_Video) {
            continue;
        }

        UINT32 width = 0;
        UINT32 height = 0;
        if (FAILED(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &width, &height))) {
            continue;
        }
        if (width == 0 || height == 0) {
            continue;
        }

        UINT32 fpsNumerator = 0;
        UINT32 fpsDenominator = 0;
        if (FAILED(MFGetAttributeRatio(type.get(), MF_MT_FRAME_RATE, &fpsNumerator, &fpsDenominator)) ||
            fpsDenominator == 0) {
            fpsNumerator = 30;
            fpsDenominator = 1;
        }

        GUID subtype{};
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype))) {
            subtype = GUID_NULL;
        }
        const int rank = SubtypeLatencyRank(subtype);

        const uint64_t area = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        const uint64_t fpsMilli =
            static_cast<uint64_t>(fpsNumerator) * 1000u / static_cast<uint64_t>(fpsDenominator);
        const uint64_t scoreFps = fpsMilli * static_cast<uint64_t>(rank >= 2 ? 700u : 1000u);

        if (width <= 1920 && height <= 1080) {
            const bool better =
                area > bestArea ||
                (area == bestArea && scoreFps > bestScoreFps) ||
                (area == bestArea && scoreFps == bestScoreFps && rank < bestRank);
            if (better) {
                bestArea = area;
                bestScoreFps = scoreFps;
                bestRank = rank;
                bestWidth = width;
                bestHeight = height;
                bestFpsMilli = fpsMilli;
                bestSubtype = subtype;
                bestType = type;
            }
        }
        if (area < smallestArea || (area == smallestArea && fpsMilli > smallestFps)) {
            smallestArea = area;
            smallestFps = fpsMilli;
            smallestType = type;
        }
    }

    if (!bestType) {
        bestType = smallestType; // 1920x1080 以下が無いデバイス（4K のみ等）のフォールバック
    }

    if (bestType) {
        DebugLog(
            L"入力形式を選択: %s %ux%u / %llu.%03llu fps（%s）",
            SubtypeName(bestSubtype),
            bestWidth,
            bestHeight,
            static_cast<unsigned long long>(bestFpsMilli / 1000),
            static_cast<unsigned long long>(bestFpsMilli % 1000),
            bestRank <= 1 ? L"非圧縮" : L"圧縮");
        // デバイスにこのフォーマットを要求する（通らないデバイスは既定のまま続ける）。
        const HRESULT setResult = reader->SetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            nullptr,
            bestType.get());
        if (FAILED(setResult)) {
            DebugLog(
                L"ネイティブのメディアタイプを設定できませんでした (0x%08X)。既定の形式で続けます。",
                static_cast<unsigned int>(setResult));
        }
    }

    UINT32 width = 0;
    UINT32 height = 0;
    winrt::com_ptr<IMFMediaType> currentType;
    if (SUCCEEDED(reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            currentType.put())) &&
        currentType) {
        MFGetAttributeSize(currentType.get(), MF_MT_FRAME_SIZE, &width, &height);
    }
    if ((width == 0 || height == 0) && bestType) {
        MFGetAttributeSize(bestType.get(), MF_MT_FRAME_SIZE, &width, &height);
    }
    if (width == 0 || height == 0) {
        return MF_E_INVALIDMEDIATYPE;
    }

    // 出力は RGB32 固定（メモリ上は BGRA32）。ビデオプロセッサが変換してくれる。
    winrt::com_ptr<IMFMediaType> outputType;
    hr = MFCreateMediaType(outputType.put());
    if (FAILED(hr)) {
        return hr;
    }
    outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(outputType.get(), MF_MT_FRAME_SIZE, width, height);

    if (currentType) {
        UINT32 fpsNumerator = 0;
        UINT32 fpsDenominator = 0;
        if (SUCCEEDED(MFGetAttributeRatio(currentType.get(), MF_MT_FRAME_RATE, &fpsNumerator, &fpsDenominator)) &&
            fpsDenominator > 0) {
            MFSetAttributeRatio(outputType.get(), MF_MT_FRAME_RATE, fpsNumerator, fpsDenominator);
        }
        UINT32 interlaceMode = MFVideoInterlace_Progressive;
        if (SUCCEEDED(currentType->GetUINT32(MF_MT_INTERLACE_MODE, &interlaceMode))) {
            outputType->SetUINT32(MF_MT_INTERLACE_MODE, interlaceMode);
        }
    }

    hr = reader->SetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
        nullptr,
        outputType.get());
    if (FAILED(hr)) {
        // サイズ・フレームレートの指定が通らないデバイス向けに、
        // 「RGB32 だけ」を要求し直す（サイズはデバイスの既定のまま）。
        winrt::com_ptr<IMFMediaType> relaxedType;
        if (SUCCEEDED(MFCreateMediaType(relaxedType.put()))) {
            relaxedType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            relaxedType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            const HRESULT relaxedResult = reader->SetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                nullptr,
                relaxedType.get());
            if (SUCCEEDED(relaxedResult)) {
                hr = S_OK;
            }
        }
    }
    if (FAILED(hr)) {
        return hr;
    }

    // 実際に決まった出力サイズを確認する（デバイスによってはサイズが変わる）。
    winrt::com_ptr<IMFMediaType> finalType;
    if (SUCCEEDED(reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            finalType.put())) &&
        finalType) {
        UINT32 finalWidth = 0;
        UINT32 finalHeight = 0;
        if (SUCCEEDED(MFGetAttributeSize(finalType.get(), MF_MT_FRAME_SIZE, &finalWidth, &finalHeight)) &&
            finalWidth > 0 && finalHeight > 0) {
            width = finalWidth;
            height = finalHeight;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_frameWidth = static_cast<int>(width);
        m_frameHeight = static_cast<int>(height);
        m_aspect = static_cast<float>(width) / static_cast<float>(height);
        m_writeBuffer.reset();
        m_readyBuffer.reset();
        m_renderBuffer.reset();
        m_spareBuffer.reset();
        m_frameSerial = 0;
        m_uploadedSerial = 0;
    }

    {
        std::lock_guard<std::mutex> lock(m_readerMutex);
        m_reader = reader;
        m_mediaSource = mediaSource;
    }

    // 選んだネイティブ形式（非圧縮か圧縮か）と実際の出力サイズをログに出す。
    DebugLog(
        L"開始: \"%s\" %ux%u / 入力 %s → 出力 RGB32%s",
        m_title.c_str(),
        width,
        height,
        bestType ? SubtypeName(bestSubtype) : L"不明",
        lowLatencyEnabled ? L"（低遅延モード）" : L"（通常モード）");
    return S_OK;
}

void VideoDeviceSource::ReadLoopThread() {
    const HRESULT coResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        ReadLoop();
    } catch (...) {
        DebugLog(L"読み取りスレッドで不明な例外");
    }
    if (SUCCEEDED(coResult)) {
        CoUninitialize();
    }
    if (!m_stopped.load(std::memory_order_acquire)) {
        m_closed.store(true); // デバイスが抜かれた等で読み取りが終わった
    }
}

void VideoDeviceSource::ReadLoop() {
    winrt::com_ptr<IMFSourceReader> reader;
    {
        std::lock_guard<std::mutex> lock(m_readerMutex);
        reader = m_reader;
    }
    if (!reader) {
        return;
    }

    while (!m_stopped.load(std::memory_order_acquire) && !m_closed.load(std::memory_order_acquire)) {
        DWORD actualStreamIndex = 0;
        DWORD streamFlags = 0;
        LONGLONG timestamp = 0;
        winrt::com_ptr<IMFSample> sample;

        const HRESULT hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0,
            &actualStreamIndex,
            &streamFlags,
            &timestamp,
            sample.put());
        (void)actualStreamIndex;
        (void)timestamp;

        if (FAILED(hr)) {
            if (m_stopped.load(std::memory_order_acquire)) {
                return; // Stop による Flush で終わっただけ
            }
            const uint64_t failures = m_readFailures.fetch_add(1) + 1;
            DebugLog(L"ReadSample に失敗しました (0x%08X, %llu 回目)", static_cast<unsigned int>(hr),
                static_cast<unsigned long long>(failures));
            m_closed.store(true);
            return;
        }

        if ((streamFlags & MF_SOURCE_READERF_ERROR) != 0) {
            DebugLog(L"ReadSample がストリームエラーを返しました");
            m_closed.store(true);
            return;
        }
        if ((streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
            DebugLog(L"ストリームが終わりました（デバイスが外れた可能性）");
            m_closed.store(true);
            return;
        }
        if ((streamFlags & (MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED | MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED)) != 0) {
            // サイズが変わった直後のサンプルは、新しいサイズと一致しないことがあるので捨てる。
            UpdateFrameSizeFromReader();
            continue;
        }
        if ((streamFlags & MF_SOURCE_READERF_STREAMTICK) != 0) {
            continue; // フレームが無い時間帯
        }
        if (!sample) {
            continue;
        }

        int width = 0;
        int height = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            width = m_frameWidth;
            height = m_frameHeight;
            ++m_framesRead;
        }
        if (width > 0 && height > 0) {
            CopyFrameFromSample(sample.get(), width, height);
        }
        sample = nullptr;
    }
}

void VideoDeviceSource::UpdateFrameSizeFromReader() {
    winrt::com_ptr<IMFSourceReader> reader;
    {
        std::lock_guard<std::mutex> lock(m_readerMutex);
        reader = m_reader;
    }
    if (!reader) {
        return;
    }

    winrt::com_ptr<IMFMediaType> type;
    if (FAILED(reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            type.put())) ||
        !type) {
        return;
    }
    UINT32 width = 0;
    UINT32 height = 0;
    if (FAILED(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &width, &height)) ||
        width == 0 || height == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (static_cast<int>(width) != m_frameWidth || static_cast<int>(height) != m_frameHeight) {
        DebugLog(L"出力サイズが変わりました: %ux%u", width, height);
        m_frameWidth = static_cast<int>(width);
        m_frameHeight = static_cast<int>(height);
        m_aspect = static_cast<float>(width) / static_cast<float>(height);
        // 古いサイズのフレームは捨てる（新しいサイズのフレームから表示する）。
        m_readyBuffer.reset();
        m_renderBuffer.reset();
        m_spareBuffer.reset();
        m_frameSerial = 0;
        m_uploadedSerial = 0;
    }
}

bool VideoDeviceSource::CopyFrameFromSample(IMFSample* sample, int width, int height) {
    if (!sample || width <= 0 || height <= 0) {
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    const size_t needed = rowBytes * static_cast<size_t>(height);
    if (needed == 0) {
        return false;
    }

    winrt::com_ptr<IMFMediaBuffer> buffer;
    if (FAILED(sample->GetBufferByIndex(0, buffer.put())) || !buffer) {
        const uint64_t failures = m_copyFailures.fetch_add(1) + 1;
        if (failures <= 3 || (failures % 120) == 0) {
            DebugLog(L"サンプルからバッファを取得できません (%llu 回目)",
                static_cast<unsigned long long>(failures));
        }
        return false;
    }

    // 読み取りスレッド専用の書き込みバッファを使い回す（毎フレームの確保を避ける）。
    if (!m_writeBuffer) {
        // 空きバッファがあればそれを使う（描画スレッドが使い終わって戻したもの）。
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
    if (m_writeBuffer->pixels.size() != needed) {
        m_writeBuffer->pixels.assign(needed, 0);
    }
    uint8_t* dest = m_writeBuffer->pixels.data();
    bool copied = false;
    // 1) IMF2DBuffer があれば pitch（行のバイト数）を見て 1 行ずつ詰める。
    //    pitch が負のデバイスは下から上に並んでいるので、そのまま正しい向きへ詰め直せる。
    if (auto buffer2d = buffer.try_as<IMF2DBuffer>()) {
        BYTE* scanline0 = nullptr;
        LONG pitch = 0;
        if (SUCCEEDED(buffer2d->Lock2D(&scanline0, &pitch)) && scanline0 != nullptr) {
            const int64_t step = static_cast<int64_t>(pitch);
            for (int y = 0; y < height; ++y) {
                std::memcpy(
                    dest + rowBytes * static_cast<size_t>(y),
                    scanline0 + step * static_cast<int64_t>(y),
                    rowBytes);
            }
            buffer2d->Unlock2D();
            copied = true;
        }
    }

    // 2) 2D バッファでない場合は連続バッファとして読む（フォールバック）。
    if (!copied) {
        winrt::com_ptr<IMFMediaBuffer> flat;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(flat.put())) && flat) {
            BYTE* data = nullptr;
            DWORD maxLength = 0;
            DWORD currentLength = 0;
            if (SUCCEEDED(flat->Lock(&data, &maxLength, &currentLength)) && data != nullptr) {
                const size_t available = static_cast<size_t>(currentLength);
                if (available >= needed) {
                    const size_t srcPitch = (std::max)(rowBytes, available / static_cast<size_t>(height));
                    if ((static_cast<size_t>(height) - 1u) * srcPitch + rowBytes <= available) {
                        for (int y = 0; y < height; ++y) {
                            std::memcpy(
                                dest + rowBytes * static_cast<size_t>(y),
                                data + srcPitch * static_cast<size_t>(y),
                                rowBytes);
                        }
                        copied = true;
                    }
                }
                flat->Unlock();
            }
        }
    }

    if (!copied) {
        const uint64_t failures = m_copyFailures.fetch_add(1) + 1;
        if (failures <= 3 || (failures % 120) == 0) {
            DebugLog(L"フレームをコピーできません (%dx%d, %llu 回目)",
                width, height, static_cast<unsigned long long>(failures));
        }
        return false;
    }

    {
        // 書き込みが終わったバッファを、mutex の中で最新バッファとポインタごと入れ替える。
        // ピクセルのコピーは「サンプル → 書き込みバッファ」の 1 回だけで、ここでは何もしない。
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeBuffer->width = width;
        m_writeBuffer->height = height;
        m_writeBuffer->serial = ++m_frameSerial;
        std::swap(m_writeBuffer, m_readyBuffer);
    }
    // 入れ替えで戻ってきた前のバッファが、次のフレームの書き込みバッファになる。
    return true;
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
        // 転送するフレームをローカルに持っておく。読み取りスレッドがサイズ変更で
        // m_renderBuffer を捨てても、shared_ptr の参照カウントでバッファは消えない。
        std::shared_ptr<FrameBuffer> frame;
        bool hasNewFrame = false;
        {
            // mutex を持つのは「フレームのポインタを入れ替える」あいだだけにし、
            // 重い転送（UpdateSubresource）はロックの外で行う。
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
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                desc.CPUAccessFlags = 0;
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
                context->UpdateSubresource(
                    m_texture.get(),
                    0,
                    nullptr,
                    frame->pixels.data(),
                    static_cast<UINT>(width) * 4u,
                    0);
                m_uploadedSerial = frame->serial;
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
            L"状態: 受信 %llu / 読み取り失敗 %llu / コピー失敗 %llu / サイズ %dx%d",
            static_cast<unsigned long long>(m_framesRead.load()),
            static_cast<unsigned long long>(m_readFailures.load()),
            static_cast<unsigned long long>(m_copyFailures.load()),
            m_frameWidth,
            m_frameHeight);
    }

    return result;
}

} // namespace mcv
