// MultiCapView (MCV) - メインウィンドウとアプリケーション実装
#include "App.h"
#include "CaptureSource.h"
#include "VideoDeviceSource.h"
#include "WindowPicker.h"

#include <commctrl.h> // TRACKBAR_CLASSW（音量スライダー）
#include <windowsx.h>

#include <cstring> // memcpy（ImGui の入力欄のバッファ）
#include <cstdio>  // snprintf（アップデートの進捗表示）

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

// imgui_impl_win32.h では WndProcHandler の宣言が #if 0 で無効化されている
// （<windows.h> への依存を持ち込まないための仕様）。ヘッダーの指示通り、
// 呼び出し側で前方宣言する。
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace mcv {

namespace {

constexpr wchar_t kWindowClassName[] = L"MultiCapViewMainWindow";
// 単一インスタンス制御用の名前付き Mutex（同じセッション内だけ。Local\ が既定）。
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\MultiCapView.SingleInstance";
constexpr UINT kCommandAddSource = 1001;          // メニュー「ウィンドウを追加...」
constexpr UINT kCommandClearSources = 1002;
constexpr UINT kCommandExit = 1003;
constexpr UINT kCommandRemoveSelected = 1004;
constexpr UINT kCommandAddCaptureDevice = 1005;   // メニュー「キャプチャデバイスを追加...」
constexpr UINT kCommandAddSourceDialog = 1006;    // 右クリック「ソース追加...」（ソースプロパティを開く）
constexpr UINT kCommandAddMonitor = 1007;         // メニュー「画面全体を追加...」
constexpr UINT kCommandAddText = 1008;            // メニュー「字幕を追加...」
// ソースを右クリックしたときのメニュー
constexpr UINT kCommandSourceProperties = 1101;
constexpr UINT kCommandResetCrop = 1102;
constexpr UINT kCommandRemoveSource = 1105;
constexpr UINT kCommandSourceVolume = 1106; // 「ボリューム...」
constexpr UINT kCommandFitCanvas = 1107;    // 「キャンバスに合わせる」（トグル）
constexpr UINT kCommandSourceFront = 1108;  // 「順序 → 最前面へ」
constexpr UINT kCommandSourceUp = 1109;     // 「順序 → 一つ上へ」
constexpr UINT kCommandSourceDown = 1110;   // 「順序 → 一つ下へ」
constexpr UINT kCommandSourceBack = 1111;   // 「順序 → 最背面へ」
constexpr UINT kCommandSourceReconnect = 1112; // 「再接続を試す」（待機中のみ）
// 表示メニュー
constexpr UINT kCommandWindowFullscreen = 1301;
constexpr UINT kCommandMenuBarVisible = 1302; // 「メニューバーを表示」（トグル）
// 音声メニュー（二重音防止の出力退避先）
constexpr UINT kCommandAudioRouteNone = 1400;        // 「なし（無効）」
constexpr UINT kCommandAudioRouteRestoreAll = 1401;  // 「退避中の出力先をすべて元に戻す」
constexpr UINT kCommandAudioRouteDeviceBase = 1410;  // ここから接続中の再生デバイス
constexpr UINT kMaxAudioRouteDevices = 32;
// ソースプロパティの窓の中のコントロール（OK / キャンセルは IDOK / IDCANCEL を使う）
// スケーリングの補間モード（5 種類・連番で CheckMenuRadioItem に使う）
constexpr UINT kCommandScaleNearest = 1201;
constexpr UINT kCommandScaleBilinear = 1202;
constexpr UINT kCommandScaleBicubic = 1203;
constexpr UINT kCommandScaleLanczos3 = 1204;
constexpr UINT kCommandScaleNisSharpen = 1205;

// メニューバー「プロファイル」
constexpr UINT kCommandProfileSaveAs = 1500;     // 「名前を付けて保存...」
constexpr UINT kCommandProfileApplyBase = 1510;  // ここから保存済みプロファイル（クリックで切り替え）
constexpr UINT kCommandProfileDeleteBase = 1540; // ここから「プロファイルを削除」のサブメニュー
// 一覧に並べる上限（コマンド ID が重ならない範囲に収める）
constexpr size_t kMaxProfileMenuItems = 30;

// メニューバー「ヘルプ」
constexpr UINT kCommandCheckUpdate = 1601; // 「アップデートを確認...」

// モーダルループ（メニュー操作中・ウィンドウの移動／リサイズ中）の描画用タイマー。
// その間はメインループの Render() が回らないので、タイマーで描き続けて映像を止めない。
constexpr UINT_PTR kModalRenderTimerId = 1;
// USER_TIMER_MINIMUM（10ms）以上にする（それより短い値は OS が切り上げる）。
constexpr UINT kModalRenderIntervalMs = 16;

// 待機中のソース（未起動ウィンドウ・未接続デバイス）を探し直すタイマー。
// メニュー操作やドラッグの邪魔をしないよう、1.75 秒に 1 回だけ軽く見回す。
constexpr UINT_PTR kWaitingTimerId = 2;
constexpr UINT kWaitingIntervalMs = 1750;
// 「相手は見つかったけれど開けなかった」ときの、次の挑戦までの間隔。
constexpr uint64_t kWaitingRetryDelayMs = 5000;

// Render() の再入防止用。フレームの途中で WM_SIZE / WM_PAINT / WM_TIMER が配送されて
// Render() が入れ子で呼ばれることがあるため、内側の呼び出しは即 return する。
// 早期 return がいくつもあるので、スコープを抜けたら必ず false に戻るようにする。
class RenderGuard {
public:
    explicit RenderGuard(bool& flag) noexcept : m_flag(flag) { m_flag = true; }
    ~RenderGuard() { m_flag = false; }

    RenderGuard(RenderGuard const&) = delete;
    RenderGuard& operator=(RenderGuard const&) = delete;

private:
    bool& m_flag;
};

constexpr float kBorderThickness = 1.5f;
constexpr float kCropEdgeBand = 10.0f; // Alt + ドラッグで辺を掴む範囲（ピクセル）
constexpr float kMinCropSpan = 0.05f;  // クロップ後の最小の幅・高さ（テクスチャ比）
// キャンバスからはみ出して配置できるが、最低これだけはウィンドウ内に残す
// （完全に外へ出て掴めなくなるのを防ぐ）。
constexpr float kKeepVisiblePx = 24.0f;
// ドラッグ中にこの距離（ピクセル・DPI スケール）以内へ近づいたら吸着する。
constexpr float kSnapDistancePx = 10.0f;

// Alt + ドラッグで掴む辺
constexpr int kCropLeft = 1 << 0;
constexpr int kCropRight = 1 << 1;
constexpr int kCropTop = 1 << 2;
constexpr int kCropBottom = 1 << 3;

// マウス位置から「どの辺を掴んでいるか」に合わせたカーソルを返す。
HCURSOR CropEdgeCursor(int mask) {
    const bool horizontal = (mask & (kCropLeft | kCropRight)) != 0;
    const bool vertical = (mask & (kCropTop | kCropBottom)) != 0;
    if (horizontal && vertical) {
        const bool topLeftOrBottomRight =
            ((mask & kCropLeft) && (mask & kCropTop)) ||
            ((mask & kCropRight) && (mask & kCropBottom));
        return LoadCursorW(nullptr, topLeftOrBottomRight ? IDC_SIZENWSE : IDC_SIZENESW);
    }
    if (horizontal) {
        return LoadCursorW(nullptr, IDC_SIZEWE);
    }
    return LoadCursorW(nullptr, IDC_SIZENS);
}

void DrawRectOutline(Renderer& renderer, RectF const& box, float const color[4]) {
    const float l = box.left;
    const float t = box.top;
    const float r = box.right;
    const float b = box.bottom;
    const float d = kBorderThickness;
    renderer.DrawSolid(MakeRect(l, t, r, t + d), color);
    renderer.DrawSolid(MakeRect(l, b - d, r, b), color);
    renderer.DrawSolid(MakeRect(l, t + d, l + d, b - d), color);
    renderer.DrawSolid(MakeRect(r - d, t + d, r, b - d), color);
}

// 補間モードのメニュー項目（メニューバーと右クリックメニューで共用）
void AppendScaleModeItems(HMENU menu) {
    AppendMenuW(menu, MF_STRING, kCommandScaleNearest, L"ニアレストネイバー（ドット絵向け）");
    AppendMenuW(menu, MF_STRING, kCommandScaleBilinear, L"バイリニア（標準・軽量）");
    AppendMenuW(menu, MF_STRING, kCommandScaleBicubic, L"バイキュービック（滑らか）");
    AppendMenuW(menu, MF_STRING, kCommandScaleLanczos3, L"ランツォシュ-3（高精細）");
    AppendMenuW(menu, MF_STRING, kCommandScaleNisSharpen, L"NIS風シャープニング（輪郭強調）");
}

UINT ScaleCommandFor(ScaleMode mode) {
    switch (mode) {
    case ScaleMode::NearestNeighbor:
        return kCommandScaleNearest;
    case ScaleMode::Bicubic:
        return kCommandScaleBicubic;
    case ScaleMode::Lanczos3:
        return kCommandScaleLanczos3;
    case ScaleMode::NisSharpen:
        return kCommandScaleNisSharpen;
    case ScaleMode::Bilinear:
    default:
        return kCommandScaleBilinear;
    }
}

// タイトルバーに出す短い名前
wchar_t const* ScaleModeShortLabel(ScaleMode mode) {
    switch (mode) {
    case ScaleMode::NearestNeighbor:
        return L"ニアレスト";
    case ScaleMode::Bicubic:
        return L"バイキュービック";
    case ScaleMode::Lanczos3:
        return L"ランツォシュ-3";
    case ScaleMode::NisSharpen:
        return L"NIS風シャープ";
    case ScaleMode::Bilinear:
    default:
        return L"バイリニア";
    }
}

std::wstring TruncateMenuText(std::wstring const& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength - 1) + L"…";
}

// リリースノートの抜粋（長いとパネルに入りきらないので、先頭だけを出す）。
std::wstring ExcerptText(std::wstring const& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength) + L"\n…（以下略）";
}

// ImGui の表示用に UTF-8 へ変換する。
std::string WideToUtf8(std::wstring const& text) {
    if (text.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length, nullptr, nullptr);
    return result;
}

