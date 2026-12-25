// MultiCapView (MCV) - メインウィンドウとアプリケーション
#pragma once

#include "Common.h"
#include "Renderer.h"
#include "ICaptureSource.h"
#include "AudioMixer.h"
#include "AudioRoute.h"
#include "WindowPicker.h"
#include "VideoDeviceSource.h"
#include "MonitorList.h"
#include "ProfileStore.h"
#include "TextSource.h"
#include "AppUpdater.h"

namespace mcv {

class App {
public:
    App() = default;
    ~App();

    App(App const&) = delete;
    App& operator=(App const&) = delete;

    bool Initialize(HINSTANCE instance, int showCommand);
    int Run();

private:
    enum class DragMode {
        None,
        Move,
        Resize,
        Crop,
    };

    // ソースの取り込み元の種類（ソースプロパティの「種別」）
    enum class SourceKind {
        Window,        // ウィンドウ（Windows.Graphics.Capture）
        CaptureDevice, // 映像キャプチャデバイス（DirectShow）
        Monitor,       // 画面全体（モニター全体のキャプチャ）
        Text,          // 字幕（Direct2D + DirectWrite の透過文字）
    };

    struct SourceItem {
        // ウィンドウ（CaptureSource）とキャプチャデバイス（VideoDeviceSource）を
        // 同じように扱うための共通インターフェース。
        std::unique_ptr<ICaptureSource> capture;

        // キャンバスに対する正規化座標（0.0 - 1.0）。ウィンドウをリサイズしても配置が保たれる。
        // 1.0 を超える・負になることもある（キャンバスからはみ出した配置）。
        float x = 0.05f;
        float y = 0.05f;
        float w = 0.40f;
        float h = 0.40f;

        // テクスチャに対する正規化トリミング矩形（0.0 - 1.0、初期値は全体）。
        float cropLeft = 0.0f;
        float cropTop = 0.0f;
        float cropRight = 1.0f;
        float cropBottom = 1.0f;

        // 「キャンバスに合わせる」で MCV のクライアント領域いっぱいに広げているか。
        // 広げる前の位置・サイズを覚えておき、もう一度選ぶと元に戻す（トグル）。
        bool canvasFit = false;
        float restoreX = 0.05f;
        float restoreY = 0.05f;
        float restoreW = 0.40f;
        float restoreH = 0.40f;

        // 音声（WASAPI プロセスループバック / 録音デバイス）。audioId は AudioMixer が返す ID。
        bool audioEnabled = false;
        uint64_t audioId = 0;
        // キャプチャデバイスのソースに紐づけた録音デバイス（空なら未選択）。
        // audioDeviceId は録音デバイスの DevicePath、audioDeviceName はメニュー表示用。
        std::wstring audioDeviceId;
        std::wstring audioDeviceName;
        // 録音デバイスを「映像と同じ DirectShow グラフ」で開いているか。
        // true のとき audioId は AudioMixer の外部ソース（映像グラフのタップが PCM を流し込む）。
        // 音声 ON / OFF はミュートの切り替えだけで済み、グラフを組み直さない。
        bool audioSharedGraph = false;
        // ソースごとの音量（0.0 - 1.0）。右クリックメニューの「ボリューム...」で変える。
        // 音声を ON にし直すたびにこの値を AudioMixer へ入れ直す。
        float audioVolume = 1.0f;

        // 二重音防止で、このソースのアプリの出力先を仮想デバイスへ逃がしているか。
        // （逃がしたときだけ、音声 OFF / 削除で元に戻す）
        bool audioOutputRouted = false;
        // 逃がした相手のプロセス ID。戻すときに capture 経由で引き直すと、
        // ウィンドウが閉じた後などに ID が取れず、戻し損ねたまま印だけ消えてしまうため、
        // 逃がした時点の ID をここに覚えておく（0 なら逃がしていない）。
        DWORD audioRoutedProcessId = 0;

        // マウスカーソルを映像に含めるか（ウィンドウ / 画面全体のソースだけ。既定は含めない）。
        // 待機中でもこの値を保ち、接続したときに反映する。
        bool cursorVisible = false;

