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
//   - 既知の IID で取得でき、その IID へ QueryInterface できることを確かめてから使う
//     （ランタイムクラス名と GetIids の一覧は診断ログ用。実機では想定と違う値が
//      返ることがあり、それだけで止めると退避自体が使えなくなるため本判定にはしない）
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
#include <map>

namespace mcv {

namespace {

constexpr wchar_t kSettingsFileName[] = L"mcv_settings.ini";
constexpr wchar_t kSettingsSection[] = L"audio_route";
constexpr wchar_t kPendingSection[] = L"audio_route_restore";
constexpr int kMaxPendingRecords = AudioRouteController::kPendingRecordLimit;
// 退避対象にする子孫プロセスの上限（暴走防止）
constexpr size_t kMaxRedirectProcesses = 64;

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

// その exe で動いているプロセス ID を全部返す（前回戻せなかった記録を戻すときに使う）。
std::vector<DWORD> FindProcessIdsForImagePath(std::wstring const& exePath) {
    std::vector<DWORD> found;
    if (exePath.empty()) {
        return found;
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return found;
    }
    const DWORD self = GetCurrentProcessId();
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == 0 || entry.th32ProcessID == self) {
                continue;
            }
            const std::wstring other = QueryProcessImagePath(entry.th32ProcessID);
            if (!other.empty() && EqualsNoCase(other, exePath)) {
                found.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

// 対象プロセスと、その子孫のうち同じ exe のもの（Chrome の Audio Service など、
// 実際に音を出している子プロセス）を集める。対象が先頭。
// exePath が取れていない場合は子孫を全部入れる（上限付き）。
std::vector<DWORD> CollectRedirectProcessIds(DWORD rootProcessId, std::wstring const& exePath) {
    std::vector<DWORD> result;
    result.push_back(rootProcessId);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return result;
    }
    std::map<DWORD, DWORD> parentOf;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            parentOf[entry.th32ProcessID] = entry.th32ParentProcessID;
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);

    const DWORD self = GetCurrentProcessId();
    for (auto const& pair : parentOf) {
        const DWORD processId = pair.first;
        if (processId == 0 || processId == rootProcessId || processId == self) {
            continue;
        }
        // 祖先をたどって対象に行き着くか（循環に備えて深さ制限付き）
        DWORD current = processId;
        bool descendant = false;
        for (int depth = 0; depth < 32; ++depth) {
            auto it = parentOf.find(current);
            if (it == parentOf.end() || it->second == 0 || it->second == current) {
                break;
            }
            if (it->second == rootProcessId) {
                descendant = true;
                break;
            }
            current = it->second;
        }
        if (!descendant) {
            continue;
        }
        if (!exePath.empty()) {
            const std::wstring other = QueryProcessImagePath(processId);
            if (other.empty() || !EqualsNoCase(other, exePath)) {
                continue;
            }
        }
        result.push_back(processId);
        if (result.size() >= kMaxRedirectProcesses) {
            break;
        }
    }
    return result;
}

bool IsProcessAlive(DWORD processId) {
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        // アクセス拒否なら生きているとみなす。存在しない場合だけ終了済み扱い。
        return GetLastError() != ERROR_INVALID_PARAMETER;
    }
    const DWORD wait = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return wait != WAIT_OBJECT_0;
}

