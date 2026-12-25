// MultiCapView (MCV) - ソースごとの音声（アプリ音声 / 録音デバイス）の取得とミックス出力
#pragma once

#include "Common.h"
#include "AudioGraphTap.h"

namespace mcv {

// Windows の「録音デバイス」（USB キャプチャボードの音声入力など）1 台ぶんの情報。
struct AudioInputDeviceEntry {
    std::wstring id;           // DirectShow の DevicePath（無ければ DisplayName）
    std::wstring friendlyName; // 「デジタル オーディオ インターフェイス (USB ...)」など
};

// 接続中の録音デバイスを DirectShow の CLSID_AudioInputDeviceCategory で列挙する
// （AmarecTV などと同じ一覧）。失敗・0 台のときは空の配列を返す（理由は OutputDebugStringW に出す）。
std::vector<AudioInputDeviceEntry> EnumerateAudioInputDevices();

// 音声を加算ミックスして既定の出力デバイスへ流す。
//
// - ウィンドウ（アプリ）のソース: そのアプリの音だけを WASAPI プロセスループバックで取り出す
//   （ActivateAudioInterfaceAsync + VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK。Windows 10 21H2 / 11）
// - キャプチャデバイスのソース: 紐づけた録音デバイスを DirectShow（デバイス → SampleGrabber
//   → NullRenderer）で開いて取り出す。映像キャプチャと同じグラフに同居させられる場合は、
//   AudioGraphTap が受け取った PCM を PushExternalAudio で流し込む（別グラフは開かない）
// - どちらの音声も 1 つのミキサー出力で加算ミックス + ソフトクリップして再生する
//
// 音声まわりが使えなくてもアプリ本体（映像キャプチャ）は止めない。失敗は AddSource /
// AddInputSource の errorText で返し、呼び出し側がメッセージを出す。
class AudioMixer {
public:
    AudioMixer();
    ~AudioMixer();

    AudioMixer(AudioMixer const&) = delete;
    AudioMixer& operator=(AudioMixer const&) = delete;

    // 既定の出力デバイスを開いてミックス用スレッドを開始する。
    bool Start();
    void Stop();
    // 出力デバイスが今使えるか。デバイス無効化・既定デバイス変更で使えなくなると
    // false になり、内部で既定デバイスを開き直して復旧すると true に戻る
    // （その間の理由は LastError、復旧の検知は OutputGeneration）。
    bool IsRunning() const;

    // 出力を開くたびに増える世代（最初の開始で 1）。値が変わったら出力が
    // 開き直されたということなので、必要なら OutputFormat を読み直す
    // （形式が変わっていたら、ソースの音声を ON し直すと変換先が揃う）。
    uint64_t OutputGeneration() const;

    // 指定したプロセスの音声を取り込む。同じプロセス ID を複数回呼ぶと 1 本のキャプチャを共有する。
    // 戻り値は RemoveSource に渡す ID（0 は失敗）。
    uint64_t AddSource(DWORD processId, std::wstring& errorText);

    // 録音デバイス（DirectShow の DevicePath）の音声を取り込む。同じ ID を複数回呼ぶと 1 本を共有する。
    // 戻り値は RemoveSource に渡す ID（0 は失敗）。
    // ※ 録音デバイスを「映像と同じ DirectShow グラフ」で開ける場合は、こちらではなく
    //    CreateExternalSource + PushExternalAudio を使う（別のグラフを開かない）。
    uint64_t AddInputSource(std::wstring const& endpointId, std::wstring& errorText);

    // 映像と同じグラフで動かす録音デバイス用の受け口を作る（ミックスの 1 本として登録する）。
    // 戻り値は PushExternalAudio / SetExternalSourceMuted / RemoveSource に渡す ID（0 は失敗）。
    // 作った直後はミュート状態（音は出ない）なので、音声を出すときに SetExternalSourceMuted(id, false)。
    uint64_t CreateExternalSource(std::wstring const& label, std::wstring& errorText);

    // 外部（映像と同じグラフの AudioGraphTap）で受け取った PCM をミックスへ流し込む。
    // 形式が変わると自動で変換を作り直す。ミュート中は捨てる（遅延が溜まらない）。
    // 呼び出しは DirectShow のストリーミングスレッドから。
    bool PushExternalAudio(
        uint64_t sourceId,
        BYTE const* data,
        long length,
        DWORD sampleRate,
        WORD channels,
        WORD bitsPerSample,
        bool isFloat);

    // 外部ソースのミュートを切り替える（グラフを組み直さずに音声 ON / OFF できる）。
    void SetExternalSourceMuted(uint64_t id, bool muted);

    // ソースごとの音量を 0.0（無音）- 1.0（元の音量）で設定する。
    // AddSource / AddInputSource / CreateExternalSource が返した ID のどれにも使える。
    // ミックススレッドが次の出力バッファからすぐ反映するので、鳴らしながら調整できる。
    // 同じプロセス・同じ録音デバイスを共有している複数のソースは、その 1 本ぶんの音量になる。
    void SetSourceVolume(uint64_t id, float volume);

    // ミックス出力の形式（チャンネル数・サンプリング周波数）。
    // 録音デバイス側の音声形式を選ぶときの目安に使う。
    void OutputFormat(WORD& channels, DWORD& sampleRate) const;

    void RemoveSource(uint64_t id);
    void RemoveAllSources();
    // キャプチャが生きているか（アプリが閉じる・デバイスが抜けるなどで取れなくなったときに false。
    // 映像と同じグラフの受け口は、PCM が 3 秒以上届かないと false）。
    // 死んだキャプチャは、次に AddSource / AddInputSource したときに作り直される。
    bool IsSourceActive(uint64_t id) const;

    // 最後の出力まわりの失敗理由（開始失敗・デバイス無効化など）。復旧したら空になる。
    std::wstring LastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace mcv
