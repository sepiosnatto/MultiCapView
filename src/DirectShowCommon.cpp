// MultiCapView (MCV) - DirectShow の共通定義とヘルパー実装
#include "DirectShowCommon.h"

// VIDEOINFOHEADER2（FORMAT_VideoInfo2 の形式）は dvdmedia.h にある。
// dshow.h からは入らないので、この .cpp だけで読み込む（ヘッダーは変えない）。
#include <dvdmedia.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

// ---------------------------------------------------------------------------
// SampleGrabber の GUID は DirectShowCommon.h に inline constexpr で定義してある
// （qedit.lib / qedit.h が無い環境でも、値さえ合っていれば qcap.dll のコクラスを使える）。
// ---------------------------------------------------------------------------

namespace mcv::ds {

namespace {

// 大文字・小文字を区別しない比較（デバイスパスの比較用）。
bool EqualsNoCase(std::wstring const& left, std::wstring const& right) {
    if (left.size() != right.size()) {
        return false;
    }
    if (left.empty()) {
        return true;
    }
    return ::_wcsicmp(left.c_str(), right.c_str()) == 0;
}

// IMoniker のプロパティ（FriendlyName / DevicePath など）を 1 つ読む。
// IPropertyBag::Read は名前を書き換えうるので、書き込み可能な配列を渡す。
std::wstring ReadMonikerProperty(IMoniker* moniker, wchar_t const* propertyName) {
    std::wstring value;
    if (!moniker || !propertyName) {
        return value;
    }

    winrt::com_ptr<IPropertyBag> bag;
    if (FAILED(moniker->BindToStorage(nullptr, nullptr, IID_IPropertyBag, bag.put_void())) || !bag) {
        return value;
    }

    std::wstring name(propertyName); // Read は LPOLESTR（非 const）を取る
    VARIANT var;
    VariantInit(&var);
    if (SUCCEEDED(bag->Read(name.data(), &var, nullptr))) {
        if (var.vt == VT_BSTR && var.bstrVal != nullptr) {
            value = var.bstrVal;
        }
    }
    VariantClear(&var);
    return value;
}

std::wstring GetMonikerDisplayName(IMoniker* moniker) {
    std::wstring name;
    if (!moniker) {
        return name;
    }
    LPOLESTR display = nullptr;
    if (SUCCEEDED(moniker->GetDisplayName(nullptr, nullptr, &display)) && display != nullptr) {
        name = display;
    }
    if (display != nullptr) {
        CoTaskMemFree(display);
    }
    return name;
}

// 列挙子を作る（0 台なら S_FALSE と null の列挙子）。
HRESULT CreateCategoryEnumerator(REFCLSID category, winrt::com_ptr<IEnumMoniker>& enumerator) {
    enumerator = nullptr;
    winrt::com_ptr<ICreateDevEnum> deviceEnum;
    HRESULT hr = CoCreateInstance(
        CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_ICreateDevEnum, deviceEnum.put_void());
    if (FAILED(hr) || !deviceEnum) {
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    hr = deviceEnum->CreateClassEnumerator(category, enumerator.put(), 0);
    if (hr != S_OK) {
        return (hr == S_FALSE) ? S_FALSE : hr;
    }
    return enumerator ? S_OK : S_FALSE;
}

DeviceInfo DescribeMoniker(IMoniker* moniker) {
    DeviceInfo info;
    info.friendlyName = ReadMonikerProperty(moniker, L"FriendlyName");
    info.devicePath = ReadMonikerProperty(moniker, L"DevicePath");
    info.displayName = GetMonikerDisplayName(moniker);
    if (info.friendlyName.empty()) {
        info.friendlyName = info.devicePath.empty() ? info.displayName : info.devicePath;
    }
    if (info.devicePath.empty()) {
        info.devicePath = info.displayName; // 開くときの ID にはこちらを使う
    }
    return info;
}

struct VideoFormatInfo {
    int width = 0;
    int height = 0;
    int stride = 0;
    bool bottomUp = false;
    unsigned long long fpsMilli = 0;
};

// VIDEOINFOHEADER / VIDEOINFOHEADER2 からサイズとフレームレートを読む。
// VIDEOINFOHEADER2 は bmiHeader の位置が違うので、formattype で分岐する。
bool ReadVideoInfo(AM_MEDIA_TYPE const& mediaType, VideoFormatInfo& info) {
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

    info.width = header->biWidth;
    info.height = (header->biHeight < 0) ? -header->biHeight : header->biHeight;
    info.bottomUp = (header->biHeight > 0); // 正なら下から上（ボトムアップ）
    info.stride = info.width * 4;           // RGB32
    if (header->biSizeImage != 0) {
        const int imageStride = static_cast<int>(header->biSizeImage / static_cast<DWORD>(info.height));
        if (imageStride >= info.stride) {
            info.stride = imageStride;
        }
    }

    // AvgTimePerFrame は 100ns 単位。ミリ fps（例: 59.94fps → 59940）に直す。
    if (averageTimePerFrame > 0) {
        info.fpsMilli = 10000000ull * 1000ull / static_cast<unsigned long long>(averageTimePerFrame);
    }
    return true;
}

// 選んだ形式を覚えておく（pbFormat は scc の中を指しているので、自前の配列へ複製する）。
void RememberFormat(
    AM_MEDIA_TYPE const& source,
    AM_MEDIA_TYPE& destination,
    std::vector<BYTE>& formatBlock) {
    if (source.pbFormat != nullptr && source.cbFormat != 0) {
        auto const* start = reinterpret_cast<BYTE const*>(source.pbFormat);
        formatBlock.assign(start, start + source.cbFormat);
    } else {
        formatBlock.clear();
    }
    destination = source;
    destination.pbFormat = formatBlock.empty() ? nullptr : formatBlock.data();
    destination.pUnk = nullptr; // ストリームの候補に pUnk は無い（持っていても解放しない）
}

} // namespace

void DebugLog(wchar_t const* format, ...) {
    wchar_t buffer[512]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);

