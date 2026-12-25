// MultiCapView (MCV) - アプリごとの出力先（二重音防止のための「退避」）の実装
//
// 仕組み（Windows 10 1803 以降 / Windows 11）
// ---------------------------------------------------------------
// 音量ミキサーの「アプリごとの出力デバイス」と同じ、非公開の WinRT クラス
//   Windows.Media.Internal.AudioPolicyConfig
// を使う。取得は CoCreateInstance ではなく WinRT の有効化
//   RoGetActivationFactory("Windows.Media.Internal.AudioPolicyConfig", IID, ...)
// で、IID は OS のビルドで 2 種類ある（Windows 11 / Windows 10 21H2 以降と、それ以前）。
//
//   IAudioPolicyConfigFactoryVariantFor21H2      ab3d4648-e242-459f-b02f-541c70306324
//   IAudioPolicyConfigFactoryVariantForDownlevel 2a59116d-6c4f-45e0-a74f-707e3fef9258
//
// どちらも vtable の並びは同じ（IUnknown 3 + IInspectable 3 + 内部メソッド 19 +
// Set/Get/ClearAll 3）。違うのは IID だけで、Microsoft が OS の途中で IID を変えたため
// 2 種類ある（EarTrumpet / SoundSwitch が同じ対処をしている）。
//
// 安全のための約束事（ここを崩すと OS ごと巻き込むクラッシュになりうる）
//   - 既知のビルド範囲（17134 以降）だけを使い、それ以外は何もしない
//   - 取得できたオブジェクトのランタイムクラス名と IID の一覧を確かめてから使う
//   - 未公開関数の呼び出しは SEH（__try / __except）で包み、vtable がずれて
//     別の関数へ飛んでもアクセス違反でアプリを落とさない
//   - 失敗したら何も変えず、[MCV/audio] へログを出してプロセスループバックだけ続ける
//
// デバイス ID の形
// ---------------------------------------------------------------
// Set に渡すのは IMMDevice::GetId の値（{0.0.0.00000000}.{...}）を
//   \?\SWD#MMDEVAPI#{device-id}#{e6327cad-dcec-4949-ae8a-991e976a79d2}
// の形に包んだもの。Get はこの包みで返ってくるので、外してから使う。
// 空文字列 / NULL は「システム既定（アプリごとの指定なし）」。
#include "AudioRoute.h"

#include <objbase.h>
#include <propidl.h>
#include <inspectable.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <roapi.h>
#include <winstring.h>
#include <winternl.h>
#include <tlhelp32.h>

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cwchar>

