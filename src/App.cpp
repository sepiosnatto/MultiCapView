// MultiCapView (MCV) - メインウィンドウとアプリケーション実装
#include "App.h"
#include "CaptureSource.h"
#include "VideoDeviceSource.h"
#include "WindowPicker.h"

#include <commctrl.h> // TRACKBAR_CLASSW（音量スライダー）
#include <windowsx.h>

namespace mcv {

namespace {

constexpr wchar_t kWindowClassName[] = L"MultiCapViewMainWindow";
constexpr wchar_t kVolumeWindowClassName[] = L"MultiCapViewVolumeWindow";
constexpr UINT kCommandAddSource = 1001;
constexpr UINT kCommandClearSources = 1002;
constexpr UINT kCommandExit = 1003;
constexpr UINT kCommandRemoveSelected = 1004;
constexpr UINT kCommandAddCaptureDevice = 1005;
// ソース（ウィンドウ）を右クリックしたときのメニュー
constexpr UINT kCommandToggleAudio = 1101;
constexpr UINT kCommandResetCrop = 1102;
constexpr UINT kCommandBringToFront = 1103;
constexpr UINT kCommandSendToBack = 1104;
constexpr UINT kCommandRemoveSource = 1105;
constexpr UINT kCommandSourceVolume = 1106; // ソースの右クリックメニュー「ボリューム...」
// 音量スライダーの窓の中のコントロール
constexpr int kVolumeTrackbarId = 1200;
constexpr int kVolumeValueLabelId = 1201;
constexpr int kVolumeCloseButtonId = 1202;
// ソースの右クリックメニュー: 音声入力デバイス（録音デバイス）の選択。
// kCommandAudioDeviceNone が「なし（ミュート）」、それ以降が 1 台ずつの録音デバイス。
constexpr UINT kCommandAudioDeviceNone = 1400;
constexpr UINT kCommandAudioDeviceBase = 1401;
constexpr size_t kMaxAudioInputMenuEntries = 40;
// スケーリングの補間モード（5 種類・連番で CheckMenuRadioItem に使う）
constexpr UINT kCommandScaleNearest = 1201;
constexpr UINT kCommandScaleBilinear = 1202;
constexpr UINT kCommandScaleBicubic = 1203;
constexpr UINT kCommandScaleLanczos3 = 1204;
constexpr UINT kCommandScaleNisSharpen = 1205;

constexpr float kBorderThickness = 1.5f;
constexpr float kCropEdgeBand = 10.0f; // Alt + ドラッグで辺を掴む範囲（ピクセル）
constexpr float kMinCropSpan = 0.05f;  // クロップ後の最小の幅・高さ（テクスチャ比）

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

// メニューに出す名前を整える（& はアクセラレータ記号なのでエスケープする）。
std::wstring EscapeMenuText(std::wstring const& text) {
    std::wstring escaped;
    escaped.reserve(text.size() + 8);
    for (wchar_t ch : text) {
        if (ch == L'&') {
            escaped.append(L"&&");
        } else if (ch == L'\t') {
            escaped.push_back(L' ');
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

std::wstring TruncateMenuText(std::wstring const& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength - 1) + L"…";
}

// 大文字・小文字を無視して比べるための小文字化（録音デバイス名の照合に使う）。
std::wstring LowercaseCopy(std::wstring const& text) {
    std::wstring lowered = text;
    if (!lowered.empty()) {
        ::CharLowerBuffW(lowered.data(), static_cast<DWORD>(lowered.size()));
    }
    return lowered;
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

} // namespace

App::~App() {
    m_sources.clear();
}

bool App::Initialize(HINSTANCE instance, int showCommand) {
    m_instance = instance;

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

    // 音量スライダーの小さなポップアップウィンドウ（背景はダイアログ色で普通に描く）
    WNDCLASSEXW volumeClass{};
    volumeClass.cbSize = sizeof(volumeClass);
    volumeClass.style = CS_HREDRAW | CS_VREDRAW;
    volumeClass.lpfnWndProc = &App::StaticVolumeWndProc;
    volumeClass.hInstance = instance;
    volumeClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    volumeClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    volumeClass.lpszClassName = kVolumeWindowClassName;
    volumeClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    volumeClass.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);

    if (!RegisterClassExW(&volumeClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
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
    AppendMenuW(sourceMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sourceMenu, MF_STRING, kCommandClearSources, L"すべてクリア(&C)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(sourceMenu), L"ソース(&S)");

    // 表示 → スケーリング品質（5 種類の補間モード）
    HMENU viewMenu = CreatePopupMenu();
    HMENU scaleMenu = CreatePopupMenu();
    AppendScaleModeItems(scaleMenu);
    AppendMenuW(viewMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(scaleMenu), L"スケーリング品質(&Q)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(viewMenu), L"表示(&V)");
    m_scaleMenu = scaleMenu;

    HMENU fileMenu = CreatePopupMenu();
    AppendMenuW(fileMenu, MF_STRING, kCommandExit, L"終了(&X)\tAlt+F4");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(fileMenu), L"ファイル(&F)");

    return menuBar;
}

bool App::CreateMainWindow(HINSTANCE instance, int showCommand) {
    HMENU menu = BuildMenuBar();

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
        return false;
    }

    ShowWindow(m_hwnd, showCommand);
    UpdateWindow(m_hwnd);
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

    BOOL darkTitleBar = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkTitleBar, sizeof(darkTitleBar));

    // 音声（プロセスループバック + ミックス出力）は使えなくても起動は止めない。
    // 使えない環境ではソースのメニューから音声を ON にしたときに理由を出す。
    if (!m_audio.Start()) {
        OutputDebugStringW(L"[MCV] 音声出力を開始できませんでした: ");
        OutputDebugStringW(m_audio.LastError().c_str());
        OutputDebugStringW(L"\n");
    }

    UpdateTitle();
    UpdateScaleMenuChecks();
    return true;
}

LRESULT App::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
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

    case WM_KEYDOWN:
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
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnLeftButtonDown(point);
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnLeftButtonUp(point);
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        OnRightButtonUp(point);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT point{};
            if (GetCursorPos(&point)) {
                ScreenToClient(hwnd, &point);
                UpdateCursor(point);
                return TRUE;
            }
        }
        break;

    case WM_CAPTURECHANGED:
        ResetDrag();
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
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        OnDestroy();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void App::OnSize(int width, int height) {
    m_renderer.Resize(
        static_cast<UINT>(std::max(0, width)),
        static_cast<UINT>(std::max(0, height)));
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
    ResetDrag();
    CloseSourceVolumeWindow();
    m_audio.Stop();
    m_sources.clear();
    m_rtDevice = nullptr;
    m_renderer.Shutdown();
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

void App::Render() {
    if (!m_renderer.IsValid()) {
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

    if (!m_renderer.BeginFrame(0.055f, 0.063f, 0.075f, 1.0f)) {
        return;
    }

    ID3D11DeviceContext* context = m_renderer.Context();
    ID3D11Device* device = m_renderer.Device();

    const float normalBorder[4] = { 0.30f, 0.33f, 0.37f, 1.0f };
    const float hoverBorder[4] = { 0.55f, 0.60f, 0.68f, 1.0f };
    const float selectedBorder[4] = { 0.26f, 0.60f, 1.00f, 1.0f };
    const float placeholderColor[4] = { 0.10f, 0.11f, 0.13f, 1.0f };
    const float cropMarkColor[4] = { 0.30f, 0.85f, 0.45f, 1.0f };
    const float audioOnColor[4] = { 0.24f, 0.86f, 0.42f, 1.0f };
    const float audioLostColor[4] = { 0.95f, 0.55f, 0.20f, 1.0f };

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
            m_renderer.DrawTexture(
                texture,
                FitInside(box, aspect),
                MakeRect(item.cropLeft, item.cropTop, item.cropRight, item.cropBottom));
        } else {
            m_renderer.DrawSolid(box, placeholderColor);
        }

        float const* border = normalBorder;
        if (static_cast<int>(i) == m_selectedIndex) {
            border = selectedBorder;
        } else if (static_cast<int>(i) == m_hoverIndex) {
            border = hoverBorder;
        }
        DrawRectOutline(m_renderer, box, border);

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
            const bool active = m_audio.IsSourceActive(item.audioId);
            m_renderer.DrawSolid(
                MakeRect(box.right - inset - dotSize, box.top + inset, box.right - inset, box.top + inset + dotSize),
                active ? audioOnColor : audioLostColor);
        }
    }

    const HRESULT presentResult = m_renderer.EndFrame();
    if (presentResult == DXGI_STATUS_OCCLUDED) {
        Sleep(40);
    }
}

void App::PruneClosedSources() {
    for (size_t i = 0; i < m_sources.size();) {
        ICaptureSource* source = m_sources[i].capture.get();
        bool dead = (!source) || source->IsClosed();
        if (!dead) {
            // ウィンドウのソースだけ、対象ウィンドウが閉じられたら取り除く。
            // キャプチャデバイスのソースは TargetWindow() が nullptr なのでここでは死んでいない。
            const HWND target = source->TargetWindow();
            if (target != nullptr && !IsWindow(target)) {
                dead = true;
            }
        }
        if (dead) {
            CloseSourceVolumeWindow();
            StopSourceAudio(m_sources[i], true);
            m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(i));
            AdjustSelectionAfterRemoval(i);
            UpdateTitle();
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
    auto source = std::make_unique<CaptureSource>();
    try {
        source->Start(m_rtDevice, m_renderer.Device(), entry.hwnd, entry.title);
    } catch (winrt::hresult_error const& error) {
        ShowCaptureError(m_hwnd, entry, error);
        return;
    } catch (...) {
        MessageBoxW(
            m_hwnd,
            L"キャプチャの開始中に予期しないエラーが発生しました。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONWARNING);
        return;
    }

    SourceItem item;
    item.capture = std::move(source);
    PlaceNewSource(item);
    m_sources.push_back(std::move(item));
    m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
    UpdateTitle();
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

    WORD audioChannels = 2;
    DWORD audioRate = 48000;
    m_audio.OutputFormat(audioChannels, audioRate);

    uint64_t externalAudioId = 0;
    AudioPushCallback audioPush;
    if (hasMatchedAudio) {
        std::wstring audioError;
        externalAudioId = m_audio.CreateExternalSource(matchedAudio.friendlyName, audioError); // ミュートで作られる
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
                entry.devicePath, entry.friendlyName, matchedAudio.id, audioPush, audioChannels, audioRate);
        } else {
            source->Start(entry.devicePath, entry.friendlyName);
        }
    } catch (winrt::hresult_error const& error) {
        if (externalAudioId != 0) {
            m_audio.RemoveSource(externalAudioId);
        }
        ShowDeviceCaptureError(m_hwnd, entry, error);
        return;
    } catch (...) {
        if (externalAudioId != 0) {
            m_audio.RemoveSource(externalAudioId);
        }
        MessageBoxW(
            m_hwnd,
            L"キャプチャデバイスの開始中に予期しないエラーが発生しました。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONWARNING);
        return;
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

    SourceItem item;
    item.capture = std::move(source);
    item.audioDeviceId = hasMatchedAudio ? matchedAudio.id : std::wstring();
    item.audioDeviceName = hasMatchedAudio ? matchedAudio.friendlyName : std::wstring();
    item.audioId = externalAudioId;
    item.audioSharedGraph = sharedAudio;
    item.audioEnabled = false; // 音声は初期状態では OFF（同居させているだけで鳴らさない）

    PlaceNewSource(item);
    m_sources.push_back(std::move(item));
    m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
    UpdateTitle();
}

void App::ClearSources() {
    CloseSourceVolumeWindow();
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

void App::ShowCanvasContextMenu(POINT const& point) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    AppendMenuW(menu, MF_STRING, kCommandAddSource, L"ウィンドウを追加(&A)...");
    AppendMenuW(menu, MF_STRING, kCommandAddCaptureDevice, L"キャプチャデバイスを追加(&D)...");
    AppendMenuW(
        menu,
        MF_STRING | (m_sources.empty() ? static_cast<UINT>(MF_GRAYED) : 0u),
        kCommandClearSources,
        L"すべてクリア(&C)");

    // キャンバスの空き領域からも補間モードを切り替えられるようにする
    HMENU scaleMenu = CreatePopupMenu();
    AppendScaleModeItems(scaleMenu);
    CheckMenuRadioItem(
        scaleMenu,
        kCommandScaleNearest,
        kCommandScaleNisSharpen,
        ScaleCommandFor(m_renderer.GetScaleMode()),
        MF_BYCOMMAND);
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(scaleMenu), L"スケーリング品質(&Q)");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCommandExit, L"終了(&X)");

    POINT screenPoint = point;
    ClientToScreen(m_hwnd, &screenPoint);

    const UINT command = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        screenPoint.x,
        screenPoint.y,
        m_hwnd,
        nullptr);