    ::OutputDebugStringW(L"[MCV/dshow] ");
    ::OutputDebugStringW(buffer);
    ::OutputDebugStringW(L"\n");
}

HRESULT EnumerateDeviceCategory(REFCLSID category, std::vector<DeviceInfo>& devices) {
    devices.clear();

    winrt::com_ptr<IEnumMoniker> enumerator;
    const HRESULT hr = CreateCategoryEnumerator(category, enumerator);
    if (hr == S_FALSE) {
        return S_FALSE; // 0 台
    }
    if (FAILED(hr) || !enumerator) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    while (true) {
        winrt::com_ptr<IMoniker> moniker;
        ULONG fetched = 0;
        if (enumerator->Next(1, moniker.put(), &fetched) != S_OK || !moniker) {
            break;
        }
        DeviceInfo info = DescribeMoniker(moniker.get());
        if (info.devicePath.empty() && info.displayName.empty()) {
            continue; // 開けないデバイスは出さない
        }
        devices.push_back(std::move(info));
    }

    return devices.empty() ? S_FALSE : S_OK;
}

HRESULT FindDeviceMoniker(
    REFCLSID category,
    std::wstring const& key,
    winrt::com_ptr<IMoniker>& moniker,
    std::wstring& friendlyName) {
    moniker = nullptr;
    friendlyName.clear();
    if (key.empty()) {
        return E_INVALIDARG;
    }

    winrt::com_ptr<IEnumMoniker> enumerator;
    HRESULT hr = CreateCategoryEnumerator(category, enumerator);
    if (hr == S_FALSE) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    if (FAILED(hr) || !enumerator) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    // DevicePath が一致 > DisplayName が一致 > FriendlyName が一致 の順に優先する。
    int bestScore = 0;
    while (true) {
        winrt::com_ptr<IMoniker> candidate;
        ULONG fetched = 0;
        if (enumerator->Next(1, candidate.put(), &fetched) != S_OK || !candidate) {
            break;
        }
        const DeviceInfo info = DescribeMoniker(candidate.get());
        int score = 0;
        if (!info.devicePath.empty() && EqualsNoCase(info.devicePath, key)) {
            score = 3;
        } else if (!info.displayName.empty() && EqualsNoCase(info.displayName, key)) {
            score = 2;
        } else if (!info.friendlyName.empty() && EqualsNoCase(info.friendlyName, key)) {
            score = 1;
        }
        if (score > bestScore) {
            bestScore = score;
            moniker = candidate;
            friendlyName = info.friendlyName;
        }
    }

    if (!moniker || bestScore <= 0) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    return S_OK;
}

HRESULT FindPinByDirection(IBaseFilter* filter, PIN_DIRECTION direction, int index, winrt::com_ptr<IPin>& pin) {
    pin = nullptr;
    if (!filter) {
        return E_POINTER;
    }

    winrt::com_ptr<IEnumPins> pins;
    HRESULT hr = filter->EnumPins(pins.put());
    if (FAILED(hr) || !pins) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    int seen = 0;
    while (true) {
        winrt::com_ptr<IPin> candidate;
        ULONG fetched = 0;
        if (pins->Next(1, candidate.put(), &fetched) != S_OK || !candidate) {
            break;
        }
        PIN_DIRECTION candidateDirection{};
        if (FAILED(candidate->QueryDirection(&candidateDirection)) || candidateDirection != direction) {
            continue;
        }
        if (seen == index) {
            pin = candidate;
            return S_OK;
        }
        ++seen;
    }

    return E_FAIL;
}

HRESULT FindCapturePin(
    ICaptureGraphBuilder2* builder,
    IBaseFilter* filter,
    GUID const* category,
    REFGUID majorType,
    winrt::com_ptr<IPin>& pin) {
    pin = nullptr;
    if (!builder || !filter) {
        return E_POINTER;
    }

    // 1) 指定カテゴリ（PIN_CATEGORY_CAPTURE など）の出力 pin
    if (category != nullptr) {
        if (SUCCEEDED(builder->FindPin(filter, PINDIR_OUTPUT, category, &majorType, TRUE, 0, pin.put())) && pin) {
            return S_OK;
        }
        pin = nullptr;
    }

    // 2) カテゴリ指定なしの出力 pin
    if (SUCCEEDED(builder->FindPin(filter, PINDIR_OUTPUT, nullptr, &majorType, TRUE, 0, pin.put())) && pin) {
        return S_OK;
    }
    pin = nullptr;

    // 3) 最初の出力 pin（カテゴリを持たないデバイス向け）
    return FindPinByDirection(filter, PINDIR_OUTPUT, 0, pin);
}

void FreeMediaTypeBlock(AM_MEDIA_TYPE& mediaType) {
    if (mediaType.cbFormat != 0 && mediaType.pbFormat != nullptr) {
        CoTaskMemFree(mediaType.pbFormat);
    }
    if (mediaType.pUnk != nullptr) {
        mediaType.pUnk->Release();
    }
    ZeroMemory(&mediaType, sizeof(mediaType));
}

HRESULT DisableGraphClock(IGraphBuilder* graph) {
    if (!graph) {
        return E_POINTER;
    }
    winrt::com_ptr<IMediaFilter> mediaFilter;
    HRESULT hr = graph->QueryInterface(IID_IMediaFilter, mediaFilter.put_void());
    if (FAILED(hr) || !mediaFilter) {
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    // リファレンスクロックを外すと、レンダラのタイムスタンプ待ち・先読みが無くなり、
    // デバイスから届いたフレームがそのまま（待たずに）コールバックへ流れる。
    return mediaFilter->SetSyncSource(nullptr);
}

int VideoSubtypeLatencyRank(REFGUID subtype) {
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB32)) {
        return 0; // そのまま描画できる
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB24) || IsEqualGUID(subtype, MEDIASUBTYPE_YUY2) ||
        IsEqualGUID(subtype, MEDIASUBTYPE_UYVY) || IsEqualGUID(subtype, MEDIASUBTYPE_NV12)) {
        return 1; // 非圧縮（色変換のみ）
    }
    return 2; // MJPEG / H.264 など（デコードのぶん遅れる）
}

