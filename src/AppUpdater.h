// MultiCapView (MCV) - GitHub Releases を使ったアップデート確認・通知・自己差し替え
//
// - 起動時（とメニューの「ヘルプ → アップデートを確認」）に GitHub の最新リリースを調べる
// - 新しいバージョンがあれば、ダウンロード → SHA-256 の検証 → 再起動して差し替えまで行う
// - 取得先は GitHub 系ホストだけに限り、リダイレクト先も含めて検証する
// - 差し替え時は旧版を .bak へ退避し、新版が起動直後に落ちたら旧版へ戻す
// - 外部ライブラリは使わない（WinHTTP で通信、BCrypt でハッシュ）
#pragma once

#include "Common.h"

#include <optional>
#include <thread>

namespace mcv {

// アプリのバージョン。CMakeLists.txt の project(VERSION ...) を既定値にし、
// Release ビルドでは scripts/build-release.ps1 がタグ名（v0.2.0 → 0.2.0）を
// -DMCV_APP_VERSION=... で渡す。
#ifndef MCV_APP_VERSION
#define MCV_APP_VERSION "0.0.0"
#endif

inline constexpr char kAppVersionUtf8[] = MCV_APP_VERSION;
inline constexpr wchar_t kAppVersionWide[] = L"" MCV_APP_VERSION;

// "v0.2.0" / "0.2.0" / "v0.2.0-beta.1" の数値部分（major.minor.patch）。
struct AppVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

// 読めなければ nullopt（先頭の v は許す。後ろの -beta などは無視する）。
std::optional<AppVersion> ParseAppVersion(std::wstring const& text);
// candidate が current より新しいか（数値で major → minor → patch の順に比べる）。
bool IsNewerVersion(std::wstring const& candidate, std::wstring const& current);
// このアプリのバージョン（L"0.2.0"）。
std::wstring CurrentAppVersion();

// GitHub Releases の最新リリース（/releases/latest の応答から必要なものだけ）。
struct UpdateRelease {
    std::wstring tagName;   // v0.2.0
    std::wstring version;   // 0.2.0
    std::wstring title;     // リリース名（空なら tagName）
    std::wstring notes;     // リリースノート（本文）
    std::wstring htmlUrl;   // ブラウザーで開く URL
    std::wstring exeUrl;    // MultiCapView.exe の browser_download_url
    std::wstring sha256Url; // MultiCapView.exe.sha256 の browser_download_url
    bool hasAssets = false; // exe と .sha256 の両方が見つかったか
};

class AppUpdater {
public:
    enum class CheckStatus {
        Idle,           // まだ確認していない
        Checking,       // 確認中
        UpdateAvailable,
        UpToDate,
        Failed,
    };

    enum class DownloadStatus {
        Idle,
        Downloading,
        Verifying,
        Ready,      // ダウンロードと検証が終わり、適用できる
        Failed,
        Cancelled,
    };

    AppUpdater();
    ~AppUpdater();

    AppUpdater(AppUpdater const&) = delete;
    AppUpdater& operator=(AppUpdater const&) = delete;

    // --- 確認 ---
    // 別スレッドで最新リリースを調べる。すでに確認中なら false（何もしない）。
    bool StartCheck();
    bool IsChecking() const;
    // 確認が終わっていれば結果を取り出す（1 回だけ true）。
    bool TakeCheckResult(CheckStatus& status, UpdateRelease& release, std::wstring& error);
    // いまの確認状態（表示用）。
    CheckStatus Status() const;

    // --- ダウンロード ---
    // 見つかった新しいバージョンの exe と .sha256 をダウンロードして検証する（別スレッド）。
    bool StartDownload();
    bool IsDownloading() const;
    void CancelDownload();
    // 進捗（percent は 0〜100。全体の大きさが分からないときは -1）と状態。
    DownloadStatus GetDownloadState(int& percent, std::wstring& error) const;
    uint64_t DownloadedBytes() const;

    // --- 適用 ---
    // ダウンロード済みの MultiCapView.exe.new を --apply-update モードで起動する。
    bool LaunchUpdateWorker(std::wstring& error);

    // --- 起動時の後片付け / 更新の実行 ---
    // 失敗した更新の残り（MultiCapView.exe.new など）を消す。
    // --cleanup-update <path> は、自 exe のフォルダーか更新用の一時フォルダーにある
    // 決まった名前の残骸だけを消す（任意パスの削除には使えない）。
    static void CleanupStaleUpdateFiles();
    // コマンドラインに --apply-update があれば、差し替えを実行して終了コードを入れる。
    // 処理したら true（呼び出し側はすぐ終了する）。
    static bool RunUpdateCommandIfPresent(int& exitCode);

private:
    struct SharedState;

    static void CheckWorker(std::shared_ptr<SharedState> state, std::wstring apiUrl);
    static void DownloadWorker(
        std::shared_ptr<SharedState> state, UpdateRelease release, std::wstring targetExePath);

    std::shared_ptr<SharedState> m_state;
    std::thread m_checkThread;
    std::thread m_downloadThread;
};

} // namespace mcv
