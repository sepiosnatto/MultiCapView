cmake_minimum_required(VERSION 3.20)

project(MultiCapView VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "MultiCapView は Windows 専用です（Windows.Graphics.Capture / Direct3D 11 を使用）。")
endif()

# 配布用に、VC++ 再頒布可能パッケージを入れなくても動く単体の exe を作るかどうか。
# 既定は Visual Studio と同じ /MD（開発中はビルドが軽い）。
option(MCV_STATIC_RUNTIME "MSVC のランタイムを静的にリンクする（配布用の単体 exe）" OFF)
if(MSVC AND MCV_STATIC_RUNTIME)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(MultiCapView WIN32
    src/main.cpp
    src/App.cpp
    src/Renderer.cpp
    src/CaptureSource.cpp
    src/MonitorList.cpp
    src/TextSource.cpp
    src/DirectShowCommon.cpp
    src/VideoDeviceSource.cpp
    src/AudioMixer.cpp
    src/AudioRoute.cpp
    src/WindowPicker.cpp
    src/ProfileStore.cpp
    # Dear ImGui v1.93.1（ソース取り込み。右クリックメニューの表示に使う）
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
    third_party/imgui/backends/imgui_impl_dx11.cpp
)

target_include_directories(MultiCapView PRIVATE
    third_party/imgui
    third_party/imgui/backends
)

target_compile_features(MultiCapView PRIVATE cxx_std_20)

target_compile_definitions(MultiCapView PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    # ソースは UTF-8（日本語のメニュー文字列）で保存している
    target_compile_options(MultiCapView PRIVATE /utf-8 /W4 /EHsc)
endif()

# Windows 10/11 標準 SDK のライブラリのみ。外部パッケージ（vcpkg / FetchContent）は使わない。
target_link_libraries(MultiCapView PRIVATE
    d3d11
    dxgi
    d3dcompiler
    d2d1        # 字幕ソースの描画（Direct2D）
    dwrite      # 字幕ソースの文字のレイアウト・輪郭（DirectWrite）
    windowsapp
    dwmapi
    mmdevapi
    avrt
    strmiids    # DirectShow の GUID（CLSID_FilterGraph / MEDIATYPE_Video / PIN_CATEGORY_* など）
    quartz      # DirectShow のエラー文字列・共通フィルタ
    comctl32    # 音量スライダー（TRACKBAR_CLASSW）と InitCommonControlsEx
    user32
    gdi32
    ole32
    oleaut32    # VARIANT / VariantClear（IMoniker のプロパティ読み出し）
    shell32
)

set_target_properties(MultiCapView PROPERTIES
    OUTPUT_NAME "MultiCapView"
)

# Visual Studio で「フォルダーを開く」したときに起動ターゲットになる
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT MultiCapView)