    DestroyMenu(menu);

    if (command != 0) {
        OnCommand(command);
    }
}

void App::OnCommand(UINT commandId) {
    switch (commandId) {
    case kCommandAddSource:
        AddSource();
        break;
    case kCommandAddCaptureDevice:
        AddCaptureDevice();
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
    default:
        break;
    }
}

void App::OnKeyDown(WPARAM key) {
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
    if (key == VK_ESCAPE) {
        m_selectedIndex = -1;
        return;
    }
}

void App::OnMouseMove(POINT const& point) {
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

    SetCapture(m_hwnd);
}

void App::OnLeftButtonUp(POINT const&) {
    if (m_dragIndex >= 0) {
        ResetDrag();
        if (GetCapture() == m_hwnd) {
            ReleaseCapture();
        }
    }
}

void App::OnRightButtonUp(POINT const& point) {
    const int hit = HitTest(point);
    if (hit >= 0) {
        // ソースの上では「音声」「トリミング」「最前面 / 最背面」「削除」のメニュー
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

    if (m_dragCorner < 0) {
        // 移動
        item.x = std::clamp(m_dragOriginX + deltaX, 0.0f, (std::max)(0.0f, 1.0f - m_dragOriginW));
        item.y = std::clamp(m_dragOriginY + deltaY, 0.0f, (std::max)(0.0f, 1.0f - m_dragOriginH));
        item.w = m_dragOriginW;
        item.h = m_dragOriginH;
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

    left = std::clamp(left, 0.0f, (std::max)(0.0f, 1.0f - minWidth));
    top = std::clamp(top, 0.0f, (std::max)(0.0f, 1.0f - minHeight));
    // std::clamp は lo <= hi が前提なので、min/max で順に収める
    right = (std::min)(right, 1.0f);
    right = (std::max)(right, left + minWidth);
    bottom = (std::min)(bottom, 1.0f);
    bottom = (std::max)(bottom, top + minHeight);

    item.x = left;
    item.y = top;
    item.w = right - left;
    item.h = bottom - top;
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
    // 今どの補間モードで描いているかが分かるようにしておく
    title += L" ｜ 補間: ";
    title += ScaleModeShortLabel(m_renderer.GetScaleMode());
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
}

void App::ShowSourceContextMenu(int index, POINT const& point) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];
    m_selectedIndex = index;

    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    const UINT audioFlags = MF_STRING | (item.audioEnabled ? static_cast<UINT>(MF_CHECKED) : 0u);
    const bool windowSource = item.capture && item.capture->ProcessId() != 0;
    // キャプチャデバイスのソースでは、録音デバイス（キャプチャボードの音声入力など）を
    // 紐づけて音声を出す。メニューを出している間、この一覧を生かしておく。
    std::vector<AudioInputDeviceEntry> inputDevices;
    if (windowSource) {
        AppendMenuW(
            menu,
            audioFlags,
            kCommandToggleAudio,
            item.audioEnabled ? L"🔇 音声を止める（出力中）" : L"🔊 音声を出力する（ミュート中）");
    } else {
        inputDevices = EnumerateAudioInputDevices();
        if (!inputDevices.empty()) {
            AppendMenuW(
                menu,
                audioFlags,
                kCommandToggleAudio,
                item.audioEnabled ? L"🔇 音声を止める（出力中）" : L"🔊 音声を出力する（ミュート中）");

            HMENU inputMenu = CreatePopupMenu();
            if (inputMenu) {
                AppendMenuW(
                    inputMenu,
                    MF_STRING | (item.audioDeviceId.empty() ? static_cast<UINT>(MF_CHECKED) : 0u),
                    kCommandAudioDeviceNone,
                    L"なし（ミュート）");
                AppendMenuW(inputMenu, MF_SEPARATOR, 0, nullptr);

                const size_t count = (std::min)(inputDevices.size(), kMaxAudioInputMenuEntries);
                for (size_t i = 0; i < count; ++i) {
                    std::wstring label = EscapeMenuText(TruncateMenuText(inputDevices[i].friendlyName, 60));
                    AppendMenuW(
                        inputMenu,
                        MF_STRING | (inputDevices[i].id == item.audioDeviceId ? static_cast<UINT>(MF_CHECKED) : 0u),
                        kCommandAudioDeviceBase + static_cast<UINT>(i),
                        label.c_str());
                }
                AppendMenuW(
                    menu,
                    MF_POPUP,
                    reinterpret_cast<UINT_PTR>(inputMenu),
                    L"🔊 音声入力デバイスを選ぶ");
            }
        } else {
            // 録音デバイスが 1 台も無いときは、音声を出す手段がないことを伝える。
            AppendMenuW(
                menu,
                MF_STRING | MF_GRAYED,
                kCommandToggleAudio,
                L"🔊 音声（録音デバイスが見つかりません）");
        }
    }

    // ソースごとの音量。音声を出している間はスライダーを動かすとその場で音量が変わる。
    // （音声を止めている間は値を覚えておき、次に ON にしたときに使う）
    AppendMenuW(menu, MF_STRING, kCommandSourceVolume, L"ボリューム...");

    AppendMenuW(
        menu,
        MF_STRING | (item.HasCrop() ? 0u : static_cast<UINT>(MF_GRAYED)),
        kCommandResetCrop,
        L"✂️ トリミングをリセット");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // m_sources の後ろほど手前に描かれる
    const bool canBringToFront = static_cast<size_t>(index) + 1 < m_sources.size();
    const bool canSendToBack = index > 0;
    AppendMenuW(
        menu,
        MF_STRING | (canBringToFront ? 0u : static_cast<UINT>(MF_GRAYED)),
        kCommandBringToFront,
        L"⬆️ 最前面へ移動");
    AppendMenuW(
        menu,
        MF_STRING | (canSendToBack ? 0u : static_cast<UINT>(MF_GRAYED)),
        kCommandSendToBack,
        L"⬇️ 最背面へ移動");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCommandRemoveSource, L"🗑️ このソースを削除\tDel");