std::wstring GuidText(GUID const& guid) {
    wchar_t buffer[64]{};
    swprintf_s(buffer, L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        static_cast<unsigned long>(guid.Data1), guid.Data2, guid.Data3,
        guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
        guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
    return buffer;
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

HRESULT SafeQueryInterface(::IUnknown* unknown, GUID const& iid, void** object) noexcept {
    __try {
        return unknown->QueryInterface(iid, object);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

// 取得できたオブジェクトが本当に想定したインターフェースか確かめる。
//
// 本判定は「既知の IID（21H2 / Downlevel のどちらか）で RoGetActivationFactory が成功し、
// その IID へ QueryInterface できること」。クラス名は RoGetActivationFactory に渡した
// 固定文字列で、IID は COM の契約そのものなので、ここが通れば vtable の並びは
// その IID の定義どおりとみなせる。
//
// ランタイムクラス名と GetIids の一覧は診断ログにだけ使う。実機では想定と違う値
// （空・別名・既知 IID を含まない一覧）が返ることがあり、昨夜まではそれを本判定に
// していたため、退避自体が無効化されて二重音になっていた。値が想定と違う場合は
// 警告ログを出して使い続ける（呼び出し自体は SEH で包んである）。
bool VerifyFactory(::IUnknown* unknown, GUID const& requestedIid) {
    if (!unknown) {
        return false;
    }
    auto* inspectable = static_cast<::IInspectable*>(unknown);

    // --- 診断情報（クラス名） ---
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
    const bool classNameMatches =
        SUCCEEDED(nameResult) && !className.empty() &&
        _wcsicmp(className.c_str(), kActivatableClass) == 0;

    // --- 診断情報（GetIids の一覧） ---
    ULONG count = 0;
    IID* iids = nullptr;
    const HRESULT iidsResult = SafeGetIids(inspectable, &count, &iids);
    bool knownIidListed = false;
    std::wstring iidListText;
    if (SUCCEEDED(iidsResult) && iids != nullptr) {
        for (ULONG i = 0; i < count; ++i) {
            if (IsEqualGUID(iids[i], kIidFor21H2) || IsEqualGUID(iids[i], kIidForDownlevel)) {
                knownIidListed = true;
            }
            if (i < 8) {
                if (!iidListText.empty()) {
                    iidListText += L" ";
                }
                iidListText += GuidText(iids[i]);
            }
        }
        if (count > 8) {
            iidListText += L" …";
        }
    }
    if (iids != nullptr) {
        CoTaskMemFree(iids);
    }

    RouteLog(
        L"AudioPolicyConfig の診断: クラス名=%s（%s）/ GetIids=%lu 件（%s）%s / 要求 IID=%s",
        className.empty() ? L"(空)" : className.c_str(),
        HresultText(nameResult).c_str(),
        static_cast<unsigned long>(SUCCEEDED(iidsResult) ? count : 0),
        HresultText(iidsResult).c_str(),
        iidListText.empty() ? L"" : (L" [" + iidListText + L"]").c_str(),
        GuidText(requestedIid).c_str());

    // --- 本判定（既知 IID への QueryInterface） ---
    if (!IsEqualGUID(requestedIid, kIidFor21H2) &&
        !IsEqualGUID(requestedIid, kIidForDownlevel)) {
        RouteLog(L"要求 IID が既知のものではないため、出力先は切り替えません");
        return false;
    }
    void* queried = nullptr;
    const HRESULT qiResult = SafeQueryInterface(unknown, requestedIid, &queried);
    if (queried) {
        static_cast<::IUnknown*>(queried)->Release();
    }
    if (FAILED(qiResult) || !queried) {
        RouteLog(
            L"既知の IID へ QueryInterface できませんでした（%s）。出力先は切り替えません",
            HresultText(qiResult).c_str());
        return false;
    }
    void* inspectableQueried = nullptr;
    const HRESULT inspectableResult =
        SafeQueryInterface(unknown, __uuidof(IInspectable), &inspectableQueried);
    if (inspectableQueried) {
        static_cast<::IUnknown*>(inspectableQueried)->Release();
    }
    if (FAILED(inspectableResult) || !inspectableQueried) {
        RouteLog(
            L"IInspectable へ QueryInterface できませんでした（%s）。出力先は切り替えません",
            HresultText(inspectableResult).c_str());
        return false;
    }

    if (!classNameMatches || !knownIidListed) {
        RouteLog(
            L"診断情報は想定と違いますが、既知の IID で取得・確認できたため出力先の切り替えを使います");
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

    if (!VerifyFactory(unknown.get(), iid)) {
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

bool AudioRouteController::ApplyGroupTarget(
    void* factory, ActiveRedirect const& group, std::vector<ProcessRedirect>& failed) {
    failed.clear();
    Endpoints target;
    target.console = m_targetId;
    target.multimedia = m_targetId;

    bool anyApplied = false;
    for (ProcessRedirect const& process : group.processes) {
        if (!IsProcessAlive(process.processId)) {
            continue; // 終了済みは対象外（成功にも失敗にも数えない）
        }
        std::wstring error;
        bool applied = ApplyEndpoints(factory, process.processId, target, error);
        if (applied) {
            // 読み戻して、本当に退避先になっているか確かめる（空振りの検知）。
            Endpoints readBack;
            std::wstring readError;
            if (!ReadEndpoints(factory, process.processId, readBack, readError)) {
                RouteLog(L"退避の読み戻し確認ができませんでした（pid=%lu）: %s",
                    static_cast<unsigned long>(process.processId), readError.c_str());
            } else if (readBack.console == target.console &&
                       readBack.multimedia == target.multimedia) {
                // 確認できた
            } else if (readBack.console.empty() && readBack.multimedia.empty()) {
                // 音声セッションがまだ無いプロセスでは指定が読めないことがある。
                // Set 自体は成功しているので、未確認として通す。
                RouteLog(L"退避を指定しましたが読み戻しでは未確認です（pid=%lu、セッション未作成の可能性）",
                    static_cast<unsigned long>(process.processId));
            } else {
                RouteLog(
                    L"退避したはずの出力先が読み戻しと合いません（pid=%lu）: console=%s / multimedia=%s",
                    static_cast<unsigned long>(process.processId),
                    readBack.console.empty() ? L"(既定)" : readBack.console.c_str(),
                    readBack.multimedia.empty() ? L"(既定)" : readBack.multimedia.c_str());
                applied = false;
            }
        }
        if (applied) {
            anyApplied = true;
        } else {
            // 中途半端に片方の役割だけ変わらないよう、そのプロセスだけ元へ戻す。
            std::wstring ignored;
            ApplyEndpoints(factory, process.processId, process.original, ignored);
            failed.push_back(process);
            RouteLog(L"出力先を退避できませんでした（pid=%lu）: %s",
                static_cast<unsigned long>(process.processId),
                error.empty() ? L"読み戻し確認で不一致" : error.c_str());
        }
    }
    return anyApplied;
}

bool AudioRouteController::RestoreGroup(
    void* factory, ActiveRedirect const& group, std::vector<ProcessRedirect>& failed) {
    failed.clear();
    bool anyRestored = false;
    for (ProcessRedirect const& process : group.processes) {
        if (!IsProcessAlive(process.processId)) {
            anyRestored = true; // 終了済みは戻す相手がいないので戻せた扱い
            continue;
        }
        std::wstring error;
        if (ApplyEndpoints(factory, process.processId, process.original, error)) {
            anyRestored = true;
        } else {
            failed.push_back(process);
            RouteLog(L"出力先を元に戻せませんでした（pid=%lu）: %s",
                static_cast<unsigned long>(process.processId), error.c_str());
        }
    }
    return anyRestored && failed.empty();
}

void AudioRouteController::AddNewProcesses(
    void* factory, ActiveRedirect& group, DWORD rootProcessId) {
    if (!factory || !IsTargetEnabled()) {
        return;
    }
    const std::vector<DWORD> current = CollectRedirectProcessIds(rootProcessId, group.exePath);
    std::vector<ProcessRedirect> added;
    for (DWORD processId : current) {
        bool known = false;
        for (ProcessRedirect const& process : group.processes) {
            if (process.processId == processId) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        Endpoints original;
        std::wstring error;
        if (!ReadEndpoints(factory, processId, original, error)) {
            RouteLog(L"後から増えたプロセスの元の出力先が分からないため退避しません（pid=%lu）: %s",
                static_cast<unsigned long>(processId), error.c_str());
            continue;
        }
        // すでに退避先を向いている場合は、前回の退避の残りとみなして既定を元の値にする
        // （退避先そのものを「元の出力先」として覚えて戻らなくなるのを防ぐ）。
        if (original.console == m_targetId && original.multimedia == m_targetId) {
            original = Endpoints{};
        }
        added.push_back(ProcessRedirect{ processId, original });
    }
    if (added.empty()) {
        return;
    }

    // 途中で落ちても次回に戻せるよう、先に控えを残す。
    if (!group.exePath.empty()) {
        std::vector<PendingRecord> records = PendingFor(group.exePath);
        for (ProcessRedirect const& process : added) {
            records.push_back(PendingRecord{ group.exePath, process.original });
        }
        ReplacePending(group.exePath, std::move(records));
        Save();
    }

    ActiveRedirect trial;
    trial.exePath = group.exePath;
    trial.processes = added;
    std::vector<ProcessRedirect> failed;
    ApplyGroupTarget(factory, trial, failed);

    std::vector<ProcessRedirect> succeeded;
    for (ProcessRedirect const& process : added) {
        bool isFailed = false;
        for (ProcessRedirect const& failure : failed) {
            if (failure.processId == process.processId) {
                isFailed = true;
                break;
            }
        }
        if (!isFailed && IsProcessAlive(process.processId)) {
            succeeded.push_back(process);
            group.processes.push_back(process);
        }
    }
    if (!group.exePath.empty() && !failed.empty()) {
        // 失敗した分の控えは不要なので、成功した分だけに絞り直す。
        std::vector<PendingRecord> records;
        for (ProcessRedirect const& process : group.processes) {
            records.push_back(PendingRecord{ group.exePath, process.original });
        }
        ReplacePending(group.exePath, std::move(records));
        Save();
    }
    if (!succeeded.empty()) {
        RouteLog(L"後から増えた %u プロセスも出力先を退避しました: %s",
            static_cast<unsigned>(succeeded.size()),
            group.exePath.empty() ? L"(不明)" : FileNameOf(group.exePath).c_str());
    }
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

    if (m_active.empty()) {
        return saved;
    }
    void* factory = EnsureFactory();
    if (!factory) {
        return saved;
    }

    // 同じグループを共有する別ウィンドウ分を重複して処理しない。
    std::vector<std::shared_ptr<ActiveRedirect>> groups;
    for (auto const& pair : m_active) {
        bool seen = false;
        for (auto const& group : groups) {
            if (group == pair.second) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            groups.push_back(pair.second);
        }
    }

    for (auto const& group : groups) {
        if (!m_targetId.empty()) {
            // 退避先の変更を、すでに逃がしている全プロセスへすぐ反映する。
            std::vector<ProcessRedirect> failed;
            ApplyGroupTarget(factory, *group, failed);
            continue;
        }
        // 無効にした: 元へ戻し、戻せたグループだけ記録を消す。
        std::vector<ProcessRedirect> failed;
        if (RestoreGroup(factory, *group, failed)) {
            if (!group->exePath.empty()) {
                RemovePending(group->exePath);
            }
            for (auto it = m_active.begin(); it != m_active.end();) {
                if (it->second == group) {
                    it = m_active.erase(it);
                } else {
                    ++it;
                }
            }
        } else if (!group->exePath.empty()) {
            std::vector<PendingRecord> records;
            for (ProcessRedirect const& process : failed) {
                records.push_back(PendingRecord{ group->exePath, process.original });
            }
            ReplacePending(group->exePath, std::move(records));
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

    void* factory = EnsureFactory();
    if (!factory) {
        reason = m_factoryReason;
        return false;
    }

    const std::wstring exePath = QueryProcessImagePath(processId);

    // 同じウィンドウ／同じ exe の別ウィンドウは、同じグループを共有する。
    auto existing = m_active.find(processId);
    if (existing == m_active.end() && !exePath.empty()) {
        for (auto const& pair : m_active) {
            if (!pair.second->exePath.empty() && EqualsNoCase(pair.second->exePath, exePath)) {
                existing = m_active.find(pair.first);
                break;
            }
        }
    }
    if (existing != m_active.end()) {
        // 後から増えた子プロセス（音声サービス等）があれば取り込んでから数える。
        AddNewProcesses(factory, *existing->second, processId);
        ++existing->second->refCount;
        m_active[processId] = existing->second;
        return true;
    }

    // 対象＋同じ exe の子孫プロセス（実際に音を出している子プロセスを含む）
    const std::vector<DWORD> processIds = CollectRedirectProcessIds(processId, exePath);

    // 前回の終了時に戻せずに残った記録があれば、そちらを「元の出力先」として使う
    // （退避先を元の値として覚えてしまい、OFF にしても戻らなくなるのを防ぐ）。
    const std::vector<PendingRecord> pending = PendingFor(exePath);
    const bool hadPending = !pending.empty();
    if (hadPending) {
        RouteLog(L"前回の記録から元の出力先を使います: %s（%u 件）",
            FileNameOf(exePath).c_str(), static_cast<unsigned>(pending.size()));
    }

    auto group = std::make_shared<ActiveRedirect>();
    group->exePath = exePath;
    for (size_t i = 0; i < processIds.size(); ++i) {
        const DWORD targetPid = processIds[i];
        Endpoints original;
        if (i < pending.size()) {
            original = pending[i].original;
        } else {
            std::wstring readError;
            if (!ReadEndpoints(factory, targetPid, original, readError)) {
                if (targetPid == processId) {
                    reason = readError;
                    RouteLog(L"元の出力先が分からないため、退避しません（pid=%lu）: %s",
                        static_cast<unsigned long>(targetPid), reason.c_str());
                    return false;
                }
                RouteLog(L"子プロセスの元の出力先が分からないため、その分は退避しません（pid=%lu）: %s",
                    static_cast<unsigned long>(targetPid), readError.c_str());
                continue;
            }
            if (hadPending && original.console == m_targetId &&
                original.multimedia == m_targetId) {
                // 前回の退避の残りを向いている分は、記録側の元の値を使う。
                original = pending.front().original;
            }
        }
        group->processes.push_back(ProcessRedirect{ targetPid, original });
    }
    if (group->processes.empty()) {
        reason = L"退避できるプロセスがありませんでした";
        return false;
    }

    // 途中で落ちても次回に戻せるように、先に控えを残す（プロセスごと）。
    if (!exePath.empty()) {
        std::vector<PendingRecord> records;
        for (ProcessRedirect const& process : group->processes) {
            records.push_back(PendingRecord{ exePath, process.original });
        }
        ReplacePending(exePath, std::move(records));
        Save();
    }

    std::vector<ProcessRedirect> failed;
    const bool applied = ApplyGroupTarget(factory, *group, failed);
    if (!applied) {
        if (!exePath.empty() && !hadPending) {
            RemovePending(exePath);
            Save();
        }
        reason = L"出力先を変更できませんでした（詳しくは [MCV/audio] のログ）";
        return false;
    }
    if (!failed.empty()) {
        // 成功した分だけをグループに残し、控えもその分だけにする。
        std::vector<ProcessRedirect> succeeded;
        for (ProcessRedirect const& process : group->processes) {
            bool isFailed = false;
            for (ProcessRedirect const& failure : failed) {
                if (failure.processId == process.processId) {
                    isFailed = true;
                    break;
                }
            }
            if (!isFailed) {
                succeeded.push_back(process);
            }
        }
        group->processes = succeeded;
        if (!exePath.empty()) {
            std::vector<PendingRecord> records;
            for (ProcessRedirect const& process : group->processes) {
                records.push_back(PendingRecord{ exePath, process.original });
            }
            ReplacePending(exePath, std::move(records));
            Save();
        }
        RouteLog(L"一部のプロセスだけ出力先を退避できませんでした（%u / %u 件）",
            static_cast<unsigned>(failed.size()),
            static_cast<unsigned>(failed.size() + group->processes.size()));
    }

    m_active[processId] = group;
    RouteLog(L"アプリの出力先を退避しました: %s（pid=%lu ほか全 %u プロセス）→ %s",
        FileNameOf(exePath).empty() ? L"(不明)" : FileNameOf(exePath).c_str(),
        static_cast<unsigned long>(processId),
        static_cast<unsigned>(group->processes.size()), m_targetName.c_str());
    return true;
}

void AudioRouteController::Restore(DWORD processId) {
    auto it = m_active.find(processId);
    if (it == m_active.end()) {
        return;
    }
    std::shared_ptr<ActiveRedirect> group = it->second;
    m_active.erase(it);
    if (group->refCount > 1) {
        --group->refCount;
        return;
    }

    void* factory = EnsureFactory();
    std::vector<ProcessRedirect> failed;
    const bool restored = factory && RestoreGroup(factory, *group, failed);
    // 同じグループを共有していた別ウィンドウ分の印も消す。
    for (auto alias = m_active.begin(); alias != m_active.end();) {
        if (alias->second == group) {
            alias = m_active.erase(alias);
        } else {
            ++alias;
        }
    }
    if (restored) {
        RouteLog(L"アプリの出力先を元に戻しました: %s（全 %u プロセス）",
            group->exePath.empty() ? L"(不明)" : FileNameOf(group->exePath).c_str(),
            static_cast<unsigned>(group->processes.size()));
        if (!group->exePath.empty()) {
            RemovePending(group->exePath);
        }
    } else {
        // 戻せなかった分だけ控えを残し、次の起動やメニューから戻せるようにする。
        RouteLog(L"アプリの出力先を元に戻せませんでした（%u プロセス）。控えは残します",
            static_cast<unsigned>(failed.size()));
        if (!group->exePath.empty() && !failed.empty()) {
            std::vector<PendingRecord> records;
            for (ProcessRedirect const& process : failed) {
                records.push_back(PendingRecord{ group->exePath, process.original });
            }
            ReplacePending(group->exePath, std::move(records));
        }
    }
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

    // 1) この起動中に逃がした分（グループごと）
    std::vector<std::shared_ptr<ActiveRedirect>> groups;
    for (auto const& pair : m_active) {
        bool seen = false;
        for (auto const& group : groups) {
            if (group == pair.second) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            groups.push_back(pair.second);
        }
    }
    m_active.clear();

    std::vector<std::wstring> attemptedExePaths;
    for (auto const& group : groups) {
        if (!group->exePath.empty()) {
            attemptedExePaths.push_back(group->exePath);
        }
        std::vector<ProcessRedirect> failed;
        if (RestoreGroup(factory, *group, failed)) {
            ++restored;
            RouteLog(L"アプリの出力先を元に戻しました: %s（全 %u プロセス）",
                group->exePath.empty() ? L"(不明)" : FileNameOf(group->exePath).c_str(),
                static_cast<unsigned>(group->processes.size()));
            if (!group->exePath.empty()) {
                RemovePending(group->exePath);
            }
        } else {
            report += L"・" +
                      (group->exePath.empty() ? std::wstring(L"(不明なアプリ)")
                                              : FileNameOf(group->exePath)) +
                      L" を戻せませんでした（" + std::to_wstring(failed.size()) +
                      L" プロセス分）\n";
            if (!group->exePath.empty()) {
                std::vector<PendingRecord> records;
                for (ProcessRedirect const& process : failed) {
                    records.push_back(PendingRecord{ group->exePath, process.original });
                }
                ReplacePending(group->exePath, std::move(records));
            }
        }
    }

    // 2) 前回の終了時に戻せなかった記録の分（その exe が動いていれば戻す）。
    //    同じ exe の記録が複数ある場合は、別々のプロセスへ 1 件ずつ適用する。
    std::vector<PendingRecord> remaining;
    std::map<std::wstring, size_t> usedProcessCount;
    std::map<std::wstring, std::vector<DWORD>> processIdsByExe;
    for (PendingRecord const& record : m_pending) {
        bool attempted = false;
        for (std::wstring const& path : attemptedExePaths) {
            if (EqualsNoCase(path, record.exePath)) {
                attempted = true;
                break;
            }
        }
        if (attempted) {
            remaining.push_back(record); // 1) で処理済み（失敗分は控えとして残す）
            continue;
        }
        auto idsIt = processIdsByExe.find(record.exePath);
        if (idsIt == processIdsByExe.end()) {
            idsIt = processIdsByExe
                        .emplace(record.exePath, FindProcessIdsForImagePath(record.exePath))
                        .first;
        }
        const size_t index = usedProcessCount[record.exePath]++;
        if (index >= idsIt->second.size()) {
            if (index == 0) {
                report += L"・" + FileNameOf(record.exePath) +
                          L" は起動していないため、次回に戻します\n";
            }
            remaining.push_back(record);
            continue;
        }
        const DWORD targetPid = idsIt->second[index];
        std::wstring error;
        if (ApplyEndpoints(factory, targetPid, record.original, error)) {
            ++restored;
            RouteLog(L"前回の記録から出力先を元に戻しました: %s（pid=%lu）",
                FileNameOf(record.exePath).c_str(),
                static_cast<unsigned long>(targetPid));
        } else {
            report += L"・" + FileNameOf(record.exePath) + L" を戻せませんでした（" +
                      error + L"）\n";
            remaining.push_back(record);
        }
    }
    m_pending = std::move(remaining);

    Save();
    return restored;
}

bool AudioRouteController::IsRedirected(DWORD processId) const {
    return m_active.find(processId) != m_active.end();
}

int AudioRouteController::ActiveCount() const {
    int count = 0;
    std::vector<ActiveRedirect const*> seen;
    for (auto const& pair : m_active) {
        bool known = false;
        for (ActiveRedirect const* group : seen) {
            if (group == pair.second.get()) {
                known = true;
                break;
            }
        }
        if (!known) {
            seen.push_back(pair.second.get());
            ++count;
        }
    }
    return count;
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
    for (size_t i = m_pending.size(); i < static_cast<size_t>(kMaxPendingRecords); ++i) {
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
    std::vector<PendingRecord> remaining;
    for (PendingRecord const& record : m_pending) {
        if (!EqualsNoCase(record.exePath, exePath)) {
            remaining.push_back(record);
        }
    }
    m_pending = std::move(remaining);
}

std::vector<AudioRouteController::PendingRecord> AudioRouteController::PendingFor(
    std::wstring const& exePath) const {
    std::vector<PendingRecord> records;
    if (exePath.empty()) {
        return records;
    }
    for (PendingRecord const& record : m_pending) {
        if (EqualsNoCase(record.exePath, exePath)) {
            records.push_back(record);
        }
    }
    return records;
}

void AudioRouteController::ReplacePending(
    std::wstring const& exePath, std::vector<PendingRecord> records) {
    if (exePath.empty()) {
        return;
    }
    RemovePending(exePath);
    for (PendingRecord& record : records) {
        m_pending.push_back(std::move(record));
    }
    while (static_cast<int>(m_pending.size()) > kMaxPendingRecords) {
        RouteLog(L"戻せていない記録が上限を超えたため、古い記録を捨てます: %s",
            FileNameOf(m_pending.front().exePath).c_str());
        m_pending.erase(m_pending.begin());
    }
}

} // namespace mcv
