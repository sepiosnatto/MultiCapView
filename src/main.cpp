// MultiCapView (MCV) - エントリーポイント
#include "Common.h"
#include "App.h"
#include "AppUpdater.h"

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    // 更新の差し替え役（MultiCapView.exe.new --apply-update <PID> "<exe>"）として
    // 起動されたときは、GUI を出さずにファイルを入れ替えて終わる。
    int updateExitCode = 0;
    if (mcv::AppUpdater::RunUpdateCommandIfPresent(updateExitCode)) {
        return updateExitCode;
    }
    // 失敗した更新の残り（MultiCapView.exe.new や .sha256）を片付ける。
    mcv::AppUpdater::CleanupStaleUpdateFiles();

    // クライアント座標を物理ピクセルで扱う（高 DPI でも配置がずれないように）
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }

    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    } catch (...) {
        MessageBoxW(
            nullptr,
            L"Windows ランタイムの初期化に失敗しました。",
            L"MultiCapView (MCV)",
            MB_OK | MB_ICONERROR);
        return 1;
    }

    int exitCode = 1;
    {
        mcv::App app;
        if (app.Initialize(instance, showCommand)) {
            exitCode = app.Run();
        }
    }

    winrt::uninit_apartment();
    return exitCode;
}
