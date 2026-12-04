// MultiCapView (MCV) - DirectShow の共通定義とヘルパー
//
// Windows 10/11 SDK には qedit.h が含まれないため、SampleGrabber（qcap.dll）の
// CLSID / IID / COM インターフェースを、qedit.h と同じ形（vtable の順序・引数の型・
// 呼び出し規約 STDMETHODCALLTYPE）でここに自前定義する。
//
//   CLSID_SampleGrabber  … qcap.dll が実体を持つコクラス（CoCreateInstance で作れる）
//   CLSID_NullRenderer   … 同上
//   IID_ISampleGrabber / IID_ISampleGrabberCB
//                        … qedit.lib が SDK に無いので、値（GUID）をヘッダーに自前定義する
//
// インターフェースの宣言順は qedit.h の ISampleGrabber / ISampleGrabberCB と
// 完全に同じ（vtable の並びが 1 つでも違うと実行時に壊れる）。
#pragma once

#include "Common.h"

// dshow.h が strmif.h（COM インターフェース）・uuids.h（GUID）・evcode.h（イベント）・
// errors.h（VFW_E_*）をまとめて読み込む。GUID の実体は strmiids.lib が持つ。
#include <dshow.h>
// 念のため明示しておく（dshow.h からも入る）。
#include <errors.h> // VFW_E_ALREADY_CONNECTED / VFW_E_INVALIDMEDIATYPE
#include <evcode.h> // EC_DEVICE_LOST / EC_ERRORABORT

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// SampleGrabber（qedit.h の代わり）
// ---------------------------------------------------------------------------
// GUID は inline constexpr でヘッダーに持つ（qedit.lib は SDK に無いが、値さえ合っていれば
// qcap.dll のコクラスを CoCreateInstance で作れる）。リンク時のシンボルにも依存しない。
inline constexpr GUID CLSID_SampleGrabber = {
    0xC1F400A0, 0x3F08, 0x11D3, { 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 } };
inline constexpr GUID CLSID_NullRenderer = {
    0xC1F400A4, 0x3F08, 0x11D3, { 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 } };
inline constexpr GUID IID_ISampleGrabberCB = {
    0x0579154A, 0x2B53, 0x4994, { 0xB0, 0xD0, 0xE7, 0x73, 0x14, 0x8E, 0xFF, 0x85 } };
inline constexpr GUID IID_ISampleGrabber = {
    0x6B652FFF, 0x11FE, 0x4FCE, { 0x92, 0xAD, 0x02, 0x66, 0xB5, 0xD7, 0xC7, 0x8F } };

// MIDL_INTERFACE で uuid を付けておく（C++/WinRT の com_ptr::try_as が __uuidof を使うため）。
MIDL_INTERFACE("0579154A-2B53-4994-B0D0-E773148EFF85") ISampleGrabberCB : public IUnknown
{
public:
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double SampleTime, IMediaSample* pSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double SampleTime, BYTE* pBuffer, long BufferLen) = 0;
};

MIDL_INTERFACE("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F") ISampleGrabber : public IUnknown
{
public:
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL OneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(AM_MEDIA_TYPE const* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL BufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long* pBufferSize, long* pBuffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample** ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(ISampleGrabberCB* pCallback, long WhichMethodToCallback) = 0;
};

namespace mcv::ds {

// IID_IUnknown（{00000000-0000-0000-C000-000000000046}）。
// QueryInterface の比較に __uuidof(IUnknown) を使わずに済むよう、値を持っておく。
inline constexpr GUID kIidUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };

// 「Color Space Converter」フィルタ（YUY2 / NV12 / RGB24 など → RGB32）。
// quartz.dll が提供する。CLSID は uuids.h に無いので、値を持っておく。
inline constexpr GUID kColorSpaceConverterClsid = {
    0x1643A9C1, 0x2A6F, 0x11D3, { 0x8C, 0x7C, 0x00, 0xC0, 0x4F, 0xB6, 0xBD, 0x3D } };

// VS の「出力」ウィンドウにだけ出る簡易ログ（[MCV/dshow]）。
void DebugLog(wchar_t const* format, ...);

// 列挙したデバイス 1 台ぶんの情報。
struct DeviceInfo {
    std::wstring friendlyName; // メニューに出す名前
    std::wstring devicePath;   // デバイスを開くときの ID（DevicePath。無ければ DisplayName）
    std::wstring displayName;  // IMoniker::GetDisplayName（一意な名前）
};

// 指定のカテゴリ（CLSID_VideoInputDeviceCategory / CLSID_AudioInputDeviceCategory）の
// デバイスを列挙する。0 台のときは S_FALSE。
HRESULT EnumerateDeviceCategory(REFCLSID category, std::vector<DeviceInfo>& devices);

// key（DevicePath / DisplayName / FriendlyName のどれか）に一致する moniker を探す。
// 見つからないと HRESULT_FROM_WIN32(ERROR_NOT_FOUND)。
HRESULT FindDeviceMoniker(
    REFCLSID category,
    std::wstring const& key,
    winrt::com_ptr<IMoniker>& moniker,
    std::wstring& friendlyName);

// フィルタの pin を方向で探す（index は同じ方向の pin のうち何番目か）。
HRESULT FindPinByDirection(IBaseFilter* filter, PIN_DIRECTION direction, int index, winrt::com_ptr<IPin>& pin);

// キャプチャフィルタの出力 pin（できれば PIN_CATEGORY_CAPTURE）を探す。
// category が見つからないデバイス向けに、カテゴリなし → 最初の出力 pin の順に落とす。
HRESULT FindCapturePin(
    ICaptureGraphBuilder2* builder,
    IBaseFilter* filter,
    GUID const* category,
    REFGUID majorType,
    winrt::com_ptr<IPin>& pin);

// GetConnectedMediaType / GetStreamCaps で受け取った AM_MEDIA_TYPE の後始末。
void FreeMediaTypeBlock(AM_MEDIA_TYPE& mediaType);

// グラフのリファレンスクロックを外す（超低遅延化）。成功で S_OK。
HRESULT DisableGraphClock(IGraphBuilder* graph);

// 形式の遅延ランク（小さいほど低遅延）とログ用の名前。
int VideoSubtypeLatencyRank(REFGUID subtype);
wchar_t const* VideoSubtypeName(REFGUID subtype);

// キャプチャ pin のネイティブ形式を「1920x1080 以下で最大の解像度 → 実効 FPS が最大 →
// 遅延の少ない形式」で選んで SetFormat する。
//   S_OK      … 選んで設定した（chosen* に選んだ形式が入る）
//   S_FALSE   … 候補が無い（設定はしていない）
//   その他    … 失敗（IAMStreamConfig が無い / SetFormat が通らない）
HRESULT ConfigureVideoFormat(
    IPin* pin,
    GUID& chosenSubtype,
    int& chosenWidth,
    int& chosenHeight,
    unsigned long long& chosenFpsMilli);

// RGB32 の VIDEOINFOHEADER（/ VIDEOINFOHEADER2）から、幅・高さ・1 行のバイト数・
// 上下の向き（bottomUp = biHeight > 0）を取り出す。
HRESULT DescribeRgb32Format(AM_MEDIA_TYPE const& mediaType, int& width, int& height, int& stride, bool& bottomUp);

} // namespace mcv::ds
