// MultiCapView (MCV) - メインウィンドウとアプリケーション実装
#include "App.h"
#include "WindowPicker.h"

#include <windowsx.h>

namespace mcv {

namespace {

constexpr wchar_t kWindowClassName[] = L"MultiCapViewMainWindow";
constexpr UINT kCommandAddSource = 1001;
constexpr UINT kCommandClearSources = 1002;
constexpr UINT kCommandExit = 1003;
constexpr UINT kCommandRemoveSelected = 1004;

constexpr float kBorderThickness = 1.5f;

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
    AppendMenuW(sourceMenu, MF_STRING, kCommandClearSources, L"すべてクリア(&C)");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(sourceMenu), L"ソース(&S)");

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

    UpdateTitle();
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
            const float aspect = item.capture->ContentAspect();
            m_renderer.DrawTexture(texture, FitInside(box, aspect));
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
    }

    const HRESULT presentResult = m_renderer.EndFrame();
    if (presentResult == DXGI_STATUS_OCCLUDED) {
        Sleep(40);
    }
}

void App::PruneClosedSources() {
    for (size_t i = 0; i < m_sources.size();) {
        CaptureSource* source = m_sources[i].capture.get();
        const bool dead = (!source) || source->IsClosed() || !IsWindow(source->TargetWindow());
        if (dead) {
            m_sources.erase(m_sources.begin() + static_cast<std::ptrdiff_t>(i));
            AdjustSelectionAfterRemoval(i);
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

void App::ClearSources() {
    m_sources.clear();
    m_selectedIndex = -1;
    m_hoverIndex = -1;
    ResetDrag();
    UpdateTitle();
}

void App::RemoveSource(size_t index) {
    if (index >= m_sources.size()) {
        return;
    }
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
    AppendMenuW(
        menu,
        MF_STRING | (m_sources.empty() ? static_cast<UINT>(MF_GRAYED) : 0u),
        kCommandClearSources,
        L"すべてクリア(&C)");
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
    default:
        break;
    }
}

void App::OnKeyDown(WPARAM key) {
    const bool controlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    if (controlDown && key == 'N') {
        AddSource();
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

    const SourceItem& item = m_sources[static_cast<size_t>(hit)];
    m_dragIndex = hit;
    m_dragCorner = HitTestCorner(hit, point);
    m_dragStart = point;
    m_dragOriginX = item.x;
    m_dragOriginY = item.y;
    m_dragOriginW = item.w;
    m_dragOriginH = item.h;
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
        RemoveSource(static_cast<size_t>(hit)); // 右クリックでそのソースを削除
        return;
    }
    ShowCanvasContextMenu(point);
}

void App::ResetDrag() {
    m_dragIndex = -1;
    m_dragCorner = -1;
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
        const int corner = HitTestCorner(hit, point);
        if (corner == 0 || corner == 3) {
            cursor = LoadCursorW(nullptr, IDC_SIZENWSE);
        } else if (corner == 1 || corner == 2) {
            cursor = LoadCursorW(nullptr, IDC_SIZENESW);
        } else {
            cursor = LoadCursorW(nullptr, IDC_SIZEALL);
        }
    }
    SetCursor(cursor);
}

void App::UpdateTitle() {
    std::wstring title = L"MultiCapView (MCV)";
    if (!m_sources.empty()) {
        title += L" — ソース ";
        title += std::to_wstring(m_sources.size());
    }
    if (m_hwnd) {
        SetWindowTextW(m_hwnd, title.c_str());
    }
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

} // namespace mcv
