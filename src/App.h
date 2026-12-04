// MultiCapView (MCV) - メインウィンドウとアプリケーション
#pragma once

#include "Common.h"
#include "Renderer.h"
#include "ICaptureSource.h"
#include "AudioMixer.h"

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

    struct SourceItem {
        // ウィンドウ（CaptureSource）とキャプチャデバイス（VideoDeviceSource）を
        // 同じように扱うための共通インターフェース。
        std::unique_ptr<ICaptureSource> capture;

        // キャンバスに対する正規化座標（0.0 - 1.0）。ウィンドウをリサイズしても配置が保たれる。
        float x = 0.05f;
        float y = 0.05f;
        float w = 0.40f;
        float h = 0.40f;

        // テクスチャに対する正規化トリミング矩形（0.0 - 1.0、初期値は全体）。
        float cropLeft = 0.0f;
        float cropTop = 0.0f;
        float cropRight = 1.0f;
        float cropBottom = 1.0f;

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

    // 音声
    void ToggleSourceAudio(int index);
    void StartSourceAudio(int index);
    void SetSourceAudioDevice(int index, std::wstring deviceId, std::wstring deviceName);

    // ソースごとの音量（右クリックメニュー「ボリューム...」）
    // 小さなスライダーの窓を 1 つだけ開き、スライダーを動かすたびに AudioMixer へ反映する。
    struct VolumeWindow {
        HWND hwnd = nullptr;
        HWND trackbar = nullptr;
        HWND valueLabel = nullptr;
        HWND closeButton = nullptr;
        int sourceIndex = -1; // m_sources の添え字（ソースが変わったら閉じる）
    };
    void ShowSourceVolumeWindow(int index);
    void CloseSourceVolumeWindow();
    void ApplyVolumeFromTrackbar();
    void LayoutVolumeWindow(int clientWidth, int clientHeight);
    static LRESULT CALLBACK StaticVolumeWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT VolumeWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    // releaseSharedAudio … ソースを消すときに true（同居している受け口も AudioMixer から外す）。
    //                      false なら映像のグラフはそのままで、音声の出力だけ止める。
    void StopSourceAudio(SourceItem& item, bool releaseSharedAudio = false);
    // 映像キャプチャデバイスのソースを、録音デバイスを同じグラフに同居させて開き直す。
    // audioDeviceId が空なら音声なしのグラフにする。失敗したら errorText に理由を入れる。
    bool RestartVideoDevice(SourceItem& item, std::wstring const& audioDeviceId, std::wstring& errorText);
    int CountAudioSources() const;

    // トリミング
    void ResetSourceCrop(int index);
    void BringSourceToFront(int index);
    void SendSourceToBack(int index);
    float EffectiveAspect(SourceItem const& item) const;

    int HitTest(POINT const& point) const;
    int HitTestCorner(int index, POINT const& point) const;
    int HitTestCropEdge(int index, POINT const& point) const;
    bool GetSourceBoxPixels(int index, RectF& box) const;
    void ApplyDrag(POINT const& point);
    void ApplyCropDrag(POINT const& point);
    void UpdateCursor(POINT const& point);

    void UpdateTitle();
    void AdjustSelectionAfterRemoval(size_t removedIndex);

    // スケーリングの補間モード
    void SetScaleMode(ScaleMode mode);
    void UpdateScaleMenuChecks();

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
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
    bool m_trackingMouseLeave = false;

    // メニューバーの「表示 → スケーリング品質」（チェックマークの更新に使う）
    HMENU m_scaleMenu = nullptr;

    // ソースの音量スライダーの窓（開いていなければ hwnd が nullptr）
    VolumeWindow m_volumeWindow;
};

} // namespace mcv