        // --- 復元用の「このソースは何を映していたか」 ---
        // 待機中のソースは capture が空でも、これだけを頼りに相手を見つけて繋ぎ直す。
        SavedKind restoreKind = SavedKind::Window;
        std::wstring restoreWindowExe;   // ウィンドウ: 実行ファイル名（例: notepad.exe）
        std::wstring restoreWindowTitle; // ウィンドウ: タイトル
        std::wstring restoreDevicePath;  // キャプチャデバイス: DevicePath
        std::wstring restoreDeviceName;  // キャプチャデバイス: 表示名
        std::wstring restoreMonitorDevice; // 画面全体: モニターのデバイス名（\\.\DISPLAY1）
        int restoreMonitorIndex = -1;      // 画面全体: 見つからなかったとき用の並び順
        TextSettings restoreText;          // 字幕: すべての設定

        // 対象（ウィンドウ / キャプチャデバイス / モニター）が見つからず、自動接続を待っているか。
        // true の間は capture が空で、位置・トリミング・音声の設定だけを持つ。
        bool waiting = false;
        // 待機中に復帰させる音声の状態（待機に入る前の audioEnabled）。
        bool waitingAudio = false;
        // 相手は見つかったが開けなかったときの、次の挑戦時刻（GetTickCount64）。
        // 他のアプリがデバイスを使っているときに、1.75 秒ごとに開き直さないための間隔。
        uint64_t retryAfterTick = 0;

        float CropWidth() const noexcept { return cropRight - cropLeft; }
        float CropHeight() const noexcept { return cropBottom - cropTop; }
        bool HasCrop() const noexcept {
            return cropLeft > 0.001f || cropTop > 0.001f ||
                   cropRight < 0.999f || cropBottom < 0.999f;
        }
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    bool CreateMainWindow(HINSTANCE instance, int showCommand);
    HMENU BuildMenuBar();
    bool CreateWinRTDevice();

    bool OnCreate();
    void OnSize(int width, int height);
    void OnPaint();
    void OnCommand(UINT commandId);
    void OnKeyDown(WPARAM key);
    void OnMouseMove(POINT const& point);
    void OnMouseLeave();
    void OnLeftButtonDown(POINT const& point);
    void OnLeftButtonUp(POINT const& point);
    void OnRightButtonUp(POINT const& point);
    void OnDestroy();

    void Render();
    // GPU デバイス消失を一度だけ知らせる（再構築はせず、起動し直しを促す）。
    void NotifyDeviceRemovedOnce();
    // 音声出力の喪失・復旧（AudioMixer::IsRunning / OutputGeneration の遷移）を
    // フレームループで見て、ログとタイトル表示で知らせる。
    void PollAudioOutputState();
    // モーダルループ（Win32 メニュー操作中・ウィンドウの移動／リサイズ中）でも
    // 映像を止めないために、タイマーから 1 フレーム分だけ進める。
    void RenderModalFrame();
    // モーダルループの入れ子の深さを見て、描画用タイマーの開始／停止を切り替える。
    void UpdateModalRenderTimer();
    void PruneClosedSources();

    void AddSource();
    void AddCaptureDevice();
    void ClearSources();
    void RemoveSource(size_t index);
    void ShowCanvasContextMenu(POINT const& point);
    void ShowSourceContextMenu(int index, POINT const& point);
    void HandleSourceCommand(int index, UINT commandId);
    void PlaceNewSource(SourceItem& item);
    void ResetDrag();
    // 位置・サイズ・トリミング・音量を別の SourceItem へ引き継ぐ（差し替え用）。
    static void CopySourceLayout(SourceItem const& from, SourceItem& to);
    // 復元情報（restoreKind と種別ごとの手がかり）を別の SourceItem へ引き継ぐ（差し替え用）。
    // 種別を変えたときにこれを引き継がないと、切断後に古い種別・古い相手へ再接続してしまう。
    static void CopyRestoreInfo(SourceItem const& from, SourceItem& to);

    // ソースの生成（キャプチャ開始まで）。失敗したら理由を出して false を返す。
    // quiet が true のときはダイアログを出さない（復元・自動再接続のとき）。
    bool CreateWindowSourceItem(SourceItem& item, WindowEntry const& entry, bool quiet = false);
    bool CreateMonitorSourceItem(
        SourceItem& item,
        HMONITOR monitor,
        std::wstring const& monitorName,
        bool quiet = false);
    bool CreateTextSourceItem(SourceItem& item, TextSettings const& settings, bool quiet = false);
    bool CreateDeviceSourceItem(
        SourceItem& item,
        VideoDeviceEntry const& entry,
        std::wstring const& audioDeviceId,
        std::wstring const& audioDeviceName,
        bool audioEnabled,
        bool quiet = false);

