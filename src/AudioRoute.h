// MultiCapView (MCV) - アプリごとの出力先（二重音防止のための「退避」）
//
// ウィンドウのソースの音声を ON にすると、そのアプリの音は
//   - 元のアプリ自身の出力先（スピーカーなど）
//   - MCV のミックス出力
// の 2 か所から鳴り、二重に聞こえる。これを防ぐために、音声を ON にしている間だけ、
// そのアプリの Windows の出力先（設定 > システム > サウンド > 音量ミキサーの「出力デバイス」）を
// 仮想デバイス（VB-Cable の CABLE Input など）へ逃がし、OFF / 削除 / 終了で元に戻す。
//
// 切り替えには Windows の非公開インターフェース
//   Windows.Media.Internal.AudioPolicyConfig（IAudioPolicyConfigFactory）
// の SetPersistedDefaultAudioEndpoint / GetPersistedDefaultAudioEndpoint を使う
// （Windows の音量ミキサーでアプリごとの出力先を選んだときに使われるものと同じ）。
// 使えない環境・呼び出しに失敗したときは何も変えずに [MCV/audio] へログを出すだけで、
// MCV の音声（プロセスループバック）はそのまま動く。
#pragma once

#include "Common.h"

#include <map>

namespace mcv {

// 接続中の再生デバイス 1 台ぶんの情報
// （IMMDeviceEnumerator::EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE)）。
struct AudioOutputDeviceEntry {
    // IMMDevice::GetId の値（{0.0.0.00000000}.{...}）。退避先はこの文字列で覚える。
    std::wstring id;
    // 「スピーカー (Realtek(R) Audio)」「CABLE Input (VB-Audio Virtual Cable)」など。
    std::wstring friendlyName;
};

// 接続中の再生デバイスを列挙する。失敗・0 台のときは空を返す（理由は [MCV/audio] に出す）。
std::vector<AudioOutputDeviceEntry> EnumerateAudioOutputDevices();

// アプリ（プロセス）ごとの出力先を切り替える。アプリ側の設定なので、
// アプリを再起動しても残る（Windows が覚えている）。だから必ず元に戻すこと。
class AudioRouteController {
public:
    AudioRouteController() = default;
    ~AudioRouteController();

    AudioRouteController(AudioRouteController const&) = delete;
    AudioRouteController& operator=(AudioRouteController const&) = delete;

    // exe と同じフォルダーの mcv_settings.ini から、退避先と「前回戻せなかった記録」を読む。
    // 起動時に 1 回呼ぶ。ファイルが無ければ既定（無効）のまま。
    void Load();

    std::wstring const& SettingsPath() const noexcept { return m_settingsPath; }

    // 退避先が設定されているか（空 = 無効）。
    bool IsTargetEnabled() const noexcept { return !m_targetId.empty(); }
    std::wstring const& TargetDeviceId() const noexcept { return m_targetId; }
    std::wstring const& TargetDeviceName() const noexcept { return m_targetName; }

    // この Windows で出力先の切り替えを使えるか（初回だけ判定し、結果を覚えておく）。
    // 使えないときの理由は UnavailableReason()。
    bool IsAvailable();
    std::wstring const& UnavailableReason() const noexcept { return m_factoryReason; }

    // 退避先を設定する（deviceId が空なら無効）。すでに逃がしているアプリにもすぐ反映する。
    // 戻り値は「設定ファイルへ保存できたか」（保存できなくても、この起動中は有効）。
    bool SetTarget(std::wstring deviceId, std::wstring friendlyName);

    // そのプロセスの出力先を退避先へ逃がす。音声を ON にしたときに呼ぶ。
    // すでに逃がしているプロセスなら何もしない（同じアプリのウィンドウが複数あっても 1 回だけ）。
    // 失敗したら false で、元の設定は変えない（reason に理由）。
    bool Redirect(DWORD processId, std::wstring& reason);

    // 逃がした出力先を元に戻す。音声を OFF / ソース削除するときに呼ぶ。
    // 同じプロセスのソースが複数あるときは、最後の 1 つで戻す（参照カウント）。
    void Restore(DWORD processId);

    // 今逃がしている分と、前回の終了時に戻せなかった記録の分をまとめて元に戻す
    // （メニューの「退避中の出力先をすべて元に戻す」と、MCV の終了時に使う）。
    // 戻せた件数を返し、人に見せる短い説明を report に入れる。
    int RestoreAll(std::wstring& report);

    bool IsRedirected(DWORD processId) const;
    int ActiveCount() const noexcept { return static_cast<int>(m_active.size()); }
    // 前回の終了時に戻せずに残っている記録の件数（メニューの表示用）。
    int PendingRecordCount() const noexcept { return static_cast<int>(m_pending.size()); }

private:
    // 1 つのアプリの「元の出力先」。空文字列は「システム既定」。
    struct Endpoints {
        std::wstring console;    // ERole::eConsole
        std::wstring multimedia; // ERole::eMultimedia
    };

    // いま逃がしているアプリ
    struct ActiveRedirect {
        std::wstring exePath; // クラッシュしたときの手がかり（空なら記録しない）
        Endpoints original;
        int refCount = 1;
    };

    // 前回の終了時に戻せなかった記録（exe のパスごと）
    struct PendingRecord {
        std::wstring exePath;
        Endpoints original;
    };

    // 非公開インターフェースを用意する（初回だけ。使えなければ nullptr）。
    // 一度無効化したら（DisableFactory）、以降は nullptr を返し続ける。
    void* EnsureFactory(); // 実体は IAudioPolicyConfigFactory*

    // 非公開インターフェースの呼び出しで例外を捕まえたときなど、これ以上触らないと決める。
    // オブジェクト自体はデストラクタまで保持する（呼び出し側が持っている生ポインタを
    // 解放済みにしないため）。以降の EnsureFactory / ReadEndpoints / ApplyEndpoints は失敗する。
    void DisableFactory(std::wstring reason);

    bool ApplyEndpoints(void* factory, DWORD processId, Endpoints const& values, std::wstring& error);
    bool ReadEndpoints(void* factory, DWORD processId, Endpoints& values, std::wstring& error);

    bool Save() const;
    void RemovePending(std::wstring const& exePath);
    PendingRecord const* FindPending(std::wstring const& exePath) const;

    std::wstring m_settingsPath;
    std::wstring m_targetId;
    std::wstring m_targetName;

    std::map<DWORD, ActiveRedirect> m_active;
    std::vector<PendingRecord> m_pending;

    bool m_factoryChecked = false;
    bool m_factoryAvailable = false;
    std::wstring m_factoryReason;
    void* m_factory = nullptr; // IAudioPolicyConfigFactory*（AddRef 済み）
};

} // namespace mcv