    // どのソースのメニューかを上に出す（デバイスは「キャプチャデバイス」と添える）
    // header はメニューを表示し終わるまで生かしておく必要がある。
    std::wstring header;
    if (item.capture) {
        header = EscapeMenuText(TruncateMenuText(item.capture->Title(), 60));
        if (!windowSource) {
            header += L"（キャプチャデバイス）";
            if (!item.audioDeviceName.empty()) {
                header += L" ｜ 音声: ";
                header += EscapeMenuText(TruncateMenuText(item.audioDeviceName, 40));
                if (item.audioSharedGraph) {
                    header += L"（同じグラフ）";
                }
            }
        }
        InsertMenuW(menu, 0, MF_BYPOSITION | MF_STRING | MF_DISABLED, 0, header.c_str());
        InsertMenuW(menu, 1, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
    }

    POINT screenPoint = point;
    ClientToScreen(m_hwnd, &screenPoint);

    const UINT command = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        screenPoint.x,
        screenPoint.y,
        m_hwnd,
        nullptr);

    DestroyMenu(menu);

    if (command == kCommandAudioDeviceNone) {
        SetSourceAudioDevice(index, std::wstring(), std::wstring());
        return;
    }
    if (command >= kCommandAudioDeviceBase &&
        command < kCommandAudioDeviceBase + static_cast<UINT>(kMaxAudioInputMenuEntries)) {
        const size_t deviceIndex = static_cast<size_t>(command - kCommandAudioDeviceBase);
        if (deviceIndex < inputDevices.size()) {
            SetSourceAudioDevice(index, inputDevices[deviceIndex].id, inputDevices[deviceIndex].friendlyName);
        }
        return;
    }
    if (command != 0) {
        HandleSourceCommand(index, command);
    }
}