    // そのソースが音声を出せるか（ウィンドウ／キャプチャデバイスのみ。画面全体・字幕は音声なし）。
    static bool SourceSupportsAudio(SourceItem const& item);
    // そのソースの「種別」（編集画面の初期表示に使う）。
    static SourceKind SourceItemKind(SourceItem const& item);

    // ------------------------------------------------------------------
    // ソースプロパティ（「ソース追加...」と右クリックの「ソースプロパティ...」で共通）
    // ------------------------------------------------------------------
    // ダイアログの入力をまとめたもの。
    struct SourceSettings {
        SourceKind kind = SourceKind::Window;
        HWND window = nullptr;
        std::wstring windowTitle;
        HMONITOR monitor = nullptr;
        std::wstring monitorName;
        std::wstring devicePath;
        std::wstring deviceName;
        TextSettings text;
        bool audioEnabled = false;
        std::wstring audioDeviceId;
        std::wstring audioDeviceName;
        // マウスカーソルを映像に含めるか（ウィンドウ / 画面全体だけ）
        bool cursorVisible = false;
    };

    struct SourcePropertiesWindow {
        bool open = false;      // パネル表示中
        bool requested = false; // 次の描画フレームで開く要求

        // 編集しているソース（m_sources の添え字）。-1 なら新規追加。
        int sourceIndex = -1;

        SourceKind kind = SourceKind::Window; // 「種別」ラジオの状態
        bool audioChosenManually = false;     // 音声デバイスをユーザーが選んだか（自動ペアリングを止める）
        int targetIndex = -1;                 // 対象の選択行（windows / devices / monitors への添え字）
        int audioIndex = 0;                   // 音声の選択行（0 = なし／固定表示、1〜 = audioDevices の添え字 + 1）
        bool audioEnabled = false;            // 「音声を出力する」チェック
        bool cursorVisible = false;           // 「マウスカーソルを表示する」チェック（ウィンドウ / 画面全体）
        bool resizeRequested = false;         // 種別でパネルの大きさが変わるときに次のフレームで適用

        std::string title;    // パネルのタイトル（UTF-8、「##SourceProperties」を含む）
        std::string hintText; // ヒント文（UTF-8）
        // コンボの表示文字列（UTF-8）。同名の項目でも ID が衝突しないよう末尾に ##t<番号> / ##a<番号> を付ける。
        std::vector<std::string> targetLabels;
        std::vector<std::string> audioLabels;

        std::vector<WindowEntry> windows;
        std::vector<VideoDeviceEntry> devices;
        std::vector<AudioInputDeviceEntry> audioDevices;
        std::vector<MonitorEntry> monitors;

        // 字幕の設定（編集用）。色や字体はここを直接いじり、OK で TextSource へ渡す。
        TextSettings textSettings;
        // ImGui の入力欄は UTF-8 の文字列を使うので、テキストとフォント名はここで持つ。
        char textBuffer[2048] = {};
        char fontBuffer[128] = {};
        // フォント選択コンボに並べる候補（日本語が使える代表的なフォント）。
        std::vector<std::string> fontChoices;
    };

    // index < 0 なら新規追加の画面を開く。initialKind は新規のときの「種別」の初期値。
    void ShowSourceProperties(int index, SourceKind initialKind = SourceKind::Window);
    void CloseSourcePropertiesWindow();
    void PopulateSourcePropertiesTargets();
    void PopulateSourcePropertiesAudio();
    void UpdateSourcePropertiesState();
    void UpdateSourcePropertiesHint();
    bool SelectSourcePropertiesAudioDevice(std::wstring const& deviceId);
    void AutoPairSourcePropertiesAudio();
    bool ReadSourceSettings(SourceSettings& settings) const;
    // 設定を適用する（index < 0 なら新しく追加）。失敗したら false。
    bool ApplySourceSettings(int index, SourceSettings const& settings);
    void ApplySourcePropertiesAndClose();
    void BuildSourcePropertiesPanel();

    // 「キャンバスに合わせる」（MCV のクライアント領域いっぱいにアスペクト比を保って広げる）
    void ToggleSourceCanvasFit(int index);
    void FitSourceToCanvas(int index);
    void RefitSourcesToCanvas();

    // ウィンドウの全画面表示（ディスプレイ全体。ソースの「キャンバスに合わせる」とは別）
    void ToggleWindowFullscreen();
    void EnterWindowFullscreen();
    void ExitWindowFullscreen();
    void UpdateFullscreenMenuCheck();