namespace mcv {

namespace {

constexpr wchar_t kSettingsFileName[] = L"mcv_settings.ini";
constexpr wchar_t kSettingsSection[] = L"audio_route";
constexpr wchar_t kPendingSection[] = L"audio_route_restore";
constexpr int kMaxPendingRecords = 16;

// 非公開の WinRT クラス名
constexpr wchar_t kActivatableClass[] = L"Windows.Media.Internal.AudioPolicyConfig";

// アプリごとの出力先を指定するときに Windows が内部で使う形
// 実際の文字列は \\?\SWD#MMDEVAPI#（Win32 のデバイスインターフェースパス）で、
// 先頭の 2 本のバックスラッシュが欠けると Set が E_INVALIDARG (0x80070057) を返す。
constexpr wchar_t kMmDevApiToken[] = L"\\\\?\\SWD#MMDEVAPI#";
constexpr wchar_t kRenderInterface[] = L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
constexpr wchar_t kCaptureInterface[] = L"#{2eef81be-33fa-4800-9670-1cd474972c3f}";

// EDataFlow::eRender / ERole::eConsole / ERole::eMultimedia
constexpr int kFlowRender = 0;
constexpr int kRoleConsole = 0;
constexpr int kRoleMultimedia = 1;

// この API は Windows 10 1803（17134）以降にある
constexpr DWORD kMinimumBuild = 17134;
// Windows 11 / Windows 10 21H2 以降はこちらの IID（ビルド 22000 以上）
constexpr DWORD kBuildFor21H2 = 22000;

// IAudioPolicyConfigFactoryVariantFor21H2      {ab3d4648-e242-459f-b02f-541c70306324}
constexpr GUID kIidFor21H2 = {
    0xab3d4648, 0xe242, 0x459f, { 0xb0, 0x2f, 0x54, 0x1c, 0x70, 0x30, 0x63, 0x24 } };
// IAudioPolicyConfigFactoryVariantForDownlevel  {2a59116d-6c4f-45e0-a74f-707e3fef9258}
constexpr GUID kIidForDownlevel = {
    0x2a59116d, 0x6c4f, 0x45e0, { 0xa7, 0x4f, 0x70, 0x7e, 0x3f, 0xef, 0x92, 0x58 } };

// 音声のセッションがまだ無いアプリに対して返る HRESULT（失敗ではない）
constexpr HRESULT kProcessNoAudio = static_cast<HRESULT>(0x80070057L); // E_INVALIDARG
constexpr HRESULT kAudclntResourceInvalidated = static_cast<HRESULT>(0x88890008L);

void RouteLog(wchar_t const* format, ...) {
    wchar_t buffer[512]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
    va_end(args);

    ::OutputDebugStringW(L"[MCV/audio] ");
    ::OutputDebugStringW(buffer);
    ::OutputDebugStringW(L"\n");
}

std::wstring HresultText(HRESULT hr) {
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08X", static_cast<unsigned int>(hr));

    std::wstring text = code;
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
        std::wstring detail(message, length);
        while (!detail.empty() && (detail.back() == L'\r' || detail.back() == L'\n' || detail.back() == L' ')) {
            detail.pop_back();
        }
        if (!detail.empty()) {
            text += L": ";
            text += detail;
        }
    }
    if (message) {
        LocalFree(message);
    }
    return text;
}

// 失敗ではあるが「アプリがまだ鳴っていないだけ」の HRESULT か。
bool IsBenignFailure(HRESULT hr) {
    return hr == kProcessNoAudio || hr == kAudclntResourceInvalidated;
}

bool EqualsNoCase(std::wstring const& a, std::wstring const& b) {
    if (a.size() != b.size()) {
        return false;
    }
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::wstring FileNameOf(std::wstring const& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? path : path.substr(slash + 1);
}

// デバイス ID を、Windows が内部で使う形へ包む / 外す
std::wstring PackDeviceId(std::wstring const& deviceId) {
    return std::wstring(kMmDevApiToken) + deviceId + kRenderInterface;
}

std::wstring UnpackDeviceId(std::wstring const& packed) {
    std::wstring id = packed;
    const size_t prefixLength = _countof(kMmDevApiToken) - 1;
    if (id.size() >= prefixLength && _wcsnicmp(id.c_str(), kMmDevApiToken, prefixLength) == 0) {
        id.erase(0, prefixLength);
    }
    const size_t renderLength = _countof(kRenderInterface) - 1;
    if (id.size() >= renderLength &&
        _wcsnicmp(id.c_str() + (id.size() - renderLength), kRenderInterface, renderLength) == 0) {
        id.erase(id.size() - renderLength);
    } else {
        const size_t captureLength = _countof(kCaptureInterface) - 1;
        if (id.size() >= captureLength &&
            _wcsnicmp(id.c_str() + (id.size() - captureLength), kCaptureInterface, captureLength) == 0) {
            id.erase(id.size() - captureLength);
        }
    }
    return id;
}

// OS のビルド番号。GetVersionEx は互換性のために古い値を返すので RtlGetVersion を使う。
DWORD WindowsBuildNumber() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        return 0;
    }
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtlGetVersion =
        reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!rtlGetVersion) {
        return 0;
    }
    RTL_OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (rtlGetVersion(&info) != 0) {
        return 0;
    }
    return info.dwBuildNumber;
}

// 起動している exe のパス（取れなければ空）
std::wstring QueryProcessImagePath(DWORD processId) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        return std::wstring();
    }
    wchar_t buffer[1024]{};
    DWORD size = static_cast<DWORD>(_countof(buffer));
    std::wstring path;
    if (QueryFullProcessImageNameW(process, 0, buffer, &size) && size > 0) {
        path.assign(buffer, size);
    }
    CloseHandle(process);
    return path;
}

// その exe が動いていれば、そのプロセス ID を 1 つ返す（前回戻せなかった記録を戻すときに使う）。
DWORD FindProcessIdForImagePath(std::wstring const& exePath) {
    if (exePath.empty()) {
        return 0;
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    const DWORD self = GetCurrentProcessId();
    DWORD found = 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == 0 || entry.th32ProcessID == self) {
                continue;
            }
            const std::wstring other = QueryProcessImagePath(entry.th32ProcessID);
            if (!other.empty() && EqualsNoCase(other, exePath)) {
                found = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

std::wstring DeviceFriendlyName(IMMDevice* device) {
    std::wstring name;
    if (!device) {
        return name;
    }
    winrt::com_ptr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.put()))) {
        return name;
    }
    PROPVARIANT value{};
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal) {
        name = value.pwszVal;
    }
    PropVariantClear(&value);
    return name;
}

