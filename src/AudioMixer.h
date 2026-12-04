// MultiCapView (MCV) - ソースごとのアプリ音声の取得とミックス出力
#pragma once

#include "Common.h"

namespace mcv {

// ソース（ウィンドウ）ごとに「そのアプリの音だけ」を WASAPI プロセスループバックで取り出し、
// 音声を ON にしたソースぶんを加算ミックスして既定の出力デバイスへ流す。
//
// - 使う API: ActivateAudioInterfaceAsync + VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
//   (Windows 10 21H2 / build 20348 以降、Windows 11)
// - 音声まわりが使えなくてもアプリ本体（映像キャプチャ）は止めない。失敗は AddSource の
//   errorText で返し、呼び出し側がメッセージを出す。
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
    void RemoveSource(uint64_t id);
    void RemoveAllSources();
    // キャプチャが生きているか（アプリが閉じるなどで取れなくなったときに false）。
    bool IsSourceActive(uint64_t id) const;

    std::wstring LastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace mcv