    // メニューバーの表示／非表示（メニューバーの「表示」と右クリックメニューの
    // 「メニューバーを表示」で切り替える。全画面中は常に出さない）
    void ToggleMenuBar();
    void SetMenuBarVisible(bool visible);
    // 「メニューバーを表示」の設定を実際のウィンドウへ反映する。
    void SyncMenuBarToWindow();
    void UpdateMenuBarMenuChecks();

    // 音声
    void ToggleSourceAudio(int index);
    void StartSourceAudio(int index, bool quiet = false);
    void SetSourceAudioDevice(int index, std::wstring deviceId, std::wstring deviceName);

    // 二重音防止: ウィンドウのソースの音声を ON にしたとき、そのアプリの Windows の出力先を
    // メニュー「音声」で選んだ退避先（VB-Cable の CABLE Input など）へ逃がす。
    // 音声 OFF / ソース削除 / 終了のときに元へ戻す（stop 側は StopSourceAudio が行う）。
    // quiet … 復元・自動再接続のときは、失敗してもダイアログを出さない（ログだけ）。
    void RouteSourceAudioOutput(SourceItem& item, bool quiet = false);
    void UnrouteSourceAudioOutput(SourceItem& item);
    void ChooseAudioRouteDestination(std::wstring deviceId, std::wstring friendlyName);
    void FillAudioRouteMenu(HMENU menu);
    void RestoreAllAudioRoutes();

    // ソースごとの音量（右クリックメニュー「ボリューム...」）
    // キャンバス内の ImGui パネルを 1 つだけ開き、スライダーを動かすたびに AudioMixer へ反映する。
    struct VolumeWindow {
        bool open = false;      // パネル表示中
        bool requested = false; // 次の描画フレームで開く要求
        int sourceIndex = -1;   // m_sources の添え字（ソースが変わったら閉じる）
        int percent = 100;      // スライダーの現在値（0〜100）
        POINT anchor{};         // 開く位置（クライアント座標）
        std::string title;      // パネルのタイトル（UTF-8、「##VolumePanel」を含む）
    };
    void ShowSourceVolumeWindow(int index);
    void CloseSourceVolumeWindow();
    void ApplyVolumePercent(int percent);
    void BuildVolumePanel();
    // releaseSharedAudio … ソースを消すときに true（同居している受け口も AudioMixer から外す）。
    //                      false なら映像のグラフはそのままで、音声の出力だけ止める。
    void StopSourceAudio(SourceItem& item, bool releaseSharedAudio = false);
    // 映像キャプチャデバイスのソースを、録音デバイスを同じグラフに同居させて開き直す。
    // audioDeviceId が空なら音声なしのグラフにする。失敗したら errorText に理由を入れる。
    bool RestartVideoDevice(SourceItem& item, std::wstring const& audioDeviceId, std::wstring& errorText);
    int CountAudioSources() const;

    // トリミング
    void ResetSourceCrop(int index);
    // 重なり順（m_sources の配列順。後ろほど手前）。MoveSourceTo が本体で、
    // 選択・音量窓・プロパティ画面が持つ添え字も一緒に付け替える。
    void MoveSourceTo(int index, int target);
    void BringSourceToFront(int index);
    void SendSourceToBack(int index);
    void MoveSourceUp(int index);   // 手前へ 1 つ
    void MoveSourceDown(int index); // 奥へ 1 つ

    // ImGui（右クリックメニュー・音量パネル・ソースプロパティ。入力を消化するため毎フレーム回す）
    bool InitImGui();
    void ShutdownImGui();
    // ImGui が使えない状態でパネルを開こうとしたときに、その旨を知らせる。
    // （開く要求だけ立ててしまうと、表示されないパネルが「開いている」扱いのまま残り、
    //   キー入力が恒久的に効かなくなるため、要求を立てる前にここで止める）
    void NotifyImGuiUnavailable();
    // ImGui のポップアップやパネルがマウスを持っているか（true ならキャンバスを操作しない）
    bool IsImGuiCapturingMouse() const;
    void BuildContextMenuPopup();
    float EffectiveAspect(SourceItem const& item) const;