// ImGui の入力欄（UTF-8）の文字列をワイド文字列へ変換する。
std::wstring Utf8ToWide(std::string const& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

// UTF-8 の文字列を固定長のバッファへコピーする（ImGui の入力欄用。あふれたら切る）。
void CopyUtf8ToBuffer(std::string const& text, char* buffer, size_t bufferSize) {
    if (buffer == nullptr || bufferSize == 0) {
        return;
    }
    const size_t count = (std::min)(text.size(), bufferSize - 1);
    if (count > 0) {
        std::memcpy(buffer, text.data(), count);
    }
    buffer[count] = '\0';
}

// 字幕のフォント選択コンボに並べる候補（このほかは「フォント名」の欄に直接入力できる）。
char const* const kFontChoices[] = {
    "Meiryo",
    "Yu Gothic UI",
    "Yu Gothic",
    "MS PGothic",
    "MS Gothic",
    "BIZ UDPGothic",
    "BIZ UDGothic",
    "Segoe UI",
    "Arial",
    "Noto Sans JP",
};

// ソースの矩形（正規化座標）はキャンバスの外にはみ出してよいが、
// 最低 kKeepVisiblePx はウィンドウ内に残す（全部外へ出て掴めなくなるのを防ぐ）。
void ClampSourceRectToCanvas(
    float& x,
    float& y,
    float& w,
    float& h,
    float clientWidth,
    float clientHeight) {
    const float clientW = (std::max)(clientWidth, 1.0f);
    const float clientH = (std::max)(clientHeight, 1.0f);
    const float spanW = (std::max)(w, 0.0001f);
    const float spanH = (std::max)(h, 0.0001f);
    const float keepX = (std::min)(spanW, kKeepVisiblePx / clientW);
    const float keepY = (std::min)(spanH, kKeepVisiblePx / clientH);
    // keepX <= 0.5 ではないが、lo <= 0 <= hi になるので std::clamp の前提は満たす。
    x = std::clamp(x, -(spanW - keepX), 1.0f - keepX);
    y = std::clamp(y, -(spanH - keepY), 1.0f - keepY);
}

// 2 辺（nearEdge / farEdge）のどちらかが、いちばん近い線に吸着する量を返す。
bool FindSnapShift(
    float nearEdge,
    float farEdge,
    std::vector<float> const& edges,
    float tolerance,
    float& shift) {
    bool found = false;
    float best = tolerance;
    float bestShift = 0.0f;
    for (float edge : edges) {
        const float nearDelta = edge - nearEdge;
        if (std::fabs(nearDelta) <= best) {
            best = std::fabs(nearDelta);
            bestShift = nearDelta;
            found = true;
        }
        const float farDelta = edge - farEdge;
        if (std::fabs(farDelta) <= best) {
            best = std::fabs(farDelta);
            bestShift = farDelta;
            found = true;
        }
    }
    if (found) {
        shift = bestShift;
    }
    return found;
}

// 1 辺だけを線に吸着させる（リサイズで掴んでいる辺用）。
float SnapEdgeValue(float value, std::vector<float> const& edges, float tolerance) {
    float shift = 0.0f;
    if (FindSnapShift(value, value, edges, tolerance, shift)) {
        return value + shift;
    }
    return value;
}

// 大文字・小文字を無視して比べるための小文字化（録音デバイス名の照合に使う）。
std::wstring LowercaseCopy(std::wstring const& text) {
    std::wstring lowered = text;
    if (!lowered.empty()) {
        ::CharLowerBuffW(lowered.data(), static_cast<DWORD>(lowered.size()));
    }
    return lowered;
}

// 大文字・小文字を無視して同じ文字列か（ウィンドウの実行ファイル名・タイトルの照合に使う）。
bool SameTextNoCase(std::wstring const& left, std::wstring const& right) {
    if (left.empty() || right.empty()) {
        return false;
    }
    return LowercaseCopy(left) == LowercaseCopy(right);
}

// Win32 のメニューに出す文字列のエスケープ（& はアクセラレータ記号なので二重にする）。
std::wstring EscapeMenuText(std::wstring const& text) {
    std::wstring escaped;
    escaped.reserve(text.size() + 8);
    for (wchar_t ch : text) {
        if (ch == L'&') {
            escaped.append(L"&&");
        } else if (ch == L'\t' || ch == L'\r' || ch == L'\n') {
            escaped.push_back(L' ');
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

// 保存した手がかり（実行ファイル名＋タイトル → 実行ファイル名 → タイトル）に合う
// ウィンドウの行を探す。見つからなければ -1。
//
// 候補が複数あるときは、どれか 1 つを勝手に選ばずに -1 を返す。
// 同じアプリのウィンドウが複数ある状態で「実行ファイル名だけ」で先頭に繋ぐと、
// 映したくないウィンドウ（別のタブ・別の文書など）が配信画面に映る事故になるため。
// その場合は待機のままにし、候補が 1 つに絞れたとき（相手を閉じた・タイトルが
// 一致したとき）に繋ぎ直すか、ソースプロパティで選び直してもらう。
int FindWindowRowFor(
    std::vector<WindowEntry> const& windows,
    std::wstring const& exe,
    std::wstring const& title) {
    int exact = -1;
    int exactCount = 0;
    int byExe = -1;
    int byExeCount = 0;
    int byTitle = -1;
    int byTitleCount = 0;
    for (int i = 0; i < static_cast<int>(windows.size()); ++i) {
        WindowEntry const& entry = windows[static_cast<size_t>(i)];
        if (!exe.empty() && SameTextNoCase(entry.processName, exe)) {
            if (byExe < 0) {
                byExe = i;
            }
            ++byExeCount;
            if (!title.empty() && SameTextNoCase(entry.title, title)) {
                if (exact < 0) {
                    exact = i;
                }
                ++exactCount;
            }
        } else if (exe.empty() && !title.empty() && SameTextNoCase(entry.title, title)) {
            if (byTitle < 0) {
                byTitle = i;
            }
            ++byTitleCount;
        }
    }
    // 実行ファイル名とタイトルの両方が一致するものが 1 つだけなら、それが相手。
    // 同じタイトルのウィンドウが複数あるときは見分けが付かないので選ばない。
    if (exactCount == 1) {
        return exact;
    }
    if (exactCount > 1) {
        return -1;
    }
    // タイトルが変わっていても、同じアプリのウィンドウが 1 つだけならそれに繋ぐ。
    if (byExeCount == 1) {
        return byExe;
    }
    if (byExeCount > 1) {
        return -1;
    }
    // 実行ファイル名が分からないときは、タイトルが一致するものが 1 つだけのときに限る。
    return (byTitleCount == 1) ? byTitle : -1;
}

// 保存した手がかり（DevicePath → 表示名）に合うキャプチャデバイスの行を探す。
// 表示名だけの照合は、同名のデバイスが複数あるときは選ばない
// （別のキャプチャボードの映像を映してしまう事故を防ぐため。ウィンドウと同じ考え方）。
int FindDeviceRowFor(
    std::vector<VideoDeviceEntry> const& devices,
    std::wstring const& devicePath,
    std::wstring const& friendlyName) {
    if (!devicePath.empty()) {
        for (int i = 0; i < static_cast<int>(devices.size()); ++i) {
            if (devices[static_cast<size_t>(i)].devicePath == devicePath) {
                return i;
            }
        }
    }
    if (!friendlyName.empty()) {
        int byName = -1;
        int byNameCount = 0;
        for (int i = 0; i < static_cast<int>(devices.size()); ++i) {
            if (SameTextNoCase(devices[static_cast<size_t>(i)].friendlyName, friendlyName)) {
                if (byName < 0) {
                    byName = i;
                }
                ++byNameCount;
            }
        }
        return (byNameCount == 1) ? byName : -1;
    }
    return -1;
}

// 種別として音声を出せるか（ウィンドウとキャプチャデバイスだけ。画面全体・字幕は音声なし）。
bool KindSupportsAudio(SavedKind kind) {
    return kind == SavedKind::Window || kind == SavedKind::CaptureDevice;
}

// 前後の空白（全角スペースも）を落とした名前。
std::wstring TrimmedName(std::wstring const& name) {
    size_t begin = 0;
    size_t end = name.size();
    auto isSpace = [](wchar_t ch) {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\u3000';
    };
    while (begin < end && isSpace(name[begin])) {
        ++begin;
    }
    while (end > begin && isSpace(name[end - 1])) {
        --end;
    }
    return name.substr(begin, end - begin);
}

// 補間モードと保存用の数値（0〜4）の行き来。
int ScaleModeToInt(ScaleMode mode) {
    switch (mode) {
    case ScaleMode::NearestNeighbor:
        return 0;
    case ScaleMode::Bicubic:
        return 2;
    case ScaleMode::Lanczos3:
        return 3;
    case ScaleMode::NisSharpen:
        return 4;
    case ScaleMode::Bilinear:
    default:
        return 1;
    }
}

ScaleMode ScaleModeFromInt(int value) {
    switch (value) {
    case 0:
        return ScaleMode::NearestNeighbor;
    case 2:
        return ScaleMode::Bicubic;
    case 3:
        return ScaleMode::Lanczos3;
    case 4:
        return ScaleMode::NisSharpen;
    case 1:
    default:
        return ScaleMode::Bilinear;
    }
}

// 字幕の設定を、保存用の素のデータへ / から変換する。
SavedText ToSavedText(TextSettings const& text) {
    SavedText saved;
    saved.text = text.text;
    saved.fontFamily = text.fontFamily;
    saved.fontSize = text.fontSize;
    saved.bold = text.bold;
    saved.italic = text.italic;
    saved.alignment = text.alignment;
    for (int i = 0; i < 4; ++i) {
        saved.textColor[i] = text.textColor[i];
        saved.outlineColor[i] = text.outlineColor[i];
        saved.backgroundColor[i] = text.backgroundColor[i];
    }
    saved.outlineWidth = text.outlineWidth;
    return saved;
}

TextSettings ToTextSettings(SavedText const& saved) {
    TextSettings text;
    text.text = saved.text;
    text.fontFamily = saved.fontFamily.empty() ? std::wstring(L"Meiryo") : saved.fontFamily;
    text.fontSize = std::clamp(saved.fontSize, 16.0f, 160.0f);
    text.bold = saved.bold;
    text.italic = saved.italic;
    text.alignment = std::clamp(saved.alignment, 0, 2);
    for (int i = 0; i < 4; ++i) {
        text.textColor[i] = saved.textColor[i];
        text.outlineColor[i] = saved.outlineColor[i];
        text.backgroundColor[i] = saved.backgroundColor[i];
    }
    text.outlineWidth = std::clamp(saved.outlineWidth, 0.0f, 16.0f);
    return text;
}

// 映像キャプチャデバイス名を含む録音デバイスを 1 台探す。
//   例：「MiraBox Video Capture」→「デジタル オーディオ インターフェイス (MiraBox Video Capture)」
// USB キャプチャボードは、映像と音声が同じ名前を含む別のデバイス（moniker）として見える。
bool FindMatchingAudioDevice(std::wstring const& videoName, AudioInputDeviceEntry& matched) {
    if (videoName.empty()) {
        return false;
    }
    const std::wstring needle = LowercaseCopy(videoName);
    std::vector<AudioInputDeviceEntry> devices = EnumerateAudioInputDevices();
    for (AudioInputDeviceEntry const& device : devices) {
        const std::wstring haystack = LowercaseCopy(device.friendlyName);
        if (haystack.find(needle) != std::wstring::npos) {
            matched = device;
            return true;
        }
    }
    return false;
}

// 音声を開始できなかったときの案内（ウィンドウの音声 / 録音デバイスの音声で文面を変える）。
void ShowAudioStartError(HWND owner, std::wstring const& error, bool inputDevice) {
    std::wstring message = L"このソースの音声を出力できませんでした。\n\n";
    message += error.empty() ? L"原因が分かりませんでした。" : error;
    if (inputDevice) {
        message += L"\n\n・OBS など他のアプリがその録音デバイスを使っていないか確認してください。\n";
        message += L"・USB を抜き差ししたときは、もう一度「🔊 音声入力デバイスを選ぶ」から選び直してください。";
    } else {
        message += L"\n\n・音声の取り出しは Windows 10 21H2（ビルド 20348）以降 / Windows 11 で使えます。\n";
        message += L"・既定の出力デバイスが有効になっているかも確認してみてください。";
    }
    MessageBoxW(owner, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
}

void ShowDeviceCaptureError(HWND owner, VideoDeviceEntry const& entry, winrt::hresult_error const& error) {
    const unsigned int codeValue = static_cast<unsigned int>(error.code().value);
    const wchar_t digits[] = L"0123456789ABCDEF";
    std::wstring code = L"0x";
    for (int shift = 28; shift >= 0; shift -= 4) {
        code.push_back(digits[(codeValue >> shift) & 0xFu]);
    }

    std::wstring message = L"「";
    message += entry.friendlyName;
    message += L"」を開けませんでした。\n\n";
    message += error.message().c_str();
    message += L" (";
    message += code;
    message += L")\n\n";
    message += L"・OBS やカメラアプリなど、他のアプリがそのデバイスを使っていないか確認してください。\n";
    message += L"・USB を抜き差ししてから、もう一度試してみてください。\n";
    message += L"・Web カメラなら「設定 → プライバシー → カメラ」でアクセスが許可されているか確認してください。\n";
    message += L"・キャプチャボードが HDCP などで保護された映像を出している場合は映せません。";
    MessageBoxW(owner, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
}

void ShowCaptureError(HWND owner, WindowEntry const& entry, winrt::hresult_error const& error) {
    const unsigned int codeValue = static_cast<unsigned int>(error.code().value);
    const wchar_t digits[] = L"0123456789ABCDEF";
    std::wstring code = L"0x";
    for (int shift = 28; shift >= 0; shift -= 4) {
        code.push_back(digits[(codeValue >> shift) & 0xFu]);
    }

    std::wstring message = L"「";
    message += entry.title;
    message += L"」をキャプチャできませんでした。\n\n";
    message += error.message().c_str();
    message += L" (";
    message += code;
    message += L")\n\n";
    message += L"・管理者として実行しているウィンドウを映すには、MultiCapView も管理者として実行してください。\n";
    message += L"・保護されたコンテンツ（DRM のかかった映像など）はキャプチャできません。\n";
    message += L"・ウィンドウが最小化されていると映像が届きません。";
    MessageBoxW(owner, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
}

// 画面全体（モニター）のキャプチャを始められなかったときの案内。
void ShowMonitorCaptureError(HWND owner, std::wstring const& monitorName, winrt::hresult_error const& error) {
    const unsigned int codeValue = static_cast<unsigned int>(error.code().value);
    const wchar_t digits[] = L"0123456789ABCDEF";
    std::wstring code = L"0x";
    for (int shift = 28; shift >= 0; shift -= 4) {
        code.push_back(digits[(codeValue >> shift) & 0xFu]);
    }

    std::wstring message = L"「";
    message += monitorName.empty() ? L"画面全体" : monitorName;
    message += L"」をキャプチャできませんでした。\n\n";
    message += error.message().c_str();
    message += L" (";
    message += code;
    message += L")\n\n";
    message += L"・保護されたコンテンツ（DRM のかかった映像など）はキャプチャできません。\n";
    message += L"・画面のキャプチャは Windows 10 1903 以降で使えます。\n";
    message += L"・同じ画面を別のアプリがキャプチャしている場合は、そのアプリを止めて試してみてください。";
    MessageBoxW(owner, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
}

// 字幕ソースを作れなかったときの案内。
void ShowTextSourceError(HWND owner) {
    MessageBoxW(
        owner,
        L"字幕のテクスチャを作れませんでした。\n\n"
        L"・Direct2D / DirectWrite が使えるか確認してください（Windows 10 以降なら標準で入っています）。\n"
        L"・文字数や行数が極端に多いときは、短くしてからもう一度試してみてください。",
        L"MultiCapView (MCV)",
        MB_OK | MB_ICONWARNING);
}

} // namespace

App::~App() {
    ShutdownImGui();
    m_sources.clear();
    // OnDestroy を通らない終わり方（初期化の途中で失敗した等）でも、
    // 逃がした出力先が残らないようにしておく。
    // 戻せなかった分は記録（pending）に残り、次回起動時に知らせるので、
    // ここでは理由をログにだけ残す。
    if (m_audioRoute.ActiveCount() > 0 || m_audioRoute.PendingRecordCount() > 0) {
        std::wstring report;
        m_audioRoute.RestoreAll(report);
        if (!report.empty()) {
            OutputDebugStringW(L"[MCV/audio] 終了時に戻せなかった出力先があります:\n");
            OutputDebugStringW(report.c_str());
        }
    }
    if (m_singleInstanceMutex != nullptr) {
        CloseHandle(m_singleInstanceMutex);
        m_singleInstanceMutex = nullptr;
    }
}

bool App::Initialize(HINSTANCE instance, int showCommand) {
    m_instance = instance;

    // 単一インスタンス制御。二重に起動すると、レイアウトの自動保存や
    // 二重音防止の復元記録（mcv_settings.ini）を 2 つのプロセスで取り合ってしまうため、
    // すでに起動していたら既存のウィンドウを前面に出して、このプロセスは終了する。
    //
    // アップデートの差し替え役（--apply-update）は main で先に処理されてここには来ず、
    // 差し替え後の起動は旧プロセスの終了を待ってから行われるので、競合しない
    // （Mutex は旧プロセスの終了で解放される）。
    {
        SetLastError(ERROR_SUCCESS);
        HANDLE mutex = CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
        const DWORD mutexError = GetLastError();
        if (mutex != nullptr && mutexError != ERROR_ALREADY_EXISTS) {
            // 最初のインスタンス。Mutex はプロセスの生存中ずっと保持する。
            m_singleInstanceMutex = mutex;
        } else {
            // すでに起動している（ERROR_ALREADY_EXISTS）。
            // 管理者として起動した既存インスタンスがあると、Mutex を開けずに
            // ERROR_ACCESS_DENIED になることがあるので、その場合も既存を探す。
            // どちらでもなければ（Mutex を作れないだけなら）起動を止めない。
            const bool alreadyRunning =
                (mutex != nullptr && mutexError == ERROR_ALREADY_EXISTS) ||
                (mutex == nullptr && mutexError == ERROR_ACCESS_DENIED);
            if (mutex != nullptr) {
                // 二重起動した側は Mutex を保持しない
                // （保持したまま既存が終了すると、名前だけ残って次の起動を邪魔するため）。
                CloseHandle(mutex);
            }
            if (alreadyRunning) {
                // 既存が起動の途中だと、まだウィンドウが無いことがあるので少し待って探す。
                HWND existing = nullptr;
                for (int attempt = 0; attempt < 20 && existing == nullptr; ++attempt) {
                    existing = FindWindowW(kWindowClassName, nullptr);
                    if (existing == nullptr) {
                        Sleep(50);
                    }
                }
                if (existing != nullptr) {
                    if (IsIconic(existing)) {
                        ShowWindow(existing, SW_RESTORE);
                    }
                    SetForegroundWindow(existing);
                    // Run() に入らず正常終了させる（終了コード 0）。
                    m_running = false;
                    return true;
                }
                if (mutexError == ERROR_ALREADY_EXISTS) {
                    MessageBoxW(
                        nullptr,
                        L"MultiCapView はすでに起動しています。\n"
                        L"タスクバーやタスクトレイ付近にウィンドウが無いか確認してみてください。",
                        L"MultiCapView (MCV)",
                        MB_OK | MB_ICONINFORMATION);
                    m_running = false;
                    return true;
                }
                // アクセス拒否だが既存ウィンドウも見つからない場合は、
                // 起動できない理由にはしない（単一インスタンス制御なしで続ける）。
                OutputDebugStringW(
                    L"[MCV] 単一インスタンス制御用の Mutex を開けませんでした。そのまま起動します。\n");
            } else {
                OutputDebugStringW(
                    L"[MCV] 単一インスタンス制御用の Mutex を作れませんでした。そのまま起動します。\n");
            }
        }
    }

    // 音量スライダー（TRACKBAR_CLASSW）を使うので、コモンコントロールを初期化する。
    INITCOMMONCONTROLSEX commonControls{};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_BAR_CLASSES;
    InitCommonControlsEx(&commonControls);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    windowClass.lpfnWndProc = &App::StaticWndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = nullptr;
    windowClass.lpszClassName = kWindowClassName;
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);

    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    return CreateMainWindow(instance, showCommand);
}

LRESULT CALLBACK App::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    App* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<App*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_hwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->WndProc(hwnd, message, wParam, lParam);
}

HMENU App::BuildMenuBar() {
    HMENU menuBar = CreateMenu();
    if (!menuBar) {
        return nullptr;
    }

    HMENU sourceMenu = CreatePopupMenu();
    AppendMenuW(sourceMenu, MF_STRING, kCommandAddSource, L"ウィンドウを追加(&A)...\tCtrl+N");
    AppendMenuW(
        sourceMenu,
        MF_STRING,
        kCommandAddCaptureDevice,
        L"キャプチャデバイスを追加(&D)...\tCtrl+Shift+N");
    AppendMenuW(sourceMenu, MF_STRING, kCommandAddMonitor, L"画面全体を追加(&M)...");
    AppendMenuW(sourceMenu, MF_STRING, kCommandAddText, L"字幕を追加(&T)...");
    AppendMenuW(sourceMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sourceMenu, MF_STRING, kCommandClearSources, L"すべてクリア(&C)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(sourceMenu), L"ソース(&S)");

    // プロファイル（前回のレイアウトの復元と、名前付きのレイアウト）。
    // 保存した一覧はメニューを開くたび（WM_INITMENUPOPUP）に作り直すので、ここでは枠だけ作る。
    HMENU profileMenu = CreatePopupMenu();
    AppendMenuW(profileMenu, MF_STRING, kCommandProfileSaveAs, L"名前を付けて保存(&S)...");
    AppendMenuW(profileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        profileMenu,
        MF_STRING | MF_GRAYED,
        0,
        L"（メニューを開くと保存した一覧を読み込みます）");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(profileMenu), L"プロファイル(&P)");
    m_profileMenu = profileMenu;

    // 音声 → 二重音防止（ウィンドウのソースの音声を ON にしている間だけ、
    // そのアプリの出力先を仮想デバイスへ逃がして、二重に鳴らないようにする）。
    // デバイスの一覧はメニューを開くたび（WM_INITMENUPOPUP）に作り直すので、ここでは枠だけ作る。
    HMENU audioMenu = CreatePopupMenu();
    HMENU routeMenu = CreatePopupMenu();
    AppendMenuW(
        routeMenu, MF_STRING | MF_GRAYED, 0, L"（メニューを開くと読み込みます）");
    AppendMenuW(
        audioMenu,
        MF_POPUP,
        reinterpret_cast<UINT_PTR>(routeMenu),
        L"二重音防止の出力退避先(&D)");
    AppendMenuW(audioMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        audioMenu,
        MF_STRING,
        kCommandAudioRouteRestoreAll,
        L"退避中の出力先をすべて元に戻す(&R)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(audioMenu), L"音声(&A)");
    m_audioMenu = audioMenu;
    m_audioRouteMenu = routeMenu;

    // 表示 → スケーリング品質（5 種類の補間モード）とウィンドウの全画面表示
    HMENU viewMenu = CreatePopupMenu();
    HMENU scaleMenu = CreatePopupMenu();
    AppendScaleModeItems(scaleMenu);
    AppendMenuW(viewMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(scaleMenu), L"スケーリング品質(&Q)");
    AppendMenuW(viewMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        viewMenu,
        MF_STRING,
        kCommandWindowFullscreen,
        L"ウィンドウを全画面表示(&F)\tF11");
    AppendMenuW(viewMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(viewMenu, MF_STRING, kCommandMenuBarVisible, L"メニューバーを表示(&M)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(viewMenu), L"表示(&V)");
    m_scaleMenu = scaleMenu;
    m_viewMenu = viewMenu;
    UpdateMenuBarMenuChecks();

    HMENU fileMenu = CreatePopupMenu();
    AppendMenuW(fileMenu, MF_STRING, kCommandExit, L"終了(&X)\tAlt+F4");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(fileMenu), L"ファイル(&F)");

    // ヘルプ: アップデートの確認と、いまのバージョンの表記。
    HMENU helpMenu = CreatePopupMenu();
    AppendMenuW(helpMenu, MF_STRING, kCommandCheckUpdate, L"アップデートを確認(&U)...");
    AppendMenuW(helpMenu, MF_SEPARATOR, 0, nullptr);
    const std::wstring versionLabel = L"バージョン " + CurrentAppVersion();
    AppendMenuW(helpMenu, MF_STRING | MF_GRAYED, 0, versionLabel.c_str());
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(helpMenu), L"ヘルプ(&H)");

    return menuBar;
}

bool App::CreateMainWindow(HINSTANCE instance, int showCommand) {
    HMENU menu = BuildMenuBar();
    m_menuBar = menu;

    RECT rect{ 0, 0, 1280, 720 };
    AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, TRUE, 0);

    m_hwnd = CreateWindowExW(
        0,
        kWindowClassName,
        L"MultiCapView (MCV)",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        rect.right - rect.left,
        rect.bottom - rect.top,
        nullptr,
        menu,
        instance,
        this);

    if (!m_hwnd) {
        // ウィンドウができなかったら、渡せなかったメニューバーをここで破棄する。
        if (m_menuBar) {
            DestroyMenu(m_menuBar);
            m_menuBar = nullptr;
        }
        return false;
    }

    ShowWindow(m_hwnd, showCommand);
    UpdateWindow(m_hwnd);

    // 前回のウィンドウの位置・サイズ・最大化を、表示したあとに合わせる
    // （WM_CREATE の時点で最大化すると、そのあとの ShowWindow で元に戻されてしまう）。
    ApplySavedWindowGeometry();
    return true;
}

bool App::CreateWinRTDevice() {
    if (!m_renderer.Device()) {
        return false;
    }
    try {
        winrt::com_ptr<IDXGIDevice> dxgiDevice;
        winrt::check_hresult(m_renderer.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));

        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(), inspectable.put()));

        m_rtDevice = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    } catch (...) {
        return false;
    }
    return m_rtDevice != nullptr;
}

bool App::OnCreate() {
    if (!m_renderer.Initialize(m_hwnd)) {
        MessageBoxW(
            m_hwnd,
            L"Direct3D 11 の初期化に失敗しました。\nグラフィックドライバーを更新してから、もう一度起動してみてください。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONERROR);
        return false;
    }
    if (!CreateWinRTDevice()) {
        MessageBoxW(
            m_hwnd,
            L"キャプチャ用の Direct3D デバイスを作成できませんでした。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONERROR);
        return false;
    }

    // ImGui（右クリックメニュー・各種パネル用）。失敗しても本体は止めない
    // （メニューバーからの追加やキー操作はそのまま使える）。
    // ただしパネルを開く操作は使えなくなるので、そのことは最初に知らせる
    // （知らせないと、メニューを選んでも何も起きない理由が分からなくなる）。
    if (!InitImGui()) {
        OutputDebugStringW(L"[MCV] ImGui の初期化に失敗しました。\n");
        MessageBoxW(
            m_hwnd,
            L"画面内パネル（右クリックメニュー・ソースプロパティなど）の初期化に失敗しました。\n\n"
            L"映像の表示とメニューバーからのソース追加、キー操作はそのまま使えますが、"
            L"右クリックメニューや設定パネルは開けません。\n"
            L"グラフィックドライバーを更新してから、MultiCapView を起動し直してみてください。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONWARNING);
    }

    BOOL darkTitleBar = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkTitleBar, sizeof(darkTitleBar));

    // 音声（プロセスループバック + ミックス出力）は使えなくても起動は止めない。
    // 使えない環境ではソースのメニューから音声を ON にしたときに理由を出す。
    if (!m_audio.Start()) {
        OutputDebugStringW(L"[MCV] 音声出力を開始できませんでした: ");
        OutputDebugStringW(m_audio.LastError().c_str());
        OutputDebugStringW(L"\n");
    }
    // 音声出力の喪失・復旧を遷移で検知するための基準を取る。
    // 起動直後に開始できなかった場合は従来どおりログだけで知らせ、
    // あとから「喪失した」と二重に知らせないようにする。
    m_audioWasRunning = m_audio.IsRunning();
    m_audioOutputGeneration = m_audio.OutputGeneration();
    m_audio.OutputFormat(m_audioOutputChannels, m_audioOutputSampleRate);
    m_audioStateKnown = true;

    // 二重音防止の設定（退避先と、前回戻せなかった記録）を読む。
    // 退避先は「なし」が既定なので、勝手に有効化はしない。
    m_audioRoute.Load();

    // 前回の終了時に戻せなかった出力先の記録が残っていたら、まず戻す。
    // 戻さないままにすると、そのアプリの音が仮想デバイスへ出たまま
    // （スピーカーから聞こえないまま）になってしまう。
    // アプリが起動していない分は記録に残るので、そのことは知らせておく
    // （そのアプリを起動してから、メニュー「音声 → 退避中の出力先をすべて元に戻す」
    //   を選ぶと戻せる。音声を ON にして OFF にしても戻る）。
    if (m_audioRoute.PendingRecordCount() > 0) {
        std::wstring report;
        m_audioRoute.RestoreAll(report);
        if (m_audioRoute.PendingRecordCount() > 0) {
            std::wstring message =
                L"前回、二重音防止で退避したアプリの出力先をまだ戻せていません（" +
                std::to_wstring(m_audioRoute.PendingRecordCount()) + L" 件）。\n\n";
            if (!report.empty()) {
                message += report;
                message += L"\n";
            }
            message +=
                L"対象のアプリを起動してから、メニュー「音声 → 退避中の出力先をすべて元に戻す」"
                L"を選んでください。\n"
                L"戻すまでは、そのアプリの音がスピーカーから聞こえないことがあります。";
            MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
        } else if (!report.empty()) {
            OutputDebugStringW(L"[MCV/audio] 前回の出力先の復元結果:\n");
            OutputDebugStringW(report.c_str());
        }
    }

    // 前回のレイアウト（終了時に自動で保存したもの）を読んで、あれば復元する。
    // 見つからないウィンドウ・デバイスは捨てずに待機状態にし、あとで自動で繋ぎ直す。
    if (!m_profiles.LoadDefault()) {
        // 読み込めなかったプロファイルを空の状態で上書き消去しないよう、
        // その旨を知らせる（保存時は元のファイルを .bak へ退避してから書く）。
        std::wstring message = m_profiles.LastError();
        if (message.empty()) {
            message = L"プロファイルを読み込めませんでした。";
        }
        message += L"\n\n保存されていたレイアウトとプロファイルは復元せずに起動します。"
                   L"\n元のファイルはそのまま残し、次に保存するときに .bak へ退避してから書き直します"
                   L"（退避できない場合は保存しません）。";
        if (!m_profiles.Path().empty()) {
            message += L"\n\nファイル: " + m_profiles.Path();
        }
        MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
    }
    RestoreSessionLayout();

    // ここまで済んだら、終了時にレイアウトを保存してよい。
    m_initialized = true;

    UpdateTitle();
    UpdateScaleMenuChecks();

    // 起動時に、GitHub の最新リリースを裏で確認する（別スレッド。失敗しても何も出さない）。
    // 新しいバージョンが見つかったときだけ、小さなパネルで知らせる。
    StartUpdateCheck(false);
    return true;
}

LRESULT App::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    // ImGui へは常に入力を渡す（公式の組み込み方と同じ）。
    // ImGui のフレーム（NewFrame）は Render() で毎フレーム回しているので、
    // ここで渡した入力はその場で消化される（UI が閉じている間もキューに溜まらない）。
    bool imguiWantsMouse = false;
    bool imguiWantsKeyboard = false;
    if (m_imguiReady) {
        // 0 以外が返ったら、そのメッセージは ImGui 側で処理済み（WM_IME_COMPOSITION の
        // 確定文字列は ImGui が内部で DefWindowProcW に渡している）。ここで打ち切らないと
        // 末尾の DefWindowProcW でもう一度処理され、日本語 IME の確定文字が2回入る。
        // ただし WM_SETCURSOR だけは、このあとのキャンバス側のカーソル処理（トリミングの
        // サイズカーソルなど）に流したいので、打ち切らずに続ける。
        const LRESULT imguiResult = ImGui_ImplWin32_WndProcHandler(hwnd, message, wParam, lParam);
        if (imguiResult != 0 && message != WM_SETCURSOR) {
            return 1;
        }
        const ImGuiIO& io = ImGui::GetIO();
        imguiWantsMouse = io.WantCaptureMouse;
        imguiWantsKeyboard = io.WantCaptureKeyboard;
    }

    // UI（右クリックメニュー・音量パネル・ソースプロパティ）が開いているか。
    // ImGui が使えないときは、パネルは表示されず開く要求も消化されないので、
    // 「開いている」扱いにしない（扱ってしまうとキー入力が恒久的に効かなくなる）。
    const bool uiActive = m_imguiReady &&
        (m_contextMenuRequested || m_contextMenuOpen ||
         m_volumeWindow.requested || m_volumeWindow.open ||
         m_sourceProperties.requested || m_sourceProperties.open ||
         m_saveProfileWindow.requested || m_saveProfileWindow.open ||
         m_updateWindow.requested || m_updateWindow.open);

    // UI を操作している間はキャンバス側のホバー表示を消す
    // （パネルを開いているのにソースの枠・音声ドットが残らないように）。
    if (uiActive) {
        m_hoverIndex = -1;
    }

    // マウスのボタン操作を ImGui 側だけに渡すか（キャンバスには流さないか）。
    // ImGui のパネルやメニューの上では ImGui のもの。メニューを開いている間も、
    // 外側のクリックは「メニューを閉じる」ためだけに使う。
    // 毎フレーム NewFrame を回しているので WantCaptureMouse は古いまま残らず、
    // パネルが開いていてもキャンバス側（マウスがパネルの上に無いとき）は普通に操作できる。
    const bool mouseGoesToUi =
        imguiWantsMouse || (m_imguiReady && (m_contextMenuRequested || m_contextMenuOpen));

    switch (message) {
    case WM_CREATE:
        return OnCreate() ? 0 : -1;

    case WM_SIZE:
        OnSize(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_PAINT:
        OnPaint();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_COMMAND:
        OnCommand(LOWORD(wParam));
        return 0;

    case WM_INITMENUPOPUP:
        // 「音声 → 二重音防止の出力退避先」を開くたびに、接続中の再生デバイスで作り直す
        // （VB-Cable を後から入れた・抜いたときも、開き直せば一覧が合う）。
        if (reinterpret_cast<HMENU>(wParam) == m_audioRouteMenu) {
            FillAudioRouteMenu(m_audioRouteMenu);
        }
        // 「音声」を開くたびに、戻せていない出力先の件数を項目名に出す
        // （記録が残っていることに、メニューを見ただけで気づけるように）。
        if (reinterpret_cast<HMENU>(wParam) == m_audioMenu && m_audioMenu != nullptr) {
            // 記録（pending）には、いま退避中の分も含まれる。
            // 差し引きが「前回から戻せていない分」の目安になる。
            const int active = m_audioRoute.ActiveCount();
            const int leftover = m_audioRoute.PendingRecordCount() - active;
            std::wstring label = L"退避中の出力先をすべて元に戻す(&R)";
            if (active > 0 || leftover > 0) {
                label += L"（退避中 " + std::to_wstring(active) + L" 件";
                if (leftover > 0) {
                    label += L"／未復元 " + std::to_wstring(leftover) + L" 件";
                }
                label += L"）";
            }
            ModifyMenuW(
                m_audioMenu, kCommandAudioRouteRestoreAll, MF_BYCOMMAND | MF_STRING,
                kCommandAudioRouteRestoreAll, label.c_str());
        }
        // 「プロファイル」も開くたびに作り直す（保存・削除・追加がすぐ一覧に反映される）。
        if (reinterpret_cast<HMENU>(wParam) == m_profileMenu) {
            RebuildProfileMenu(m_profileMenu);
        }
        break;

    case WM_KEYDOWN:
        // ImGui のメニューやパネルが開いている間は、キー（矢印・Enter・Esc）は ImGui 側のもの。
        // 裏で Delete や Ctrl+↑ が効いてしまわないようにする。
        if (uiActive || imguiWantsKeyboard) {
            return 0;
        }
        OnKeyDown(wParam);
        return 0;

    case WM_MOUSEMOVE: {
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnMouseMove(point);
        return 0;
    }

    case WM_MOUSELEAVE:
        OnMouseLeave();
        return 0;

    case WM_LBUTTONDOWN: {
        if (mouseGoesToUi) {
            return 0;
        }
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnLeftButtonDown(point);
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        // キャンバスのドラッグ中は、ImGui がマウスを持っていても必ずここで終わらせる。
        // 離し損ねると、次からソースを掴めなくなる（ドラッグが残ったままになる）。
        if (mouseGoesToUi && m_dragIndex < 0) {
            return 0;
        }
        OnLeftButtonUp(point);
        return 0;
    }

    case WM_RBUTTONDOWN:
        if (mouseGoesToUi) {
            return 0;
        }
        break;

    case WM_RBUTTONUP: {
        if (mouseGoesToUi) {
            return 0;
        }
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnRightButtonUp(point);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            // ImGui のパネルやメニューの上では、カーソルは ImGui に任せる
            // （テキスト入力の I ビームやスライダーの左右カーソルをキャンバス側で上書きしない）。
            // ImGui の WndProcHandler が同じメッセージでカーソルを当てているので、
            // ここで何もしなければそのまま ImGui のカーソルが残る。
            if (mouseGoesToUi) {
                return TRUE;
            }
            POINT point{};
            if (GetCursorPos(&point)) {
                ScreenToClient(hwnd, &point);
                UpdateCursor(point);
                return TRUE;
            }
        }
        break;

    case WM_CAPTURECHANGED:
        // lParam はキャプチャを受け取ったウィンドウ（hwnd 自身なら 1、他なら 2）。
        // ImGui が WM_LBUTTONDOWN の先頭で SetCapture したあと、こちらが改めて
        // SetCapture(hwnd) すると「hwnd 自身が受け取った」通知が来る。それは自分が
        // キャプチャを持ち続けているだけなので、ドラッグは解除しない。
        {
            const HWND newCapture = reinterpret_cast<HWND>(lParam);
            if (newCapture != hwnd) {
                ResetDrag();
            }
        }
        return 0;

    case WM_SYSCOMMAND:
        // Alt を押しただけでメニューバーにフォーカスが移るのを止める。
        // （Alt + ドラッグでトリミングするときに操作が切られないように）
        if ((wParam & 0xFFF0u) == SC_KEYMENU) {
            return 0;
        }
        break;

    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        info->ptMinTrackSize.x = 640;
        info->ptMinTrackSize.y = 400;
        return 0;
    }

    case WM_DPICHANGED: {
        auto* suggested = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(
            hwnd,
            nullptr,
            suggested->left,
            suggested->top,
            suggested->right - suggested->left,
            suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_CLOSE:
        // 終了する前に、いまのレイアウトを「前回の状態」として保存する
        // （ソースを片付ける前の、この時点でしか正しい配置は取れない）。
        SaveSessionLayout();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        OnDestroy();
        return 0;

    // メニューバーを開いている間・ウィンドウを移動／リサイズしている間は、
    // DispatchMessageW の内側のモーダルループに入ってメインループが止まる。
    // その間もタイマーで描画して、キャプチャ映像が止まらないようにする。
    case WM_ENTERMENULOOP:
        ++m_menuLoopDepth;
        UpdateModalRenderTimer();
        return 0;

    case WM_EXITMENULOOP:
        if (m_menuLoopDepth > 0) {
            --m_menuLoopDepth;
        } else {
            m_menuLoopDepth = 0;
        }
        UpdateModalRenderTimer();
        return 0;

    case WM_ENTERSIZEMOVE:
        ++m_sizeMoveDepth;
        UpdateModalRenderTimer();
        return 0;

    case WM_EXITSIZEMOVE:
        if (m_sizeMoveDepth > 0) {
            --m_sizeMoveDepth;
        } else {
            m_sizeMoveDepth = 0;
        }
        UpdateModalRenderTimer();
        return 0;

    case WM_TIMER:
        if (wParam == kModalRenderTimerId) {
            if (m_modalFrameDrawn) {
                // リサイズ中の WM_SIZE など、タイマーの直前に描いたばかりなら今回は見送る。
                m_modalFrameDrawn = false;
            } else {
                RenderModalFrame();
            }
            return 0;
        }
        if (wParam == kWaitingTimerId) {
            // 待機中のソース（未起動のウィンドウ・未接続のデバイス）を探し直す。
            CheckWaitingSources();
            return 0;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void App::OnSize(int width, int height) {
    m_renderer.Resize(
        static_cast<UINT>(std::max(0, width)),
        static_cast<UINT>(std::max(0, height)));
    // 「キャンバスに合わせる」で広げているソースは、ウィンドウの形が変わったら広げ直す。
    if (width > 8 && height > 8) {
        RefitSourcesToCanvas();
    }
    Render();
}

void App::OnPaint() {
    PAINTSTRUCT paint{};
    BeginPaint(m_hwnd, &paint);
    Render();
    EndPaint(m_hwnd, &paint);
}

void App::OnDestroy() {
    m_running = false;
    // 終了時のレイアウトの自動保存（WM_CLOSE を通らない終わり方でも 1 回だけ残す）。
    SaveSessionLayout();
    // モーダルループ用の描画タイマーと、待機中ソースの再接続タイマーを止めてから後片付けする
    // （止め忘れると破棄済みのウィンドウへ WM_TIMER が届きうる）。
    m_menuLoopDepth = 0;
    m_sizeMoveDepth = 0;
    UpdateModalRenderTimer();
    if (m_waitingTimer) {
        KillTimer(m_hwnd, kWaitingTimerId);
        m_waitingTimer = false;
    }
    ResetDrag();
    CloseSourcePropertiesWindow();
    CloseSourceVolumeWindow();
    // 二重音防止で逃がしたアプリの出力先を必ず元に戻す。
    // （アプリごとの出力先は Windows が覚えるので、戻さないとそのアプリの音が鳴らなくなる）
    // 戻せなかった分は記録に残り、次回起動時に知らせるので、ここではログだけ残す。
    {
        std::wstring report;
        m_audioRoute.RestoreAll(report);
        if (!report.empty()) {
            OutputDebugStringW(L"[MCV/audio] 終了時に戻せなかった出力先があります:\n");
            OutputDebugStringW(report.c_str());
        }
    }
    m_audio.Stop();
    m_sources.clear();
    m_rtDevice = nullptr;
    m_renderer.Shutdown();
    // メニューバーはウィンドウに付いているときは OS が破棄するが、
    // 非表示中（SetMenu で外している間）は自動で破棄されないので、ここで破棄する。
    if (m_menuBar) {
        if (GetMenu(m_hwnd) == m_menuBar) {
            SetMenu(m_hwnd, nullptr);
        }
        DestroyMenu(m_menuBar);
        m_menuBar = nullptr;
        m_scaleMenu = nullptr;
        m_viewMenu = nullptr;
        m_audioMenu = nullptr;
        m_audioRouteMenu = nullptr;
        m_profileMenu = nullptr;
    }
    PostQuitMessage(0);
}

int App::Run() {
    MSG message{};
    while (m_running) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                m_running = false;
                return static_cast<int>(message.wParam);
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (!m_running) {
            break;
        }
        Render();
    }
    return 0;
}

// GPU デバイスが失われたことを一度だけ知らせる。
// デバイスの作り直し（ソースの開き直しまで含む本格再構築）はせず、
// 起動し直しを促すだけにする。知らせたあとはタイトル表示に状態を残す。
void App::NotifyDeviceRemovedOnce() {
    if (m_deviceRemovedNotified) {
        return;
    }
    // ダイアログ表示中に入れ子で呼ばれても二重に出さないよう、先に印を付ける。
    m_deviceRemovedNotified = true;

    wchar_t code[16]{};
    swprintf_s(
        code, L"0x%08X",
        static_cast<unsigned int>(m_renderer.DeviceRemovedReason()));
    OutputDebugStringW(L"[MCV] GPU デバイスが失われました (");
    OutputDebugStringW(code);
    OutputDebugStringW(L")。起動し直しが必要です。\n");
    UpdateTitle();

    std::wstring message =
        L"GPU デバイスが失われました（グラフィックドライバーのリセットなど）。\n"
        L"このままでは映像の表示を続けられません。\n\n";
    message += L"理由: ";
    message += code;
    message +=
        L"\n\nMultiCapView を終了して、起動し直してください。\n"
        L"レイアウトは終了時に保存されるので、起動し直せば配置は戻ります。";
    MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONERROR);
}

// 音声出力の喪失・復旧をフレームループで見る。
// AudioMixer は出力デバイスが使えなくなると IsRunning が false になり、
// 既定の出力デバイスを開き直して復旧すると true に戻って OutputGeneration が増える。
// 既定デバイスの切り替えなどでは短時間で自動復旧することが多いので、
// ダイアログは出さず、ログ＋タイトル表示（＋背面のときだけタスクバーの点滅）で知らせる。
// ただし復旧時に出力形式が変わっていて、音程がずれるおそれのあるソースがあるときだけ、
// 対処（音声の OFF → ON）をダイアログで知らせる。
void App::PollAudioOutputState() {
    if (!m_initialized || !m_running || !m_audioStateKnown) {
        return;
    }
    const bool running = m_audio.IsRunning();
    const uint64_t generation = m_audio.OutputGeneration();
    if (running == m_audioWasRunning && generation == m_audioOutputGeneration) {
        return;
    }
    const bool wasRunning = m_audioWasRunning;
    const WORD previousChannels = m_audioOutputChannels;
    const DWORD previousRate = m_audioOutputSampleRate;
    // 通知の途中で再入しても同じ遷移を二重に知らせないよう、先に状態を進める。
    m_audioWasRunning = running;
    m_audioOutputGeneration = generation;

    if (!running) {
        // 一度も開けていない（世代 0）のは起動時の開始失敗の続きなので知らせない。
        if (!wasRunning || generation == 0) {
            return;
        }
        m_audioOutputLost = true;
        const std::wstring error = m_audio.LastError();
        OutputDebugStringW(L"[MCV/audio] 音声出力が使えなくなりました");
        if (!error.empty()) {
            OutputDebugStringW(L": ");
            OutputDebugStringW(error.c_str());
        }
        OutputDebugStringW(L"\n");
        UpdateTitle();
        // 背面・最小化のときに気づけるよう、タスクバーボタンを少しだけ点滅させる。
        if (m_hwnd != nullptr && GetForegroundWindow() != m_hwnd) {
            FLASHWINFO flash{};
            flash.cbSize = sizeof(flash);
            flash.hwnd = m_hwnd;
            flash.dwFlags = FLASHW_TRAY;
            flash.uCount = 3;
            flash.dwTimeout = 0;
            FlashWindowEx(&flash);
        }
        return;
    }

    // 復旧（喪失を見逃したまま世代だけ進んだ場合もここに来る）。
    // 出力形式を読み直して、変わっていないか確かめる。
    // 実際に使う側（キャプチャデバイスのグラフを開くとき）はそのたびに
    // OutputFormat を読み直しているので、ここでは変化の検知だけを行う。
    WORD channels = 0;
    DWORD sampleRate = 0;
    m_audio.OutputFormat(channels, sampleRate);
    m_audioOutputChannels = channels;
    m_audioOutputSampleRate = sampleRate;
    const bool formatChanged =
        channels != previousChannels || sampleRate != previousRate;
    m_audioOutputLost = false;
    {
        std::wstring log = L"[MCV/audio] 音声出力が復旧しました（";
        log += std::to_wstring(channels);
        log += L" ch / ";
        log += std::to_wstring(sampleRate);
        log += L" Hz）\n";
        OutputDebugStringW(log.c_str());
    }
    UpdateTitle();

    if (!formatChanged) {
        return;
    }
    {
        std::wstring log = L"[MCV/audio] 音声出力の形式が変わりました: ";
        log += std::to_wstring(previousChannels);
        log += L" ch / ";
        log += std::to_wstring(previousRate);
        log += L" Hz → ";
        log += std::to_wstring(channels);
        log += L" ch / ";
        log += std::to_wstring(sampleRate);
        log += L" Hz\n";
        OutputDebugStringW(log.c_str());
    }
    // 映像と同じグラフの受け口（外部ソース）は変換が自動で作り直されるが、
    // それ以外のキャプチャは変換先が開いたときの形式のままなので、
    // 音程がずれることがある。該当するソースが鳴っているときだけ対処を知らせる。
    int affected = 0;
    for (SourceItem const& item : m_sources) {
        if (item.audioEnabled && !item.audioSharedGraph) {
            ++affected;
        }
    }
    if (affected == 0) {
        return;
    }
    std::wstring message =
        L"音声の出力デバイスが復旧しましたが、出力形式が変わりました（";
    message += std::to_wstring(previousChannels);
    message += L" ch / ";
    message += std::to_wstring(previousRate);
    message += L" Hz → ";
    message += std::to_wstring(channels);
    message += L" ch / ";
    message += std::to_wstring(sampleRate);
    message +=
        L" Hz）。\n\n"
        L"ソースの音声の音程がずれている場合は、そのソースの音声をいったん OFF にして、"
        L"もう一度 ON にし直してください。";
    MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
}

void App::Render() {
    // フレームの途中でメッセージが配送されて Render() が入れ子で呼ばれることがある
    // （WM_TIMER・WM_PAINT・WM_SIZE など）。BeginFrame / EndFrame が入れ子になると
    // 描画が壊れるので、内側の呼び出しは何もしない。
    if (m_rendering) {
        return;
    }
    RenderGuard renderGuard(m_rendering);

    if (!m_renderer.IsValid()) {
        return;
    }

    // 音声出力の喪失・復旧は、最小化中やデバイス消失後でも知らせられるよう、
    // サイズ判定や描画の前に見る。
    PollAudioOutputState();

    // GPU デバイスが失われたら BeginFrame が false を返し続けるので、
    // ここで一度だけ知らせて、メインループが空回りしないよう間隔を空ける
    // （終了操作などのメッセージ処理はこの間隔で回る）。
    if (m_renderer.IsDeviceRemoved()) {
        NotifyDeviceRemovedOnce();
        Sleep(100);
        return;
    }

    RECT client{};
    GetClientRect(m_hwnd, &client);
    const int clientWidth = client.right - client.left;
    const int clientHeight = client.bottom - client.top;
    if (clientWidth <= 8 || clientHeight <= 8) {
        Sleep(15);
        return;
    }

    PruneClosedSources();

    // アップデートの確認結果とダウンロードの進み具合を見る（見つかったらパネルを出す）。
    PollUpdater();

    if (!m_renderer.BeginFrame(0.055f, 0.063f, 0.075f, 1.0f)) {
        // BeginFrame の中でデバイス消失に気づいた場合も、ここで知らせて間隔を空ける。
        // それ以外（レンダーターゲットが無い等）でも空回りしないよう少し待つ。
        if (m_renderer.IsDeviceRemoved()) {
            NotifyDeviceRemovedOnce();
            Sleep(100);
        } else {
            Sleep(15);
        }
        return;
    }

    ID3D11DeviceContext* context = m_renderer.Context();
    ID3D11Device* device = m_renderer.Device();

    const float hoverBorder[4] = { 0.55f, 0.60f, 0.68f, 1.0f };
    const float selectedBorder[4] = { 0.26f, 0.60f, 1.00f, 1.0f };
    const float placeholderColor[4] = { 0.10f, 0.11f, 0.13f, 1.0f };
    const float cropMarkColor[4] = { 0.30f, 0.85f, 0.45f, 1.0f };
    const float audioOnColor[4] = { 0.24f, 0.86f, 0.42f, 1.0f };
    const float audioLostColor[4] = { 0.95f, 0.55f, 0.20f, 1.0f };
    const float waitingBorder[4] = { 0.42f, 0.45f, 0.50f, 0.85f };

    for (size_t i = 0; i < m_sources.size(); ++i) {
        SourceItem& item = m_sources[i];
        RectF box = MakeRect(
            item.x * static_cast<float>(clientWidth),
            item.y * static_cast<float>(clientHeight),
            (item.x + item.w) * static_cast<float>(clientWidth),
            (item.y + item.h) * static_cast<float>(clientHeight));

        ID3D11ShaderResourceView* texture = item.capture
            ? item.capture->AcquireLatest(context, device)
            : nullptr;

        if (texture) {
            // クロップ後の実効アスペクト比で枠内に収める（引き伸ばさない）。
            const float aspect = EffectiveAspect(item);
            const RectF fitted = FitInside(box, aspect);
            RectF cropRect =
                MakeRect(item.cropLeft, item.cropTop, item.cropRight, item.cropBottom);
            if (item.capture && item.capture->FlipVertical()) {
                // テクスチャの中身が上下逆（キャプチャデバイスのボトムアップ）。
                // クロップ範囲を反転した V で渡し、シェーダー側の補間で戻す。
                // 表示上端が画像の cropTop に対応するので V は 1-cropTop から始まる。
                cropRect = MakeRect(
                    item.cropLeft, 1.0f - item.cropTop, item.cropRight, 1.0f - item.cropBottom);
            }
            // 字幕（アルファ付き）は下のソースに透かして重ねる。
            if (item.capture && item.capture->HasAlpha()) {
                m_renderer.DrawTextureAlpha(texture, fitted, cropRect);
            } else {
                m_renderer.DrawTexture(texture, fitted, cropRect);
            }
        } else {
            m_renderer.DrawSolid(box, placeholderColor);
            // 待機中（相手が見つかるのを待っている）ソースは、薄い点線風の枠でそれとなく示す。
            // 何のソースかは、ホバーしたときに ImGui の札で出す（BuildWaitingOverlay）。
            if (item.waiting) {
                constexpr int kDashes = 9;
                constexpr int kGaps = 8;
                for (int d = 0; d < kDashes; ++d) {
                    const float left = box.left + box.Width() * static_cast<float>(d) / kDashes;
                    const float width = box.Width() / kDashes * 0.55f;
                    m_renderer.DrawSolid(MakeRect(left, box.top, left + width, box.top + 2.0f), waitingBorder);
                    m_renderer.DrawSolid(MakeRect(left, box.bottom - 2.0f, left + width, box.bottom), waitingBorder);
                }
                for (int d = 0; d < kGaps; ++d) {
                    const float top = box.top + box.Height() * static_cast<float>(d) / kGaps;
                    const float height = box.Height() / kGaps * 0.55f;
                    m_renderer.DrawSolid(MakeRect(box.left, top, box.left + 2.0f, top + height), waitingBorder);
                    m_renderer.DrawSolid(MakeRect(box.right - 2.0f, top, box.right, top + height), waitingBorder);
                }
            }
        }

        // 枠線・クロップの緑線・音声ドットは、そのソースを操作している間（ドラッグ中）か、
        // マウスカーソルを乗せている間だけ出す。普段（視聴・キャプチャ中）は映像だけを表示する。
        // m_selectedIndex では出さない：一度クリックして選択されただけの状態で枠が残らない
        // ようにするため（Delete や Ctrl+↑↓ が使う選択自体はそのまま維持する）。
        const bool draggingThis = (static_cast<int>(i) == m_dragIndex);
        const bool hoveredThis = (static_cast<int>(i) == m_hoverIndex);
        if (draggingThis || hoveredThis) {
            DrawRectOutline(m_renderer, box, draggingThis ? selectedBorder : hoverBorder);

            // クロップしている辺を緑の線で示す（トリミング中であることが分かるように）
            const float mark = 3.0f;
            if (item.cropLeft > 0.001f) {
                m_renderer.DrawSolid(MakeRect(box.left, box.top, box.left + mark, box.bottom), cropMarkColor);
            }
            if (item.cropRight < 0.999f) {
                m_renderer.DrawSolid(MakeRect(box.right - mark, box.top, box.right, box.bottom), cropMarkColor);
            }
            if (item.cropTop > 0.001f) {
                m_renderer.DrawSolid(MakeRect(box.left, box.top, box.right, box.top + mark), cropMarkColor);
            }
            if (item.cropBottom < 0.999f) {
                m_renderer.DrawSolid(MakeRect(box.left, box.bottom - mark, box.right, box.bottom), cropMarkColor);
            }

            // 音声を出しているソースは右上に緑の点。取れなくなったらオレンジ。
            if (item.audioEnabled) {
                const float dotSize = 9.0f;
                const float inset = 6.0f;
                const bool audioActive = m_audio.IsSourceActive(item.audioId);
                m_renderer.DrawSolid(
                    MakeRect(box.right - inset - dotSize, box.top + inset, box.right - inset, box.top + inset + dotSize),
                    audioActive ? audioOnColor : audioLostColor);
            }
        }
    }

    // ImGui の右クリックメニューとパネル類。映像の合成が終わった後に、
    // 同じバックバッファへ描いて同じ Present で出す。
    // UI を開いていない間も毎フレーム必ず回す：WndProc は常に入力を ImGui へ渡しているので、
    // ここで NewFrame を回さないと入力がキューに溜まり、開いた瞬間に過去のクリックで
    // 即閉じたり、io.WantCaptureMouse が古いまま残ってキャンバスの操作（ドラッグ・右クリック）
    // を奪ってしまう。何も開いていないときは描画頂点が空なので負荷はほぼゼロ。
    if (m_imguiReady) {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        BuildContextMenuPopup();
        BuildVolumePanel();
        BuildSourcePropertiesPanel();
        BuildSaveProfilePanel();
        BuildUpdatePanel();
        BuildWaitingOverlay();
        ImGui::Render();
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }

    const HRESULT presentResult = m_renderer.EndFrame();
    if (presentResult == DXGI_STATUS_OCCLUDED) {
        Sleep(40);
    }

    // ImGui メニューで選ばれたコマンドは、フレームが完全に終わってから実行する。
    // ハンドラの一部（キャンバスに合わせる等）は Render() を直接呼ぶので、
    // ImGui フレームの内側で実行すると Render() が再入してしまう。
    if (m_pendingCommandValid) {
        const int index = m_pendingCommandIndex;
        const UINT command = m_pendingCommandId;
        m_pendingCommandValid = false;
        if (index >= 0) {
            HandleSourceCommand(index, command);
        } else {
            OnCommand(command);
        }
    }

    // ソースプロパティの OK / キャンセルも、フレームが完全に終わってから実行する
    // （ApplySourceSettings が Render() を直接呼ぶため）。
    if (m_propertiesAction != 0) {
        const int action = m_propertiesAction;
        m_propertiesAction = 0;
        if (action == 1) {
            ApplySourcePropertiesAndClose();
        } else {
            CloseSourcePropertiesWindow();
        }
    }

    // 「プロファイル → 名前を付けて保存」の入力パネルの OK / キャンセルも、
    // フレームの外で実行する（保存はファイル書き込みを伴うため）。
    if (m_saveProfileWindow.action != 0) {
        const int action = m_saveProfileWindow.action;
        m_saveProfileWindow.action = 0;
        if (action == 1) {
            SaveProfileFromWindow();
        } else {
            CloseSaveProfileWindow();
        }
    }

    // アップデートのパネルの操作（ダウンロード開始・中止・適用）も、フレームの外で実行する
    // （適用は自分のプロセスを終了させるため）。
    if (m_updateWindow.action != 0) {
        const int action = m_updateWindow.action;
        m_updateWindow.action = 0;
        if (action == 1) {
            m_updater.CancelDownload();
            CloseUpdateWindow();
        } else if (action == 2) {
            if (!m_updater.StartDownload()) {
                int percent = 0;
                std::wstring downloadError;
                m_updater.GetDownloadState(percent, downloadError);
                m_updateWindow.message = WideToUtf8(
                    L"更新ファイルをダウンロードできませんでした。\n" + downloadError);
                m_updateWindow.mode = UpdatePanelMode::DownloadFailed;
            } else {
                m_updateWindow.mode = UpdatePanelMode::Available;
                m_updateWindow.message.clear();
            }
        } else if (action == 3) {
            ApplyDownloadedUpdate();
            if (!m_running) {
                // ウィンドウは破棄済み（DestroyWindow した）。このフレームはここで終わり。
                m_modalFrameDrawn = true;
                return;
            }
        }
    }

    // 待機中のソースが残っていれば再接続タイマーを走らせ、無くなったら止める。
    UpdateWaitingTimer();

    // モーダルループ用タイマーが「直前に描いたか」を判定するための印。
    m_modalFrameDrawn = true;
}

// モーダルループ中にタイマーから呼ばれる 1 フレーム。
// 移動中は WM_SIZE が来ないので、ここでもクライアントサイズに合わせておく
// （変わっていなければ Renderer::Resize は何もしない）。
void App::RenderModalFrame() {
    if (m_rendering || !m_running) {
        return;
    }

    RECT client{};
    if (GetClientRect(m_hwnd, &client)) {
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        if (width > 8 && height > 8) {
            m_renderer.Resize(static_cast<UINT>(width), static_cast<UINT>(height));
        }
    }

    Render();

    // ここで描いたぶんは「タイマー由来」として印を戻す（WM_TIMER 側で見送るのは、
    // WM_SIZE などタイマー以外が直前に描いたときだけ）。
    m_modalFrameDrawn = false;
}

// メニュー操作中・移動／リサイズ中のどちらかであれば描画用タイマーを動かし、
// どちらでもなくなったら止める（MENU と SIZEMOVE は同時に起きることがあるので、
// 深さで両方を管理する）。
void App::UpdateModalRenderTimer() {
    const bool modal = (m_menuLoopDepth > 0) || (m_sizeMoveDepth > 0);

    if (modal) {
        if (!m_modalRenderTimer && m_hwnd != nullptr) {
            // SetTimer は失敗すると 0 を返す。成功したときだけフラグを立てる
            // （WM_DESTROY で KillTimer を呼びすぎないように）。
            if (SetTimer(m_hwnd, kModalRenderTimerId, kModalRenderIntervalMs, nullptr) != 0) {
                m_modalRenderTimer = true;
            }
        }
        return;
    }

    if (m_modalRenderTimer) {
        if (m_hwnd != nullptr) {
            KillTimer(m_hwnd, kModalRenderTimerId);
        }
        m_modalRenderTimer = false;
    }
}

void App::PruneClosedSources() {
    for (size_t i = 0; i < m_sources.size();) {
        // 待機中のソースは capture を持たないので、ここでは何もしない
        // （相手が見つかるのを待っているだけ）。
        if (m_sources[i].waiting || !m_sources[i].capture) {
            ++i;
            continue;
        }

        ICaptureSource* source = m_sources[i].capture.get();
        bool dead = source->IsClosed();
        if (!dead) {
            // ウィンドウのソースだけ、対象ウィンドウが閉じられたら「待機」に移す。
            // キャプチャデバイスのソースは TargetWindow() が nullptr なのでここでは死んでいない。
            const HWND target = source->TargetWindow();
            if (target != nullptr && !IsWindow(target)) {
                dead = true;
            }
        }
        if (dead) {
            // 設定（位置・トリミング・音声）を保ったまま待機状態にする。
            // アプリを起動し直したりデバイスを挿し直したら、タイマーが自動で繋ぎ直す。
            MoveSourceToWaiting(i);
            ++i;
        } else {
            ++i;
        }
    }
}

void App::AddSource() {
    if (!m_rtDevice || !m_renderer.Device()) {
        MessageBoxW(
            m_hwnd,
            L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONWARNING);
        return;
    }

    std::vector<WindowEntry> windows = EnumerateCapturableWindows(m_hwnd);
    if (windows.empty()) {
        MessageBoxW(
            m_hwnd,
            L"キャプチャできるウィンドウが見つかりませんでした。\n他のアプリのウィンドウを開いてから、もう一度試してみてね。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONINFORMATION);
        return;
    }

    const size_t index = ShowWindowPickerMenu(m_hwnd, windows);
    if (index == kNoWindow || index >= windows.size()) {
        return;
    }

    const WindowEntry entry = windows[index];
    SourceItem item;
    if (!CreateWindowSourceItem(item, entry)) {
        return;
    }

    PlaceNewSource(item);
    m_sources.push_back(std::move(item));
    m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
    UpdateTitle();
}

// ウィンドウのソースを作ってキャプチャを開始する（失敗したら理由を出して false）。
bool App::CreateWindowSourceItem(SourceItem& item, WindowEntry const& entry, bool quiet) {
    if (!m_rtDevice || !m_renderer.Device()) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    auto source = std::make_unique<CaptureSource>();
    try {
        source->Start(m_rtDevice, m_renderer.Device(), entry.hwnd, entry.title, item.cursorVisible);
    } catch (winrt::hresult_error const& error) {
        if (!quiet) {
            ShowCaptureError(m_hwnd, entry, error);
        }
        return false;
    } catch (...) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"キャプチャの開始中に予期しないエラーが発生しました。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    item.capture = std::move(source);
    item.audioDeviceId.clear();
    item.audioDeviceName.clear();

    // 復元・自動再接続の手がかり（実行ファイル名とタイトル）を覚えておく。
    // 他の種別の手がかりは消しておく（種別を変えたときに古い相手が残らないように）。
    item.restoreKind = SavedKind::Window;
    item.restoreWindowTitle = entry.title;
    item.restoreWindowExe = entry.processName;
    if (item.restoreWindowExe.empty() && entry.hwnd != nullptr) {
        DWORD processId = 0;
        GetWindowThreadProcessId(entry.hwnd, &processId);
        item.restoreWindowExe = ProcessImageName(processId);
    }
    item.restoreDevicePath.clear();
    item.restoreDeviceName.clear();
    item.restoreMonitorDevice.clear();
    item.restoreMonitorIndex = -1;
    item.restoreText = TextSettings{};
    item.restoreText.text.clear();
    item.waiting = false;
    return true;
}

// 画面全体（モニター）のソースを作ってキャプチャを開始する。
// モニター全体なので単一アプリの音声ではなく、音声はなし。
bool App::CreateMonitorSourceItem(
    SourceItem& item,
    HMONITOR monitor,
    std::wstring const& monitorName,
    bool quiet) {
    if (!m_rtDevice || !m_renderer.Device()) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }
    if (monitor == nullptr) {
        return false;
    }

    auto source = std::make_unique<CaptureSource>();
    try {
        source->StartMonitor(
            m_rtDevice,
            m_renderer.Device(),
            monitor,
            monitorName.empty() ? std::wstring(L"画面全体") : monitorName,
            item.cursorVisible);
    } catch (winrt::hresult_error const& error) {
        if (!quiet) {
            ShowMonitorCaptureError(m_hwnd, monitorName, error);
        }
        return false;
    } catch (...) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"画面全体のキャプチャの開始中に予期しないエラーが発生しました。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    item.capture = std::move(source);
    item.audioDeviceId.clear();
    item.audioDeviceName.clear();
    item.audioEnabled = false;

    // 復元の手がかり（HMONITOR は再起動で変わるので、デバイス名と並び順で覚える）。
    // 他の種別の手がかりは消しておく（種別を変えたときに古い相手が残らないように）。
    item.restoreKind = SavedKind::Monitor;
    item.restoreMonitorDevice.clear();
    item.restoreMonitorIndex = -1;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) {
        item.restoreMonitorDevice = info.szDevice;
        const std::vector<MonitorEntry> monitors = EnumerateMonitors();
        for (size_t i = 0; i < monitors.size(); ++i) {
            if (monitors[i].monitor == monitor) {
                item.restoreMonitorIndex = static_cast<int>(i);
                break;
            }
        }
    }
    item.restoreWindowExe.clear();
    item.restoreWindowTitle.clear();
    item.restoreDevicePath.clear();
    item.restoreDeviceName.clear();
    item.restoreText = TextSettings{};
    item.restoreText.text.clear();
    item.waiting = false;
    return true;
}

// 字幕のソースを作る（Direct2D + DirectWrite で文字をテクスチャにする）。
bool App::CreateTextSourceItem(SourceItem& item, TextSettings const& settings, bool quiet) {
    if (!m_renderer.Device()) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    auto source = std::make_unique<TextSource>();
    if (!source->Start(m_renderer.Device(), settings)) {
        if (!quiet) {
            ShowTextSourceError(m_hwnd);
        }
        return false;
    }

    // settings が item.restoreText 自身を指していることがある（待機中の字幕の再接続）ので、
    // 先に写しを取ってから item 側を書き換える。
    const TextSettings appliedSettings = settings;

    item.capture = std::move(source);
    item.audioDeviceId.clear();
    item.audioDeviceName.clear();
    item.audioEnabled = false;
    item.audioId = 0;
    item.audioSharedGraph = false;

    // 他の種別の手がかりは消しておく（種別を変えたときに古い相手が残らないように）。
    item.restoreKind = SavedKind::Text;
    item.restoreText = appliedSettings;
    item.restoreWindowExe.clear();
    item.restoreWindowTitle.clear();
    item.restoreDevicePath.clear();
    item.restoreDeviceName.clear();
    item.restoreMonitorDevice.clear();
    item.restoreMonitorIndex = -1;
    item.waiting = false;
    return true;
}

// 音声を出せるソースか（ウィンドウのアプリ音声と、キャプチャデバイスの録音デバイスだけ）。
bool App::SourceSupportsAudio(SourceItem const& item) {
    if (!item.capture) {
        return false;
    }
    if (dynamic_cast<TextSource*>(item.capture.get()) != nullptr) {
        return false;
    }
    if (auto* windowSource = dynamic_cast<CaptureSource*>(item.capture.get())) {
        return windowSource->TargetMonitor() == nullptr;
    }
    return dynamic_cast<VideoDeviceSource*>(item.capture.get()) != nullptr;
}

// ソースの種別（ソースプロパティの初期表示に使う）。
App::SourceKind App::SourceItemKind(SourceItem const& item) {
    if (!item.capture) {
        // 待機中のソースは、覚えておいた種別で答える。
        switch (item.restoreKind) {
        case SavedKind::CaptureDevice:
            return SourceKind::CaptureDevice;
        case SavedKind::Monitor:
            return SourceKind::Monitor;
        case SavedKind::Text:
            return SourceKind::Text;
        case SavedKind::Window:
        default:
            return SourceKind::Window;
        }
    }
    if (dynamic_cast<TextSource*>(item.capture.get()) != nullptr) {
        return SourceKind::Text;
    }
    if (auto* windowSource = dynamic_cast<CaptureSource*>(item.capture.get())) {
        return (windowSource->TargetMonitor() != nullptr) ? SourceKind::Monitor : SourceKind::Window;
    }
    return SourceKind::CaptureDevice;
}

void App::AddCaptureDevice() {
    if (!m_renderer.Device()) {
        MessageBoxW(
            m_hwnd,
            L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONWARNING);
        return;
    }

    std::vector<VideoDeviceEntry> devices = EnumerateVideoCaptureDevices();
    if (devices.empty()) {
        MessageBoxW(
            m_hwnd,
            L"映像キャプチャデバイスが見つかりませんでした。\n\n"
            L"・USB キャプチャボード（ゲーム機の HDMI 取り込みなど）や Web カメラが接続されているか確認してください。\n"
            L"・OBS など他のアプリがそのデバイスを使っていると、こちらからは開けません。\n"
            L"・DirectShow のデバイス一覧は、AmarecTV などと同じ並びです。\n"
            L"・接続した直後は、少し待ってからもう一度試してみてください。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONINFORMATION);
        return;
    }

    const size_t index = ShowVideoDevicePickerMenu(m_hwnd, devices);
    if (index == kNoVideoDevice || index >= devices.size()) {
        return;
    }

    const VideoDeviceEntry entry = devices[index];

    // 同じ名前を含む録音デバイス（「デジタル オーディオ インターフェイス (MiraBox Video Capture)」など）が
    // あれば、音声として自動で紐づける。映像と音声を 1 つの DirectShow グラフで開くので、AmarecTV と
    // 同じように「サウンド → 入力」のメーターも動く（音声の出力は初期状態では OFF）。
    AudioInputDeviceEntry matchedAudio;
    const bool hasMatchedAudio = FindMatchingAudioDevice(entry.friendlyName, matchedAudio);

    SourceItem item;
    if (!CreateDeviceSourceItem(
            item,
            entry,
            hasMatchedAudio ? matchedAudio.id : std::wstring(),
            hasMatchedAudio ? matchedAudio.friendlyName : std::wstring(),
            false)) {
        return;
    }

    PlaceNewSource(item);
    m_sources.push_back(std::move(item));
    m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
    UpdateTitle();
}

// 映像キャプチャデバイスのソースを作る。audioDeviceId が空でなければ、録音デバイスを
// 映像と同じ DirectShow グラフに同居させて開く（音声の出力は audioEnabled で決める）。
bool App::CreateDeviceSourceItem(
    SourceItem& item,
    VideoDeviceEntry const& entry,
    std::wstring const& audioDeviceId,
    std::wstring const& audioDeviceName,
    bool audioEnabled,
    bool quiet) {
    if (!m_renderer.Device()) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"Direct3D デバイスの準備ができていません。アプリを起動し直してみてください。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    WORD audioChannels = 2;
    DWORD audioRate = 48000;
    m_audio.OutputFormat(audioChannels, audioRate);

    uint64_t externalAudioId = 0;
    AudioPushCallback audioPush;
    if (!audioDeviceId.empty()) {
        std::wstring audioError;
        externalAudioId = m_audio.CreateExternalSource(
            audioDeviceName.empty() ? entry.friendlyName : audioDeviceName, audioError); // ミュートで作られる
        if (externalAudioId != 0) {
            audioPush = [this, externalAudioId](
                            BYTE const* data,
                            long length,
                            DWORD sampleRate,
                            WORD channelCount,
                            WORD bitsPerSample,
                            bool isFloat) {
                m_audio.PushExternalAudio(
                    externalAudioId, data, length, sampleRate, channelCount, bitsPerSample, isFloat);
            };
        }
    }

    auto source = std::make_unique<VideoDeviceSource>();
    try {
        if (externalAudioId != 0) {
            source->StartWithAudio(
                entry.devicePath, entry.friendlyName, audioDeviceId, audioPush, audioChannels, audioRate);
        } else {
            source->Start(entry.devicePath, entry.friendlyName);
        }
    } catch (winrt::hresult_error const& error) {
        if (externalAudioId != 0) {
            m_audio.RemoveSource(externalAudioId);
        }
        if (!quiet) {
            ShowDeviceCaptureError(m_hwnd, entry, error);
        }
        return false;
    } catch (...) {
        if (externalAudioId != 0) {
            m_audio.RemoveSource(externalAudioId);
        }
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"キャプチャデバイスの開始中に予期しないエラーが発生しました。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONWARNING);
        }
        return false;
    }

    // 音声側の接続に失敗していたら、受け口は片付ける（映像はそのまま使う）。
    bool sharedAudio = false;
    if (externalAudioId != 0) {
        sharedAudio = source->HasSharedAudio();
        if (!sharedAudio) {
            m_audio.RemoveSource(externalAudioId);
            externalAudioId = 0;
        }
    }

    item.capture = std::move(source);
    item.audioDeviceId = audioDeviceId;
    item.audioDeviceName = audioDeviceName;
    item.audioId = externalAudioId;
    item.audioSharedGraph = sharedAudio;
    // 復元・自動再接続の手がかり（DevicePath と表示名）。
    // 他の種別の手がかりは消しておく（種別を変えたときに古い相手が残らないように）。
    item.restoreKind = SavedKind::CaptureDevice;
    item.restoreDevicePath = entry.devicePath;
    item.restoreDeviceName = entry.friendlyName;
    item.restoreWindowExe.clear();
    item.restoreWindowTitle.clear();
    item.restoreMonitorDevice.clear();
    item.restoreMonitorIndex = -1;
    item.restoreText = TextSettings{};
    item.restoreText.text.clear();
    item.waiting = false;
    // 音声を ON で追加する場合は、ミュートを外してそのまま鳴らす。
    item.audioEnabled = audioEnabled && externalAudioId != 0;
    if (item.audioEnabled) {
        m_audio.SetSourceVolume(item.audioId, item.audioVolume);
        m_audio.SetExternalSourceMuted(item.audioId, false);
    }
    return true;
}

void App::ClearSources() {
    CloseSourcePropertiesWindow();
    CloseSourceVolumeWindow();
    // 二重音防止で逃がした出力先を元に戻す（音声そのものは RemoveAllSources で止まる）。
    for (SourceItem& item : m_sources) {
        UnrouteSourceAudioOutput(item);
    }
    m_sources.clear();
    m_audio.RemoveAllSources();
    m_selectedIndex = -1;
    m_hoverIndex = -1;
    ResetDrag();
    UpdateTitle();
}

void App::RemoveSource(size_t index) {
    if (index >= m_sources.size()) {
        return;
    }
    // ソースが減ると添え字がずれるので、音量窓は先に閉じる。
    CloseSourceVolumeWindow();
    StopSourceAudio(m_sources[index], true);
    m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(index));
    AdjustSelectionAfterRemoval(index);
    ResetDrag();
    UpdateTitle();
}

void App::PlaceNewSource(SourceItem& item) {
    RECT client{};
    GetClientRect(m_hwnd, &client);
    const float clientWidth = static_cast<float>(std::max<LONG>(1, client.right - client.left));
    const float clientHeight = static_cast<float>(std::max<LONG>(1, client.bottom - client.top));

    float aspect = item.capture ? item.capture->ContentAspect() : (16.0f / 9.0f);
    if (aspect <= 0.05f) {
        aspect = 16.0f / 9.0f;
    }

    // キャンバスの 45% 幅を基準に、元のウィンドウのアスペクト比で置く
    float pixelWidth = clientWidth * 0.45f;
    float pixelHeight = pixelWidth / aspect;
    if (pixelHeight > clientHeight * 0.75f) {
        pixelHeight = clientHeight * 0.75f;
        pixelWidth = pixelHeight * aspect;
    }

    item.w = std::clamp(pixelWidth / clientWidth, 0.05f, 0.95f);
    item.h = std::clamp(pixelHeight / clientHeight, 0.05f, 0.95f);

    // 追加するたびに少しずつずらして重ならないようにする
    const float step = 0.035f;
    const int slot = static_cast<int>(m_sources.size() % 6);
    item.x = (std::min)(0.06f + step * static_cast<float>(slot), 1.0f - item.w);
    item.y = (std::min)(0.10f + step * static_cast<float>(slot), 1.0f - item.h);
}

// ---------------------------------------------------------------------------
// ImGui（右クリックメニュー）
// ---------------------------------------------------------------------------

bool App::InitImGui() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    // フォント: Segoe UI を土台に、日本語フォントをマージする
    // （ImGui の標準フォントには日本語が無いため。探索順は qBlank-ja と同じ）。
    const UINT dpi = GetDpiForWindow(m_hwnd);
    const float dpiScale = (dpi > 0) ? static_cast<float>(dpi) / 96.0f : 1.0f;
    m_imguiScale = dpiScale;
    const float fontSize = 17.0f * dpiScale;

    ImFontGlyphRangesBuilder rangeBuilder;
    rangeBuilder.AddRanges(io.Fonts->GetGlyphRangesJapanese());
    rangeBuilder.AddText("↑↓←→");
    static ImVector<ImWchar> glyphRanges;
    rangeBuilder.BuildRanges(&glyphRanges);

    if (io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", fontSize) == nullptr) {
        io.Fonts->AddFontDefault();
    }
    constexpr wchar_t const* kJapaneseFontFiles[] = {
        L"C:\\Windows\\Fonts\\YuGothM.ttc",
        L"C:\\Windows\\Fonts\\YuGothR.ttc",
        L"C:\\Windows\\Fonts\\meiryo.ttc",
        L"C:\\Windows\\Fonts\\msgothic.ttc",
    };
    for (wchar_t const* fontFile : kJapaneseFontFiles) {
        if (GetFileAttributesW(fontFile) == INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        char fontPathUtf8[MAX_PATH * 3]{};
        if (WideCharToMultiByte(
                CP_UTF8, 0, fontFile, -1, fontPathUtf8, static_cast<int>(sizeof(fontPathUtf8)), nullptr, nullptr) <= 0) {
            continue;
        }
        ImFontConfig mergeConfig{};
        mergeConfig.MergeMode = true;
        if (io.Fonts->AddFontFromFileTTF(fontPathUtf8, fontSize, &mergeConfig, glyphRanges.Data) != nullptr) {
            break;
        }
    }

    // スタイル: ダークを土台に、キャンバスの選択枠と同じ青へ寄せる。
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.FrameRounding = 3.0f;
    style.WindowPadding = ImVec2(10.0f, 8.0f);
    style.ItemSpacing = ImVec2(8.0f, 5.0f);
    style.Colors[ImGuiCol_PopupBg] = ImVec4(0.10f, 0.11f, 0.13f, 1.0f);
    style.Colors[ImGuiCol_Header] = ImVec4(0.26f, 0.60f, 1.00f, 0.45f);
    style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.60f, 1.00f, 0.65f);
    style.Colors[ImGuiCol_HeaderActive] = ImVec4(0.26f, 0.60f, 1.00f, 0.85f);
    if (dpiScale != 1.0f) {
        style.ScaleAllSizes(dpiScale);
    }

    if (!ImGui_ImplWin32_Init(m_hwnd)) {
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(m_renderer.Device(), m_renderer.Context())) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }
    m_imguiReady = true;
    return true;
}

void App::ShutdownImGui() {
    if (!m_imguiReady) {
        return;
    }
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    m_imguiReady = false;
}

// ImGui が使えない状態でパネルを開こうとしたときの案内。
// 開く要求（requested）は立てない。立てたまま表示されないと、
// 「パネルが開いている」扱いが残ってキー入力や自動再接続が止まってしまうため。
void App::NotifyImGuiUnavailable() {
    MessageBoxW(
        m_hwnd,
        L"画面内パネル（右クリックメニュー・ソースプロパティなど）が使えない状態です。\n\n"
        L"起動時に初期化に失敗しています。グラフィックドライバーを更新してから、"
        L"MultiCapView を起動し直してみてください。\n"
        L"メニューバーからのソース追加とキー操作はそのまま使えます。",
        L"MultiCapView (MCV)",
        MB_OK | MB_ICONWARNING);
}

// ImGui がマウスを持っているか（ポップアップ・パネルの上、またはそのドラッグ中）。
// ImGui のフレームは毎フレーム回しているので、値は最新（直前のフレーム時点）になる。
bool App::IsImGuiCapturingMouse() const {
    if (!m_imguiReady) {
        return false;
    }
    return ImGui::GetIO().WantCaptureMouse;
}

void App::QueueContextMenuCommand(int index, UINT commandId) {
    m_pendingCommandIndex = index;
    m_pendingCommandId = commandId;
    m_pendingCommandValid = true;
}

// 右クリックメニューを ImGui のポップアップで出す。
// OnRightButtonUp が覚えた要求を、描画フレームの中で開く（同期的には出さない）。
void App::BuildContextMenuPopup() {
    constexpr char const* kPopupId = "##ContextMenu";

    if (m_contextMenuRequested) {
        m_contextMenuRequested = false;
        m_contextMenuOpen = true;
        ImGui::SetNextWindowPos(ImVec2(
            static_cast<float>(m_contextMenuPoint.x),
            static_cast<float>(m_contextMenuPoint.y)));
        ImGui::OpenPopup(kPopupId);
    }

    if (!ImGui::BeginPopup(kPopupId)) {
        m_contextMenuOpen = false;
        return;
    }

    if (m_contextMenuIndex < 0) {
        // 何もないところの右クリックは「ソース追加...」と「メニューバーを表示」
        // （スケーリング品質などはメニューバーに集約）。
        if (ImGui::MenuItem("ソース追加...")) {
            QueueContextMenuCommand(-1, kCommandAddSourceDialog);
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("メニューバーを表示", nullptr, m_menuBarVisible)) {
            QueueContextMenuCommand(-1, kCommandMenuBarVisible);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        return;
    }

    const int index = m_contextMenuIndex;
    if (static_cast<size_t>(index) >= m_sources.size() ||
        static_cast<int>(m_sources.size()) != m_contextMenuCount) {
        // 開いている間にソースの構成が変わったら、対象がずれる前に閉じる。
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    SourceItem const& item = m_sources[static_cast<size_t>(index)];
    const bool canvasFit = item.canvasFit;
    const bool hasCrop = item.HasCrop();
    const bool isFront = static_cast<size_t>(index) + 1 >= m_sources.size();
    const bool isBack = index <= 0;
    const bool audioCapable = SourceSupportsAudio(item);

    if (item.waiting) {
        // 待機中（相手の起動・接続待ち）のときは、そのことが分かるようにする。
        ImGui::TextDisabled("待機中（見つかると自動で接続します）");
        if (ImGui::MenuItem("今すぐ再接続を試す")) {
            QueueContextMenuCommand(index, kCommandSourceReconnect);
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
    }

    if (ImGui::MenuItem("ソースプロパティ...")) {
        QueueContextMenuCommand(index, kCommandSourceProperties);
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::MenuItem("ボリューム...", nullptr, false, audioCapable)) {
        QueueContextMenuCommand(index, kCommandSourceVolume);
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    if (ImGui::BeginMenu("順序")) {
        if (ImGui::MenuItem("最前面へ", nullptr, false, !isFront)) {
            QueueContextMenuCommand(index, kCommandSourceFront);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem("一つ上へ", "Ctrl+↑", false, !isFront)) {
            QueueContextMenuCommand(index, kCommandSourceUp);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem("一つ下へ", "Ctrl+↓", false, !isBack)) {
            QueueContextMenuCommand(index, kCommandSourceDown);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem("最背面へ", nullptr, false, !isBack)) {
            QueueContextMenuCommand(index, kCommandSourceBack);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndMenu();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("キャンバスに合わせる", nullptr, canvasFit)) {
        QueueContextMenuCommand(index, kCommandFitCanvas);
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::MenuItem("トリミングをリセット", nullptr, false, hasCrop)) {
        QueueContextMenuCommand(index, kCommandResetCrop);
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("このソースを削除", "Del")) {
        QueueContextMenuCommand(index, kCommandRemoveSource);
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("メニューバーを表示", nullptr, m_menuBarVisible)) {
        QueueContextMenuCommand(-1, kCommandMenuBarVisible);
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void App::ShowCanvasContextMenu(POINT const& point) {
    if (!m_imguiReady) {
        return;
    }
    m_contextMenuIndex = -1;
    m_contextMenuCount = static_cast<int>(m_sources.size());
    m_contextMenuPoint = point;
    m_contextMenuRequested = true;
}

void App::OnCommand(UINT commandId) {
    switch (commandId) {
    case kCommandAddSource:
        AddSource();
        break;
    case kCommandAddCaptureDevice:
        AddCaptureDevice();
        break;
    case kCommandAddSourceDialog:
        ShowSourceProperties(-1);
        break;
    case kCommandAddMonitor:
        ShowSourceProperties(-1, SourceKind::Monitor);
        break;
    case kCommandAddText:
        ShowSourceProperties(-1, SourceKind::Text);
        break;
    case kCommandClearSources:
        ClearSources();
        break;
    case kCommandRemoveSelected:
        if (m_selectedIndex >= 0) {
            RemoveSource(static_cast<size_t>(m_selectedIndex));
        }
        break;
    case kCommandExit:
        DestroyWindow(m_hwnd);
        break;
    case kCommandWindowFullscreen:
        ToggleWindowFullscreen();
        break;
    case kCommandMenuBarVisible:
        ToggleMenuBar();
        break;
    case kCommandAudioRouteNone:
        ChooseAudioRouteDestination(std::wstring(), std::wstring());
        break;
    case kCommandAudioRouteRestoreAll:
        RestoreAllAudioRoutes();
        break;
    case kCommandScaleNearest:
        SetScaleMode(ScaleMode::NearestNeighbor);
        break;
    case kCommandScaleBilinear:
        SetScaleMode(ScaleMode::Bilinear);
        break;
    case kCommandScaleBicubic:
        SetScaleMode(ScaleMode::Bicubic);
        break;
    case kCommandScaleLanczos3:
        SetScaleMode(ScaleMode::Lanczos3);
        break;
    case kCommandScaleNisSharpen:
        SetScaleMode(ScaleMode::NisSharpen);
        break;
    case kCommandProfileSaveAs:
        ShowSaveProfileWindow();
        break;
    case kCommandCheckUpdate:
        StartUpdateCheck(true);
        break;
    default:
        // 「プロファイル」の保存済み一覧と削除のサブメニュー（番号から名前を引く）
        if (commandId >= kCommandProfileApplyBase) {
            HandleProfileMenuCommand(commandId);
            break;
        }
        // 「二重音防止の出力退避先」のデバイス（メニューを開いたときに並べた順）
        if (commandId >= kCommandAudioRouteDeviceBase &&
            commandId < kCommandAudioRouteDeviceBase + kMaxAudioRouteDevices) {
            const size_t index = static_cast<size_t>(commandId - kCommandAudioRouteDeviceBase);
            if (index < m_audioRouteDevices.size()) {
                ChooseAudioRouteDestination(
                    m_audioRouteDevices[index].id, m_audioRouteDevices[index].friendlyName);
            }
        }
        break;
    }
}

void App::OnKeyDown(WPARAM key) {
    // ImGui のメニューやパネルが開いている間は、キー（矢印・Enter・Esc）は ImGui 側のもの。
    // 裏で Delete や Ctrl+↑ が効いてしまわないようにする。
    // ImGui が使えないときはパネル自体が出ないので、キー操作を止めない。
    if (m_imguiReady &&
        (m_contextMenuOpen || m_volumeWindow.open || m_sourceProperties.open ||
         m_updateWindow.open)) {
        return;
    }

    const bool controlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    if (controlDown && key == 'N') {
        // Ctrl+Shift+N はキャプチャデバイス、Ctrl+N はウィンドウ
        if (shiftDown) {
            AddCaptureDevice();
        } else {
            AddSource();
        }
        return;
    }
    if (controlDown && (key == VK_UP || key == VK_DOWN)) {
        // 選択中のソースの重なり順を 1 つ動かす（右クリックの「順序」と同じ）。
        if (m_selectedIndex >= 0) {
            if (key == VK_UP) {
                MoveSourceUp(m_selectedIndex);
            } else {
                MoveSourceDown(m_selectedIndex);
            }
        }
        return;
    }
    if (!controlDown && key == 'M') {
        // 選択中のソースの音声を ON / OFF
        if (m_selectedIndex >= 0) {
            ToggleSourceAudio(m_selectedIndex);
        }
        return;
    }
    if (key == VK_DELETE || key == VK_BACK) {
        if (m_selectedIndex >= 0) {
            RemoveSource(static_cast<size_t>(m_selectedIndex));
        }
        return;
    }
    if (key == VK_F11) {
        // ウィンドウ全体（ディスプレイ全体）の全画面表示。ソースの「キャンバスに合わせる」とは別。
        ToggleWindowFullscreen();
        return;
    }
    if (key == VK_ESCAPE) {
        if (m_fullscreen) {
            ExitWindowFullscreen();
            return;
        }
        m_selectedIndex = -1;
        return;
    }
}

void App::OnMouseMove(POINT const& point) {
    // ドラッグの終了は WM_LBUTTONUP / WM_CAPTURECHANGED / 右クリックで行う。
    // 以前はここで GetKeyState(VK_LBUTTON) を見て強制終了していたが、その判定が
    // ドラッグ開始直後に false になってしまい、「選択枠は出るのに掴んだまま動かせない」
    // 状態を作っていたため外した。

    // ImGui のポップアップやパネルの上では、ホバーやカーソル形状をキャンバス側で変えない。
    // ただしキャンバスのドラッグ中は、ImGui の上を通っても操作を途中で奪わない。
    if (m_dragIndex < 0 && IsImGuiCapturingMouse()) {
        m_hoverIndex = -1;
        return;
    }

    if (!m_trackingMouseLeave) {
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = m_hwnd;
        TrackMouseEvent(&track);
        m_trackingMouseLeave = true;
    }

    if (m_dragIndex >= 0) {
        ApplyDrag(point);
        return;
    }

    m_hoverIndex = HitTest(point);
    UpdateCursor(point);
}

void App::OnMouseLeave() {
    m_trackingMouseLeave = false;
    if (m_dragIndex < 0) {
        m_hoverIndex = -1;
    }
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
}

void App::OnLeftButtonDown(POINT const& point) {
    // ImGui のポップアップやパネルの上のクリックは、キャンバスの操作にしない。
    if (IsImGuiCapturingMouse()) {
        return;
    }

    SetFocus(m_hwnd);

    const int hit = HitTest(point);
    m_selectedIndex = hit;

    if (hit < 0) {
        ResetDrag();
        return;
    }

    SourceItem& item = m_sources[static_cast<size_t>(hit)];

    // Alt を押しながらなら、掴った辺をトリミングする（OBS の Alt + ドラッグ相当）
    const bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const int cropMask = altDown ? HitTestCropEdge(hit, point) : 0;

    m_dragIndex = hit;
    m_dragStart = point;
    m_dragOriginX = item.x;
    m_dragOriginY = item.y;
    m_dragOriginW = item.w;
    m_dragOriginH = item.h;

    if (cropMask != 0) {
        m_dragMode = DragMode::Crop;
        m_cropMask = cropMask;
        m_dragCorner = -1;

        RectF box{};
        if (GetSourceBoxPixels(hit, box)) {
            m_dragFitRect = FitInside(box, EffectiveAspect(item));
        } else {
            m_dragFitRect = box;
        }
        m_cropOriginLeft = item.cropLeft;
        m_cropOriginTop = item.cropTop;
        m_cropOriginRight = item.cropRight;
        m_cropOriginBottom = item.cropBottom;
    } else {
        m_cropMask = 0;
        m_dragCorner = HitTestCorner(hit, point);
        m_dragMode = (m_dragCorner >= 0) ? DragMode::Resize : DragMode::Move;
    }

    // ImGui が WM_LBUTTONDOWN の先頭で SetCapture しているので、ここでは
    // まだ自ウィンドウが持っていないときだけ取得する（再取得すると
    // WM_CAPTURECHANGED が飛んでドラッグが始まった直後に切られる）。
    if (GetCapture() != m_hwnd) {
        SetCapture(m_hwnd);
    }
}

void App::OnLeftButtonUp(POINT const& point) {
    if (m_dragIndex >= 0) {
        ResetDrag();
        if (GetCapture() == m_hwnd) {
            ReleaseCapture();
        }
        // ドラッグ中はホバーを更新していないので、離した位置で合わせ直す
        // （枠や音声ドットが、カーソルの下にあるソースにだけ出るように）。
        m_hoverIndex = HitTest(point);
    }
}

void App::OnRightButtonUp(POINT const& point) {
    // ImGui のポップアップやパネルの上の右クリックでは、別のメニューを開かない。
    if (IsImGuiCapturingMouse()) {
        return;
    }

    // メニューを開いている間はホバー表示を出さない
    m_hoverIndex = -1;

    // ドラッグ中にメニューを開くと状態が競合するので、ドラッグはここで打ち切る。
    if (m_dragIndex >= 0) {
        ResetDrag();
        if (GetCapture() == m_hwnd) {
            ReleaseCapture();
        }
    }

    const int hit = HitTest(point);
    if (hit >= 0) {
        // ソースの上では「プロパティ」「音声」「順序」「トリミング」「削除」のメニュー
        ShowSourceContextMenu(hit, point);
        return;
    }
    ShowCanvasContextMenu(point);
}

void App::ResetDrag() {
    m_dragIndex = -1;
    m_dragCorner = -1;
    m_dragMode = DragMode::None;
    m_cropMask = 0;
}

bool App::GetSourceBoxPixels(int index, RectF& box) const {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return false;
    }
    RECT client{};
    GetClientRect(m_hwnd, &client);
    const float clientWidth = static_cast<float>(std::max<LONG>(1, client.right - client.left));
    const float clientHeight = static_cast<float>(std::max<LONG>(1, client.bottom - client.top));

    const SourceItem& item = m_sources[static_cast<size_t>(index)];
    box = MakeRect(
        item.x * clientWidth,
        item.y * clientHeight,
        (item.x + item.w) * clientWidth,
        (item.y + item.h) * clientHeight);
    return true;
}

int App::HitTest(POINT const& point) const {
    for (int i = static_cast<int>(m_sources.size()) - 1; i >= 0; --i) {
        RectF box{};
        if (!GetSourceBoxPixels(i, box)) {
            continue;
        }
        if (point.x >= box.left && point.x <= box.right &&
            point.y >= box.top && point.y <= box.bottom) {
            return i;
        }
    }
    return -1;
}

int App::HitTestCorner(int index, POINT const& point) const {
    RectF box{};
    if (!GetSourceBoxPixels(index, box)) {
        return -1;
    }

    const float radius = 14.0f;
    const float corners[4][2] = {
        { box.left, box.top },
        { box.right, box.top },
        { box.left, box.bottom },
        { box.right, box.bottom },
    };

    int best = -1;
    float bestDistance = radius;
    for (int i = 0; i < 4; ++i) {
        const float dx = std::fabs(static_cast<float>(point.x) - corners[i][0]);
        const float dy = std::fabs(static_cast<float>(point.y) - corners[i][1]);
        const float distance = (std::max)(dx, dy); // 角は正方形の判定領域
        if (distance <= bestDistance) {
            bestDistance = distance;
            best = i;
        }
    }
    return best;
}

void App::ApplyDrag(POINT const& point) {
    if (m_dragIndex < 0 || static_cast<size_t>(m_dragIndex) >= m_sources.size()) {
        return;
    }

    RECT client{};
    GetClientRect(m_hwnd, &client);
    const float clientWidth = static_cast<float>(std::max<LONG>(1, client.right - client.left));
    const float clientHeight = static_cast<float>(std::max<LONG>(1, client.bottom - client.top));

    SourceItem& item = m_sources[static_cast<size_t>(m_dragIndex)];
    if (m_dragMode == DragMode::Crop) {
        ApplyCropDrag(point);
        return;
    }

    const float deltaX = static_cast<float>(point.x - m_dragStart.x) / clientWidth;
    const float deltaY = static_cast<float>(point.y - m_dragStart.y) / clientHeight;

    // ドラッグしたら「キャンバスに合わせる」は解除する（広げたままの配置ではなくなる）。
    item.canvasFit = false;

    // Shift を押している間は吸着しない。
    const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const float snapX = SnapTolerancePixels() / clientWidth;
    const float snapY = SnapTolerancePixels() / clientHeight;

    if (m_dragCorner < 0) {
        // 移動（キャンバスの外へも移動できる。最低 kKeepVisiblePx は内側に残す）
        float x = m_dragOriginX + deltaX;
        float y = m_dragOriginY + deltaY;
        if (!shiftDown) {
            std::vector<float> xs;
            std::vector<float> ys;
            CollectSnapEdges(m_dragIndex, xs, ys);
            float shift = 0.0f;
            if (FindSnapShift(x, x + m_dragOriginW, xs, snapX, shift)) {
                x += shift;
            }
            if (FindSnapShift(y, y + m_dragOriginH, ys, snapY, shift)) {
                y += shift;
            }
        }
        float w = m_dragOriginW;
        float h = m_dragOriginH;
        ClampSourceRectToCanvas(x, y, w, h, clientWidth, clientHeight);
        item.x = x;
        item.y = y;
        item.w = w;
        item.h = h;
        return;
    }

    // リサイズ（0: 左上, 1: 右上, 2: 左下, 3: 右下）
    const float minWidth = (std::min)(0.5f, 72.0f / clientWidth);
    const float minHeight = (std::min)(0.5f, 48.0f / clientHeight);

    float left = m_dragOriginX;
    float top = m_dragOriginY;
    float right = m_dragOriginX + m_dragOriginW;
    float bottom = m_dragOriginY + m_dragOriginH;

    if (m_dragCorner == 0 || m_dragCorner == 2) {
        left += deltaX;
    }
    if (m_dragCorner == 0 || m_dragCorner == 1) {
        top += deltaY;
    }
    if (m_dragCorner == 1 || m_dragCorner == 3) {
        right += deltaX;
    }
    if (m_dragCorner == 2 || m_dragCorner == 3) {
        bottom += deltaY;
    }

    // 動かしている辺だけを、ウィンドウの四辺や他のソースの四辺に吸着させる。
    if (!shiftDown) {
        std::vector<float> xs;
        std::vector<float> ys;
        CollectSnapEdges(m_dragIndex, xs, ys);
        if (m_dragCorner == 0 || m_dragCorner == 2) {
            left = SnapEdgeValue(left, xs, snapX);
        }
        if (m_dragCorner == 1 || m_dragCorner == 3) {
            right = SnapEdgeValue(right, xs, snapX);
        }
        if (m_dragCorner == 0 || m_dragCorner == 1) {
            top = SnapEdgeValue(top, ys, snapY);
        }
        if (m_dragCorner == 2 || m_dragCorner == 3) {
            bottom = SnapEdgeValue(bottom, ys, snapY);
        }
    }

    // 最小サイズ（掴んでいる辺を止める）
    if (right - left < minWidth) {
        if (m_dragCorner == 0 || m_dragCorner == 2) {
            left = right - minWidth;
        } else {
            right = left + minWidth;
        }
    }
    if (bottom - top < minHeight) {
        if (m_dragCorner == 0 || m_dragCorner == 1) {
            top = bottom - minHeight;
        } else {
            bottom = top + minHeight;
        }
    }

    float x = left;
    float y = top;
    float w = right - left;
    float h = bottom - top;
    ClampSourceRectToCanvas(x, y, w, h, clientWidth, clientHeight);

    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
}

// 吸着先の線（キャンバスの四辺 + 他のソースの四辺）を集める（正規化座標）。
void App::CollectSnapEdges(int excludeIndex, std::vector<float>& xs, std::vector<float>& ys) const {
    xs.clear();
    ys.clear();
    xs.push_back(0.0f);
    xs.push_back(1.0f);
    ys.push_back(0.0f);
    ys.push_back(1.0f);
    for (size_t i = 0; i < m_sources.size(); ++i) {
        if (static_cast<int>(i) == excludeIndex) {
            continue;
        }
        SourceItem const& other = m_sources[i];
        xs.push_back(other.x);
        xs.push_back(other.x + other.w);
        ys.push_back(other.y);
        ys.push_back(other.y + other.h);
    }
}

// 吸着の許容距離（ピクセル・DPI スケール済み）。
float App::SnapTolerancePixels() const {
    const UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96u;
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    return kSnapDistancePx * scale;
}

void App::UpdateCursor(POINT const& point) {
    if (m_dragIndex >= 0) {
        // ドラッグ中は操作に合ったカーソルを維持する
        if (m_dragMode == DragMode::Crop) {
            SetCursor(CropEdgeCursor(m_cropMask));
            return;
        }
        HCURSOR dragCursor = LoadCursorW(nullptr, IDC_SIZEALL);
        if (m_dragCorner == 0 || m_dragCorner == 3) {
            dragCursor = LoadCursorW(nullptr, IDC_SIZENWSE);
        } else if (m_dragCorner == 1 || m_dragCorner == 2) {
            dragCursor = LoadCursorW(nullptr, IDC_SIZENESW);
        }
        SetCursor(dragCursor);
        return;
    }

    HCURSOR cursor = LoadCursorW(nullptr, IDC_ARROW);
    const int hit = HitTest(point);
    if (hit >= 0) {
        const bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (altDown) {
            const int mask = HitTestCropEdge(hit, point);
            cursor = (mask != 0) ? CropEdgeCursor(mask) : LoadCursorW(nullptr, IDC_SIZEALL);
        } else {
            const int corner = HitTestCorner(hit, point);
            if (corner == 0 || corner == 3) {
                cursor = LoadCursorW(nullptr, IDC_SIZENWSE);
            } else if (corner == 1 || corner == 2) {
                cursor = LoadCursorW(nullptr, IDC_SIZENESW);
            } else {
                cursor = LoadCursorW(nullptr, IDC_SIZEALL);
            }
        }
    }
    SetCursor(cursor);
}

void App::UpdateTitle() {
    std::wstring title = L"MultiCapView (MCV)";
    if (!m_sources.empty()) {
        title += L" — ソース ";
        title += std::to_wstring(m_sources.size());
        const int audioCount = CountAudioSources();
        if (audioCount > 0) {
            title += L"（音声 ";
            title += std::to_wstring(audioCount);
            title += L"）";
        }
    }
    // 音声出力の喪失中・GPU デバイス消失中は、ダイアログを閉じたあとも
    // 状態が分かるようタイトルに残す。
    if (m_audioOutputLost) {
        title += L" ｜ 音声出力: 停止中（再接続中）";
    }
    if (m_renderer.IsDeviceRemoved()) {
        title += L" ｜ GPUデバイス消失（要再起動）";
    }
    // 今どの補間モードで描いているかが分かるようにしておく
    title += L" ｜ 補間: ";
    title += ScaleModeShortLabel(m_renderer.GetScaleMode());
    if (!m_currentProfileName.empty()) {
        title += L" ｜ ";
        title += TruncateMenuText(m_currentProfileName, 40);
    }
    if (m_hwnd) {
        SetWindowTextW(m_hwnd, title.c_str());
    }
}

void App::SetScaleMode(ScaleMode mode) {
    if (m_renderer.GetScaleMode() == mode) {
        return;
    }
    m_renderer.SetScaleMode(mode);
    UpdateScaleMenuChecks();
    UpdateTitle();
    Render(); // 次のフレームを待たずにすぐ反映する
}

void App::UpdateScaleMenuChecks() {
    if (!m_scaleMenu) {
        return;
    }
    CheckMenuRadioItem(
        m_scaleMenu,
        kCommandScaleNearest,
        kCommandScaleNisSharpen,
        ScaleCommandFor(m_renderer.GetScaleMode()),
        MF_BYCOMMAND);
}

void App::AdjustSelectionAfterRemoval(size_t removedIndex) {
    const int removed = static_cast<int>(removedIndex);

    if (m_selectedIndex == removed) {
        m_selectedIndex = -1;
    } else if (m_selectedIndex > removed) {
        --m_selectedIndex;
    }

    if (m_hoverIndex == removed) {
        m_hoverIndex = -1;
    } else if (m_hoverIndex > removed) {
        --m_hoverIndex;
    }

    if (m_dragIndex == removed) {
        m_dragIndex = -1;
        m_dragCorner = -1;
    } else if (m_dragIndex > removed) {
        --m_dragIndex;
    }

    // ソースプロパティで編集中のソースが消えたら、そのパネルは閉じる（別のソースを編集しないように）。
    if ((m_sourceProperties.open || m_sourceProperties.requested) &&
        m_sourceProperties.sourceIndex >= 0) {
        if (m_sourceProperties.sourceIndex == removed) {
            CloseSourcePropertiesWindow();
        } else if (m_sourceProperties.sourceIndex > removed) {
            --m_sourceProperties.sourceIndex;
        }
    }
}

void App::ShowSourceContextMenu(int index, POINT const& point) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    m_selectedIndex = index;

    if (!m_imguiReady) {
        return;
    }
    // 実際に出すのは描画フレームの中（BuildContextMenuPopup）。
    m_contextMenuIndex = index;
    m_contextMenuCount = static_cast<int>(m_sources.size());
    m_contextMenuPoint = point;
    m_contextMenuRequested = true;
}

void App::HandleSourceCommand(int index, UINT commandId) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    switch (commandId) {
    case kCommandSourceProperties:
        ShowSourceProperties(index);
        break;
    case kCommandSourceVolume:
        ShowSourceVolumeWindow(index);
        break;
    case kCommandFitCanvas:
        ToggleSourceCanvasFit(index);
        break;
    case kCommandResetCrop:
        ResetSourceCrop(index);
        break;
    case kCommandSourceFront:
        BringSourceToFront(index);
        break;
    case kCommandSourceUp:
        MoveSourceUp(index);
        break;
    case kCommandSourceDown:
        MoveSourceDown(index);
        break;
    case kCommandSourceBack:
        SendSourceToBack(index);
        break;
    case kCommandRemoveSource:
        RemoveSource(static_cast<size_t>(index));
        break;
    case kCommandSourceReconnect:
        if (m_sources[static_cast<size_t>(index)].waiting) {
            if (!ReconnectWaitingSource(static_cast<size_t>(index))) {
                MessageBoxW(
                    m_hwnd,
                    L"まだ見つかりませんでした。\n\n"
                    L"アプリを起動するか、キャプチャデバイスを接続してから、もう一度試してみてください\n"
                    L"（見つかり次第、自動でも繋ぎ直します）。",
                    L"MultiCapView (MCV)",
                    MB_OK | MB_ICONINFORMATION);
            }
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// キャンバスに合わせる（MCV のクライアント領域いっぱいに、アスペクト比を保って広げる）
// ---------------------------------------------------------------------------

void App::ToggleSourceCanvasFit(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];

    if (item.canvasFit) {
        // 広げる前の位置・サイズへ戻す。
        item.x = item.restoreX;
        item.y = item.restoreY;
        item.w = item.restoreW;
        item.h = item.restoreH;
        item.canvasFit = false;
        Render();
        return;
    }

    item.restoreX = item.x;
    item.restoreY = item.y;
    item.restoreW = item.w;
    item.restoreH = item.h;
    item.canvasFit = true;
    FitSourceToCanvas(index);
    Render();
}

void App::FitSourceToCanvas(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    RECT client{};
    GetClientRect(m_hwnd, &client);
    const float clientWidth = static_cast<float>(std::max<LONG>(1, client.right - client.left));
    const float clientHeight = static_cast<float>(std::max<LONG>(1, client.bottom - client.top));

    SourceItem& item = m_sources[static_cast<size_t>(index)];
    const RectF canvas = MakeRect(0.0f, 0.0f, clientWidth, clientHeight);
    const RectF fit = FitInside(canvas, EffectiveAspect(item));

    item.x = fit.left / clientWidth;
    item.y = fit.top / clientHeight;
    item.w = (std::max)(fit.Width(), 1.0f) / clientWidth;
    item.h = (std::max)(fit.Height(), 1.0f) / clientHeight;
}

// ウィンドウの大きさが変わったら、広げているソースを広げ直す。
void App::RefitSourcesToCanvas() {
    for (size_t i = 0; i < m_sources.size(); ++i) {
        if (m_sources[i].canvasFit) {
            FitSourceToCanvas(static_cast<int>(i));
        }
    }
}

// ---------------------------------------------------------------------------
// ウィンドウの全画面表示（ディスプレイ全体。ソースの「キャンバスに合わせる」とは別）
// ---------------------------------------------------------------------------

void App::ToggleWindowFullscreen() {
    if (m_fullscreen) {
        ExitWindowFullscreen();
    } else {
        EnterWindowFullscreen();
    }
}

void App::EnterWindowFullscreen() {
    if (m_fullscreen || !m_hwnd) {
        return;
    }

    m_fullscreenPlacement = WINDOWPLACEMENT{};
    m_fullscreenPlacement.length = sizeof(WINDOWPLACEMENT);
    if (!GetWindowPlacement(m_hwnd, &m_fullscreenPlacement)) {
        return;
    }
    m_fullscreenStyle = GetWindowLongPtrW(m_hwnd, GWL_STYLE);

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const HMONITOR monitorHandle = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitorHandle, &monitor)) {
        return;
    }

    // メニューバーを外して、枠のないウィンドウをモニター全体に広げる。
    // 戻すかどうかは「メニューバーを表示」の設定に従う（ExitWindowFullscreen）。
    if (GetMenu(m_hwnd) != nullptr) {
        SetMenu(m_hwnd, nullptr);
    }
    SetWindowLongPtrW(
        m_hwnd,
        GWL_STYLE,
        (m_fullscreenStyle & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP | WS_VISIBLE);
    SetWindowPos(
        m_hwnd,
        HWND_TOP,
        monitor.rcMonitor.left,
        monitor.rcMonitor.top,
        monitor.rcMonitor.right - monitor.rcMonitor.left,
        monitor.rcMonitor.bottom - monitor.rcMonitor.top,
        SWP_NOOWNERZORDER | SWP_FRAMECHANGED);

    m_fullscreen = true;
    UpdateFullscreenMenuCheck();
}

void App::ExitWindowFullscreen() {
    if (!m_fullscreen || !m_hwnd) {
        return;
    }
    m_fullscreen = false;

    SetWindowLongPtrW(m_hwnd, GWL_STYLE, m_fullscreenStyle);

    WINDOWPLACEMENT placement = m_fullscreenPlacement;
    placement.showCmd = SW_SHOWNORMAL;
    placement.flags = 0;
    SetWindowPlacement(m_hwnd, &placement);
    SetWindowPos(
        m_hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    // メニューバーは「メニューバーを表示」の設定に従って戻す
    // （非表示のまま全画面に入って出たら、非表示のまま戻る）。
    SyncMenuBarToWindow();
    UpdateFullscreenMenuCheck();
    UpdateMenuBarMenuChecks();
    Render();
}

void App::UpdateFullscreenMenuCheck() {
    if (!m_viewMenu) {
        return;
    }
    CheckMenuItem(
        m_viewMenu,
        kCommandWindowFullscreen,
        MF_BYCOMMAND | (m_fullscreen ? MF_CHECKED : MF_UNCHECKED));
}

// ---------------------------------------------------------------------------
// メニューバーの表示／非表示
// ---------------------------------------------------------------------------

void App::ToggleMenuBar() {
    SetMenuBarVisible(!m_menuBarVisible);
}

void App::SetMenuBarVisible(bool visible) {
    m_menuBarVisible = visible;
    SyncMenuBarToWindow();
    UpdateMenuBarMenuChecks();
}

void App::SyncMenuBarToWindow() {
    if (!m_hwnd) {
        return;
    }

    // 全画面中はメニューバーを出さない（枠のないウィンドウでモニター全体に広げるため）。
    const bool show = m_menuBarVisible && !m_fullscreen && m_menuBar != nullptr;
    const HMENU current = GetMenu(m_hwnd);

    if (show) {
        if (current != m_menuBar) {
            SetMenu(m_hwnd, m_menuBar);
        }
    } else {
        // 外したメニューは破棄せずに m_menuBar に持っておく
        // （次に表示するときにそのまま付け直す。破棄は OnDestroy で行う）。
        if (current != nullptr) {
            SetMenu(m_hwnd, nullptr);
        }
    }

    // メニューバーの有無でクライアント領域の高さが変わるので、枠を計算し直させる
    // （WM_SIZE が届いて、スワップチェーンと「キャンバスに合わせる」も合わせ直される）。
    SetWindowPos(
        m_hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    DrawMenuBar(m_hwnd);
}

void App::UpdateMenuBarMenuChecks() {
    if (!m_viewMenu) {
        return;
    }
    CheckMenuItem(
        m_viewMenu,
        kCommandMenuBarVisible,
        MF_BYCOMMAND | (m_menuBarVisible ? MF_CHECKED : MF_UNCHECKED));
}

void App::ToggleSourceAudio(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];

    // 待機中のソースは鳴らせないので、復帰したときに鳴らすかどうかだけを切り替える。
    if (item.waiting || !item.capture) {
        if (!KindSupportsAudio(item.restoreKind)) {
            return;
        }
        item.waitingAudio = !item.waitingAudio;
        UpdateTitle();
        return;
    }

    if (item.audioEnabled) {
        StopSourceAudio(item);
        UpdateTitle();
        return;
    }

    StartSourceAudio(index);
}

// 音声を ON にする（ウィンドウならプロセスループバック、キャプチャデバイスなら録音デバイス）。
// quiet … 失敗してもダイアログを出さない（復元・自動再接続のとき）。
void App::StartSourceAudio(int index, bool quiet) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];
    if (!item.capture) {
        return;
    }

    // 画面全体・字幕のソースには音声がない（単一アプリの音声でも録音デバイスでもない）。
    if (!SourceSupportsAudio(item)) {
        if (!quiet) {
            MessageBoxW(
                m_hwnd,
                L"このソース（画面全体／字幕）は音声を出力できません。\n\n"
                L"画面全体の音声はまだ取り込めません。音を出したいときは、\n"
                L"そのアプリのウィンドウを「ウィンドウ」のソースとして追加してください。",
                L"MultiCapView (MCV)",
                MB_OK | MB_ICONINFORMATION);
        }
        return;
    }

    // 1) ウィンドウ（アプリ）のソース: そのアプリの音だけをプロセスループバックで取る。
    const DWORD processId = item.capture->ProcessId();
    if (processId != 0) {
        // 二重音防止: キャプチャを始める前に、アプリの出力先を退避先へ逃がしておく。
        // （鳴らしながら出力先を変えると、アプリ側の音声セッションが作り直されて
        //   取り込みが途切れることがあるため。失敗しても音声は普通に鳴る）
        RouteSourceAudioOutput(item, quiet);

        std::wstring error;
        const uint64_t id = m_audio.AddSource(processId, error);
        if (id == 0) {
            // 音声を取れなかったので、逃がした出力先は元に戻す（無音のままにしない）。
            UnrouteSourceAudioOutput(item);
            if (!quiet) {
                ShowAudioStartError(m_hwnd, error, false);
            }
            return;
        }
        item.audioEnabled = true;
        item.audioId = id;
        m_audio.SetSourceVolume(id, item.audioVolume);
        UpdateTitle();
        return;
    }

    // 2) キャプチャデバイスのソース: 紐づけた録音デバイスを取る。
    if (item.audioDeviceId.empty()) {
        MessageBoxW(
            m_hwnd,
            L"このソースには音声入力デバイスがまだ紐づいていません。\n\n"
            L"ソースを右クリック → 「🔊 音声入力デバイスを選ぶ」から、\n"
            L"キャプチャボードの音声（「デジタル オーディオ インターフェイス」など）を選んでください。\n"
            L"選んだあとは、この「音声を出力する」や M キーで ON / OFF できます。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONINFORMATION);
        return;
    }

    // 映像キャプチャデバイスのソースは、録音デバイスを「映像と同じ DirectShow グラフ」で開く。
    // （AmarecTV と同じ構成。別のグラフで開くと音声が届かないキャプチャボードがあるため）
    if (dynamic_cast<VideoDeviceSource*>(item.capture.get()) != nullptr) {
        // すでに同じグラフに入っている: ミュートを外すだけで済む（映像は途切れない）。
        if (item.audioSharedGraph && item.audioId != 0) {
            m_audio.SetSourceVolume(item.audioId, item.audioVolume);
            m_audio.SetExternalSourceMuted(item.audioId, false);
            item.audioEnabled = true;
            UpdateTitle();
            return;
        }

        // まだ映像だけで開いている: 音声を同居させて開き直す（映像が一瞬途切れる）。
        std::wstring error;
        if (RestartVideoDevice(item, item.audioDeviceId, error)) {
            m_audio.SetSourceVolume(item.audioId, item.audioVolume);
            m_audio.SetExternalSourceMuted(item.audioId, false);
            item.audioEnabled = true;
            UpdateTitle();
            return;
        }

        // 同じグラフで開けなかったので、従来どおり別のグラフで録音デバイスを開く。
        std::wstring fallbackError;
        const uint64_t fallbackId = m_audio.AddInputSource(item.audioDeviceId, fallbackError);
        if (fallbackId != 0) {
            item.audioEnabled = true;
            item.audioId = fallbackId;
            item.audioSharedGraph = false;
            m_audio.SetSourceVolume(fallbackId, item.audioVolume);
            UpdateTitle();
            return;
        }

        std::wstring message = error.empty() ? fallbackError : error;
        if (!error.empty() && !fallbackError.empty()) {
            message += L"\n（別のグラフでも開けませんでした: " + fallbackError + L"）";
        }
        if (!quiet) {
            ShowAudioStartError(m_hwnd, message, true);
        }
        return;
    }

    std::wstring error;
    const uint64_t id = m_audio.AddInputSource(item.audioDeviceId, error);
    if (id == 0) {
        if (!quiet) {
            ShowAudioStartError(m_hwnd, error, true);
        }
        return;
    }
    item.audioEnabled = true;
    item.audioId = id;
    item.audioSharedGraph = false;
    m_audio.SetSourceVolume(id, item.audioVolume);
    UpdateTitle();
}

// キャプチャデバイスのソースに録音デバイスを紐づける（空の ID は「なし（ミュート）」）。
void App::SetSourceAudioDevice(int index, std::wstring deviceId, std::wstring deviceName) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];
    const bool wasEnabled = item.audioEnabled;

    // 映像キャプチャデバイスのソースは、録音デバイスを同じグラフに入れて開き直す。
    if (dynamic_cast<VideoDeviceSource*>(item.capture.get()) != nullptr) {
        // 同じデバイスを選び直しただけなら、グラフを組み直さない。
        if (deviceId == item.audioDeviceId && !deviceId.empty() && item.audioSharedGraph) {
            if (wasEnabled) {
                m_audio.SetExternalSourceMuted(item.audioId, false);
            }
            return;
        }

        item.audioDeviceId = std::move(deviceId);
        item.audioDeviceName = std::move(deviceName);

        std::wstring error;
        if (!item.audioDeviceId.empty()) {
            if (RestartVideoDevice(item, item.audioDeviceId, error)) {
                // 音声を出していたソースは、新しいデバイスでそのまま出し直す。
                m_audio.SetExternalSourceMuted(item.audioId, !wasEnabled);
                item.audioEnabled = wasEnabled;
                UpdateTitle();
                return;
            }

            // 同じグラフで開けなかった: 別のグラフで音声だけ取る。
            std::wstring fallbackError;
            const uint64_t fallbackId = m_audio.AddInputSource(item.audioDeviceId, fallbackError);
            if (fallbackId != 0) {
                item.audioId = fallbackId;
                item.audioSharedGraph = false;
                item.audioEnabled = wasEnabled;
                m_audio.SetSourceVolume(fallbackId, item.audioVolume);
                if (!wasEnabled) {
                    m_audio.RemoveSource(fallbackId);
                    item.audioId = 0;
                }
                UpdateTitle();
                return;
            }

            std::wstring message = error.empty() ? fallbackError : error;
            if (!error.empty() && !fallbackError.empty()) {
                message += L"\n（別のグラフでも開けませんでした: " + fallbackError + L"）";
            }
            ShowAudioStartError(m_hwnd, message, true);
            item.audioEnabled = false;
            UpdateTitle();
            return;
        }

        // 「なし（ミュート）」: 音声を外したグラフで映像を開き直す。
        if (item.audioSharedGraph || item.audioId != 0) {
            RestartVideoDevice(item, std::wstring(), error);
        }
        item.audioEnabled = false;
        item.audioSharedGraph = false;
        UpdateTitle();
        return;
    }

    // 選び直すときはいったん止める（別のデバイスの音が混ざらないように）。
    if (wasEnabled) {
        StopSourceAudio(item);
    }

    item.audioDeviceId = std::move(deviceId);
    item.audioDeviceName = std::move(deviceName);

    // 音声を出していたソースは、新しいデバイスでそのまま出し直す（「なし」なら止めたまま）。
    if (wasEnabled && !item.audioDeviceId.empty()) {
        StartSourceAudio(index);
        return;
    }
    UpdateTitle();
}

// 映像キャプチャデバイスのソースを、録音デバイスを「同じ DirectShow グラフ」に同居させて開き直す。
// audioDeviceId が空なら音声なしのグラフにする。
bool App::RestartVideoDevice(SourceItem& item, std::wstring const& audioDeviceId, std::wstring& errorText) {
    auto* videoSource = dynamic_cast<VideoDeviceSource*>(item.capture.get());
    if (videoSource == nullptr) {
        errorText = L"このソースは映像キャプチャデバイスではありません。";
        return false;
    }

    const std::wstring devicePath = videoSource->DevicePath();
    const std::wstring title = videoSource->Title();

    // 前の音声（別グラフで開いていたもの・同居で使っていた受け口）を止める。
    if (item.audioId != 0) {
        m_audio.RemoveSource(item.audioId);
        item.audioId = 0;
    }
    item.audioSharedGraph = false;

    // 同じデバイスを二重に開けないよう、先に止める。
    item.capture->Stop();

    auto replacement = std::make_unique<VideoDeviceSource>();
    if (audioDeviceId.empty()) {
        try {
            replacement->Start(devicePath, title);
        } catch (winrt::hresult_error const& error) {
            errorText = error.message().c_str();
            return false;
        }
        item.capture = std::move(replacement);
        return true;
    }

    // 同居する音声の受け口を先に作る（ミュート状態で作られる）。
    WORD channels = 2;
    DWORD rate = 48000;
    m_audio.OutputFormat(channels, rate);
    std::wstring audioError;
    const uint64_t externalId = m_audio.CreateExternalSource(item.audioDeviceName, audioError);

    if (externalId != 0) {
        AudioPushCallback push = [this, externalId](
                                      BYTE const* data,
                                      long length,
                                      DWORD sampleRate,
                                      WORD channelCount,
                                      WORD bitsPerSample,
                                      bool isFloat) {
            m_audio.PushExternalAudio(
                externalId, data, length, sampleRate, channelCount, bitsPerSample, isFloat);
        };

        try {
            replacement->StartWithAudio(devicePath, title, audioDeviceId, push, channels, rate);
        } catch (winrt::hresult_error const& error) {
            m_audio.RemoveSource(externalId);
            errorText = error.message().c_str();
            // 映像だけでも戻しておく（音声が理由で映像を失わないように）。
            auto plain = std::make_unique<VideoDeviceSource>();
            try {
                plain->Start(devicePath, title);
                item.capture = std::move(plain);
            } catch (...) {
                // 映像も開けない: 停止したまま（ソースは残る）
            }
            return false;
        }

        if (!replacement->HasSharedAudio()) {
            // 映像は開いたが、音声を同じグラフに入れられなかった。
            errorText = replacement->LastAudioError();
            if (errorText.empty()) {
                errorText = L"この録音デバイスを映像と同じグラフに接続できませんでした。";
            }
            m_audio.RemoveSource(externalId);
            item.capture = std::move(replacement);
            return false;
        }

        item.capture = std::move(replacement);
        item.audioId = externalId;
        item.audioSharedGraph = true;
        // 音量は開き直しても引き継ぐ（新しい受け口に同じ値を入れる）。
        m_audio.SetSourceVolume(externalId, item.audioVolume);
        return true;
    }

    // ミキサーが使えない（音声出力が初期化されていない）: 映像だけ開く。
    errorText = audioError;
    try {
        replacement->Start(devicePath, title);
    } catch (winrt::hresult_error const& error) {
        errorText = error.message().c_str();
        return false;
    }
    item.capture = std::move(replacement);
    return false;
}

void App::StopSourceAudio(SourceItem& item, bool releaseSharedAudio) {
    if (item.audioId != 0) {
        if (item.audioSharedGraph && !releaseSharedAudio) {
            // 映像と同じグラフはそのまま（音声エンドポイントを起こしたまま）にして、出力だけ止める。
            m_audio.SetExternalSourceMuted(item.audioId, true);
        } else {
            m_audio.RemoveSource(item.audioId);
            item.audioId = 0;
        }
    }
    if (releaseSharedAudio) {
        item.audioSharedGraph = false;
    }
    item.audioEnabled = false;

    // 二重音防止で逃がした出力先を元へ戻す（取り込みを止めてから戻す）。
    // アプリごとの出力先は Windows が覚えてしまうので、必ず戻す。
    UnrouteSourceAudioOutput(item);
}

// ---------------------------------------------------------------------------
// 二重音防止（アプリごとの出力先の退避）
// ウィンドウのソースの音声を ON にしている間だけ、そのアプリの Windows の出力先を
// 仮想デバイス（VB-Cable の CABLE Input など）へ逃がす。プロセスループバックは出力先に
// 依存せずに取れるので、MCV からは 1 つだけ鳴り、二重に聞こえない。
// ---------------------------------------------------------------------------

void App::RouteSourceAudioOutput(SourceItem& item, bool quiet) {
    if (item.audioOutputRouted || !item.capture) {
        return;
    }
    if (!m_audioRoute.IsTargetEnabled()) {
        return; // 「なし（無効）」のときは何もしない
    }
    const DWORD processId = item.capture->ProcessId();
    if (processId == 0) {
        return; // キャプチャデバイス・画面全体などは対象外
    }

    std::wstring reason;
    if (m_audioRoute.Redirect(processId, reason)) {
        item.audioOutputRouted = true;
        // 戻すときに相手を取り違えないよう、逃がした相手を覚えておく
        // （ウィンドウが閉じた後など、capture から ID が取れない場合でも戻せるように）。
        item.audioRoutedProcessId = processId;
        // 復元記録が上限に近づくと、古い記録が押し出されて消えることがある。
        // 上限そのものは AudioRoute 側の管理なので、ここではログで気づけるようにだけする。
        if (m_audioRoute.PendingRecordCount() >= m_audioRoute.PendingRecordLimit()) {
            OutputDebugStringW(
                L"[MCV/audio] 出力先の復元記録が上限付近です。古い記録が消える可能性があります。\n");
        }
        return;
    }

    // 切り替えられなくても、音声そのもの（プロセスループバック）は普通に取れて鳴る。
    // ただし二重に聞こえる状態になるので、手動で音声を ON にしたときは一度だけ知らせる
    // （復元・自動再接続のときや、すでに知らせた後はログだけにする）。
    OutputDebugStringW(L"[MCV/audio] 二重音防止で出力先を退避できませんでした: ");
    OutputDebugStringW(reason.c_str());
    OutputDebugStringW(L"\n");
    if (!quiet && !m_audioRouteFailureNotified) {
        m_audioRouteFailureNotified = true;
        std::wstring message =
            L"二重音防止のためアプリの出力先を退避しようとしましたが、切り替えられませんでした。\n\n";
        if (!reason.empty()) {
            message += reason;
            message += L"\n\n";
        }
        message +=
            L"音声そのものは鳴りますが、元のアプリと MultiCapView の両方から聞こえて"
            L"二重になることがあります。\n"
            L"メニュー「音声 → 二重音防止の出力退避先」の設定を確認してみてください。";
        MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
    }
}

void App::UnrouteSourceAudioOutput(SourceItem& item) {
    if (!item.audioOutputRouted) {
        return;
    }
    // 逃がしたときに覚えた相手へ戻す。capture がもう無い・ID が取れない場合でも、
    // 印だけ消して戻し損ねる（記録が静かに残る／消える）ことがないようにする。
    DWORD processId = item.audioRoutedProcessId;
    if (processId == 0 && item.capture) {
        processId = item.capture->ProcessId();
    }
    item.audioOutputRouted = false;
    item.audioRoutedProcessId = 0;
    if (processId != 0) {
        m_audioRoute.Restore(processId);
    } else {
        OutputDebugStringW(
            L"[MCV/audio] 退避した相手が分からないため、出力先を戻せませんでした。"
            L"メニュー「音声 → 退避中の出力先をすべて元に戻す」で戻してください。\n");
    }
}

void App::ChooseAudioRouteDestination(std::wstring deviceId, std::wstring friendlyName) {
    const bool saved = m_audioRoute.SetTarget(std::move(deviceId), std::move(friendlyName));
    // 退避先を変えたら、退避に失敗したときの案内はもう一度出してよいことにする。
    m_audioRouteFailureNotified = false;
    if (!saved) {
        // 保存できないと、退避先だけでなく「戻すための記録」も次回へ残らない。
        // 静かに失われないよう、その場で知らせる。
        OutputDebugStringW(L"[MCV/audio] 二重音防止の設定を mcv_settings.ini に保存できませんでした\n");
        std::wstring message =
            L"二重音防止の設定を保存できませんでした。\n\n"
            L"この起動中は設定が有効ですが、MultiCapView を終了すると退避先の設定と、"
            L"出力先を元に戻すための記録が残らないことがあります。\n"
            L"MultiCapView.exe のあるフォルダーへ書き込めるか確認してみてください"
            L"（Program Files の中など、書き込みできない場所では保存できません）。";
        if (!m_audioRoute.SettingsPath().empty()) {
            message += L"\n\nファイル: " + m_audioRoute.SettingsPath();
        }
        MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
    }

    // すでに音声を出しているソースの「逃がしている」印を、実際の状態に合わせる。
    // 退避先を選んだ時点で音声 ON のソースは、ここで逃がす（セッション中もすぐ反映）。
    for (SourceItem& item : m_sources) {
        if (!item.audioEnabled || !item.capture) {
            continue;
        }
        const DWORD processId = item.capture->ProcessId();
        if (processId == 0) {
            continue;
        }
        if (m_audioRoute.IsTargetEnabled()) {
            RouteSourceAudioOutput(item);
        }
        item.audioOutputRouted = m_audioRoute.IsRedirected(processId);
        item.audioRoutedProcessId = item.audioOutputRouted ? processId : 0;
    }
    UpdateTitle();
}

// 「音声 → 二重音防止の出力退避先」を開くたびに中身を作り直す（接続中の再生デバイスの一覧）。
void App::FillAudioRouteMenu(HMENU menu) {
    if (!menu) {
        return;
    }
    while (GetMenuItemCount(menu) > 0) {
        DeleteMenu(menu, 0, MF_BYPOSITION);
    }

    AppendMenuW(menu, MF_STRING, kCommandAudioRouteNone, L"なし（無効）");
    if (!m_audioRoute.IsTargetEnabled()) {
        CheckMenuItem(menu, kCommandAudioRouteNone, MF_BYCOMMAND | MF_CHECKED);
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // この Windows で切り替え自体が使えないときは、そのことを出す（選んでも仄かない）。
    if (!m_audioRoute.IsAvailable()) {
        std::wstring label = L"（この Windows では使えません）" +
                              TruncateMenuText(m_audioRoute.UnavailableReason(), 48);
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, label.c_str());
        return;
    }

    m_audioRouteDevices = EnumerateAudioOutputDevices();
    if (m_audioRouteDevices.empty()) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"（接続中の再生デバイスが見つかりません）");
        return;
    }

    bool matched = false;
    const size_t limit =
        (std::min)(m_audioRouteDevices.size(), static_cast<size_t>(kMaxAudioRouteDevices));
    for (size_t i = 0; i < limit; ++i) {
        const AudioOutputDeviceEntry& device = m_audioRouteDevices[i];
        std::wstring label = device.friendlyName.empty() ? device.id : device.friendlyName;
        label = TruncateMenuText(label, 60);
        const UINT commandId = kCommandAudioRouteDeviceBase + static_cast<UINT>(i);
        AppendMenuW(menu, MF_STRING, commandId, label.c_str());
        if (m_audioRoute.IsTargetEnabled() && device.id == m_audioRoute.TargetDeviceId()) {
            CheckMenuItem(menu, commandId, MF_BYCOMMAND | MF_CHECKED);
            matched = true;
        }
    }

    // 選んだデバイスが今つながっていない（VB-Cable を外した等）ときは、そのことを出す。
    if (m_audioRoute.IsTargetEnabled() && !matched) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        std::wstring label = L"（未接続）" + TruncateMenuText(m_audioRoute.TargetDeviceName(), 52);
        AppendMenuW(menu, MF_STRING | MF_GRAYED | MF_CHECKED, 0, label.c_str());
    }
}

void App::RestoreAllAudioRoutes() {
    std::wstring report;
    const int restored = m_audioRoute.RestoreAll(report);
    // すべて戻せたときだけ、ソース側の印も戻す（音声は ON のままなので、次に OFF にしても何もしない）。
    // 戻せなかった分があるときは印を残しておく。印を消してしまうと、音声を OFF にしたときに
    // もう一度戻しに行く機会が無くなり、記録だけが静かに残ってしまうため。
    if (report.empty()) {
        for (SourceItem& item : m_sources) {
            item.audioOutputRouted = false;
            item.audioRoutedProcessId = 0;
        }
    }

    std::wstring message;
    if (restored > 0) {
        message = L"アプリの出力先を " + std::to_wstring(restored) + L" 件、元に戻しました。";
    } else if (report.empty()) {
        message = L"戻す必要のある出力先はありませんでした。";
    } else {
        message = L"出力先を元に戻せませんでした。";
    }
    if (!report.empty()) {
        message += L"\n\n";
        message += report;
        message +=
            L"\n戻せなかった分は記録に残っています。対象のアプリを起動してから、"
            L"もう一度このメニューを選んでみてください。";
    }
    MessageBoxW(
        m_hwnd,
        message.c_str(),
        L"MultiCapView (MCV)",
        MB_OK | (report.empty() ? MB_ICONINFORMATION : MB_ICONWARNING));
}

int App::CountAudioSources() const {
    int count = 0;
    for (SourceItem const& item : m_sources) {
        if (item.audioEnabled) {
            ++count;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// ソースごとの音量（右クリックメニュー「ボリューム...」）
// キャンバス内の ImGui パネルで出す（フェーズ2）。開く要求だけ立てておき、
// 実際の表示は描画フレームの中（BuildVolumePanel）で行う。
// ---------------------------------------------------------------------------

void App::ShowSourceVolumeWindow(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    if (!m_imguiReady) {
        NotifyImGuiUnavailable();
        return;
    }

    // 既に開いているパネルがあれば閉じてから、このソースのパネルを開き直す（二重に開かない）。
    CloseSourceVolumeWindow();

    SourceItem& item = m_sources[static_cast<size_t>(index)];
    m_selectedIndex = index;

    m_volumeWindow.sourceIndex = index;
    // このソースの今の音量をスライダーの初期値にする。
    m_volumeWindow.percent = std::clamp(
        static_cast<int>(std::lround(item.audioVolume * 100.0f)), 0, 100);

    // マウスのすぐ横に出す（ImGui の座標系＝クライアント座標に直し、
    // キャンバスの外にはみ出さないようクライアント領域内に収める）。
    POINT anchor{};
    GetCursorPos(&anchor);
    ScreenToClient(m_hwnd, &anchor);
    anchor.x += static_cast<LONG>(12.0f * m_imguiScale);
    anchor.y += static_cast<LONG>(12.0f * m_imguiScale);
    RECT client{};
    GetClientRect(m_hwnd, &client);
    const LONG maxX = (std::max)(0L, client.right - static_cast<LONG>(280.0f * m_imguiScale));
    const LONG maxY = (std::max)(0L, client.bottom - static_cast<LONG>(104.0f * m_imguiScale));
    anchor.x = std::clamp(anchor.x, 0L, maxX);
    anchor.y = std::clamp(anchor.y, 0L, maxY);
    m_volumeWindow.anchor = anchor;

    // タイトルは ImGui 用に UTF-8 で持つ（末尾の ## 以降は表示されない ID 部分）。
    std::wstring title = L"ボリューム";
    if (item.capture && !item.capture->Title().empty()) {
        title += L" - ";
        title += TruncateMenuText(item.capture->Title(), 48);
    }
    title += L"##VolumePanel";
    const int utf8Length = WideCharToMultiByte(
        CP_UTF8, 0, title.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Length > 1) {
        m_volumeWindow.title.resize(static_cast<size_t>(utf8Length - 1));
        WideCharToMultiByte(
            CP_UTF8, 0, title.c_str(), -1,
            m_volumeWindow.title.data(), utf8Length, nullptr, nullptr);
    }
    if (m_volumeWindow.title.empty()) {
        m_volumeWindow.title = "ボリューム##VolumePanel";
    }

    m_volumeWindow.requested = true;
}

void App::CloseSourceVolumeWindow() {
    m_volumeWindow = VolumeWindow{};
}

// スライダーの位置を、そのソースの音量（と鳴っている音）へすぐ反映する。
void App::ApplyVolumePercent(int percent) {
    const int index = m_volumeWindow.sourceIndex;
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return; // ソースが消えていたら、パネル側の検証で閉じる
    }

    SourceItem& item = m_sources[static_cast<size_t>(index)];
    item.audioVolume = static_cast<float>(std::clamp(percent, 0, 100)) / 100.0f;
    if (item.audioId != 0) {
        // ミックススレッドが次のバッファから新しい音量で加算する（鳴らしながら変わる）。
        m_audio.SetSourceVolume(item.audioId, item.audioVolume);
    }
}

// 音量パネルを ImGui で出す（Render の ImGui フレームの中で呼ぶ）。
void App::BuildVolumePanel() {
    bool justOpened = false;
    if (m_volumeWindow.requested) {
        m_volumeWindow.requested = false;
        m_volumeWindow.open = true;
        justOpened = true;
        ImGui::SetNextWindowPos(ImVec2(
            static_cast<float>(m_volumeWindow.anchor.x),
            static_cast<float>(m_volumeWindow.anchor.y)), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(
            280.0f * m_imguiScale, 104.0f * m_imguiScale), ImGuiCond_Always);
    }
    if (!m_volumeWindow.open) {
        return;
    }

    const int index = m_volumeWindow.sourceIndex;
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        // 対象のソースが無くなっていたら閉じる。
        CloseSourceVolumeWindow();
        return;
    }

    bool open = true;
    if (ImGui::Begin(m_volumeWindow.title.c_str(), &open,
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize)) {
        if (justOpened) {
            // 開いたらすぐ矢印キーで微調整できるように、スライダーへフォーカスを置く。
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x);
        const bool sliderChanged = ImGui::SliderInt("##volume", &m_volumeWindow.percent, 0, 100, "%d%%");
        const bool sliderFocused = ImGui::IsItemFocused();
        ImGui::PopItemWidth();
        if (sliderChanged) {
            // ドラッグの途中も含めて、変わるたびに音量を反映する。
            ApplyVolumePercent(m_volumeWindow.percent);
        }
        if (sliderFocused) {
            // 旧トラックバーと同じキー操作（PageUp / PageDown で 10 ずつ）。
            if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) {
                m_volumeWindow.percent = std::clamp(m_volumeWindow.percent + 10, 0, 100);
                ApplyVolumePercent(m_volumeWindow.percent);
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) {
                m_volumeWindow.percent = std::clamp(m_volumeWindow.percent - 10, 0, 100);
                ApplyVolumePercent(m_volumeWindow.percent);
            }
        }

        // 「閉じる」ボタンは右下（旧窓のレイアウトと同じ）。
        const float buttonWidth = 88.0f * m_imguiScale;
        const float offsetX = (std::max)(0.0f, ImGui::GetContentRegionAvail().x - buttonWidth);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offsetX);
        if (ImGui::Button("閉じる", ImVec2(buttonWidth, 0.0f))) {
            open = false;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            open = false;
        }
    }
    ImGui::End();

    if (!open) {
        CloseSourceVolumeWindow();
    }
}

// ---------------------------------------------------------------------------
// ソースプロパティ（「ソース追加...」と右クリックの「ソースプロパティ...」で共通）
// キャンバス内の ImGui パネルで出す（フェーズ3）。開く要求だけ立てておき、
// 実際の表示は描画フレームの中（BuildSourcePropertiesPanel）で行う。
// OK / キャンセルもフレーム内では実行せず、Render の最後で実行する
// （ApplySourceSettings が Render() を直接呼ぶため）。
// ---------------------------------------------------------------------------

void App::ShowSourceProperties(int index, SourceKind initialKind) {
    if (!m_imguiReady) {
        NotifyImGuiUnavailable();
        return;
    }
    if (m_sourceProperties.open || m_sourceProperties.requested) {
        CloseSourcePropertiesWindow();
    }

    const bool editing = index >= 0 && static_cast<size_t>(index) < m_sources.size();
    if (!editing) {
        index = -1;
    }

    // 開いた時点の一覧を使う（閉じるまで保持する）。
    m_sourceProperties = SourcePropertiesWindow{};
    m_sourceProperties.sourceIndex = editing ? index : -1;
    m_sourceProperties.windows = EnumerateCapturableWindows(m_hwnd);
    m_sourceProperties.devices = EnumerateVideoCaptureDevices();
    m_sourceProperties.audioDevices = EnumerateAudioInputDevices();
    m_sourceProperties.monitors = EnumerateMonitors();
    m_sourceProperties.fontChoices.assign(kFontChoices, kFontChoices + _countof(kFontChoices));

    // 初期値（編集なら今のソースの設定、新規なら指定された種別）
    SourceKind kind = initialKind;
    TextSettings textSettings;
    bool audioEnabled = false;
    bool cursorVisible = false;
    if (editing) {
        SourceItem const& item = m_sources[static_cast<size_t>(index)];
        audioEnabled = item.waiting ? item.waitingAudio : item.audioEnabled;
        cursorVisible = item.cursorVisible;
        kind = SourceItemKind(item);
        if (auto* textSource = dynamic_cast<TextSource*>(item.capture.get())) {
            textSettings = textSource->Settings();
        } else if (!item.capture) {
            // 待機中（まだ繋がっていない）の字幕は、覚えておいた設定を出す。
            textSettings = item.restoreText;
        }
    }
    m_sourceProperties.kind = kind;
    m_sourceProperties.textSettings = textSettings;
    m_sourceProperties.cursorVisible = cursorVisible;
    // 画面全体・字幕は音声なし（チェックボックスも出さない）
    m_sourceProperties.audioEnabled =
        audioEnabled && kind != SourceKind::Monitor && kind != SourceKind::Text;
    CopyUtf8ToBuffer(
        WideToUtf8(textSettings.text),
        m_sourceProperties.textBuffer,
        _countof(m_sourceProperties.textBuffer));
    CopyUtf8ToBuffer(
        WideToUtf8(textSettings.fontFamily),
        m_sourceProperties.fontBuffer,
        _countof(m_sourceProperties.fontBuffer));
    m_sourceProperties.title = editing
        ? "ソースプロパティ##SourceProperties"
        : "ソースを追加##SourceProperties";

    // 種別・一覧・音声の初期状態
    UpdateSourcePropertiesState();
    m_sourceProperties.resizeRequested = true;

    m_propertiesAction = 0;
    m_sourceProperties.requested = true;
}

void App::CloseSourcePropertiesWindow() {
    m_sourceProperties = SourcePropertiesWindow{};
}

void App::PopulateSourcePropertiesTargets() {
    SourcePropertiesWindow& state = m_sourceProperties;
    state.targetLabels.clear();
    switch (state.kind) {
    case SourceKind::Window:
        for (size_t i = 0; i < state.windows.size(); ++i) {
            WindowEntry const& entry = state.windows[i];
            std::wstring label = TruncateMenuText(entry.title, 60);
            if (!entry.processName.empty()) {
                label += L"  —  ";
                label += TruncateMenuText(entry.processName, 28);
            }
            // 同じ表示の項目が並んでも ImGui の ID が衝突しないよう、末尾に見えない ID を付ける。
            state.targetLabels.push_back(WideToUtf8(label) + "##t" + std::to_string(i));
        }
        break;
    case SourceKind::CaptureDevice:
        for (size_t i = 0; i < state.devices.size(); ++i) {
            state.targetLabels.push_back(
                WideToUtf8(TruncateMenuText(state.devices[i].friendlyName, 70)) +
                "##t" + std::to_string(i));
        }
        break;
    case SourceKind::Monitor:
        for (size_t i = 0; i < state.monitors.size(); ++i) {
            state.targetLabels.push_back(
                WideToUtf8(state.monitors[i].label) + "##t" + std::to_string(i));
        }
        break;
    case SourceKind::Text:
    default:
        // 字幕は「取り込み対象」がない（テキストと見た目だけを設定する）。
        break;
    }
}

void App::PopulateSourcePropertiesAudio() {
    SourcePropertiesWindow& state = m_sourceProperties;
    state.audioLabels.clear();
    if (state.kind == SourceKind::Window) {
        state.audioLabels.push_back(WideToUtf8(L"（このウィンドウの音声）") + "##a0");
        state.audioIndex = 0;
    } else if (state.kind == SourceKind::Monitor || state.kind == SourceKind::Text) {
        // 画面全体は単一アプリの音声ではなく、字幕はそもそも音声を持たない。
        state.audioLabels.push_back(WideToUtf8(L"（音声なし）") + "##a0");
        state.audioIndex = 0;
    } else if (state.audioDevices.empty()) {
        state.audioLabels.push_back(WideToUtf8(L"（録音デバイスが見つかりません）") + "##a0");
        state.audioIndex = 0;
    } else {
        state.audioLabels.push_back(WideToUtf8(L"なし") + "##a0");
        for (size_t i = 0; i < state.audioDevices.size(); ++i) {
            state.audioLabels.push_back(
                WideToUtf8(TruncateMenuText(state.audioDevices[i].friendlyName, 70)) +
                "##a" + std::to_string(i + 1));
        }
        state.audioIndex = std::clamp(
            state.audioIndex, 0, static_cast<int>(state.audioLabels.size()) - 1);
    }
}

bool App::SelectSourcePropertiesAudioDevice(std::wstring const& deviceId) {
    SourcePropertiesWindow& state = m_sourceProperties;
    if (deviceId.empty()) {
        return false;
    }
    for (size_t i = 0; i < state.audioDevices.size(); ++i) {
        if (state.audioDevices[i].id == deviceId) {
            // 0 番目は「なし」なので、1 つずらす。
            state.audioIndex = static_cast<int>(i) + 1;
            return true;
        }
    }
    return false;
}

// 選んでいる映像キャプチャデバイスに合う録音デバイス（同じ名前を含むもの）を選ぶ。
void App::AutoPairSourcePropertiesAudio() {
    SourcePropertiesWindow& state = m_sourceProperties;
    if (state.kind != SourceKind::CaptureDevice) {
        return;
    }
    const int targetIndex = state.targetIndex;
    if (targetIndex < 0 || static_cast<size_t>(targetIndex) >= state.devices.size()) {
        return;
    }
    AudioInputDeviceEntry matched;
    if (FindMatchingAudioDevice(state.devices[static_cast<size_t>(targetIndex)].friendlyName, matched)) {
        SelectSourcePropertiesAudioDevice(matched.id);
    }
}

void App::UpdateSourcePropertiesHint() {
    SourcePropertiesWindow& state = m_sourceProperties;

    std::wstring hint;
    if (state.kind == SourceKind::Window) {
        hint = L"ウィンドウの音声は、そのアプリの音をそのまま取り込みます。\n"
               L"「音声を出力する」で鳴らす／止めるを切り替えられます。\n"
               L"「マウスカーソルを表示する」をオンにすると、カーソルも一緒に映ります。";
    } else if (state.kind == SourceKind::Monitor) {
        hint = L"画面全体（モニター全体）をそのまま映します。\n"
               L"「マウスカーソルを表示する」でカーソルも映せます。\n"
               L"音声はありません（画面全体の音はまだ取り込めません）。";
    } else if (state.kind == SourceKind::Text) {
        hint = L"文字をテクスチャにして、ほかのソースの上に重ねます。\n"
               L"背景色のアルファを 0 にすると、文字と縁取りだけになります。";
    } else if (state.audioDevices.empty()) {
        hint = L"録音デバイスが見つかりません。音声を出すときは、キャプチャボードを接続してから\n"
               L"この画面を開き直してください（映像だけでも追加できます）。";
    } else {
        if (state.audioIndex <= 0) {
            hint = L"音声を出さない場合はこのままです。あとから「ソースプロパティ...」で選び直せます。";
        } else {
            hint = L"キャプチャデバイスに合う録音デバイスを自動で選んでいます。\n"
                   L"別のデバイスや「なし」にも変更できます。";
        }
    }
    state.hintText = WideToUtf8(hint);
}

void App::UpdateSourcePropertiesState() {
    SourcePropertiesWindow& state = m_sourceProperties;

    PopulateSourcePropertiesTargets();

    // 選ぶ行: 編集ならそのソースの今の対象（待機中なら覚えておいた手がかり）に合わせる。
    // 新規のときだけ先頭を選んでおく（編集で見つからないときは、勝手に別の対象へ
    // 切り替えないよう未選択のままにする。OK を押すと「取り込み対象をお選びください」になる）。
    const bool editing =
        state.sourceIndex >= 0 && static_cast<size_t>(state.sourceIndex) < m_sources.size();
    SourceItem const* editedItem = editing ? &m_sources[static_cast<size_t>(state.sourceIndex)] : nullptr;

    int row = -1;
    switch (state.kind) {
    case SourceKind::Window: {
        HWND wanted = nullptr;
        std::wstring wantedExe;
        std::wstring wantedTitle;
        if (editedItem) {
            if (auto* windowSource = dynamic_cast<CaptureSource*>(editedItem->capture.get())) {
                wanted = windowSource->TargetWindow();
            }
            wantedExe = editedItem->restoreWindowExe;
            wantedTitle = editedItem->restoreWindowTitle;
        }
        if (wanted != nullptr) {
            for (size_t i = 0; i < state.windows.size(); ++i) {
                if (state.windows[i].hwnd == wanted) {
                    row = static_cast<int>(i);
                    break;
                }
            }
        }
        if (row < 0) {
            row = FindWindowRowFor(state.windows, wantedExe, wantedTitle);
        }
        if (row < 0 && !editing && !state.windows.empty()) {
            row = 0;
        }
        break;
    }
    case SourceKind::CaptureDevice: {
        std::wstring wantedPath;
        std::wstring wantedName;
        if (editedItem) {
            if (auto* deviceSource = dynamic_cast<VideoDeviceSource*>(editedItem->capture.get())) {
                wantedPath = deviceSource->DevicePath();
            }
            if (wantedPath.empty()) {
                wantedPath = editedItem->restoreDevicePath;
            }
            wantedName = editedItem->restoreDeviceName;
        }
        row = FindDeviceRowFor(state.devices, wantedPath, wantedName);
        if (row < 0 && !editing && !state.devices.empty()) {
            row = 0;
        }
        break;
    }
    case SourceKind::Monitor: {
        HMONITOR wanted = nullptr;
        std::wstring wantedDevice;
        int wantedIndex = -1;
        if (editedItem) {
            if (auto* monitorSource = dynamic_cast<CaptureSource*>(editedItem->capture.get())) {
                wanted = monitorSource->TargetMonitor();
            }
            wantedDevice = editedItem->restoreMonitorDevice;
            wantedIndex = editedItem->restoreMonitorIndex;
        }
        if (wanted != nullptr) {
            for (size_t i = 0; i < state.monitors.size(); ++i) {
                if (state.monitors[i].monitor == wanted) {
                    row = static_cast<int>(i);
                    break;
                }
            }
        }
        if (row < 0 && !wantedDevice.empty()) {
            for (size_t i = 0; i < state.monitors.size(); ++i) {
                if (state.monitors[i].deviceName == wantedDevice) {
                    row = static_cast<int>(i);
                    break;
                }
            }
        }
        if (row < 0 && wantedIndex >= 0 &&
            static_cast<size_t>(wantedIndex) < state.monitors.size()) {
            row = wantedIndex;
        }
        if (row < 0 && !editing && !state.monitors.empty()) {
            row = 0;
        }
        break;
    }
    case SourceKind::Text:
    default:
        row = -1;
        break;
    }
    state.targetIndex = row;

    PopulateSourcePropertiesAudio();
    if (state.kind == SourceKind::CaptureDevice) {
        bool selected = false;
        if (state.sourceIndex >= 0 && static_cast<size_t>(state.sourceIndex) < m_sources.size()) {
            const std::wstring wantedAudio = m_sources[static_cast<size_t>(state.sourceIndex)].audioDeviceId;
            if (!wantedAudio.empty()) {
                selected = SelectSourcePropertiesAudioDevice(wantedAudio);
            }
        }
        if (!selected && !state.audioChosenManually) {
            AutoPairSourcePropertiesAudio();
        }
    }

    UpdateSourcePropertiesHint();
}

bool App::ReadSourceSettings(SourceSettings& settings) const {
    settings = SourceSettings{};
    const SourcePropertiesWindow& state = m_sourceProperties;

    const int targetIndex = state.targetIndex;
    settings.kind = state.kind;
    settings.audioEnabled = state.audioEnabled;
    settings.cursorVisible = state.cursorVisible;

    switch (state.kind) {
    case SourceKind::Window:
        if (targetIndex < 0 || static_cast<size_t>(targetIndex) >= state.windows.size()) {
            return false;
        }
        settings.window = state.windows[static_cast<size_t>(targetIndex)].hwnd;
        settings.windowTitle = state.windows[static_cast<size_t>(targetIndex)].title;
        return settings.window != nullptr;

    case SourceKind::CaptureDevice: {
        if (targetIndex < 0 || static_cast<size_t>(targetIndex) >= state.devices.size()) {
            return false;
        }
        settings.devicePath = state.devices[static_cast<size_t>(targetIndex)].devicePath;
        settings.deviceName = state.devices[static_cast<size_t>(targetIndex)].friendlyName;

        const int audioIndex = state.audioIndex;
        if (audioIndex >= 1 && state.audioDevices.size() >= static_cast<size_t>(audioIndex)) {
            const AudioInputDeviceEntry& device = state.audioDevices[static_cast<size_t>(audioIndex - 1)];
            settings.audioDeviceId = device.id;
            settings.audioDeviceName = device.friendlyName;
        }
        return !settings.devicePath.empty();
    }

    case SourceKind::Monitor:
        if (targetIndex < 0 || static_cast<size_t>(targetIndex) >= state.monitors.size()) {
            return false;
        }
        settings.monitor = state.monitors[static_cast<size_t>(targetIndex)].monitor;
        settings.monitorName = state.monitors[static_cast<size_t>(targetIndex)].label;
        settings.audioEnabled = false;
        return settings.monitor != nullptr;

    case SourceKind::Text:
    default: {
        // 入力欄の UTF-8 の文字列を、そのまま字幕の設定にする。
        settings.text = state.textSettings;
        settings.text.text = Utf8ToWide(state.textBuffer);
        if (settings.text.text.empty()) {
            // 空欄のままでも枠だけは置ける（真っ白なソースになる）ので、
            // 分かりやすいように空白 1 つを入れておく。
            settings.text.text = L" ";
        }
        const std::wstring font = Utf8ToWide(state.fontBuffer);
        settings.text.fontFamily = font.empty() ? std::wstring(L"Meiryo") : font;
        settings.audioEnabled = false;
        return true;
    }
    }
}

void App::ApplySourcePropertiesAndClose() {
    SourceSettings settings;
    if (!ReadSourceSettings(settings)) {
        const wchar_t* message = m_sourceProperties.kind == SourceKind::Monitor
            ? L"映すディスプレイを選んでください。\n（モニターが見つからないときは、接続を確認してもう一度開いてみてください）"
            : L"取り込み対象を選んでください。\n（一覧が空のときは、ウィンドウやキャプチャデバイスを開いてから、もう一度試してみてください）";
        MessageBoxW(m_hwnd, message, L"MultiCapView (MCV)", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const int index = m_sourceProperties.sourceIndex;
    CloseSourcePropertiesWindow();
    ApplySourceSettings(index, settings);
}

void App::CopySourceLayout(SourceItem const& from, SourceItem& to) {
    to.x = from.x;
    to.y = from.y;
    to.w = from.w;
    to.h = from.h;
    to.cropLeft = from.cropLeft;
    to.cropTop = from.cropTop;
    to.cropRight = from.cropRight;
    to.cropBottom = from.cropBottom;
    to.canvasFit = from.canvasFit;
    to.restoreX = from.restoreX;
    to.restoreY = from.restoreY;
    to.restoreW = from.restoreW;
    to.restoreH = from.restoreH;
    to.audioVolume = from.audioVolume;
}

// 復元情報（「このソースは何を映していたか」）を丸ごと引き継ぐ。
// ソースプロパティで種別や相手を変えたときは、新しく開いた側（replacement）の
// 復元情報を元のソースへ移すこと。移し忘れると、切断して待機に入ったときに
// 古い種別・古い相手へ自動再接続してしまう。
void App::CopyRestoreInfo(SourceItem const& from, SourceItem& to) {
    to.restoreKind = from.restoreKind;
    to.restoreWindowExe = from.restoreWindowExe;
    to.restoreWindowTitle = from.restoreWindowTitle;
    to.restoreDevicePath = from.restoreDevicePath;
    to.restoreDeviceName = from.restoreDeviceName;
    to.restoreMonitorDevice = from.restoreMonitorDevice;
    to.restoreMonitorIndex = from.restoreMonitorIndex;
    to.restoreText = from.restoreText;
}

// 設定を適用する（index < 0 なら新しく追加）。
// 映像の取り込み元が変わらないときは、キャプチャは開き直さずに音声の設定だけ変える。
bool App::ApplySourceSettings(int index, SourceSettings const& settings) {
    if (index < 0) {
        SourceItem item;
        if (settings.kind == SourceKind::Window) {
            WindowEntry entry;
            entry.hwnd = settings.window;
            entry.title = settings.windowTitle;
            item.cursorVisible = settings.cursorVisible;
            if (!CreateWindowSourceItem(item, entry)) {
                return false;
            }
            PlaceNewSource(item);
            m_sources.push_back(std::move(item));
            const int newIndex = static_cast<int>(m_sources.size()) - 1;
            m_selectedIndex = newIndex;
            if (settings.audioEnabled) {
                StartSourceAudio(newIndex);
            }
            UpdateTitle();
            Render();
            return true;
        }

        if (settings.kind == SourceKind::Monitor) {
            item.cursorVisible = settings.cursorVisible;
            if (!CreateMonitorSourceItem(item, settings.monitor, settings.monitorName)) {
                return false;
            }
            PlaceNewSource(item);
            m_sources.push_back(std::move(item));
            m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
            UpdateTitle();
            Render();
            return true;
        }

        if (settings.kind == SourceKind::Text) {
            if (!CreateTextSourceItem(item, settings.text)) {
                return false;
            }
            PlaceNewSource(item);
            m_sources.push_back(std::move(item));
            m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
            UpdateTitle();
            Render();
            return true;
        }

        VideoDeviceEntry entry;
        entry.devicePath = settings.devicePath;
        entry.friendlyName = settings.deviceName.empty() ? settings.devicePath : settings.deviceName;
        entry.displayName = entry.friendlyName;
        if (!CreateDeviceSourceItem(
                item, entry, settings.audioDeviceId, settings.audioDeviceName, settings.audioEnabled)) {
            return false;
        }
        PlaceNewSource(item);
        m_sources.push_back(std::move(item));
        m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
        UpdateTitle();
        Render();
        return true;
    }

    if (static_cast<size_t>(index) >= m_sources.size()) {
        return false;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];

    if (settings.kind == SourceKind::Window) {
        auto* windowSource = dynamic_cast<CaptureSource*>(item.capture.get());
        const bool sameWindow = windowSource != nullptr && settings.window != nullptr &&
                                windowSource->TargetWindow() == settings.window;
        if (!sameWindow) {
            // 新しいウィンドウを先に開いてから差し替える（失敗したら元のソースはそのまま）。
            SourceItem replacement;
            CopySourceLayout(item, replacement);
            replacement.cursorVisible = settings.cursorVisible;
            WindowEntry entry;
            entry.hwnd = settings.window;
            entry.title = settings.windowTitle;
            if (!CreateWindowSourceItem(replacement, entry)) {
                return false;
            }
            StopSourceAudio(item, true);
            if (item.capture) {
                item.capture->Stop();
            }
            item.capture = std::move(replacement.capture);
            // 復元情報も新しい相手のものへ差し替える
            // （移し忘れると、切断後に古い種別・古い相手へ再接続してしまう）。
            CopyRestoreInfo(replacement, item);
            item.audioId = 0;
            item.audioDeviceId.clear();
            item.audioDeviceName.clear();
            item.audioSharedGraph = false;
            item.audioEnabled = false;
        } else {
            // 同じウィンドウのままでも、復元情報は今の設定に合わせておく
            // （以前の種別変更で古い情報が残っている場合に備える）。
            item.restoreKind = SavedKind::Window;
            if (!settings.windowTitle.empty()) {
                item.restoreWindowTitle = settings.windowTitle;
            }
            const DWORD processId = windowSource->ProcessId();
            if (processId != 0) {
                const std::wstring exe = ProcessImageName(processId);
                if (!exe.empty()) {
                    item.restoreWindowExe = exe;
                }
            }
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
        }

        if (settings.audioEnabled != item.audioEnabled) {
            if (settings.audioEnabled) {
                StartSourceAudio(index);
            } else {
                StopSourceAudio(item);
            }
        }
    } else if (settings.kind == SourceKind::Monitor) {
        auto* monitorSource = dynamic_cast<CaptureSource*>(item.capture.get());
        const bool sameMonitor = monitorSource != nullptr && settings.monitor != nullptr &&
                                 monitorSource->TargetMonitor() == settings.monitor;
        if (!sameMonitor) {
            // 別のディスプレイを先に開いてから差し替える（失敗したら元のソースはそのまま）。
            SourceItem replacement;
            CopySourceLayout(item, replacement);
            replacement.cursorVisible = settings.cursorVisible;
            if (!CreateMonitorSourceItem(replacement, settings.monitor, settings.monitorName)) {
                return false;
            }
            StopSourceAudio(item, true);
            if (item.capture) {
                item.capture->Stop();
            }
            item.capture = std::move(replacement.capture);
            CopyRestoreInfo(replacement, item);
            item.audioId = 0;
            item.audioDeviceId.clear();
            item.audioDeviceName.clear();
            item.audioSharedGraph = false;
            item.audioEnabled = false;
        } else {
            // 同じディスプレイのままでも、復元情報は今の設定に合わせておく。
            item.restoreKind = SavedKind::Monitor;
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(settings.monitor, &info)) {
                item.restoreMonitorDevice = info.szDevice;
                const std::vector<MonitorEntry> monitors = EnumerateMonitors();
                for (size_t i = 0; i < monitors.size(); ++i) {
                    if (monitors[i].monitor == settings.monitor) {
                        item.restoreMonitorIndex = static_cast<int>(i);
                        break;
                    }
                }
            }
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
        }
    } else if (settings.kind == SourceKind::Text) {
        // すでに字幕のソースなら、作り直さずにテクスチャだけを更新する
        // （位置・サイズ・トリミングをそのまま保てる）。
        if (auto* textSource = dynamic_cast<TextSource*>(item.capture.get())) {
            textSource->UpdateSettings(settings.text);
            item.audioEnabled = false;
            // 復元情報も今の字幕設定に合わせておく
            // （以前の種別変更で古い情報が残っている場合に備える）。
            item.restoreKind = SavedKind::Text;
            item.restoreText = settings.text;
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
        } else {
            SourceItem replacement;
            CopySourceLayout(item, replacement);
            if (!CreateTextSourceItem(replacement, settings.text)) {
                return false;
            }
            StopSourceAudio(item, true);
            if (item.capture) {
                item.capture->Stop();
            }
            item.capture = std::move(replacement.capture);
            CopyRestoreInfo(replacement, item);
            item.audioId = 0;
            item.audioDeviceId.clear();
            item.audioDeviceName.clear();
            item.audioSharedGraph = false;
            item.audioEnabled = false;
        }
    } else {
        auto* deviceSource = dynamic_cast<VideoDeviceSource*>(item.capture.get());
        const bool sameDevice = deviceSource != nullptr && !settings.devicePath.empty() &&
                                deviceSource->DevicePath() == settings.devicePath;
        if (sameDevice) {
            // 同じデバイスのままでも、復元情報は今の設定に合わせておく
            // （表示名が古いままだと、DevicePath が変わったときに別の同名デバイスへ繋ぎかねない）。
            item.restoreKind = SavedKind::CaptureDevice;
            item.restoreDevicePath = settings.devicePath;
            item.restoreDeviceName =
                settings.deviceName.empty() ? settings.devicePath : settings.deviceName;
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
            if (settings.audioDeviceId != item.audioDeviceId) {
                SetSourceAudioDevice(index, settings.audioDeviceId, settings.audioDeviceName);
            }
            if (settings.audioEnabled != item.audioEnabled) {
                if (settings.audioEnabled) {
                    StartSourceAudio(index);
                } else {
                    StopSourceAudio(item);
                }
            }
        } else {
            SourceItem replacement;
            CopySourceLayout(item, replacement);
            VideoDeviceEntry entry;
            entry.devicePath = settings.devicePath;
            entry.friendlyName = settings.deviceName.empty() ? settings.devicePath : settings.deviceName;
            entry.displayName = entry.friendlyName;
            if (!CreateDeviceSourceItem(
                    replacement, entry, settings.audioDeviceId, settings.audioDeviceName, settings.audioEnabled)) {
                return false;
            }
            StopSourceAudio(item, true);
            if (item.capture) {
                item.capture->Stop();
            }
            item.capture = std::move(replacement.capture);
            CopyRestoreInfo(replacement, item);
            // 新しい受け口の音声をこのソースへ引き継ぐ（受け口を二重に片付けないように 0 にする）。
            item.audioId = replacement.audioId;
            item.audioDeviceId = replacement.audioDeviceId;
            item.audioDeviceName = replacement.audioDeviceName;
            item.audioSharedGraph = replacement.audioSharedGraph;
            item.audioEnabled = replacement.audioEnabled;
            replacement.audioId = 0;
        }
    }

    // マウスカーソルの表示（ウィンドウ / 画面全体だけ。実行中でもその場で切り替える）。
    // 待機中のソースは値だけ覚えておき、繋がったときに Create*SourceItem が反映する。
    if (settings.kind == SourceKind::Window || settings.kind == SourceKind::Monitor) {
        if (item.cursorVisible != settings.cursorVisible) {
            if (auto* captureSource = dynamic_cast<CaptureSource*>(item.capture.get())) {
                captureSource->SetCursorVisible(settings.cursorVisible);
            }
        }
        item.cursorVisible = settings.cursorVisible;
    }

    // 待機中だったソースを設定し直して繋がったら、待機を終える。
    // 待機中の音声の予定や再挑戦の時刻も、今の状態に合わせて片付けておく
    // （古い予定が残ると、次に待機へ入ったときに意図しない音声復帰の元になる）。
    if (item.capture) {
        item.waiting = false;
        item.waitingAudio = item.audioEnabled;
        item.retryAfterTick = 0;
    }

    if (item.canvasFit) {
        FitSourceToCanvas(index);
    }
    UpdateWaitingTimer();
    UpdateTitle();
    Render();
    return true;
}

// ソースプロパティのパネルを ImGui で出す（Render の ImGui フレームの中で呼ぶ）。
// OK / キャンセルはここでは実行せず、m_propertiesAction に要求だけ立てて
// Render の最後で実行する（ApplySourceSettings が Render() を直接呼ぶため）。
void App::BuildSourcePropertiesPanel() {
    SourcePropertiesWindow& state = m_sourceProperties;

    bool justOpened = false;
    if (state.requested) {
        state.requested = false;
        state.open = true;
        justOpened = true;
        state.resizeRequested = true;
    }
    if (!state.open) {
        return;
    }

    // 種別によってパネルの大きさを変える（字幕は項目が多いので大きめ）。
    float panelWidth = 540.0f;
    float panelHeight = 370.0f;
    if (state.kind == SourceKind::Text) {
        panelWidth = 580.0f;
        panelHeight = 520.0f;
    } else if (state.kind == SourceKind::Monitor) {
        panelWidth = 540.0f;
        panelHeight = 360.0f;
    }
    if (state.resizeRequested) {
        state.resizeRequested = false;
        // メインウィンドウの真ん中に出す。
        const float scaledWidth = panelWidth * m_imguiScale;
        const float scaledHeight = panelHeight * m_imguiScale;
        RECT client{};
        GetClientRect(m_hwnd, &client);
        const float x = (std::max)(
            0.0f, (static_cast<float>(client.right - client.left) - scaledWidth) * 0.5f);
        const float y = (std::max)(
            0.0f, (static_cast<float>(client.bottom - client.top) - scaledHeight) * 0.5f);
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(scaledWidth, scaledHeight), ImGuiCond_Always);
    }

    bool open = true;
    if (ImGui::Begin(state.title.c_str(), &open,
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize)) {
        // 「種別」の切り替え。ラジオを押したときだけ、一覧とヒントを作り直す。
        const auto selectKind = [this, &state](SourceKind kind) {
            if (state.kind == kind) {
                return;
            }
            state.kind = kind;
            state.audioChosenManually = false;
            state.targetIndex = -1;
            state.resizeRequested = true;
            UpdateSourcePropertiesState();
        };

        ImGui::TextUnformatted("種別");
        if (ImGui::RadioButton("ウィンドウ", state.kind == SourceKind::Window)) {
            selectKind(SourceKind::Window);
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("キャプチャデバイス", state.kind == SourceKind::CaptureDevice)) {
            selectKind(SourceKind::CaptureDevice);
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("画面全体", state.kind == SourceKind::Monitor)) {
            selectKind(SourceKind::Monitor);
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("字幕", state.kind == SourceKind::Text)) {
            selectKind(SourceKind::Text);
        }

        // OK / キャンセルのぶんを残して、中身はスクロールできるようにする。
        const float buttonHeight = 28.0f * m_imguiScale;
        const float okWidth = 108.0f * m_imguiScale;
        const float cancelWidth = 100.0f * m_imguiScale;
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float footerHeight =
            buttonHeight + ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y;
        ImGui::BeginChild("##body", ImVec2(0.0f, -footerHeight), ImGuiChildFlags_None);

        // ウィンドウ / キャプチャデバイス / 画面全体は「取り込み対象」を選ぶ。
        if (state.kind != SourceKind::Text) {
            ImGui::TextUnformatted("取り込み対象");
            ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x);
            char const* targetPreview =
                (state.targetIndex >= 0 &&
                    state.targetIndex < static_cast<int>(state.targetLabels.size()))
                ? state.targetLabels[static_cast<size_t>(state.targetIndex)].c_str()
                : "";
            if (ImGui::BeginCombo("##target", targetPreview, ImGuiComboFlags_HeightLarge)) {
                for (int i = 0; i < static_cast<int>(state.targetLabels.size()); ++i) {
                    const bool selected = i == state.targetIndex;
                    if (ImGui::Selectable(state.targetLabels[static_cast<size_t>(i)].c_str(), selected)) {
                        if (state.targetIndex != i) {
                            state.targetIndex = i;
                            if (state.kind == SourceKind::CaptureDevice && !state.audioChosenManually) {
                                AutoPairSourcePropertiesAudio();
                            }
                            UpdateSourcePropertiesHint();
                        }
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();

            // マウスカーソルを映像に含めるか（ウィンドウと画面全体で切り替えられる）。
            if (state.kind == SourceKind::Window || state.kind == SourceKind::Monitor) {
                ImGui::Spacing();
                ImGui::Checkbox("マウスカーソルを表示する", &state.cursorVisible);
            }

            if (state.kind == SourceKind::Monitor) {
                ImGui::Spacing();
                ImGui::TextUnformatted("音声");
                // 画面全体は単一アプリの音声でも録音デバイスでもないので、音声の欄は使えない。
                bool audioPlaceholder = false;
                ImGui::BeginDisabled();
                ImGui::Checkbox("音声を出力する", &audioPlaceholder);
                ImGui::EndDisabled();
                ImGui::TextDisabled("（画面全体は音声なし）画面全体の音はまだ取り込めません。");
            }
        }

        // 音声はウィンドウ（そのアプリの音）とキャプチャデバイス（録音デバイス）だけ。
        if (state.kind == SourceKind::Window || state.kind == SourceKind::CaptureDevice) {
            ImGui::Checkbox("音声を出力する", &state.audioEnabled);

            ImGui::TextUnformatted("音声入力デバイス");
            ImGui::BeginDisabled(state.kind == SourceKind::Window);
            ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x);
            char const* audioPreview =
                (state.audioIndex >= 0 &&
                    state.audioIndex < static_cast<int>(state.audioLabels.size()))
                ? state.audioLabels[static_cast<size_t>(state.audioIndex)].c_str()
                : "";
            if (ImGui::BeginCombo("##audio", audioPreview, ImGuiComboFlags_HeightLarge)) {
                for (int i = 0; i < static_cast<int>(state.audioLabels.size()); ++i) {
                    const bool selected = i == state.audioIndex;
                    if (ImGui::Selectable(state.audioLabels[static_cast<size_t>(i)].c_str(), selected)) {
                        if (state.audioIndex != i) {
                            state.audioIndex = i;
                            // ユーザーが選んだら、デバイスを変えても自動で選び直さない。
                            state.audioChosenManually = true;
                            UpdateSourcePropertiesHint();
                        }
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();
            ImGui::EndDisabled();
        }

        // 字幕の設定。
        if (state.kind == SourceKind::Text) {
            TextSettings& text = state.textSettings;

            ImGui::TextUnformatted("字幕テキスト（改行できます）");
            ImGui::InputTextMultiline(
                "##text",
                state.textBuffer,
                IM_ARRAYSIZE(state.textBuffer),
                ImVec2(-1.0f, 72.0f * m_imguiScale));

            ImGui::TextUnformatted("フォント");
            const float comboWidth = ImGui::GetContentRegionAvail().x * 0.55f;
            ImGui::PushItemWidth(comboWidth);
            if (ImGui::BeginCombo("##fontCombo", state.fontBuffer,
                    ImGuiComboFlags_HeightRegular)) {
                for (size_t i = 0; i < state.fontChoices.size(); ++i) {
                    std::string const& name = state.fontChoices[i];
                    const bool selected = (name == state.fontBuffer);
                    if (ImGui::Selectable(name.c_str(), selected)) {
                        CopyUtf8ToBuffer(name, state.fontBuffer, IM_ARRAYSIZE(state.fontBuffer));
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();
            ImGui::SameLine();
            ImGui::PushItemWidth(-1.0f);
            ImGui::InputText("##fontName", state.fontBuffer, IM_ARRAYSIZE(state.fontBuffer));
            ImGui::SetItemTooltip("フォント名を直接入力してもOK（例: Meiryo, Yu Gothic UI）");
            ImGui::PopItemWidth();

            ImGui::SliderFloat("文字サイズ", &text.fontSize, 16.0f, 160.0f, "%.0f");
            ImGui::Checkbox("太字", &text.bold);
            ImGui::SameLine();
            ImGui::Checkbox("斜体", &text.italic);

            ImGui::TextUnformatted("揃え");
            if (ImGui::RadioButton("左", text.alignment == 0)) {
                text.alignment = 0;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("中央", text.alignment == 1)) {
                text.alignment = 1;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("右", text.alignment == 2)) {
                text.alignment = 2;
            }

            const ImGuiColorEditFlags colorFlags =
                ImGuiColorEditFlags_AlphaBar | ImGuiColorEditFlags_AlphaPreviewHalf;
            ImGui::ColorEdit4("文字色", text.textColor, colorFlags);
            ImGui::SliderFloat("縁取りの太さ", &text.outlineWidth, 0.0f, 16.0f, "%.1f");
            ImGui::ColorEdit4("縁取り色", text.outlineColor, colorFlags);
            ImGui::ColorEdit4("背景色", text.backgroundColor, colorFlags);

            ImGui::Spacing();
            ImGui::TextWrapped(
                "背景色のアルファ（A）を 0 にすると、文字と縁取りだけになります。");
        }

        if (!state.hintText.empty()) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", state.hintText.c_str());
        }

        ImGui::EndChild();

        // OK / キャンセルは右下（旧画面のレイアウトと同じ並び）。
        ImGui::SetCursorPosY(
            ImGui::GetWindowHeight() - buttonHeight - ImGui::GetStyle().WindowPadding.y);
        const float offsetX = (std::max)(
            0.0f, ImGui::GetContentRegionAvail().x - (okWidth + spacing + cancelWidth));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offsetX);
        if (ImGui::Button("キャンセル", ImVec2(cancelWidth, buttonHeight))) {
            m_propertiesAction = 2;
        }
        ImGui::SameLine();
        if (justOpened) {
            // 開いたら OK にフォーカスを置く（旧画面と同じ）。
            ImGui::SetKeyboardFocusHere();
        }
        if (ImGui::Button(
                state.sourceIndex >= 0 ? "OK（適用）" : "追加",
                ImVec2(okWidth, buttonHeight))) {
            m_propertiesAction = 1;
        }

        // Enter = OK、Esc = キャンセル（旧画面のダイアログ式のキー操作）。
        // ドロップダウンを開いている間と、字幕の入力中（複数行）はその操作に譲る。
        // （コンボは子ウィンドウの中にあるので、ID ではなく「開いているポップアップがあるか」で見る）
        const bool comboOpen = ImGui::IsPopupOpen(
            nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        if (!comboOpen) {
            const bool typing =
                ImGui::IsAnyItemActive() &&
                (state.kind == SourceKind::Text || ImGui::IsAnyItemFocused());
            if (!typing && !ImGui::IsAnyItemFocused() &&
                (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                    ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
                m_propertiesAction = 1;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                m_propertiesAction = 2;
            }
        }
    }
    ImGui::End();

    if (!open) {
        m_propertiesAction = 2; // × はキャンセル扱い
    }
}

void App::ResetSourceCrop(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];
    item.cropLeft = 0.0f;
    item.cropTop = 0.0f;
    item.cropRight = 1.0f;
    item.cropBottom = 1.0f;
}

// 重なり順の変更（本体）。m_sources の要素を index から target へ動かし、
// 選択・音量窓・プロパティ画面が覚えている添え字も同じソースを指し続けるよう付け替える。
void App::MoveSourceTo(int index, int target) {
    const int count = static_cast<int>(m_sources.size());
    if (index < 0 || index >= count || target < 0 || target >= count || index == target) {
        return;
    }

    SourceItem item = std::move(m_sources[static_cast<size_t>(index)]);
    m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(index));
    m_sources.insert(m_sources.begin() + static_cast<std::ptrdiff_t>(target), std::move(item));

    const auto remap = [index, target](int value) {
        if (value < 0) {
            return value;
        }
        if (value == index) {
            return target;
        }
        if (index < target && value > index && value <= target) {
            return value - 1;
        }
        if (target < index && value >= target && value < index) {
            return value + 1;
        }
        return value;
    };
    m_selectedIndex = remap(m_selectedIndex);
    m_volumeWindow.sourceIndex = remap(m_volumeWindow.sourceIndex);
    m_sourceProperties.sourceIndex = remap(m_sourceProperties.sourceIndex);
    m_hoverIndex = -1;
    ResetDrag();
}

void App::BringSourceToFront(int index) {
    MoveSourceTo(index, static_cast<int>(m_sources.size()) - 1);
}

void App::SendSourceToBack(int index) {
    MoveSourceTo(index, 0);
}

void App::MoveSourceUp(int index) {
    MoveSourceTo(index, index + 1);
}

void App::MoveSourceDown(int index) {
    MoveSourceTo(index, index - 1);
}

float App::EffectiveAspect(SourceItem const& item) const {
    float base = item.capture ? item.capture->ContentAspect() : (16.0f / 9.0f);
    if (base <= 0.01f) {
        base = 16.0f / 9.0f;
    }
    // クロップした部分だけを映すので、実効アスペクト比はクロップ幅 / 高さの比で変わる。
    const float cropWidth = (std::max)(item.CropWidth(), 0.001f);
    const float cropHeight = (std::max)(item.CropHeight(), 0.001f);
    return base * (cropWidth / cropHeight);
}

int App::HitTestCropEdge(int index, POINT const& point) const {
    RectF box{};
    if (!GetSourceBoxPixels(index, box)) {
        return 0;
    }
    if (box.Width() <= 2.0f || box.Height() <= 2.0f) {
        return 0;
    }

    const float x = static_cast<float>(point.x);
    const float y = static_cast<float>(point.y);
    if (x < box.left - 2.0f || x > box.right + 2.0f ||
        y < box.top - 2.0f || y > box.bottom + 2.0f) {
        return 0;
    }

    int mask = 0;
    if (std::fabs(x - box.left) <= kCropEdgeBand) {
        mask |= kCropLeft;
    }
    if (std::fabs(x - box.right) <= kCropEdgeBand) {
        mask |= kCropRight;
    }
    if (std::fabs(y - box.top) <= kCropEdgeBand) {
        mask |= kCropTop;
    }
    if (std::fabs(y - box.bottom) <= kCropEdgeBand) {
        mask |= kCropBottom;
    }
    return mask;
}

void App::ApplyCropDrag(POINT const& point) {
    if (m_dragIndex < 0 || static_cast<size_t>(m_dragIndex) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(m_dragIndex)];

    RECT client{};
    GetClientRect(m_hwnd, &client);
    const float clientWidth = static_cast<float>(std::max<LONG>(1, client.right - client.left));
    const float clientHeight = static_cast<float>(std::max<LONG>(1, client.bottom - client.top));

    const float originCropWidth = m_cropOriginRight - m_cropOriginLeft;
    const float originCropHeight = m_cropOriginBottom - m_cropOriginTop;
    const float fitWidth = m_dragFitRect.Width();
    const float fitHeight = m_dragFitRect.Height();
    if (originCropWidth <= 0.0f || originCropHeight <= 0.0f ||
        fitWidth <= 2.0f || fitHeight <= 2.0f) {
        return;
    }

    const float dx = static_cast<float>(point.x - m_dragStart.x);
    const float dy = static_cast<float>(point.y - m_dragStart.y);

    const float minWidthPx = (kMinCropSpan / originCropWidth) * fitWidth;
    const float minHeightPx = (kMinCropSpan / originCropHeight) * fitHeight;
    const float maxOutLeftPx = (m_cropOriginLeft / originCropWidth) * fitWidth;
    const float maxOutRightPx = ((1.0f - m_cropOriginRight) / originCropWidth) * fitWidth;
    const float maxOutTopPx = (m_cropOriginTop / originCropHeight) * fitHeight;
    const float maxOutBottomPx = ((1.0f - m_cropOriginBottom) / originCropHeight) * fitHeight;

    float left = m_dragFitRect.left;
    float right = m_dragFitRect.right;
    float top = m_dragFitRect.top;
    float bottom = m_dragFitRect.bottom;

    if (m_cropMask & kCropLeft) {
        left = std::clamp(
            m_dragFitRect.left + dx,
            m_dragFitRect.left - maxOutLeftPx,
            m_dragFitRect.right - minWidthPx);
    }
    if (m_cropMask & kCropRight) {
        right = std::clamp(
            m_dragFitRect.right + dx,
            m_dragFitRect.left + minWidthPx,
            m_dragFitRect.right + maxOutRightPx);
    }
    if (m_cropMask & kCropTop) {
        top = std::clamp(
            m_dragFitRect.top + dy,
            m_dragFitRect.top - maxOutTopPx,
            m_dragFitRect.bottom - minHeightPx);
    }
    if (m_cropMask & kCropBottom) {
        bottom = std::clamp(
            m_dragFitRect.bottom + dy,
            m_dragFitRect.top + minHeightPx,
            m_dragFitRect.bottom + maxOutBottomPx);
    }

    // 角を両側から掴んだときに潰れないようにする
    if (right - left < minWidthPx) {
        right = left + minWidthPx;
    }
    if (bottom - top < minHeightPx) {
        bottom = top + minHeightPx;
    }

    // 「映像が映る矩形」の変化量を、クロップ値の変化に換算する。
    const float fractionLeft = (left - m_dragFitRect.left) / fitWidth;
    const float fractionRight = (right - m_dragFitRect.right) / fitWidth;
    const float fractionTop = (top - m_dragFitRect.top) / fitHeight;
    const float fractionBottom = (bottom - m_dragFitRect.bottom) / fitHeight;

    item.cropLeft = std::clamp(m_cropOriginLeft + fractionLeft * originCropWidth, 0.0f, 1.0f);
    item.cropRight = std::clamp(m_cropOriginRight + fractionRight * originCropWidth, 0.0f, 1.0f);
    item.cropTop = std::clamp(m_cropOriginTop + fractionTop * originCropHeight, 0.0f, 1.0f);
    item.cropBottom = std::clamp(m_cropOriginBottom + fractionBottom * originCropHeight, 0.0f, 1.0f);

    if (item.cropRight - item.cropLeft < kMinCropSpan) {
        item.cropRight = (std::min)(1.0f, item.cropLeft + kMinCropSpan);
        item.cropLeft = (std::max)(0.0f, item.cropRight - kMinCropSpan);
    }
    if (item.cropBottom - item.cropTop < kMinCropSpan) {
        item.cropBottom = (std::min)(1.0f, item.cropTop + kMinCropSpan);
        item.cropTop = (std::max)(0.0f, item.cropBottom - kMinCropSpan);
    }

    // ボックスも新しい「映像が映る矩形」に合わせる（伸縮せず、掴んだ辺がマウスに従う）
    const float spanWidth = (std::max)((right - left) / clientWidth, 0.001f);
    const float spanHeight = (std::max)((bottom - top) / clientHeight, 0.001f);
    float boxX = left / clientWidth;
    float boxY = top / clientHeight;
    float boxW = spanWidth;
    float boxH = spanHeight;
    ClampSourceRectToCanvas(boxX, boxY, boxW, boxH, clientWidth, clientHeight);
    item.x = boxX;
    item.y = boxY;
    item.w = boxW;
    item.h = boxH;
    item.canvasFit = false;
}

// ---------------------------------------------------------------------------
// レイアウトの保存・復元（前回の状態と、名前付きプロファイル）
// ---------------------------------------------------------------------------

// メニュー・タイトル・待機中の札に出すソースの名前。
std::wstring App::SourceDisplayName(SourceItem const& item) {
    if (item.capture && !item.capture->Title().empty()) {
        return item.capture->Title();
    }
    switch (item.restoreKind) {
    case SavedKind::CaptureDevice:
        if (!item.restoreDeviceName.empty()) {
            return item.restoreDeviceName;
        }
        return item.restoreDevicePath.empty() ? std::wstring(L"キャプチャデバイス")
                                              : item.restoreDevicePath;
    case SavedKind::Monitor:
        return item.restoreMonitorDevice.empty() ? std::wstring(L"画面全体")
                                                 : item.restoreMonitorDevice;
    case SavedKind::Text: {
        // 字幕は最初の行を名前代わりにする。
        std::wstring firstLine = item.restoreText.text;
        const size_t newline = firstLine.find(L'\n');
        if (newline != std::wstring::npos) {
            firstLine.resize(newline);
        }
        return firstLine.empty() ? std::wstring(L"字幕") : firstLine;
    }
    case SavedKind::Window:
    default:
        if (!item.restoreWindowTitle.empty()) {
            return item.restoreWindowTitle;
        }
        return item.restoreWindowExe.empty() ? std::wstring(L"ウィンドウ") : item.restoreWindowExe;
    }
}

// いまの状態を保存できる形にする。
SavedLayout App::CaptureLayout() const {
    SavedLayout layout;
    layout.valid = true;

    // ウィンドウの位置・サイズ（全画面中は、全画面に入る前の配置を保存する）
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    bool havePlacement = false;
    if (m_fullscreen) {
        if (static_cast<size_t>(m_fullscreenPlacement.length) == sizeof(WINDOWPLACEMENT) &&
            m_fullscreenPlacement.rcNormalPosition.right > m_fullscreenPlacement.rcNormalPosition.left) {
            placement = m_fullscreenPlacement;
            havePlacement = true;
        }
    } else if (m_hwnd && GetWindowPlacement(m_hwnd, &placement)) {
        havePlacement = true;
    }
    if (havePlacement) {
        layout.windowLeft = placement.rcNormalPosition.left;
        layout.windowTop = placement.rcNormalPosition.top;
        layout.windowRight = placement.rcNormalPosition.right;
        layout.windowBottom = placement.rcNormalPosition.bottom;
        layout.maximized = (placement.showCmd == SW_SHOWMAXIMIZED);
    } else if (m_hwnd) {
        RECT rect{};
        if (GetWindowRect(m_hwnd, &rect)) {
            layout.windowLeft = rect.left;
            layout.windowTop = rect.top;
            layout.windowRight = rect.right;
            layout.windowBottom = rect.bottom;
        }
    }

    layout.menuBarVisible = m_menuBarVisible;
    layout.scaleMode = ScaleModeToInt(m_renderer.GetScaleMode());

    layout.sources.reserve(m_sources.size());
    for (SourceItem const& item : m_sources) {
        SavedSource saved;

        switch (SourceItemKind(item)) {
        case SourceKind::CaptureDevice:
            saved.kind = SavedKind::CaptureDevice;
            break;
        case SourceKind::Monitor:
            saved.kind = SavedKind::Monitor;
            break;
        case SourceKind::Text:
            saved.kind = SavedKind::Text;
            break;
        case SourceKind::Window:
        default:
            saved.kind = SavedKind::Window;
            break;
        }

        saved.x = item.x;
        saved.y = item.y;
        saved.w = item.w;
        saved.h = item.h;
        saved.cropLeft = item.cropLeft;
        saved.cropTop = item.cropTop;
        saved.cropRight = item.cropRight;
        saved.cropBottom = item.cropBottom;
        saved.canvasFit = item.canvasFit;
        saved.restoreX = item.restoreX;
        saved.restoreY = item.restoreY;
        saved.restoreW = item.restoreW;
        saved.restoreH = item.restoreH;

        // 待機中のソースは、復帰したときに鳴らす設定を保存する（いまは鳴っていない）。
        saved.audioEnabled = item.waiting ? item.waitingAudio : item.audioEnabled;
        saved.audioVolume = item.audioVolume;
        saved.audioDeviceId = item.audioDeviceId;
        saved.audioDeviceName = item.audioDeviceName;
        saved.cursorVisible = item.cursorVisible;

        switch (saved.kind) {
        case SavedKind::Window:
            saved.windowExe = item.restoreWindowExe;
            saved.windowTitle = item.restoreWindowTitle;
            if (item.capture) {
                if (!item.capture->Title().empty()) {
                    saved.windowTitle = item.capture->Title();
                }
                const DWORD processId = item.capture->ProcessId();
                if (processId != 0) {
                    const std::wstring exe = ProcessImageName(processId);
                    if (!exe.empty()) {
                        saved.windowExe = exe;
                    }
                }
            }
            break;
        case SavedKind::CaptureDevice:
            saved.devicePath = item.restoreDevicePath;
            saved.deviceName = item.restoreDeviceName;
            if (auto* deviceSource = dynamic_cast<VideoDeviceSource*>(item.capture.get())) {
                if (!deviceSource->DevicePath().empty()) {
                    saved.devicePath = deviceSource->DevicePath();
                }
            }
            break;
        case SavedKind::Monitor: {
            saved.monitorDevice = item.restoreMonitorDevice;
            saved.monitorIndex = item.restoreMonitorIndex;
            if (auto* monitorSource = dynamic_cast<CaptureSource*>(item.capture.get())) {
                HMONITOR monitor = monitorSource->TargetMonitor();
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                if (monitor != nullptr && GetMonitorInfoW(monitor, &info)) {
                    saved.monitorDevice = info.szDevice;
                    const std::vector<MonitorEntry> monitors = EnumerateMonitors();
                    for (size_t i = 0; i < monitors.size(); ++i) {
                        if (monitors[i].monitor == monitor) {
                            saved.monitorIndex = static_cast<int>(i);
                            break;
                        }
                    }
                }
            }
            break;
        }
        case SavedKind::Text:
            saved.text = ToSavedText(item.restoreText);
            if (auto* textSource = dynamic_cast<TextSource*>(item.capture.get())) {
                saved.text = ToSavedText(textSource->Settings());
            }
            break;
        }

        layout.sources.push_back(std::move(saved));
    }

    return layout;
}

// 保存したレイアウトを適用する（いまのソースはすべて作り直す）。
bool App::ApplyLayout(SavedLayout const& layout, bool quiet) {
    if (!layout.valid) {
        return false;
    }

    ClearSources();
    m_currentProfileName.clear();

    SetScaleMode(ScaleModeFromInt(layout.scaleMode));
    SetMenuBarVisible(layout.menuBarVisible);

    for (SavedSource const& saved : layout.sources) {
        SourceItem item;
        item.x = std::clamp(saved.x, -1.0f, 2.0f);
        item.y = std::clamp(saved.y, -1.0f, 2.0f);
        item.w = std::clamp(saved.w, 0.02f, 2.0f);
        item.h = std::clamp(saved.h, 0.02f, 2.0f);
        item.cropLeft = std::clamp(saved.cropLeft, 0.0f, 1.0f);
        item.cropTop = std::clamp(saved.cropTop, 0.0f, 1.0f);
        item.cropRight = std::clamp(saved.cropRight, 0.0f, 1.0f);
        item.cropBottom = std::clamp(saved.cropBottom, 0.0f, 1.0f);
        if (item.cropRight - item.cropLeft < kMinCropSpan ||
            item.cropBottom - item.cropTop < kMinCropSpan) {
            item.cropLeft = 0.0f;
            item.cropTop = 0.0f;
            item.cropRight = 1.0f;
            item.cropBottom = 1.0f;
        }
        item.canvasFit = saved.canvasFit;
        item.restoreX = saved.restoreX;
        item.restoreY = saved.restoreY;
        item.restoreW = saved.restoreW;
        item.restoreH = saved.restoreH;
        item.audioVolume = std::clamp(saved.audioVolume, 0.0f, 1.0f);
        item.audioDeviceId = saved.audioDeviceId;
        item.audioDeviceName = saved.audioDeviceName;
        item.cursorVisible = saved.cursorVisible;

        // 復元の手がかり
        item.restoreKind = saved.kind;
        item.restoreWindowExe = saved.windowExe;
        item.restoreWindowTitle = saved.windowTitle;
        item.restoreDevicePath = saved.devicePath;
        item.restoreDeviceName = saved.deviceName;
        item.restoreMonitorDevice = saved.monitorDevice;
        item.restoreMonitorIndex = saved.monitorIndex;
        item.restoreText = ToTextSettings(saved.text);

        // 鳴らす予定の音声（繋がってから実際に鳴らす）
        item.waitingAudio = saved.audioEnabled;
        item.waiting = true;

        // 相手を探して繋ぐ。見つからなければ待機状態のまま置いておく
        // （タイマーが自動で繋ぎ直す）。
        if (TryStartSource(item)) {
            item.waiting = false;
        }

        if (item.waiting) {
            OutputDebugStringW(L"[MCV/profile] まだ見つからないソースを待機にしました: ");
            OutputDebugStringW(SourceDisplayName(item).c_str());
            OutputDebugStringW(L"\n");
        }
        m_sources.push_back(std::move(item));
    }

    // 繋がったソースのうち、音声 ON で保存されていたものを鳴らす
    // （ダイアログは出さない。失敗しても映像はそのまま）。
    for (size_t i = 0; i < m_sources.size(); ++i) {
        SourceItem& item = m_sources[i];
        if (!item.waiting && item.waitingAudio && KindSupportsAudio(item.restoreKind)) {
            StartSourceAudio(static_cast<int>(i), true);
        }
    }

    // 「キャンバスに合わせる」で広げていたソースは、広げ直す
    for (size_t i = 0; i < m_sources.size(); ++i) {
        if (m_sources[i].canvasFit) {
            FitSourceToCanvas(static_cast<int>(i));
        }
    }

    size_t waitingCount = 0;
    for (SourceItem const& item : m_sources) {
        if (item.waiting) {
            ++waitingCount;
        }
    }

    UpdateWaitingTimer();
    UpdateTitle();
    Render();

    // プロファイルを切り替えたとき（quiet でないとき）は、待機中のソースがあれば伝える。
    if (!quiet && waitingCount > 0 && m_hwnd) {
        std::wstring message = std::to_wstring(waitingCount) +
                               L" 件のソースはまだ相手が見つからず、待機中です。\n"
                               L"アプリを起動するかキャプチャデバイスを接続すると、自動で繋ぎ直します\n"
                               L"（タイトルバーの「ソース」の数には入っています）。";
        MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONINFORMATION);
    }
    return true;
}

void App::SaveSessionLayout() {
    if (m_sessionSaved || !m_hwnd || !m_initialized) {
        return;
    }
    m_sessionSaved = true;

    m_profiles.SetLastSession(CaptureLayout());
    if (!m_profiles.SaveDefault()) {
        OutputDebugStringW(L"[MCV/profile] 前回のレイアウトを保存できませんでした: ");
        OutputDebugStringW(m_profiles.LastError().c_str());
        OutputDebugStringW(L"\n");
        // 終了時の保存失敗が無言で消えないよう知らせる。
        // WM_DESTROY の中から呼ばれることもあるので、親ウィンドウは付けない。
        std::wstring message = L"前回のレイアウトを保存できませんでした。";
        if (!m_profiles.LastError().empty()) {
            message += L"\n\n" + m_profiles.LastError();
        }
        MessageBoxW(nullptr, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
    }
}

void App::RestoreSessionLayout() {
    if (!m_profiles.HasLastSession()) {
        return;
    }
    // 起動時はダイアログを出さずに、見つからないソースは待機状態のまま置く。
    ApplyLayout(m_profiles.LastSession(), true);
}

void App::ApplySavedWindowGeometry() {
    if (!m_hwnd || !m_profiles.HasLastSession()) {
        return;
    }
    SavedLayout const& layout = m_profiles.LastSession();
    const long width = layout.windowRight - layout.windowLeft;
    const long height = layout.windowBottom - layout.windowTop;

    if (width >= 320 && height >= 240) {
        RECT rect{ layout.windowLeft, layout.windowTop, layout.windowRight, layout.windowBottom };
        const bool onScreen = MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) != nullptr;
        if (onScreen) {
            SetWindowPos(
                m_hwnd,
                nullptr,
                static_cast<int>(layout.windowLeft),
                static_cast<int>(layout.windowTop),
                static_cast<int>(width),
                static_cast<int>(height),
                SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            // モニターを外した・解像度を変えたなどで画面の外になっていたら、位置は OS に任せる。
            SetWindowPos(
                m_hwnd,
                nullptr,
                0,
                0,
                static_cast<int>(width),
                static_cast<int>(height),
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    if (layout.maximized) {
        ShowWindow(m_hwnd, SW_MAXIMIZE);
    }
}

// 保存済みのレイアウトを、その場で適用する（メニューの一覧から選んだとき）。
void App::ApplyProfile(std::wstring const& name) {
    SavedLayout layout;
    if (!m_profiles.GetProfile(name, layout)) {
        std::wstring message = L"プロファイル「" + name + L"」を読み込めませんでした。";
        MessageBoxW(m_hwnd, message.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
        return;
    }

    ApplyLayout(layout, false);
    m_currentProfileName = TrimmedName(name);
    UpdateTitle();
}

// ---------------------------------------------------------------------------
// 「プロファイル → 名前を付けて保存」の入力パネル（ImGui）
// ---------------------------------------------------------------------------

void App::ShowSaveProfileWindow() {
    if (!m_imguiReady) {
        NotifyImGuiUnavailable();
        return;
    }
    m_saveProfileWindow = SaveProfileWindow{};

    // すでにプロファイルを適用しているならその名前、そうでなければ連番の仮の名前。
    std::wstring initial = m_currentProfileName;
    if (initial.empty()) {
        initial = L"レイアウト " + std::to_wstring(m_profiles.ProfileNames().size() + 1);
    }
    CopyUtf8ToBuffer(
        WideToUtf8(initial),
        m_saveProfileWindow.nameBuffer,
        _countof(m_saveProfileWindow.nameBuffer));

    m_saveProfileWindow.title = "プロファイルに名前を付けて保存##SaveProfile";
    m_saveProfileWindow.requested = true;
}

void App::CloseSaveProfileWindow() {
    m_saveProfileWindow = SaveProfileWindow{};
}

void App::BuildSaveProfilePanel() {
    SaveProfileWindow& state = m_saveProfileWindow;

    bool justOpened = false;
    if (state.requested) {
        state.requested = false;
        state.open = true;
        justOpened = true;

        // メインウィンドウの真ん中に出す
        const float scaledWidth = 420.0f * m_imguiScale;
        const float scaledHeight = 156.0f * m_imguiScale;
        RECT client{};
        GetClientRect(m_hwnd, &client);
        const float x = (std::max)(
            0.0f, (static_cast<float>(client.right - client.left) - scaledWidth) * 0.5f);
        const float y = (std::max)(
            0.0f, (static_cast<float>(client.bottom - client.top) - scaledHeight) * 0.5f);
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(scaledWidth, scaledHeight), ImGuiCond_Always);
    }
    if (!state.open) {
        return;
    }

    bool open = true;
    if (ImGui::Begin(
            state.title.c_str(),
            &open,
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize)) {
        ImGui::TextUnformatted("いまの配置（ソース・位置・トリミング・音声）に名前を付けて保存します。");
        ImGui::TextDisabled("同じ名前があれば上書きします。");

        if (justOpened) {
            // 開いたらすぐ名前を打ち替えられるようにする（日本語 IME もそのまま使える）。
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::PushItemWidth(-1.0f);
        const bool entered = ImGui::InputText(
            "##name",
            state.nameBuffer,
            IM_ARRAYSIZE(state.nameBuffer),
            ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopItemWidth();

        if (!state.message.empty()) {
            ImGui::TextWrapped("%s", state.message.c_str());
        }

        const float buttonHeight = 28.0f * m_imguiScale;
        const float okWidth = 108.0f * m_imguiScale;
        const float cancelWidth = 100.0f * m_imguiScale;
        ImGui::SetCursorPosY(
            ImGui::GetWindowHeight() - buttonHeight - ImGui::GetStyle().WindowPadding.y);
        const float offsetX = (std::max)(
            0.0f,
            ImGui::GetContentRegionAvail().x -
                (okWidth + cancelWidth + ImGui::GetStyle().ItemSpacing.x));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offsetX);
        if (ImGui::Button("キャンセル", ImVec2(cancelWidth, buttonHeight))) {
            state.action = 2;
        }
        ImGui::SameLine();
        if (ImGui::Button("保存", ImVec2(okWidth, buttonHeight)) || entered) {
            state.action = 1;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            state.action = 2;
        }
    }
    ImGui::End();

    if (!open) {
        state.action = 2; // × はキャンセル扱い
    }
}

// 入力パネルの「保存」を実行する（Render の最後）。
void App::SaveProfileFromWindow() {
    const std::wstring name = TrimmedName(Utf8ToWide(m_saveProfileWindow.nameBuffer));
    if (name.empty()) {
        m_saveProfileWindow.message = "名前を入力してください。";
        return;
    }

    if (!m_profiles.SetProfile(name, CaptureLayout())) {
        const std::wstring error = m_profiles.LastError();
        m_saveProfileWindow.message = WideToUtf8(
            error.empty() ? std::wstring(L"保存できませんでした。") : error);
        return;
    }
    if (!m_profiles.SaveDefault()) {
        const std::wstring error = m_profiles.LastError();
        m_saveProfileWindow.message = WideToUtf8(
            error.empty() ? std::wstring(L"プロファイルを保存できませんでした。") : error);
        return;
    }

    m_currentProfileName = name;
    CloseSaveProfileWindow();
    UpdateTitle();
    Render();
}

// メニューの「プロファイル」を開くたびに、保存した一覧で作り直す。
void App::RebuildProfileMenu(HMENU menu) {
    if (!menu) {
        return;
    }
    while (GetMenuItemCount(menu) > 0) {
        // サブメニュー（削除）も、親から外すときに一緒に破棄される
        DeleteMenu(menu, 0, MF_BYPOSITION);
    }
    m_profileMenuNames.clear();

    AppendMenuW(menu, MF_STRING, kCommandProfileSaveAs, L"名前を付けて保存(&S)...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    std::vector<std::wstring> const& names = m_profiles.ProfileNames();
    const size_t limit = (std::min)(names.size(), kMaxProfileMenuItems);
    if (limit == 0) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"（保存したプロファイルはまだありません）");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(
            menu,
            MF_STRING | MF_GRAYED,
            0,
            L"前回終了時のレイアウトは、起動したときに自動で戻ります");
        return;
    }

    m_profileMenuNames.assign(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(limit));

    for (size_t i = 0; i < limit; ++i) {
        const std::wstring label = EscapeMenuText(TruncateMenuText(m_profileMenuNames[i], 60));
        const UINT commandId = kCommandProfileApplyBase + static_cast<UINT>(i);
        AppendMenuW(menu, MF_STRING, commandId, label.c_str());
        if (!m_currentProfileName.empty() && m_profileMenuNames[i] == m_currentProfileName) {
            CheckMenuItem(menu, commandId, MF_BYCOMMAND | MF_CHECKED);
        }
    }

    HMENU deleteMenu = CreatePopupMenu();
    if (deleteMenu) {
        for (size_t i = 0; i < limit; ++i) {
            const std::wstring label = EscapeMenuText(TruncateMenuText(m_profileMenuNames[i], 60));
            AppendMenuW(
                deleteMenu,
                MF_STRING,
                kCommandProfileDeleteBase + static_cast<UINT>(i),
                label.c_str());
        }
        AppendMenuW(
            menu,
            MF_POPUP,
            reinterpret_cast<UINT_PTR>(deleteMenu),
            L"プロファイルを削除(&D)");
    }
}

// メニューのプロファイル関係のコマンド（一覧から選んだ・削除する）。
void App::HandleProfileMenuCommand(UINT commandId) {
    if (commandId >= kCommandProfileDeleteBase &&
        commandId < kCommandProfileDeleteBase + kMaxProfileMenuItems) {
        const size_t index = static_cast<size_t>(commandId - kCommandProfileDeleteBase);
        if (index >= m_profileMenuNames.size()) {
            return;
        }
        const std::wstring name = m_profileMenuNames[index];
        const std::wstring message = L"プロファイル「" + name +
                                     L"」を削除しますか？\n\n"
                                     L"いまの画面と、前回終了時のレイアウトは変わりません。";
        if (MessageBoxW(
                m_hwnd,
                message.c_str(),
                L"MultiCapView (MCV)",
                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
            return;
        }

        if (!m_profiles.DeleteProfile(name)) {
            return;
        }
        if (!m_profiles.SaveDefault()) {
            std::wstring error = m_profiles.LastError();
            if (error.empty()) {
                error = L"プロファイルを保存できませんでした。";
            }
            MessageBoxW(m_hwnd, error.c_str(), L"MultiCapView (MCV)", MB_OK | MB_ICONWARNING);
        }
        if (m_currentProfileName == name) {
            m_currentProfileName.clear();
        }
        UpdateTitle();
        return;
    }

    if (commandId >= kCommandProfileApplyBase &&
        commandId < kCommandProfileApplyBase + kMaxProfileMenuItems) {
        const size_t index = static_cast<size_t>(commandId - kCommandProfileApplyBase);
        if (index >= m_profileMenuNames.size()) {
            return;
        }
        ApplyProfile(m_profileMenuNames[index]);
    }
}

// ---------------------------------------------------------------------------
// 未起動ウィンドウ・未接続デバイスの待機と自動再接続
// ---------------------------------------------------------------------------

// 待機中のソースが 1 つでもあれば、1.75 秒のタイマーで見回す（無くなったら止める）。
void App::UpdateWaitingTimer() {
    if (!m_hwnd) {
        return;
    }
    bool anyWaiting = false;
    for (SourceItem const& item : m_sources) {
        if (item.waiting) {
            anyWaiting = true;
            break;
        }
    }
    if (anyWaiting == m_waitingTimer) {
        return;
    }

    if (anyWaiting) {
        if (SetTimer(m_hwnd, kWaitingTimerId, kWaitingIntervalMs, nullptr) != 0) {
            m_waitingTimer = true;
        }
    } else {
        KillTimer(m_hwnd, kWaitingTimerId);
        m_waitingTimer = false;
    }
}

// WM_TIMER（kWaitingTimerId）から呼ぶ。待機中のソースの相手を探して繋ぎ直す。
// 軽く済ませるため、メニュー操作中・ドラッグ中・パネルを開いている間は見送る。
void App::CheckWaitingSources() {
    if (!m_hwnd || !m_renderer.IsValid()) {
        return;
    }
    if (m_dragIndex >= 0 || m_menuLoopDepth > 0 || m_sizeMoveDepth > 0) {
        return; // 操作の邪魔をしない（次のタイマーでまた見る）
    }
    if (m_imguiReady &&
        (m_contextMenuOpen || m_volumeWindow.open || m_sourceProperties.open ||
         m_saveProfileWindow.open)) {
        return;
    }

    bool anyWaiting = false;
    for (SourceItem const& item : m_sources) {
        if (item.waiting) {
            anyWaiting = true;
            break;
        }
    }
    if (!anyWaiting) {
        UpdateWaitingTimer();
        return;
    }

    for (size_t i = 0; i < m_sources.size(); ++i) {
        if (!m_sources[i].waiting) {
            continue;
        }
        // この前「見つかったけれど開けなかった」ソースは、少し間を空ける
        // （他のアプリがデバイスを使っているときに、毎回開き直さないため）。
        if (m_sources[i].retryAfterTick != 0 && GetTickCount64() < m_sources[i].retryAfterTick) {
            continue;
        }
        // 1 つ繋がったら、次のタイマーで残りを探す（1 回のタイマーで重い処理を続けない）。
        if (ReconnectWaitingSource(i)) {
            break;
        }
    }
}

// 待機中のソース 1 つを、いまの状態から探して繋ぎ直す。
bool App::ReconnectWaitingSource(size_t index) {
    if (index >= m_sources.size() || !m_sources[index].waiting) {
        return false;
    }
    SourceItem& item = m_sources[index];

    if (!TryStartSource(item)) {
        return false;
    }

    item.waiting = false;
    item.retryAfterTick = 0;
    if (item.canvasFit) {
        FitSourceToCanvas(static_cast<int>(index));
    }
    // 待機に入る前に音声を出していたソースは、繋がったら鳴らし直す（二重音防止の退避も効く）。
    if (item.waitingAudio && KindSupportsAudio(item.restoreKind)) {
        StartSourceAudio(static_cast<int>(index), true);
    }

    UpdateWaitingTimer();
    UpdateTitle();
    Render();
    return true;
}

// item に記録した手がかり（種別・実行ファイル名・タイトル・DevicePath・モニター名）から
// 相手を探してキャプチャを開始する。見つからなければ false（item は待機のまま）。
// ダイアログは出さない（起動時・バックグラウンドの再接続では邪魔になるため）。
bool App::TryStartSource(SourceItem& item) {
    if (!m_renderer.Device()) {
        return false;
    }

    switch (item.restoreKind) {
    case SavedKind::Text:
        // 字幕は相手を探す必要がない（作れなかったときだけ待機になる）。
        if (!CreateTextSourceItem(item, item.restoreText, true)) {
            item.retryAfterTick = GetTickCount64() + kWaitingRetryDelayMs;
            return false;
        }
        return true;

    case SavedKind::Monitor: {
        const std::vector<MonitorEntry> monitors = EnumerateMonitors();
        if (monitors.empty()) {
            return false;
        }
        HMONITOR monitor = nullptr;
        std::wstring label;
        if (!item.restoreMonitorDevice.empty()) {
            for (MonitorEntry const& entry : monitors) {
                if (entry.deviceName == item.restoreMonitorDevice) {
                    monitor = entry.monitor;
                    label = entry.label;
                    break;
                }
            }
        }
        if (monitor == nullptr && item.restoreMonitorIndex >= 0 &&
            static_cast<size_t>(item.restoreMonitorIndex) < monitors.size()) {
            const MonitorEntry& entry = monitors[static_cast<size_t>(item.restoreMonitorIndex)];
            monitor = entry.monitor;
            label = entry.label;
        }
        if (monitor == nullptr && monitors.size() == 1) {
            // モニターが 1 台だけなら、番号が変わっていてもそれを使う。
            monitor = monitors[0].monitor;
            label = monitors[0].label;
        }
        if (monitor == nullptr) {
            return false;
        }
        if (!CreateMonitorSourceItem(item, monitor, label, true)) {
            // 見つかったのに開けなかった（他のアプリが使っている等）: 少し間を空ける
            item.retryAfterTick = GetTickCount64() + kWaitingRetryDelayMs;
            return false;
        }
        return true;
    }

    case SavedKind::CaptureDevice: {
        const std::vector<VideoDeviceEntry> devices = EnumerateVideoCaptureDevices();
        if (devices.empty()) {
            return false;
        }
        bool found = false;
        VideoDeviceEntry matched;
        const int deviceRow =
            FindDeviceRowFor(devices, item.restoreDevicePath, item.restoreDeviceName);
        if (deviceRow >= 0) {
            matched = devices[static_cast<size_t>(deviceRow)];
            found = true;
        }
        if (!found) {
            return false;
        }
        // 録音デバイスは、保存したときのものを使う（見つからなければ自動の組み合わせに任せる）。
        if (!CreateDeviceSourceItem(
                item, matched, item.audioDeviceId, item.audioDeviceName, false, true)) {
            if (!item.audioDeviceId.empty()) {
                // 前の録音デバイスが無くなっている可能性があるので、音声なしで試す。
                item.audioDeviceId.clear();
                item.audioDeviceName.clear();
                if (CreateDeviceSourceItem(
                        item, matched, std::wstring(), std::wstring(), false, true)) {
                    return true;
                }
            }
            // 見つかったのに開けなかった（他のアプリが使っている等）: 少し間を空ける
            item.retryAfterTick = GetTickCount64() + kWaitingRetryDelayMs;
            return false;
        }
        return true;
    }

    case SavedKind::Window:
    default: {
        if (item.restoreWindowExe.empty() && item.restoreWindowTitle.empty()) {
            return false;
        }
        const std::vector<WindowEntry> windows = EnumerateCapturableWindows(m_hwnd);

        // まず「実行ファイル名＋タイトル」で一致するもの、無ければ「実行ファイル名」で探す。
        // 候補が複数あるときは選ばずに待機のままにする（別のウィンドウを映す事故を防ぐため）。
        const int chosen = FindWindowRowFor(windows, item.restoreWindowExe, item.restoreWindowTitle);
        if (chosen < 0) {
            return false;
        }
        const WindowEntry entry = windows[static_cast<size_t>(chosen)];
        if (!CreateWindowSourceItem(item, entry, true)) {
            // 見つかったのに開けなかった（管理者権限のウィンドウ等）: 少し間を空ける
            item.retryAfterTick = GetTickCount64() + kWaitingRetryDelayMs;
            return false;
        }
        return true;
    }
    }
}

// 取り込みが止まったソースを、設定（位置・トリミング・音声）を保ったまま待機状態にする。
void App::MoveSourceToWaiting(size_t index) {
    if (index >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[index];
    if (item.waiting) {
        return;
    }

    // 先に「何を映していたか」を覚えてから、キャプチャを閉じる。
    // 種別（restoreKind）も今映していたものに合わせ、他の種別の手がかりは消す。
    // ここを古いままにすると、種別を変えたソースが切断後に古い相手へ再接続してしまう。
    if (item.capture) {
        switch (SourceItemKind(item)) {
        case SourceKind::Window:
            item.restoreKind = SavedKind::Window;
            if (!item.capture->Title().empty()) {
                item.restoreWindowTitle = item.capture->Title();
            }
            {
                const DWORD processId = item.capture->ProcessId();
                if (processId != 0) {
                    const std::wstring exe = ProcessImageName(processId);
                    if (!exe.empty()) {
                        item.restoreWindowExe = exe;
                    }
                }
            }
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
            break;
        case SourceKind::CaptureDevice:
            item.restoreKind = SavedKind::CaptureDevice;
            if (auto* deviceSource = dynamic_cast<VideoDeviceSource*>(item.capture.get())) {
                if (!deviceSource->DevicePath().empty()) {
                    item.restoreDevicePath = deviceSource->DevicePath();
                }
                if (!deviceSource->Title().empty()) {
                    item.restoreDeviceName = deviceSource->Title();
                }
            }
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
            break;
        case SourceKind::Monitor:
            item.restoreKind = SavedKind::Monitor;
            if (auto* monitorSource = dynamic_cast<CaptureSource*>(item.capture.get())) {
                HMONITOR monitor = monitorSource->TargetMonitor();
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                if (monitor != nullptr && GetMonitorInfoW(monitor, &info)) {
                    item.restoreMonitorDevice = info.szDevice;
                    item.restoreMonitorIndex = -1;
                    const std::vector<MonitorEntry> monitors = EnumerateMonitors();
                    for (size_t i = 0; i < monitors.size(); ++i) {
                        if (monitors[i].monitor == monitor) {
                            item.restoreMonitorIndex = static_cast<int>(i);
                            break;
                        }
                    }
                }
            }
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreText = TextSettings{};
            item.restoreText.text.clear();
            break;
        case SourceKind::Text:
        default:
            item.restoreKind = SavedKind::Text;
            if (auto* textSource = dynamic_cast<TextSource*>(item.capture.get())) {
                item.restoreText = textSource->Settings();
            }
            item.restoreWindowExe.clear();
            item.restoreWindowTitle.clear();
            item.restoreDevicePath.clear();
            item.restoreDeviceName.clear();
            item.restoreMonitorDevice.clear();
            item.restoreMonitorIndex = -1;
            break;
        }
    }

    OutputDebugStringW(L"[MCV/profile] 取り込みが止まったので待機にします: ");
    OutputDebugStringW(SourceDisplayName(item).c_str());
    OutputDebugStringW(L"\n");

    if (m_dragIndex == static_cast<int>(index)) {
        ResetDrag();
    }
    if (m_volumeWindow.open && m_volumeWindow.sourceIndex == static_cast<int>(index)) {
        CloseSourceVolumeWindow();
    }

    // 音声の状態（鳴らすかどうか）は覚えておいて、繋がったら戻す。
    item.waitingAudio = item.audioEnabled;
    StopSourceAudio(item, true);
    if (item.capture) {
        item.capture->Stop();
    }
    item.capture.reset();
    item.audioEnabled = false;

    item.waiting = true;
    item.retryAfterTick = 0; // 次はすぐに探しに行く
    UpdateWaitingTimer();
    UpdateTitle();
}

// 待機中のソースに、ホバーしたときだけ「待機中」の札を出す。
void App::BuildWaitingOverlay() {
    const int index = (m_dragIndex >= 0) ? m_dragIndex : m_hoverIndex;
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem const& item = m_sources[static_cast<size_t>(index)];
    if (!item.waiting) {
        return;
    }

    RectF box{};
    if (!GetSourceBoxPixels(index, box)) {
        return;
    }

    const std::wstring name = SourceDisplayName(item);
    ImGui::SetNextWindowPos(
        ImVec2(box.left + 10.0f * m_imguiScale, box.top + 10.0f * m_imguiScale),
        ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.72f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * m_imguiScale, 6.0f * m_imguiScale));
    ImGui::Begin(
        "##WaitingLabel",
        nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::TextUnformatted("待機中");
    ImGui::TextDisabled("%s", WideToUtf8(TruncateMenuText(name, 48)).c_str());
    ImGui::TextDisabled("見つかると自動で接続します");
    ImGui::End();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------------------
// アップデート（GitHub Releases の確認・通知・ワンクリック更新）
// ---------------------------------------------------------------------------

void App::StartUpdateCheck(bool manual) {
    if (manual && !m_imguiReady) {
        // 結果を表示するパネルが出せないので、確認自体を始めずに理由を知らせる。
        NotifyImGuiUnavailable();
        return;
    }
    // 確認中なら、メニューから頼まれたことを覚えておくだけ（結果は PollUpdater が拾う）。
    if (m_updater.Status() == AppUpdater::CheckStatus::Checking) {
        m_manualUpdateCheck = m_manualUpdateCheck || manual;
        if (manual) {
            ShowUpdateWindow(UpdatePanelMode::Checking);
        }
        return;
    }

    // すでにダウンロード中・適用待ちなら、確認し直さずにいまのパネルを出す。
    int percent = 0;
    std::wstring error;
    const AppUpdater::DownloadStatus download = m_updater.GetDownloadState(percent, error);
    if (download == AppUpdater::DownloadStatus::Downloading ||
        download == AppUpdater::DownloadStatus::Verifying ||
        download == AppUpdater::DownloadStatus::Ready) {
        ShowUpdateWindow(UpdatePanelMode::Available);
        return;
    }

    m_manualUpdateCheck = manual;
    if (manual) {
        ShowUpdateWindow(UpdatePanelMode::Checking);
    }
    m_updater.StartCheck();
}

void App::PollUpdater() {
    AppUpdater::CheckStatus status = AppUpdater::CheckStatus::Idle;
    UpdateRelease release;
    std::wstring error;
    if (m_updater.TakeCheckResult(status, release, error)) {
        const bool manual = m_manualUpdateCheck;
        m_manualUpdateCheck = false;
        if (status == AppUpdater::CheckStatus::UpdateAvailable) {
            m_updateWindow.versionLine =
                "新しいバージョン " + WideToUtf8(release.tagName) + " があります。";
            m_updateWindow.notesUtf8 = WideToUtf8(ExcerptText(release.notes, 1200));
            ShowUpdateWindow(UpdatePanelMode::Available);
        } else if (manual) {
            // 起動時の自動確認が「最新版」「確認できません」だったときは、何も出さない。
            if (status == AppUpdater::CheckStatus::UpToDate) {
                ShowUpdateWindow(UpdatePanelMode::UpToDate);
            } else {
                m_updateWindow.message =
                    WideToUtf8(error.empty() ? L"最新版を確認できませんでした。" : error);
                ShowUpdateWindow(UpdatePanelMode::CheckFailed);
            }
        }
    }

    // ダウンロードが終わったら、フレームの外で適用する（アプリを終了させるため）。
    if (m_updateWindow.open && m_updateWindow.mode == UpdatePanelMode::Available) {
        int percent = 0;
        std::wstring downloadError;
        const AppUpdater::DownloadStatus download = m_updater.GetDownloadState(percent, downloadError);
        if (download == AppUpdater::DownloadStatus::Ready) {
            m_updateWindow.action = 3;
        } else if (download == AppUpdater::DownloadStatus::Failed) {
            m_updateWindow.message = WideToUtf8(
                L"更新ファイルをダウンロードできませんでした。\n" + downloadError);
            m_updateWindow.mode = UpdatePanelMode::DownloadFailed;
        } else if (download == AppUpdater::DownloadStatus::Cancelled) {
            CloseUpdateWindow();
        }
    }
}

void App::ShowUpdateWindow(UpdatePanelMode mode) {
    if (!m_imguiReady) {
        // パネルが出せないので、開く要求は立てない（立てたまま残るとキー入力が止まる）。
        // 起動時の自動確認で勝手にダイアログは出さず、ログだけ残す。
        // メニューから確認した場合は StartUpdateCheck 側で知らせる。
        OutputDebugStringW(L"[MCV] ImGui が使えないため、アップデートのパネルを表示できません。\n");
        return;
    }
    UpdateWindowState& state = m_updateWindow;
    state.requested = true;
    state.mode = mode;
    state.action = 0;
    state.title = "アップデート##UpdatePanel";
    if (mode != UpdatePanelMode::Available) {
        // 新しいバージョンの案内以外では、前のリリースノートを持ち越さない。
        state.versionLine.clear();
        state.notesUtf8.clear();
    }
}

void App::CloseUpdateWindow() {
    m_updateWindow = UpdateWindowState{};
}

void App::BuildUpdatePanel() {
    UpdateWindowState& state = m_updateWindow;

    if (state.requested) {
        state.requested = false;
        state.open = true;

        // メインウィンドウの真ん中に出す
        const float scaledWidth = 560.0f * m_imguiScale;
        const float scaledHeight = 440.0f * m_imguiScale;
        RECT client{};
        GetClientRect(m_hwnd, &client);
        const float x = (std::max)(
            0.0f, (static_cast<float>(client.right - client.left) - scaledWidth) * 0.5f);
        const float y = (std::max)(
            0.0f, (static_cast<float>(client.bottom - client.top) - scaledHeight) * 0.5f);
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(scaledWidth, scaledHeight), ImGuiCond_Always);
    }
    if (!state.open) {
        return;
    }

    int percent = 0;
    std::wstring downloadError;
    const AppUpdater::DownloadStatus download = m_updater.GetDownloadState(percent, downloadError);
    const bool busy = download == AppUpdater::DownloadStatus::Downloading ||
                      download == AppUpdater::DownloadStatus::Verifying;

    bool open = true;
    if (ImGui::Begin(
            state.title.c_str(),
            &open,
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize)) {
        const std::string currentVersion = WideToUtf8(CurrentAppVersion());
        const float buttonHeight = 28.0f * m_imguiScale;
        const float buttonWidth = 128.0f * m_imguiScale;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float footer = buttonHeight + ImGui::GetStyle().ItemSpacing.y * 2.0f;

        switch (state.mode) {
        case UpdatePanelMode::Checking:
            ImGui::TextUnformatted("最新版を確認しています...");
            ImGui::TextDisabled("しばらくお待ちください。");
            break;

        case UpdatePanelMode::UpToDate:
            ImGui::Text("最新版です（v%s）。", currentVersion.c_str());
            ImGui::TextDisabled("GitHub の最新リリースと同じバージョンです。");
            break;

        case UpdatePanelMode::CheckFailed:
            ImGui::TextUnformatted("最新版を確認できませんでした。");
            ImGui::Spacing();
            ImGui::TextWrapped("%s", state.message.c_str());
            ImGui::Spacing();
            ImGui::TextDisabled("インターネットにつながっているかを確かめて、時間をおいてもう一度お試しください。");
            break;

        case UpdatePanelMode::DownloadFailed:
            ImGui::TextUnformatted("更新ファイルをダウンロードできませんでした。");
            ImGui::Spacing();
            ImGui::TextWrapped("%s", state.message.c_str());
            break;

        case UpdatePanelMode::Available: {
            ImGui::TextUnformatted(state.versionLine.c_str());
            ImGui::TextDisabled("いまのバージョン v%s", currentVersion.c_str());
            ImGui::Spacing();
            ImGui::TextDisabled("リリースノート");
            ImGui::BeginChild(
                "##releaseNotes",
                ImVec2(0.0f, -footer - 40.0f * m_imguiScale),
                ImGuiChildFlags_Borders);
            ImGui::TextWrapped("%s", state.notesUtf8.c_str());
            ImGui::EndChild();

            switch (download) {
            case AppUpdater::DownloadStatus::Downloading: {
                char overlay[64] = {};
                if (percent >= 0) {
                    snprintf(overlay, sizeof(overlay), "%d%%", percent);
                } else {
                    snprintf(
                        overlay,
                        sizeof(overlay),
                        "%.1f MB",
                        static_cast<double>(m_updater.DownloadedBytes()) / (1024.0 * 1024.0));
                }
                ImGui::ProgressBar(
                    percent >= 0 ? static_cast<float>(percent) / 100.0f : 0.0f,
                    ImVec2(-1.0f, 0.0f),
                    overlay);
                ImGui::TextDisabled("ダウンロード中...");
                break;
            }
            case AppUpdater::DownloadStatus::Verifying:
                ImGui::TextDisabled("ダウンロードしたファイルを検証しています...");
                break;
            case AppUpdater::DownloadStatus::Ready:
                ImGui::TextDisabled("更新を適用して再起動します...");
                break;
            default:
                ImGui::TextDisabled(
                    "「今すぐ更新」を押すと、ダウンロードして SHA-256 を確かめてから再起動します。");
                break;
            }
            break;
        }
        }

        // ボタン（右下に揃える）
        ImGui::SetCursorPosY(
            ImGui::GetWindowHeight() - buttonHeight - ImGui::GetStyle().WindowPadding.y);
        auto alignRight = [&](float width) {
            const float offset = (std::max)(0.0f, ImGui::GetContentRegionAvail().x - width);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
        };

        if (state.mode == UpdatePanelMode::Available) {
            if (busy) {
                alignRight(buttonWidth);
                if (ImGui::Button("中止", ImVec2(buttonWidth, buttonHeight))) {
                    state.action = 1;
                }
            } else if (download == AppUpdater::DownloadStatus::Ready) {
                alignRight(buttonWidth);
                if (ImGui::Button("閉じる", ImVec2(buttonWidth, buttonHeight))) {
                    state.action = 1;
                }
            } else {
                alignRight(buttonWidth * 2.0f + gap);
                if (ImGui::Button("あとで", ImVec2(buttonWidth, buttonHeight))) {
                    state.action = 1;
                }
                ImGui::SameLine();
                if (ImGui::Button("今すぐ更新", ImVec2(buttonWidth, buttonHeight))) {
                    state.action = 2;
                }
            }
        } else if (state.mode == UpdatePanelMode::DownloadFailed) {
            alignRight(buttonWidth * 2.0f + gap);
            if (ImGui::Button("閉じる", ImVec2(buttonWidth, buttonHeight))) {
                state.action = 1;
            }
            ImGui::SameLine();
            if (ImGui::Button("もう一度", ImVec2(buttonWidth, buttonHeight))) {
                state.action = 2;
            }
        } else {
            alignRight(buttonWidth);
            if (ImGui::Button("閉じる", ImVec2(buttonWidth, buttonHeight))) {
                state.action = 1;
            }
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            state.action = 1;
        }
    }
    ImGui::End();

    if (!open) {
        state.action = 1; // × は閉じる扱い
    }
}

void App::ApplyDownloadedUpdate() {
    std::wstring error;
    if (!m_updater.LaunchUpdateWorker(error)) {
        m_updateWindow.message = WideToUtf8(L"更新を開始できませんでした。\n" + error);
        m_updateWindow.mode = UpdatePanelMode::DownloadFailed;
        return;
    }

    // 退避中の音声出力先を元に戻し、いまのレイアウトを保存してから終了する。
    // （差し替え役は、このプロセスが終わるのを待ってから exe を上書きして起動し直す）
    // 戻せなかった分は記録に残り、更新後の起動時に知らせるので、ここではログだけ残す。
    SaveSessionLayout();
    {
        std::wstring report;
        m_audioRoute.RestoreAll(report);
        if (!report.empty()) {
            OutputDebugStringW(L"[MCV/audio] 更新前に戻せなかった出力先があります:\n");
            OutputDebugStringW(report.c_str());
        }
    }
    m_running = false;
    DestroyWindow(m_hwnd);
}

} // namespace mcv
