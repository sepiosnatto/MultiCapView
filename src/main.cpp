// MultiCapView (MCV) - エントリーポイント
#include "Common.h"
#include "App.h"
#include "AppUpdater.h"

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    // 更新の差し替え役（MultiCapView.exe.new --apply-update <PID> "<exe>"）として
    // 起動されたときは、GUI を出さずにファイルを入れ替えて終わる。
    // 差し替え役は下の片付け用 Mutex も取らない（更新後の起動が片付けを行う）。
    int updateExitCode = 0;
    if (mcv::AppUpdater::RunUpdateCommandIfPresent(updateExitCode)) {
        return updateExitCode;
    }

    // 失敗した更新の残り（MultiCapView.exe.new や .sha256）の片付けは、
    // 最初のインスタンスだけが行う。二重起動した 2 つ目が片付けると、
    // 起動中の 1 つ目がダウンロード中・適用待ちの MultiCapView.exe.new を
    // 消してしまうため。
    //
    // App 側の単一インスタンス制御（Local\MultiCapView.SingleInstance）とは
    // 別の名前の Mutex を使い、プロセスの生存中ずっと保持する。
    // すでに存在する（＝起動中のインスタンスがいる）場合は片付けをせず、
    // そのまま App 側の単一インスタンス制御に任せる（既存ウィンドウを前面に出す）。
    // 管理者として起動した既存インスタンスがあると開けずに
    // ERROR_ACCESS_DENIED になることがあるが、その場合も片付けはしない。
    HANDLE cleanupMutex = nullptr;
    {
        SetLastError(ERROR_SUCCESS);
        HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\MultiCapView.UpdateCleanup");
        const DWORD mutexError = GetLastError();
        if (mutex != nullptr && mutexError != ERROR_ALREADY_EXISTS) {
            // 最初のインスタンス。片付けをして、Mutex は終了まで保持する。
            cleanupMutex = mutex;
            mcv::AppUpdater::CleanupStaleUpdateFiles();
        } else {
            if (mutex != nullptr) {
                // 二重起動した側は保持しない
                // （保持したまま既存が終了すると、名前だけ残って次の起動の片付けを止めてしまうため）。
                CloseHandle(mutex);
            }
            OutputDebugStringW(
                L"[MCV] 最初のインスタンスではないため、更新ファイルの片付けはしません。\n");
        }
    }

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
        if (cleanupMutex != nullptr) {
            CloseHandle(cleanupMutex);
        }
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
    if (cleanupMutex != nullptr) {
        CloseHandle(cleanupMutex);
    }
    return exitCode;
}