    int HitTest(POINT const& point) const;
    int HitTestCorner(int index, POINT const& point) const;
    int HitTestCropEdge(int index, POINT const& point) const;
    bool GetSourceBoxPixels(int index, RectF& box) const;
    void ApplyDrag(POINT const& point);
    void ApplyCropDrag(POINT const& point);
    void UpdateCursor(POINT const& point);

    // スナップ（吸着）用: キャンバスの四辺と他のソースの四辺の位置（正規化）。
    void CollectSnapEdges(int excludeIndex, std::vector<float>& xs, std::vector<float>& ys) const;
    // 吸着の許容距離（ピクセル・DPI スケール済み）。
    float SnapTolerancePixels() const;

    void UpdateTitle();
    void AdjustSelectionAfterRemoval(size_t removedIndex);

    // ------------------------------------------------------------------
    // レイアウトの保存・復元（前回の状態と、名前付きプロファイル）
    // ------------------------------------------------------------------
    // いまの状態を SavedLayout にする（終了時の自動保存とプロファイルの保存で使う）。
    SavedLayout CaptureLayout() const;
    // 保存したレイアウトを適用する（いまのソースはすべて作り直す）。
    // quiet … 復元で見つからなかったときにダイアログを出さない（待機状態にするだけ）。
    bool ApplyLayout(SavedLayout const& layout, bool quiet);
    // 終了時に「前回のレイアウト」として保存する（1 回だけ）。
    void SaveSessionLayout();
    // 起動時に前回のレイアウトを復元する（OnCreate の最後）。
    void RestoreSessionLayout();
    // ウィンドウの位置・サイズ・最大化を保存内容に合わせる（ShowWindow のあと）。
    void ApplySavedWindowGeometry();
    // 保存したプロファイルをすぐに適用する（メニューの一覧から選んだとき）。
    void ApplyProfile(std::wstring const& name);
    // 「名前を付けて保存」の入力パネル（ImGui）。開く要求だけ立てて、描画フレームで出す。
    struct SaveProfileWindow {
        bool open = false;
        bool requested = false;
        char nameBuffer[256] = {};
        std::string title;
        std::string message; // 名前が空だったときなどの案内
        int action = 0;      // 0: なし, 1: 保存, 2: キャンセル
    };
    void ShowSaveProfileWindow();
    void CloseSaveProfileWindow();
    void BuildSaveProfilePanel();
    // 入力パネルの「保存」を実行する（Render の最後）。
    void SaveProfileFromWindow();
    // メニューの「プロファイル」を開くたびに作り直す（保存した一覧を並べる）。
    void RebuildProfileMenu(HMENU menu);
    // プロファイル名を引数にしたメニューのコマンド（1500 番台）。
    void HandleProfileMenuCommand(UINT commandId);

    // ------------------------------------------------------------------
    // 未起動ウィンドウ・未接続デバイスの待機と自動再接続
    // ------------------------------------------------------------------
    // 待機中のソースがあれば 1.5〜2 秒のタイマーを動かす（無くなったら止める）。
    void UpdateWaitingTimer();
    // タイマーから呼ぶ。待機中のソースの相手を探して、見つかったら繋ぎ直す。
    void CheckWaitingSources();
    // 1 つの待機中ソースを繋ぎ直す。成功したら true。
    bool ReconnectWaitingSource(size_t index);
    // item の復元情報から相手を探してキャプチャを開始する（ダイアログは出さない）。
    bool TryStartSource(SourceItem& item);
    // 取り込みが止まったソースを、設定を保ったまま待機状態にする。
    void MoveSourceToWaiting(size_t index);
    // 待機中のソースに、ホバー時に「待機中」の札を出す。
    void BuildWaitingOverlay();
    // メニュー・タイトルに出すソースの名前。
    static std::wstring SourceDisplayName(SourceItem const& item);

    // スケーリングの補間モード
    void SetScaleMode(ScaleMode mode);
    void UpdateScaleMenuChecks();