void App::HandleSourceCommand(int index, UINT commandId) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    switch (commandId) {
    case kCommandToggleAudio:
        ToggleSourceAudio(index);
        break;
    case kCommandSourceVolume:
        ShowSourceVolumeWindow(index);
        break;
    case kCommandResetCrop:
        ResetSourceCrop(index);
        break;
    case kCommandBringToFront:
        BringSourceToFront(index);
        break;
    case kCommandSendToBack:
        SendSourceToBack(index);
        break;
    case kCommandRemoveSource:
        RemoveSource(static_cast<size_t>(index));
        break;
    default:
        break;
    }
}

void App::ToggleSourceAudio(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];

    if (item.audioEnabled) {
        StopSourceAudio(item);
        UpdateTitle();
        return;
    }

    StartSourceAudio(index);
}

// 音声を ON にする（ウィンドウならプロセスループバック、キャプチャデバイスなら録音デバイス）。
void App::StartSourceAudio(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    SourceItem& item = m_sources[static_cast<size_t>(index)];
    if (!item.capture) {
        return;
    }

    // 1) ウィンドウ（アプリ）のソース: そのアプリの音だけをプロセスループバックで取る。
    const DWORD processId = item.capture->ProcessId();
    if (processId != 0) {
        std::wstring error;
        const uint64_t id = m_audio.AddSource(processId, error);
        if (id == 0) {
            ShowAudioStartError(m_hwnd, error, false);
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
        ShowAudioStartError(m_hwnd, message, true);
        return;
    }

    std::wstring error;
    const uint64_t id = m_audio.AddInputSource(item.audioDeviceId, error);
    if (id == 0) {
        ShowAudioStartError(m_hwnd, error, true);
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
// ---------------------------------------------------------------------------

namespace {

// 音量窓の中のコントロール（トラックバー・閉じるボタン）で Esc を押したら窓を閉じる。
// コントロールは押されたキーを親へ回してくれないので、WndProc を差し替えて親へ WM_CLOSE を送る。
constexpr size_t kMaxVolumeChildSubclasses = 8;

struct VolumeChildSubclass {
    HWND hwnd = nullptr;
    WNDPROC previous = nullptr;
};

VolumeChildSubclass g_volumeChildSubclasses[kMaxVolumeChildSubclasses];

WNDPROC PreviousVolumeChildProc(HWND hwnd) {
    for (VolumeChildSubclass const& entry : g_volumeChildSubclasses) {
        if (entry.hwnd == hwnd) {
            return entry.previous;
        }
    }
    return nullptr;
}

void RememberVolumeChildProc(HWND hwnd, WNDPROC previous) {
    for (VolumeChildSubclass& entry : g_volumeChildSubclasses) {
        if (entry.hwnd == nullptr || entry.hwnd == hwnd) {
            entry.hwnd = hwnd;
            entry.previous = previous;
            return;
        }
    }
}

void ForgetVolumeChildProc(HWND hwnd) {
    for (VolumeChildSubclass& entry : g_volumeChildSubclasses) {
        if (entry.hwnd == hwnd) {
            entry.hwnd = nullptr;
            entry.previous = nullptr;
            return;
        }
    }
}

LRESULT CALLBACK VolumeChildKeyProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    WNDPROC previous = PreviousVolumeChildProc(hwnd);
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE) {
        const HWND parent = GetParent(hwnd);
        if (parent) {
            PostMessageW(parent, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    if (message == WM_NCDESTROY) {
        ForgetVolumeChildProc(hwnd);
    }
    if (previous) {
        return CallWindowProcW(previous, hwnd, message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void CloseVolumeWindowOnEscape(HWND child) {
    if (!child) {
        return;
    }
    WNDPROC previous = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
        child, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&VolumeChildKeyProc)));
    if (previous) {
        RememberVolumeChildProc(child, previous);
    }
}

} // namespace

void App::ShowSourceVolumeWindow(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }

    // 既に開いている音量窓があれば閉じてから、このソースの窓を開き直す（二重に開かない）。
    CloseSourceVolumeWindow();

    SourceItem& item = m_sources[static_cast<size_t>(index)];
    m_selectedIndex = index;

    const int dpi = static_cast<int>(GetDpiForWindow(m_hwnd));
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int clientWidth = static_cast<int>(280.0f * scale);
    const int clientHeight = static_cast<int>(104.0f * scale);

    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_TOOLWINDOW;

    RECT rect{ 0, 0, clientWidth, clientHeight };
    if (dpi > 0) {
        AdjustWindowRectExForDpi(&rect, style, FALSE, exStyle, static_cast<UINT>(dpi));
    } else {
        AdjustWindowRectEx(&rect, style, FALSE, exStyle);
    }

    // マウスのすぐ横に出す（画面の外にはみ出さないように作業領域内に収める）。
    POINT anchor{};
    GetCursorPos(&anchor);
    int x = anchor.x + static_cast<int>(12.0f * scale);
    int y = anchor.y + static_cast<int>(12.0f * scale);

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &monitor)) {
        const int width = rect.right - rect.left;
        const int height = rect.bottom - rect.top;
        const int workLeft = static_cast<int>(monitor.rcWork.left);
        const int workTop = static_cast<int>(monitor.rcWork.top);
        const int workRight = static_cast<int>(monitor.rcWork.right);
        const int workBottom = static_cast<int>(monitor.rcWork.bottom);
        const int maxX = (std::max)(workLeft, workRight - width);
        const int maxY = (std::max)(workTop, workBottom - height);
        x = std::clamp(x, workLeft, maxX);
        y = std::clamp(y, workTop, maxY);
    }

    std::wstring title = L"ボリューム";
    if (item.capture && !item.capture->Title().empty()) {
        title += L" - ";
        title += TruncateMenuText(item.capture->Title(), 48);
    }

    m_volumeWindow.sourceIndex = index;
    const HWND hwnd = CreateWindowExW(
        exStyle,
        kVolumeWindowClassName,
        title.c_str(),
        style,
        x,
        y,
        rect.right - rect.left,
        rect.bottom - rect.top,
        m_hwnd,
        nullptr,
        m_instance,
        this);
    if (!hwnd) {
        m_volumeWindow = VolumeWindow{};
        return;
    }

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    // すぐ矢印キーで微調整できるように、スライダーにフォーカスを置く。
    if (m_volumeWindow.trackbar) {
        SetFocus(m_volumeWindow.trackbar);
    }
}

void App::CloseSourceVolumeWindow() {
    if (m_volumeWindow.hwnd) {
        DestroyWindow(m_volumeWindow.hwnd);
    }
    m_volumeWindow = VolumeWindow{};
}

// スライダーの位置を、そのソースの音量（と鳴っている音）へすぐ反映する。
void App::ApplyVolumeFromTrackbar() {
    if (!m_volumeWindow.hwnd || !m_volumeWindow.trackbar) {
        return;
    }
    const int index = m_volumeWindow.sourceIndex;
    if (index < 0 || static_cast<size_t>(index) >= m_sources.size()) {
        // ソースが消えていたら窓も閉じる（スライダーの通知処理中なので、閉じるのは後回し）。
        PostMessageW(m_volumeWindow.hwnd, WM_CLOSE, 0, 0);
        return;
    }

    SourceItem& item = m_sources[static_cast<size_t>(index)];
    const int percent = std::clamp(
        static_cast<int>(SendMessageW(m_volumeWindow.trackbar, TBM_GETPOS, 0, 0)), 0, 100);
    item.audioVolume = static_cast<float>(percent) / 100.0f;
    if (item.audioId != 0) {
        // ミックススレッドが次のバッファから新しい音量で加算する（鳴らしながら変わる）。
        m_audio.SetSourceVolume(item.audioId, item.audioVolume);
    }
    if (m_volumeWindow.valueLabel) {
        SetWindowTextW(m_volumeWindow.valueLabel, (std::to_wstring(percent) + L"%").c_str());
    }
}

void App::LayoutVolumeWindow(int clientWidth, int clientHeight) {
    if (clientWidth <= 0 || clientHeight <= 0) {
        return;
    }
    const float scale = static_cast<float>(clientWidth) / 280.0f;
    const int margin = static_cast<int>(14.0f * scale);
    const int labelHeight = static_cast<int>(20.0f * scale);
    const int trackTop = static_cast<int>(30.0f * scale);
    const int trackHeight = static_cast<int>(34.0f * scale);
    const int buttonWidth = static_cast<int>(88.0f * scale);
    const int buttonHeight = static_cast<int>(26.0f * scale);

    if (m_volumeWindow.valueLabel) {
        MoveWindow(
            m_volumeWindow.valueLabel,
            margin,
            static_cast<int>(8.0f * scale),
            clientWidth - margin * 2,
            labelHeight,
            TRUE);
    }
    if (m_volumeWindow.trackbar) {
        MoveWindow(
            m_volumeWindow.trackbar,
            margin,
            trackTop,
            clientWidth - margin * 2,
            trackHeight,
            TRUE);
    }
    if (m_volumeWindow.closeButton) {
        MoveWindow(
            m_volumeWindow.closeButton,
            clientWidth - margin - buttonWidth,
            clientHeight - margin - buttonHeight,
            buttonWidth,
            buttonHeight,
            TRUE);
    }
}

LRESULT CALLBACK App::StaticVolumeWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    App* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<App*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_volumeWindow.hwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->VolumeWndProc(hwnd, message, wParam, lParam);
}