// ---------------------------------------------------------------------------
// Windows.Media.Internal.AudioPolicyConfig（非公開）
// ---------------------------------------------------------------------------
// vtable の並び: IUnknown(3) → IInspectable(3) → 内部メソッド 19 → Set / Get / ClearAll。
// 使わないメソッドも省かずに宣言する（省くと後ろのメソッドが別の関数を指してしまう）。
// 21H2 以降と Downlevel で IID だけが違う（並びは同じ）。
struct IAudioPolicyConfigFactory : ::IInspectable {
    virtual HRESULT STDMETHODCALLTYPE __incomplete__add_CtxVolumeChange() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__remove_CtxVolumeChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__add_RingerVibrateStateChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__remove_RingerVibrateStateChange() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__SetVolumeGroupGainForId() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetVolumeGroupGainForId() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetActiveVolumeGroupForEndpointId() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetVolumeGroupsForEndpoint() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetCurrentVolumeContext() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__SetVolumeGroupMuteForId() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetVolumeGroupMuteForId() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__SetRingerVibrateState() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetRingerVibrateState() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__SetPreferredChatApplication() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__ResetPreferredChatApplication() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetPreferredChatApplication() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__GetCurrentChatApplications() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__add_ChatContextChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE __incomplete__remove_ChatContextChanged() = 0;
    // ここからが実際に使う 3 つ（vtable の 25 / 26 / 27 番目）
    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        UINT32 processId, int flow, int role, HSTRING deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        UINT32 processId, int flow, int role, HSTRING* deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

// ここから下の Safe 系は、vtable がずれて別の関数へ飛んだ場合でもアクセス違反で
// アプリを落とさないように SEH で受け止める。デストラクタを持つ C++ オブジェクトを
// 中に置くと __try を使えない（C2712）ので、引数と戻り値だけの関数にしている。
HRESULT SafeSetPersistedDefaultAudioEndpoint(
    IAudioPolicyConfigFactory* factory, UINT32 processId, int flow, int role, HSTRING deviceId) noexcept {
    __try {
        return factory->SetPersistedDefaultAudioEndpoint(processId, flow, role, deviceId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

HRESULT SafeGetPersistedDefaultAudioEndpoint(
    IAudioPolicyConfigFactory* factory, UINT32 processId, int flow, int role, HSTRING* deviceId) noexcept {
    __try {
        return factory->GetPersistedDefaultAudioEndpoint(processId, flow, role, deviceId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

HRESULT SafeGetIids(::IInspectable* inspectable, ULONG* count, IID** iids) noexcept {
    __try {
        return inspectable->GetIids(count, iids);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

HRESULT SafeGetRuntimeClassName(::IInspectable* inspectable, HSTRING* name) noexcept {
    __try {
        return inspectable->GetRuntimeClassName(name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

// 取得できたオブジェクトが本当に想定したクラス・インターフェースか確かめる。
// （Windows の更新で IID が変わっていたら、違う vtable を叩かないように使うのをやめる）
// 確かめられなかった場合も合格にはしない。クラス名と既知の IID の両方を確認できたときだけ使う。
bool VerifyFactory(::IUnknown* unknown) {
    if (!unknown) {
        return false;
    }
    auto* inspectable = static_cast<::IInspectable*>(unknown);

    HSTRING rawName = nullptr;
    const HRESULT nameResult = SafeGetRuntimeClassName(inspectable, &rawName);
    std::wstring className;
    if (SUCCEEDED(nameResult) && rawName) {
        UINT32 length = 0;
        const wchar_t* raw = WindowsGetStringRawBuffer(rawName, &length);
        if (raw && length > 0) {
            className.assign(raw, length);
        }
    }
    if (rawName) {
        WindowsDeleteString(rawName);
    }
    if (FAILED(nameResult) || className.empty() ||
        _wcsicmp(className.c_str(), kActivatableClass) != 0) {
        RouteLog(
            L"ランタイムクラス名を確認できませんでした（%s / %s）。出力先は切り替えません",
            className.empty() ? L"(空)" : className.c_str(),
            HresultText(nameResult).c_str());
        return false;
    }

    ULONG count = 0;
    IID* iids = nullptr;
    const HRESULT iidsResult = SafeGetIids(inspectable, &count, &iids);
    bool known = false;
    if (SUCCEEDED(iidsResult) && iids != nullptr) {
        for (ULONG i = 0; i < count; ++i) {
            if (IsEqualGUID(iids[i], kIidFor21H2) || IsEqualGUID(iids[i], kIidForDownlevel)) {
                known = true;
                break;
            }
        }
    }
    if (iids != nullptr) {
        CoTaskMemFree(iids);
    }
    if (FAILED(iidsResult) || !known) {
        RouteLog(
            L"既知の IID を確認できませんでした（%s）。この Windows では出力先を切り替えません",
            HresultText(iidsResult).c_str());
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 再生デバイスの列挙
// ---------------------------------------------------------------------------

std::vector<AudioOutputDeviceEntry> EnumerateAudioOutputDevices() {
    std::vector<AudioOutputDeviceEntry> devices;

    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comInit);
    if (FAILED(comInit) && comInit != RPC_E_CHANGED_MODE) {
        RouteLog(L"再生デバイスの列挙: COM を初期化できませんでした（%s）", HresultText(comInit).c_str());
        return devices;
    }

    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        enumerator.put_void());
    if (SUCCEEDED(hr)) {
        winrt::com_ptr<IMMDeviceCollection> collection;
        hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, collection.put());
        if (SUCCEEDED(hr)) {
            UINT count = 0;
            collection->GetCount(&count);
            devices.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                winrt::com_ptr<IMMDevice> device;
                if (FAILED(collection->Item(i, device.put()))) {
                    continue;
                }
                AudioOutputDeviceEntry entry;
                LPWSTR id = nullptr;
                if (SUCCEEDED(device->GetId(&id)) && id) {
                    entry.id = id;
                    CoTaskMemFree(id);
                }
                entry.friendlyName = DeviceFriendlyName(device.get());
                if (entry.friendlyName.empty()) {
                    entry.friendlyName = L"再生デバイス " + std::to_wstring(i + 1);
                }
                if (!entry.id.empty()) {
                    devices.push_back(std::move(entry));
                }
            }
        }
    }
    if (FAILED(hr)) {
        RouteLog(L"再生デバイスの列挙に失敗しました（%s）", HresultText(hr).c_str());
    }

    if (comOwned) {
        CoUninitialize();
    }
    return devices;
}

// ---------------------------------------------------------------------------
// AudioRouteController
// ---------------------------------------------------------------------------

AudioRouteController::~AudioRouteController() {
    if (m_factory) {
        static_cast<::IUnknown*>(m_factory)->Release();
        m_factory = nullptr;
    }
}

void AudioRouteController::DisableFactory(std::wstring reason) {
    m_factoryAvailable = false;
    if (!reason.empty()) {
        m_factoryReason = std::move(reason);
    }
    RouteLog(L"アプリごとの出力先の切り替えを無効化しました: %s", m_factoryReason.c_str());
}

void* AudioRouteController::EnsureFactory() {
    if (m_factoryChecked) {
        // 無効化済みなら、オブジェクトが残っていても二度と渡さない。
        return m_factoryAvailable ? m_factory : nullptr;
    }
    m_factoryChecked = true;

    const DWORD build = WindowsBuildNumber();
    if (build < kMinimumBuild) {
        m_factoryReason = L"この Windows（ビルド " + std::to_wstring(build) +
                          L"）は、アプリごとの出力先の切り替えに対応していません";
        RouteLog(L"出力先の切り替えは使いません: %s", m_factoryReason.c_str());
        return nullptr;
    }

    const bool for21H2 = build >= kBuildFor21H2;
    GUID iid = for21H2 ? kIidFor21H2 : kIidForDownlevel;

    HSTRING className = nullptr;
    HRESULT hr = WindowsCreateString(
        kActivatableClass, static_cast<UINT32>(_countof(kActivatableClass) - 1), &className);
    if (FAILED(hr) || !className) {
        m_factoryReason = L"クラス名の文字列を作れませんでした";
        RouteLog(L"%s（%s）", m_factoryReason.c_str(), HresultText(hr).c_str());
        return nullptr;
    }

    winrt::com_ptr<::IUnknown> unknown;
    hr = RoGetActivationFactory(className, iid, unknown.put_void());
    if (FAILED(hr)) {
        // ビルドと IID の対応が今後変わっても、もう一方で取れれば使える。
        const GUID alternate = for21H2 ? kIidForDownlevel : kIidFor21H2;
        RouteLog(L"%s の IID で取得できませんでした（%s）。もう一方の IID で試します",
            for21H2 ? L"21H2" : L"Downlevel", HresultText(hr).c_str());
        hr = RoGetActivationFactory(className, alternate, unknown.put_void());
        if (SUCCEEDED(hr)) {
            iid = alternate;
        }
    }
    WindowsDeleteString(className);

    if (FAILED(hr) || !unknown) {
        m_factoryReason = L"この Windows ではアプリごとの出力先を切り替えられません";
        RouteLog(L"%s（%s）", m_factoryReason.c_str(), HresultText(hr).c_str());
        return nullptr;
    }

    if (!VerifyFactory(unknown.get())) {
        m_factoryReason = L"Windows の内部インターフェースが想定と違うため、出力先は切り替えません";
        return nullptr;
    }

    m_factory = unknown.detach();
    m_factoryAvailable = true;
    RouteLog(L"アプリごとの出力先の切り替えを使えます（ビルド %lu / IID %08lX…）",
        static_cast<unsigned long>(build), static_cast<unsigned long>(iid.Data1));
    return m_factory;
}

bool AudioRouteController::ReadEndpoints(
    void* factoryPtr, DWORD processId, Endpoints& values, std::wstring& error) {
    values = Endpoints{};
    error.clear();

    auto* factory = static_cast<IAudioPolicyConfigFactory*>(factoryPtr);
    // 無効化済みなら、呼び出し側が古いポインタを持っていても触らない。
    if (!factory || (m_factoryChecked && !m_factoryAvailable)) {
        error = m_factoryReason.empty() ? L"出力先を切り替えられません" : m_factoryReason;
        return false;
    }

    struct Target {
        int role;
        std::wstring* out;
    };
    const Target targets[2] = {
        { kRoleConsole, &values.console },
        { kRoleMultimedia, &values.multimedia },
    };

    for (Target const& target : targets) {
        HSTRING raw = nullptr;
        const HRESULT hr =
            SafeGetPersistedDefaultAudioEndpoint(factory, processId, kFlowRender, target.role, &raw);
        if (hr == E_UNEXPECTED) {
            // vtable が想定と違う可能性がある: これ以上触らない
            error = L"Windows の内部インターフェースを呼び出せませんでした";
            RouteLog(L"GetPersistedDefaultAudioEndpoint で例外を捕まえました（vtable が想定と違う可能性）");
            DisableFactory(error);
            if (raw) {
                WindowsDeleteString(raw);
            }
            return false;
        }
        if (SUCCEEDED(hr)) {
            if (raw) {
                UINT32 length = 0;
                const wchar_t* text = WindowsGetStringRawBuffer(raw, &length);
                if (text && length > 0) {
                    *target.out = UnpackDeviceId(std::wstring(text, length));
                }
                WindowsDeleteString(raw);
            }
            continue;
        }
        if (raw) {
            WindowsDeleteString(raw);
        }
        if (IsBenignFailure(hr)) {
            // アプリの音声セッションがまだ無い = 保存された指定も無い（システム既定）
            continue;
        }
        error = L"元の出力先を読めませんでした（" + HresultText(hr) + L"）";
        RouteLog(L"GetPersistedDefaultAudioEndpoint(pid=%lu, role=%d): %s",
            static_cast<unsigned long>(processId), target.role, error.c_str());
        return false;
    }
    return true;
}

bool AudioRouteController::ApplyEndpoints(
    void* factoryPtr, DWORD processId, Endpoints const& values, std::wstring& error) {
    error.clear();

    auto* factory = static_cast<IAudioPolicyConfigFactory*>(factoryPtr);
    // 無効化済みなら、呼び出し側が古いポインタを持っていても触らない
    // （SetTarget のループ途中で無効化された場合も、残りの分はここで止まる）。
    if (!factory || (m_factoryChecked && !m_factoryAvailable)) {
        error = m_factoryReason.empty() ? L"出力先を切り替えられません" : m_factoryReason;
        return false;
    }

    struct Target {
        int role;
        std::wstring const* deviceId;
    };
    const Target targets[2] = {
        { kRoleConsole, &values.console },
        { kRoleMultimedia, &values.multimedia },
    };

    for (Target const& target : targets) {
        HSTRING raw = nullptr;
        if (!target.deviceId->empty()) {
            const std::wstring packed = PackDeviceId(*target.deviceId);
            const HRESULT create = WindowsCreateString(
                packed.c_str(), static_cast<UINT32>(packed.size()), &raw);
            if (FAILED(create) || !raw) {
                error = L"デバイス ID の文字列を作れませんでした";
                return false;
            }
        }
        const HRESULT hr =
            SafeSetPersistedDefaultAudioEndpoint(factory, processId, kFlowRender, target.role, raw);
        if (raw) {
            WindowsDeleteString(raw);
        }

        if (hr == E_UNEXPECTED) {
            error = L"Windows の内部インターフェースを呼び出せませんでした";
            RouteLog(L"SetPersistedDefaultAudioEndpoint で例外を捕まえました（vtable が想定と違う可能性）");
            DisableFactory(error);
            return false;
        }
        if (SUCCEEDED(hr)) {
            continue;
        }
        if (hr == kAudclntResourceInvalidated) {
            // 音声サービス側の状態が変わっただけ。指定そのものは記録される。
            RouteLog(L"SetPersistedDefaultAudioEndpoint(pid=%lu, role=%d): 音声デバイスが無効化されていたため未確認（%s）",
                static_cast<unsigned long>(processId), target.role, HresultText(hr).c_str());
            continue;
        }
        // ここに来る E_INVALIDARG (0x80070057) はパラメーター不正（デバイス ID の形など）。
        // 成功扱いにすると「退避しました」と誤ってログが出るので、エラーとして返す。
        error = L"出力先を変更できませんでした（" + HresultText(hr) + L"）";
        RouteLog(L"SetPersistedDefaultAudioEndpoint(pid=%lu, role=%d): %s",
            static_cast<unsigned long>(processId), target.role, error.c_str());
        return false;
    }
    return true;
}

bool AudioRouteController::SetTarget(std::wstring deviceId, std::wstring friendlyName) {
    m_targetId = std::move(deviceId);
    m_targetName = std::move(friendlyName);
    if (!m_targetId.empty() && m_targetName.empty()) {
        m_targetName = m_targetId;
    }
    if (m_targetId.empty()) {
        m_targetName.clear();
    }
    const bool saved = Save();

    // すでに音声を出している（逃がしている）アプリにも、すぐ反映する。
    if (m_active.empty() && m_targetId.empty()) {
        return saved;
    }

    void* factory = EnsureFactory();
    if (!factory) {
        return saved;
    }

    std::vector<DWORD> processIds;
    processIds.reserve(m_active.size());
    for (auto const& pair : m_active) {
        processIds.push_back(pair.first);
    }

    for (DWORD processId : processIds) {
        auto it = m_active.find(processId);
        if (it == m_active.end()) {
            continue;
        }
        Endpoints target;
        if (!m_targetId.empty()) {
            target.console = m_targetId;
            target.multimedia = m_targetId;
        } else {
            target = it->second.original; // 無効にしたら元へ戻す
        }
        std::wstring error;
        const bool applied = ApplyEndpoints(factory, processId, target, error);
        if (!applied) {
            RouteLog(L"出力先を切り替え直せませんでした（pid=%lu）: %s",
                static_cast<unsigned long>(processId), error.c_str());
        }
        if (m_targetId.empty()) {
            // 無効にした: 戻せたものだけ記録を消す（戻せなかったものは次の機会に戻す）。
            if (!applied) {
                continue;
            }
            if (!it->second.exePath.empty()) {
                RemovePending(it->second.exePath);
            }
            m_active.erase(it);
        }
    }
    if (m_targetId.empty()) {
        Save();
    }
    return saved;
}

bool AudioRouteController::Redirect(DWORD processId, std::wstring& reason) {
    reason.clear();
    if (processId == 0) {
        return false;
    }
    if (!IsTargetEnabled()) {
        return false; // 退避先が「なし」なら何もしない
    }

    auto existing = m_active.find(processId);
    if (existing != m_active.end()) {
        ++existing->second.refCount; // 同じアプリのウィンドウをもう 1 つ音声 ON にした
        return true;
    }

    void* factory = EnsureFactory();
    if (!factory) {
        reason = m_factoryReason;
        return false;
    }

    const std::wstring exePath = QueryProcessImagePath(processId);

    // 前回の終了時に戻せずに残った記録があれば、そちらを「元の出力先」として使う
    // （CABLE Input を元の値として覚えてしまい、OFF にしても戻らなくなるのを防ぐ）。
    Endpoints original;
    const PendingRecord* pending = FindPending(exePath);
    if (pending) {
        original = pending->original;
        RouteLog(L"前回の記録から元の出力先を使います: %s", FileNameOf(exePath).c_str());
    } else if (!ReadEndpoints(factory, processId, original, reason)) {
        RouteLog(L"元の出力先が分からないため、退避しません（pid=%lu）: %s",
            static_cast<unsigned long>(processId), reason.c_str());
        return false;
    }

    // 途中で落ちても次回に戻せるように、先に控えを残す
    const bool recorded = (!pending && !exePath.empty());
    if (recorded) {
        m_pending.push_back(PendingRecord{ exePath, original });
        if (static_cast<int>(m_pending.size()) > kMaxPendingRecords) {
            m_pending.erase(m_pending.begin());
        }
        Save();
    }

    Endpoints target;
    target.console = m_targetId;
    target.multimedia = m_targetId;

    std::wstring error;
    if (!ApplyEndpoints(factory, processId, target, error)) {
        // 失敗したら元の設定に戻しておく（中途半端に片方の役割だけ変わらないように）
        std::wstring ignored;
        ApplyEndpoints(factory, processId, original, ignored);
        if (recorded) {
            RemovePending(exePath);
            Save();
        }
        reason = error;
        return false;
    }

    m_active[processId] = ActiveRedirect{ exePath, original, 1 };
    RouteLog(L"アプリの出力先を退避しました: %s（pid=%lu）→ %s",
        FileNameOf(exePath).empty() ? L"(不明)" : FileNameOf(exePath).c_str(),
        static_cast<unsigned long>(processId), m_targetName.c_str());
    return true;
}

void AudioRouteController::Restore(DWORD processId) {
    auto it = m_active.find(processId);
    if (it == m_active.end()) {
        return;
    }
    if (it->second.refCount > 1) {
        --it->second.refCount;
        return;
    }

    void* factory = EnsureFactory();
    std::wstring error;
    const bool restored = factory && ApplyEndpoints(factory, processId, it->second.original, error);
    if (restored) {
        RouteLog(L"アプリの出力先を元に戻しました: pid=%lu", static_cast<unsigned long>(processId));
        if (!it->second.exePath.empty()) {
            RemovePending(it->second.exePath);
        }
    } else {
        // 戻せなかった: 控えを残したままにして、次の起動やメニューから戻せるようにする
        RouteLog(L"アプリの出力先を元に戻せませんでした（pid=%lu）。控えは残します: %s",
            static_cast<unsigned long>(processId), error.c_str());
    }
    m_active.erase(it);
    Save();
}

int AudioRouteController::RestoreAll(std::wstring& report) {
    report.clear();
    int restored = 0;

    void* factory = EnsureFactory();
    if (!factory) {
        report = m_factoryReason;
        return 0;
    }

    // 1) この起動中に逃がした分
    std::vector<DWORD> processIds;
    processIds.reserve(m_active.size());
    for (auto const& pair : m_active) {
        processIds.push_back(pair.first);
    }
    for (DWORD processId : processIds) {
        auto it = m_active.find(processId);
        if (it == m_active.end()) {
            continue;
        }
        std::wstring error;
        if (ApplyEndpoints(factory, processId, it->second.original, error)) {
            ++restored;
            RouteLog(L"アプリの出力先を元に戻しました: pid=%lu", static_cast<unsigned long>(processId));
        } else {
            report += L"・" +
                      (it->second.exePath.empty() ? std::wstring(L"(不明なアプリ)")
                                                  : FileNameOf(it->second.exePath)) +
                      L" を戻せませんでした（" + error + L"）\n";
        }
        m_active.erase(it);
    }

    // 2) 前回の終了時に戻せなかった記録の分（その exe が動いていれば戻す）
    for (size_t i = 0; i < m_pending.size();) {
        const std::wstring path = m_pending[i].exePath;
        const DWORD processId = FindProcessIdForImagePath(path);
        if (processId == 0) {
            report += L"・" + FileNameOf(path) + L" は起動していないため、次回に戻します\n";
            ++i;
            continue;
        }
        std::wstring error;
        if (ApplyEndpoints(factory, processId, m_pending[i].original, error)) {
            ++restored;
            RouteLog(L"前回の記録から出力先を元に戻しました: %s（pid=%lu）",
                FileNameOf(path).c_str(), static_cast<unsigned long>(processId));
            m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        report += L"・" + FileNameOf(path) + L" を戻せませんでした（" + error + L"）\n";
        ++i;
    }

    Save();
    return restored;
}

bool AudioRouteController::IsRedirected(DWORD processId) const {
    return m_active.find(processId) != m_active.end();
}

bool AudioRouteController::IsAvailable() {
    return EnsureFactory() != nullptr && m_factoryAvailable;
}

// ---------------------------------------------------------------------------
// 設定ファイル（exe と同じフォルダーの mcv_settings.ini）
// ---------------------------------------------------------------------------

namespace {

std::wstring DefaultSettingsPath() {
    wchar_t modulePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    std::wstring path(modulePath, length);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return std::wstring(kSettingsFileName);
    }
    return path.substr(0, slash + 1) + kSettingsFileName;
}

std::wstring ReadSetting(
    wchar_t const* section, wchar_t const* key, std::wstring const& iniPath) {
    wchar_t buffer[1024]{};
    GetPrivateProfileStringW(
        section, key, L"", buffer, static_cast<DWORD>(_countof(buffer)), iniPath.c_str());
    return std::wstring(buffer);
}

} // namespace

void AudioRouteController::Load() {
    m_settingsPath = DefaultSettingsPath();
    if (m_settingsPath.empty()) {
        RouteLog(L"設定ファイルの場所が分かりませんでした（設定は保存しません）");
        return;
    }

    m_targetId = ReadSetting(kSettingsSection, L"destination", m_settingsPath);
    m_targetName = ReadSetting(kSettingsSection, L"destination_name", m_settingsPath);
    if (m_targetId.empty()) {
        m_targetName.clear();
    } else if (m_targetName.empty()) {
        m_targetName = m_targetId;
    }

    m_pending.clear();
    const int count =
        GetPrivateProfileIntW(kPendingSection, L"count", 0, m_settingsPath.c_str());
    for (int i = 0; i < count && i < kMaxPendingRecords; ++i) {
        const std::wstring keyBase = L"item" + std::to_wstring(i);
        const std::wstring path = ReadSetting(kPendingSection, (keyBase + L".path").c_str(), m_settingsPath);
        if (path.empty()) {
            continue;
        }
        PendingRecord record;
        record.exePath = path;
        record.original.console =
            ReadSetting(kPendingSection, (keyBase + L".console").c_str(), m_settingsPath);
        record.original.multimedia =
            ReadSetting(kPendingSection, (keyBase + L".multimedia").c_str(), m_settingsPath);
        m_pending.push_back(std::move(record));
    }

    RouteLog(L"設定を読みました: %s（退避先: %s / 戻せていない記録: %u 件）",
        m_settingsPath.c_str(),
        m_targetId.empty() ? L"なし" : m_targetName.c_str(),
        static_cast<unsigned>(m_pending.size()));
}

bool AudioRouteController::Save() const {
    if (m_settingsPath.empty()) {
        return false;
    }
    // WritePrivateProfileString はファイルが無いと何もしない環境があるので、先に作る。
    HANDLE file = CreateFileW(
        m_settingsPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
    }

    WritePrivateProfileStringW(kSettingsSection, L"destination", m_targetId.c_str(), m_settingsPath.c_str());
    WritePrivateProfileStringW(
        kSettingsSection, L"destination_name", m_targetName.c_str(), m_settingsPath.c_str());

    WritePrivateProfileStringW(
        kPendingSection, L"count",
        std::to_wstring(m_pending.size()).c_str(), m_settingsPath.c_str());
    for (size_t i = 0; i < m_pending.size(); ++i) {
        const std::wstring keyBase = L"item" + std::to_wstring(i);
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".path").c_str(),
            m_pending[i].exePath.c_str(), m_settingsPath.c_str());
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".console").c_str(),
            m_pending[i].original.console.c_str(), m_settingsPath.c_str());
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".multimedia").c_str(),
            m_pending[i].original.multimedia.c_str(), m_settingsPath.c_str());
    }
    // 減った分の古い項目を消す
    for (size_t i = m_pending.size(); i < m_pending.size() + kMaxPendingRecords; ++i) {
        const std::wstring keyBase = L"item" + std::to_wstring(i);
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".path").c_str(), nullptr, m_settingsPath.c_str());
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".console").c_str(), nullptr, m_settingsPath.c_str());
        WritePrivateProfileStringW(kPendingSection, (keyBase + L".multimedia").c_str(), nullptr, m_settingsPath.c_str());
    }

    return GetFileAttributesW(m_settingsPath.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void AudioRouteController::RemovePending(std::wstring const& exePath) {
    if (exePath.empty()) {
        return;
    }
    for (size_t i = 0; i < m_pending.size(); ++i) {
        if (EqualsNoCase(m_pending[i].exePath, exePath)) {
            m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

AudioRouteController::PendingRecord const* AudioRouteController::FindPending(
    std::wstring const& exePath) const {
    if (exePath.empty()) {
        return nullptr;
    }
    for (PendingRecord const& record : m_pending) {
        if (EqualsNoCase(record.exePath, exePath)) {
            return &record;
        }
    }
    return nullptr;
}

} // namespace mcv