    // ------------------------------------------------------------------
    // アップデート（GitHub Releases の確認・通知・ワンクリック更新）
    // ------------------------------------------------------------------
    // manual … メニュー「ヘルプ → アップデートを確認」から（結果を必ず表示する）。
    //          起動時の自動確認は false（新しいバージョンがあるときだけ知らせる）。
    void StartUpdateCheck(bool manual);
    // 確認の結果とダウンロードの進み具合を見て、パネルを出したり適用したりする（Render の先頭）。
    void PollUpdater();
    // アップデートのパネルの状態
    enum class UpdatePanelMode {
        Checking,       // 最新版を確認しています
        Available,      // 新しいバージョンがあります（ダウンロードの進捗もここ）
        UpToDate,       // 最新版です
        CheckFailed,    // 確認できませんでした
        DownloadFailed, // ダウンロード・検証に失敗した
    };
    struct UpdateWindowState {
        bool open = false;
        bool requested = false; // 次の描画フレームで開く要求
        UpdatePanelMode mode = UpdatePanelMode::Checking;
        int action = 0;         // 1: 閉じる（／中止）, 2: 今すぐ更新, 3: 適用（フレームの外で実行）
        std::string title;      // パネルのタイトル（UTF-8、「##UpdatePanel」を含む）
        std::string message;    // 失敗の理由など
        std::string versionLine; // 「新しいバージョン v0.2.0 があります。」
        std::string notesUtf8;  // リリースノートの抜粋（UTF-8）
    };
    void ShowUpdateWindow(UpdatePanelMode mode);
    void CloseUpdateWindow();
    void BuildUpdatePanel();
    // 「今すぐ更新」でダウンロードが終わったあと、差し替え役を起動してこのプロセスを終了する。
    void ApplyDownloadedUpdate();

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    // 単一インスタンス制御用の名前付き Mutex（プロセスの生存中ずっと保持する）。
    // 二重起動した側は保持せず、既存ウィンドウを前面に出して終了する。
    HANDLE m_singleInstanceMutex = nullptr;
    // 二重音防止の退避に失敗したことを、今回の起動で一度知らせたか
    // （音声を ON にするたびにダイアログを出さないための印）。
    bool m_audioRouteFailureNotified = false;
    // GPU デバイス消失を知らせたか（一度だけダイアログを出すための印）。
    bool m_deviceRemovedNotified = false;
    // 音声出力の状態遷移の検知用（PollAudioOutputState が前回値と比べる）。
    // m_audioStateKnown は、起動直後の開始失敗を「喪失」と誤認しないための基準取得済み印。
    bool m_audioStateKnown = false;
    bool m_audioWasRunning = false;
    // いま音声出力が止まっていて再接続中か（タイトル表示に使う）。
    bool m_audioOutputLost = false;
    uint64_t m_audioOutputGeneration = 0;
    // 前回確認した出力形式（復旧時に形式が変わったかを見るためだけに持つ。
    // 実際に使う側は開くたびに OutputFormat を読み直している）。
    WORD m_audioOutputChannels = 0;
    DWORD m_audioOutputSampleRate = 0;
    Renderer m_renderer;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice m_rtDevice{ nullptr };
    AudioMixer m_audio;
    std::vector<SourceItem> m_sources;

    DragMode m_dragMode = DragMode::None;
    int m_dragIndex = -1;
    int m_dragCorner = -1; // Resize のとき: 0: 左上, 1: 右上, 2: 左下, 3: 右下
    int m_cropMask = 0;    // Crop のとき: CropEdge の組み合わせ
    POINT m_dragStart{};
    float m_dragOriginX = 0.0f;
    float m_dragOriginY = 0.0f;
    float m_dragOriginW = 0.0f;
    float m_dragOriginH = 0.0f;
    // クロップ開始時の「映像が実際に映っている矩形」（クライアント座標）とクロップ値
    RectF m_dragFitRect{};
    float m_cropOriginLeft = 0.0f;
    float m_cropOriginTop = 0.0f;
    float m_cropOriginRight = 1.0f;
    float m_cropOriginBottom = 1.0f;

    int m_hoverIndex = -1;
    int m_selectedIndex = -1;
    bool m_running = true;
    bool m_initialized = false; // 起動の準備（D3D・音声・前回の復元）が済んだか
    bool m_trackingMouseLeave = false;

    // モーダルループ（Win32 メニュー操作中・ウィンドウの移動／リサイズ中）は
    // メインループの Render() が回らないので、WM_TIMER で描画を続ける。
    // ENTER / EXIT は入れ子になることがあるので、深さを数えて管理する。
    UINT m_menuLoopDepth = 0;  // WM_ENTERMENULOOP の入れ子の深さ
    UINT m_sizeMoveDepth = 0;  // WM_ENTERSIZEMOVE の入れ子の深さ
    bool m_modalRenderTimer = false; // 描画用タイマーが動いているか
    // タイマーの前回の呼び出し以降に 1 フレーム描いたか。リサイズ中は WM_SIZE からも
    // Render() が呼ばれるので、その直後の WM_TIMER は描かない
    // （Present(1) が 2 回続くと、モーダルループが vsync 待ちで 2 倍詰まる）。
    bool m_modalFrameDrawn = false;
    // Render() の再入防止（フレームの途中で WM_SIZE / WM_PAINT / WM_TIMER から
    // 呼ばれることがある。BeginFrame / EndFrame が入れ子にならないようにする）。
    bool m_rendering = false;

