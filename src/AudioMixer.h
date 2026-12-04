// MultiCapView (MCV) - ソースごとの音声（アプリ音声 / 録音デバイス）の取得とミックス出力
#pragma once

#include "Common.h"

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
//   → NullRenderer、リファレンスクロックなし）で開いて取り出す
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
    bool IsRunning() const;

    // 指定したプロセスの音声を取り込む。同じプロセス ID を複数回呼ぶと 1 本のキャプチャを共有する。
    // 戻り値は RemoveSource に渡す ID（0 は失敗）。
    uint64_t AddSource(DWORD processId, std::wstring& errorText);

    // 録音デバイス（DirectShow の DevicePath）の音声を取り込む。同じ ID を複数回呼ぶと 1 本を共有する。
    // 戻り値は RemoveSource に渡す ID（0 は失敗）。
    uint64_t AddInputSource(std::wstring const& endpointId, std::wstring& errorText);

    void RemoveSource(uint64_t id);
    void RemoveAllSources();
    // キャプチャが生きているか（アプリが閉じる・デバイスが抜けるなどで取れなくなったときに false）。
    bool IsSourceActive(uint64_t id) const;

    std::wstring LastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace mcv