wchar_t const* VideoSubtypeName(REFGUID subtype) {
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB32)) {
        return L"RGB32";
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB24)) {
        return L"RGB24";
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_YUY2)) {
        return L"YUY2";
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_UYVY)) {
        return L"UYVY";
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_NV12)) {
        return L"NV12";
    }
    if (IsEqualGUID(subtype, MEDIASUBTYPE_MJPG)) {
        return L"MJPG";
    }
    return L"その他";
}

HRESULT ConfigureVideoFormat(
    IPin* pin,
    GUID& chosenSubtype,
    int& chosenWidth,
    int& chosenHeight,
    unsigned long long& chosenFpsMilli) {
    chosenSubtype = GUID_NULL;
    chosenWidth = 0;
    chosenHeight = 0;
    chosenFpsMilli = 0;
    if (!pin) {
        return E_POINTER;
    }

    winrt::com_ptr<IAMStreamConfig> config;
    HRESULT hr = pin->QueryInterface(IID_IAMStreamConfig, config.put_void());
    if (FAILED(hr) || !config) {
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    int capabilityCount = 0;
    int capabilitySize = 0;
    hr = config->GetNumberOfCapabilities(&capabilityCount, &capabilitySize);
    if (FAILED(hr) || capabilityCount <= 0) {
        return E_FAIL;
    }

    AM_MEDIA_TYPE best{};
    std::vector<BYTE> bestFormat;
    bool bestFound = false;
    uint64_t bestArea = 0;
    uint64_t bestScore = 0;
    int bestRank = 99;

    AM_MEDIA_TYPE fallback{};
    std::vector<BYTE> fallbackFormat;
    bool fallbackFound = false;
    uint64_t fallbackArea = UINT64_MAX;

    // IAMStreamConfig::GetStreamCaps(index, AM_MEDIA_TYPE**, BYTE*)
    //   第 2 引数 … AM_MEDIA_TYPE* を受け取る（中身と pbFormat は CoTaskMemAlloc で確保される）
    //   第 3 引数 … 形式のケーパビリティ（VIDEO_STREAM_CONFIG_CAPS）を書き込むバッファ。
    //               GetNumberOfCapabilities が返したサイズぶんを呼び出し側で用意する。
    std::vector<BYTE> streamCaps(
        (std::max)(static_cast<size_t>(capabilitySize > 0 ? capabilitySize : 0), sizeof(VIDEO_STREAM_CONFIG_CAPS)), 0);

    for (int index = 0; index < capabilityCount; ++index) {
        AM_MEDIA_TYPE* mediaType = nullptr;
        if (FAILED(config->GetStreamCaps(index, &mediaType, streamCaps.data())) || mediaType == nullptr) {
            if (mediaType != nullptr) {
                FreeMediaTypeBlock(*mediaType);
                CoTaskMemFree(mediaType);
            }
            continue;
        }

        VideoFormatInfo format;
        if (ReadVideoInfo(*mediaType, format)) {
            const int rank = VideoSubtypeLatencyRank(mediaType->subtype);
            const uint64_t area = static_cast<uint64_t>(format.width) * static_cast<uint64_t>(format.height);
            const uint64_t fpsMilli = (format.fpsMilli != 0) ? format.fpsMilli : 30000ull;
            // 圧縮形式は実効 FPS を 0.7 倍に見積もる（同じ解像度・FPS なら非圧縮を選ぶ）
            const uint64_t score = fpsMilli * static_cast<uint64_t>(rank >= 2 ? 700u : 1000u);

            if (format.width <= 1920 && format.height <= 1080) {
                const bool better =
                    !bestFound ||
                    area > bestArea ||
                    (area == bestArea && score > bestScore) ||
                    (area == bestArea && score == bestScore && rank < bestRank);
                if (better) {
                    bestArea = area;
                    bestScore = score;
                    bestRank = rank;
                    bestFound = true;
                    RememberFormat(*mediaType, best, bestFormat);
                }
            } else if (area < fallbackArea) {
                // 1920x1080 以下が 1 つも無いデバイス（4K のみなど）のための保険
                fallbackArea = area;
                fallbackFound = true;
                RememberFormat(*mediaType, fallback, fallbackFormat);
            }
        }

        // mediaType と pbFormat は GetStreamCaps が確保したものなので、ここで返す。
        FreeMediaTypeBlock(*mediaType);
        CoTaskMemFree(mediaType);
    }

    if (!bestFound && fallbackFound) {
        best = fallback;
        bestFormat = std::move(fallbackFormat);
        best.pbFormat = bestFormat.empty() ? nullptr : bestFormat.data();
        bestFound = true;
    }
    if (!bestFound) {
        return S_FALSE;
    }

    VideoFormatInfo chosen;
    if (ReadVideoInfo(best, chosen)) {
        chosenSubtype = best.subtype;
        chosenWidth = chosen.width;
        chosenHeight = chosen.height;
        chosenFpsMilli = chosen.fpsMilli;
    }

    hr = config->SetFormat(&best);
    if (FAILED(hr)) {
        return hr;
    }
    return S_OK;
}

HRESULT DescribeRgb32Format(AM_MEDIA_TYPE const& mediaType, int& width, int& height, int& stride, bool& bottomUp) {
    VideoFormatInfo format;
    if (!ReadVideoInfo(mediaType, format)) {
        width = 0;
        height = 0;
        stride = 0;
        bottomUp = false;
        return VFW_E_INVALIDMEDIATYPE;
    }
    width = format.width;
    height = format.height;
    stride = format.stride;
    bottomUp = format.bottomUp;
    return S_OK;
}

} // namespace mcv::ds