    // メニューバーの「表示 → スケーリング品質」（チェックマークの更新に使う）
    HMENU m_scaleMenu = nullptr;
    HMENU m_viewMenu = nullptr;
    // メニューバーの「音声」（二重音防止の出力退避先）。デバイスの一覧はメニューを開くたびに
    // 作り直す（再生デバイスの抜き差しに追従する）ので、並べたデバイスをここに覚えておく。
    HMENU m_audioMenu = nullptr;
    HMENU m_audioRouteMenu = nullptr;
    std::vector<AudioOutputDeviceEntry> m_audioRouteDevices;
    AudioRouteController m_audioRoute;
    // メニューバー本体。非表示中も破棄せずに持っておき、表示に戻すときに付け直す
    // （SetMenu で外したメニューは OS が自動で破棄しないため、OnDestroy で破棄する）。
    HMENU m_menuBar = nullptr;
    bool m_menuBarVisible = true;
    // メニューバー「プロファイル」。開くたびに中身（保存した一覧）を作り直す。
    HMENU m_profileMenu = nullptr;
    // 一覧に並べたプロファイル名（メニューのコマンド ID と順番で対応する）。
    std::vector<std::wstring> m_profileMenuNames;

    // レイアウトの保存・復元（前回の状態・名前付きプロファイル）
    ProfileStore m_profiles;
    std::wstring m_currentProfileName; // いま適用しているプロファイル（タイトルと初期名に使う）
    bool m_sessionSaved = false;       // 終了時の自動保存を済ませたか
    SaveProfileWindow m_saveProfileWindow;

    // アップデート（GitHub Releases の確認・通知・ワンクリック更新）
    AppUpdater m_updater;
    UpdateWindowState m_updateWindow;
    // メニューから確認を頼んだか（起動時の自動確認と区別して、結果を必ず見せる）
    bool m_manualUpdateCheck = false;
    // 待機中ソースの自動再接続用タイマーが動いているか
    bool m_waitingTimer = false;

    // ソースの音量パネル（開いていなければ open が false）
    VolumeWindow m_volumeWindow;

    // ソースプロパティのパネル（開いていなければ open が false）
    SourcePropertiesWindow m_sourceProperties;

    // ImGui の右クリックメニュー・音量パネル・ソースプロパティ。
    // 入力を溜めずに消化するため、UI を開いていない間も毎フレームフレームを回す。
    bool m_imguiReady = false;
    float m_imguiScale = 1.0f; // 起動時 DPI から決めた ImGui の拡大率（パネルの大きさ・位置に使う）
    bool m_contextMenuRequested = false;
    bool m_contextMenuOpen = false;
    int m_contextMenuIndex = -1;   // 対象ソース（-1 はキャンバスのメニュー）
    int m_contextMenuCount = 0;    // 要求時点のソース数（開いている間に構成が変わったら閉じる）
    POINT m_contextMenuPoint{};    // 開く位置（クライアント座標）
    // メニューで選ばれたコマンドは ImGui フレームの中では実行せず、Render() の最後で実行する
    // （ハンドラの一部が Render() を直接呼ぶため、フレームの内側で実行すると再入になる）。
    bool m_pendingCommandValid = false;
    int m_pendingCommandIndex = -1; // -1 はキャンバス側（OnCommand）、それ以外は HandleSourceCommand
    UINT m_pendingCommandId = 0;
    void QueueContextMenuCommand(int index, UINT commandId);
    // ソースプロパティの OK（1）／キャンセル（2）も、ImGui フレームの中では実行せず
    // Render() の最後で実行する（ApplySourceSettings が Render() を直接呼ぶため）。
    int m_propertiesAction = 0;

    // ウィンドウの全画面表示の状態（戻すための元の配置・スタイル）
    bool m_fullscreen = false;
    WINDOWPLACEMENT m_fullscreenPlacement{};
    LONG_PTR m_fullscreenStyle = 0;
};

} // namespace mcv
