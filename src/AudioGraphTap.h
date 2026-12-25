// MultiCapView (MCV) - 映像キャプチャと同じ DirectShow グラフに録音デバイスを同居させるタップ
//
// AmarecTV は「グラフ 1（デバイス）」という 1 つの IGraphBuilder の中に、映像デバイスと
// 録音デバイスの両方を入れて Run() している。USB キャプチャボード（MiraBox など）は、
// 映像と音声を別々のグラフで開くと音声エンドポイントが起きず、Windows の
// 「サウンド → 入力」のメーターも動かない（＝音声が 1 バイトも届かない）ことがある。
//
// そのため VideoDeviceSource は、映像のグラフを組むときにこのタップを同じ IGraphBuilder へ
// 取り付け、1 回の IMediaControl::Run() で映像と音声を同時に開始する。
//
//   （同じ IGraphBuilder）
//     映像デバイス → SampleGrabber(RGB32) → NullRenderer      … VideoDeviceSource
//     録音デバイス → SampleGrabber(PCM)   → NullRenderer      … AudioGraphTap
//
// 受け取った PCM はコールバックで AudioMixer::PushExternalAudio へ渡し、
// 出力フォーマットへの変換・他のソースとの加算ミックスは AudioMixer 側で行う。
#pragma once

#include "DirectShowCommon.h"

#include <functional>
#include <memory>
#include <string>

namespace mcv {

// 録音デバイスから届いた PCM をそのまま受け取るコールバック。
// 形式（レート・チャンネル数・ビット数・float かどうか）は接続時に決まるので毎回渡す。
// 呼ばれるのは DirectShow のストリーミングスレッド（＝映像の BufferCB と同じスレッド）。
using AudioPushCallback = std::function<void(
    BYTE const* data,
    long length,
    DWORD sampleRate,
    WORD channels,
    WORD bitsPerSample,
    bool isFloat)>;

// 映像のグラフに録音デバイスを組み込むためのタップ。
// Run / Stop は呼ばない（映像側の IMediaControl で一緒に制御する）。
class AudioGraphTap {
public:
    // devicePath … CLSID_AudioInputDeviceCategory の DevicePath（無ければ DisplayName）
    // targetChannels / targetRate … ミキサー出力の形式（音声形式の候補選びに使う）
    AudioGraphTap(std::wstring devicePath, WORD targetChannels, DWORD targetRate);
    ~AudioGraphTap();

    AudioGraphTap(AudioGraphTap const&) = delete;
    AudioGraphTap& operator=(AudioGraphTap const&) = delete;

    void SetPushCallback(AudioPushCallback callback);

    // 外部の IGraphBuilder に
    //   録音デバイス → SampleGrabber（PCM）→ NullRenderer
    // を追加して接続する。呼び出しはグラフを組んでいるスレッド（COM は MTA）から行う。
    // 失敗したときは errorText に日本語の理由が入る。
    // すでに接続している状態で呼ぶと E_UNEXPECTED（開き直すときは先に Detach する）。
    HRESULT Attach(IGraphBuilder* graph, std::wstring& errorText);

    // できればグラフを止めたあとに呼ぶ。止める前に呼ばれても、実行中のコールバックの
    // 完了を待ってから外すので、以降は Push されない。追加したフィルタはグラフから
    // 取り除かれ、録音デバイスも解放される。
    void Detach();

    bool IsAttached() const noexcept;

    // 接続した録音デバイスの名前（FriendlyName）。ログ・メニュー表示用。
    std::wstring const& DeviceName() const noexcept;

    // 受け取った PCM のバイト数（切り分け用。「受信 0.0 KB」の判定に使う）。
    unsigned long long BytesReceived() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace mcv