LRESULT App::VolumeWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
        const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

        m_volumeWindow.trackbar = CreateWindowExW(
            0,
            TRACKBAR_CLASSW,
            L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
            0,
            0,
            static_cast<int>(240.0f * scale),
            static_cast<int>(34.0f * scale),
            hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kVolumeTrackbarId)),
            m_instance,
            nullptr);

        m_volumeWindow.valueLabel = CreateWindowExW(
            0,
            L"STATIC",
            L"100%",
            WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE,
            0,
            0,
            static_cast<int>(240.0f * scale),
            static_cast<int>(20.0f * scale),
            hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kVolumeValueLabelId)),
            m_instance,
            nullptr);

        m_volumeWindow.closeButton = CreateWindowExW(
            0,
            L"BUTTON",
            L"閉じる",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0,
            0,
            static_cast<int>(88.0f * scale),
            static_cast<int>(26.0f * scale),
            hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kVolumeCloseButtonId)),
            m_instance,
            nullptr);

        // このソースの今の音量をスライダーに合わせる。
        int percent = 100;
        const int index = m_volumeWindow.sourceIndex;
        if (index >= 0 && static_cast<size_t>(index) < m_sources.size()) {
            percent = static_cast<int>(std::lround(m_sources[static_cast<size_t>(index)].audioVolume * 100.0f));
        }
        percent = std::clamp(percent, 0, 100);

        if (m_volumeWindow.trackbar) {
            SendMessageW(m_volumeWindow.trackbar, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
            SendMessageW(m_volumeWindow.trackbar, TBM_SETPAGESIZE, 0, 10);
            SendMessageW(m_volumeWindow.trackbar, TBM_SETLINESIZE, 0, 1);
            SendMessageW(m_volumeWindow.trackbar, TBM_SETPOS, TRUE, percent);
            CloseVolumeWindowOnEscape(m_volumeWindow.trackbar);
        }
        if (m_volumeWindow.valueLabel) {
            SendMessageW(
                m_volumeWindow.valueLabel,
                WM_SETFONT,
                reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                TRUE);
            SetWindowTextW(m_volumeWindow.valueLabel, (std::to_wstring(percent) + L"%").c_str());
        }
        if (m_volumeWindow.closeButton) {
            SendMessageW(
                m_volumeWindow.closeButton,
                WM_SETFONT,
                reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                TRUE);
            CloseVolumeWindowOnEscape(m_volumeWindow.closeButton);
        }

        RECT client{};
        GetClientRect(hwnd, &client);
        LayoutVolumeWindow(client.right - client.left, client.bottom - client.top);
        return 0;
    }

    case WM_SIZE:
        LayoutVolumeWindow(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_HSCROLL:
        // つまみを動かしている途中（TB_THUMBTRACK）も含めて、動くたびに音量を反映する。
        ApplyVolumeFromTrackbar();
        return 0;

    case WM_CTLCOLORSTATIC:
        // % 表示のラベルを窓の背景（ダイアログ色）に溶け込ませる。
        SetBkMode(reinterpret_cast<HDC>(wParam), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));

    case WM_COMMAND:
        if (LOWORD(wParam) == kVolumeCloseButtonId || LOWORD(wParam) == IDCANCEL) {
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        m_volumeWindow = VolumeWindow{};
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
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

void App::BringSourceToFront(int index) {
    if (index < 0 || static_cast<size_t>(index) + 1 >= m_sources.size()) {
        return;
    }
    const size_t from = static_cast<size_t>(index);
    SourceItem item = std::move(m_sources[from]);
    m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(from));
    m_sources.push_back(std::move(item));

    m_selectedIndex = static_cast<int>(m_sources.size()) - 1;
    m_hoverIndex = -1;
    ResetDrag();
}

void App::SendSourceToBack(int index) {
    if (index <= 0 || static_cast<size_t>(index) >= m_sources.size()) {
        return;
    }
    const size_t from = static_cast<size_t>(index);
    SourceItem item = std::move(m_sources[from]);
    m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(from));
    m_sources.insert(m_sources.begin(), std::move(item));

    m_selectedIndex = 0;
    m_hoverIndex = -1;
    ResetDrag();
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
    item.x = (std::max)(0.0f, (std::min)(left / clientWidth, 1.0f - spanWidth));
    item.y = (std::max)(0.0f, (std::min)(top / clientHeight, 1.0f - spanHeight));
    item.w = (std::min)(spanWidth, 1.0f - item.x);
    item.h = (std::min)(spanHeight, 1.0f - item.y);
}

} // namespace mcv
