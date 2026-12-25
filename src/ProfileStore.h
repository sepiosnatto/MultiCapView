// MultiCapView (MCV) - レイアウト（配置・トリミング・音声・字幕）の保存と読み込み
//
// 保存するのは「いまキャンバスに何がどう並んでいるか」だけです。
//   - 全体: ウィンドウの位置・サイズ・最大化、メニューバーの表示、補間モード
//   - ソース（背面 → 前面の順）: 種別、配置、トリミング、音声の状態・音量・録音デバイス、
//     種別ごとの復元情報（ウィンドウの実行ファイル名とタイトル / デバイスの DevicePath /
//     モニターのデバイス名 / 字幕のすべての設定）
//
// 保存先は exe と同じフォルダーの mcv_profiles.ini（UTF-8、行ベースの自前形式）。
// 二重音防止の設定（mcv_settings.ini）とは別のファイルなので、そちらには触りません。
// このヘッダーは Windows の API に依存しません（保存形式の読み書きだけを担います）。
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace mcv {

// ソースの種別（保存したレイアウトの中の表記。App::SourceKind と 1 対 1 で対応する）。
enum class SavedKind {
    Window,        // ウィンドウ（Windows.Graphics.Capture）
    CaptureDevice, // 映像キャプチャデバイス（DirectShow）
    Monitor,       // 画面全体（モニター全体）
    Text,          // 字幕
};

// 字幕の設定（TextSource の TextSettings と同じ内容。こちらは素のデータだけを持つ）。
struct SavedText {
    std::wstring text = L"字幕テスト\n好きな文字を出せます";
    std::wstring fontFamily = L"Meiryo";
    float fontSize = 48.0f; // 16 - 160
    bool bold = true;
    bool italic = false;
    int alignment = 1; // 0: 左揃え, 1: 中央揃え, 2: 右揃え
    float textColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    float outlineWidth = 4.0f; // 0 - 16（0 で縁取りなし）
    float outlineColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    float backgroundColor[4] = { 0.0f, 0.0f, 0.0f, 0.45f };
};

// 1 つのソースの保存内容。
struct SavedSource {
    SavedKind kind = SavedKind::Window;

    // キャンバスに対する正規化座標（0.0 - 1.0）とトリミング
    float x = 0.05f;
    float y = 0.05f;
    float w = 0.40f;
    float h = 0.40f;
    float cropLeft = 0.0f;
    float cropTop = 0.0f;
    float cropRight = 1.0f;
    float cropBottom = 1.0f;

    // 「キャンバスに合わせる」の状態（広げる前の位置・サイズも覚えておく）
    bool canvasFit = false;
    float restoreX = 0.05f;
    float restoreY = 0.05f;
    float restoreW = 0.40f;
    float restoreH = 0.40f;

    // 音声
    bool audioEnabled = false;
    float audioVolume = 1.0f;
    std::wstring audioDeviceId;   // キャプチャデバイスの録音デバイス（DevicePath）
    std::wstring audioDeviceName; // その表示名

    // マウスカーソルを映像に含めるか（ウィンドウ / 画面全体だけ。既定は含めない）
    bool cursorVisible = false;

    // ウィンドウ: 実行ファイル名とタイトル（どちらも見つかったときに自動で再接続する手がかり）
    std::wstring windowExe;
    std::wstring windowTitle;
    // キャプチャデバイス: DevicePath と表示名
    std::wstring devicePath;
    std::wstring deviceName;
    // 画面全体: モニターのデバイス名（\\.\DISPLAY1。HMONITOR は再起動で変わるので使わない）と、
    // 見つからなかったとき用の並び順の控え
    std::wstring monitorDevice;
    int monitorIndex = -1;
    // 字幕: すべての設定
    SavedText text;
};

// 1 つのレイアウト（画面全体の状態＋ソースの並び）。
struct SavedLayout {
    bool valid = false; // 中身が入っているか（まだ一度も保存していなければ false）

    // ウィンドウ（最大化しているときは「元のサイズの矩形」）
    long windowLeft = 0;
    long windowTop = 0;
    long windowRight = 0;
    long windowBottom = 0;
    bool maximized = false;
    bool menuBarVisible = true;

    // スケーリングの補間モード（Renderer の ScaleMode を 0〜4 の数値にしたもの）
    int scaleMode = 1; // 1 = バイリニア

    // ソース（背面 → 前面の順。m_sources と同じ並び）
    std::vector<SavedSource> sources;
};

// 前回のレイアウト（last_session）と、名前付きプロファイルをまとめて扱う。
class ProfileStore {
public:
    // exe と同じフォルダーの mcv_profiles.ini（Windows のみ。それ以外は空）。
    static std::wstring DefaultPath();

    // ファイルを読む。無ければ空の状態で true を返す（初回起動のときも失敗にしない）。
    // ファイルがあるのに読めない・内容を読み取れない場合は false を返し、
    // LoadFailed() が true になる。その場合 Save() は元のファイルを
    // .bak へ退避してからでないと上書きしない（退避できなければ保存しない）。
    bool Load(std::wstring const& path);
    bool Save(std::wstring const& path) const;
    bool LoadDefault();
    bool SaveDefault() const;

    // 前回のレイアウト（終了時に保存したもの）
    bool HasLastSession() const noexcept { return m_lastSession.valid; }
    SavedLayout const& LastSession() const noexcept { return m_lastSession; }
    void SetLastSession(SavedLayout layout);

    // 名前付きプロファイル（保存した順に並ぶ）
    std::vector<std::wstring> const& ProfileNames() const noexcept { return m_names; }
    bool HasProfile(std::wstring const& name) const;
    bool GetProfile(std::wstring const& name, SavedLayout& out) const;
    // 同じ名前があれば上書き（順番はそのまま）。前後の空白は落とす。
    bool SetProfile(std::wstring const& name, SavedLayout layout);
    bool DeleteProfile(std::wstring const& name);

    std::wstring const& LastError() const noexcept { return m_lastError; }
    std::wstring const& Path() const noexcept { return m_path; }
    // 直近の Load() で、ファイルがあるのに読み込めなかったか。
    bool LoadFailed() const noexcept { return m_loadFailed; }
    // 読み込み失敗した元のファイルを退避した先（Save() で退避した後に分かる）。
    std::wstring const& BackupPath() const noexcept { return m_backupPath; }

private:
    std::wstring m_path;
    SavedLayout m_lastSession;
    std::vector<std::wstring> m_names;
    std::vector<SavedLayout> m_layouts; // m_names と同じ並び
    mutable std::wstring m_lastError;
    // Save()（const）の中で退避が済んだら下ろすので mutable。
    mutable bool m_loadFailed = false;
    mutable std::wstring m_backupPath;
};

} // namespace mcv
