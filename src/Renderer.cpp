// MultiCapView (MCV) - Direct3D 11 レンダラー実装
#include "Renderer.h"

#include <cstdio>

namespace mcv {

namespace {

// 4 頂点（TriangleStrip）を SV_VertexID から組み立て、定数バッファの NDC 矩形に写す。
// テクスチャ用のピクセルシェーダーは、補間モードに応じて 5 種類を使い分ける。
constexpr char kShaderSource[] = R"(
cbuffer RectCB : register(b0)
{
    float4 g_rect;   // (x0, y0, x1, y1) in NDC
    float4 g_uvRect; // (u0, v0, u1, v1) テクスチャ上の正規化矩形（トリミング）
};

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID)
{
    float2 uv = float2(((vid == 1) || (vid == 3)) ? 1.0 : 0.0,
                       (vid >= 2) ? 1.0 : 0.0);
    VSOut o;
    o.pos = float4(lerp(g_rect.x, g_rect.z, uv.x),
                   lerp(g_rect.y, g_rect.w, uv.y),
                   0.0,
                   1.0);
    o.uv = lerp(g_uvRect.xy, g_uvRect.zw, uv);
    return o;
}

Texture2D    g_texture : register(t0);
SamplerState g_sampler : register(s0);

// テクスチャ 1 テクセルの UV 幅。GetDimensions で正確に取る。
float2 TexelSize()
{
    float w = 1.0;
    float h = 1.0;
    g_texture.GetDimensions(w, h);
    return 1.0 / float2(max(w, 1.0), max(h, 1.0));
}

// トリミングされている場合に、クロップ境界の外側の色が滲み出さないよう
// UV を「クロップ内の最初 / 最後のテクセル中心」までに寄せる。
float2 ClampUvToCrop(float2 uv, float2 texel)
{
    float2 lo = g_uvRect.xy + 0.5 * texel;
    float2 hi = g_uvRect.zw - 0.5 * texel;
    lo = min(lo, hi);
    hi = max(lo, hi);
    return clamp(uv, lo, hi);
}

// 点サンプル（呼び出し側で POINT フィルタのサンプラーを束縛する）
float3 SamplePoint(float2 uv, float2 texel)
{
    return g_texture.SampleLevel(g_sampler, ClampUvToCrop(uv, texel), 0).rgb;
}

float4 PSTexture(VSOut i) : SV_Target
{
    // ウィンドウキャプチャのアルファは環境によって意味が変わるので、不透明として描く。
    // ニアレスト / バイリニアはサンプラーのフィルタで切り替えるので、ここは共通。
    float4 c = g_texture.Sample(g_sampler, ClampUvToCrop(i.uv, TexelSize()));
    return float4(c.rgb, 1.0);
}

// 字幕ソース用。Direct2D が作った「プリマルチプライド」のアルファ付きテクスチャを
// そのまま返し、ブレンド（ONE / INV_SRC_ALPHA）で重ねる。
// プリマルチプライドのままバイリニアで拡大しても、透明部分が黒ずまない。
float4 PSTextureAlpha(VSOut i) : SV_Target
{
    return g_texture.Sample(g_sampler, ClampUvToCrop(i.uv, TexelSize()));
}

cbuffer ColorCB : register(b1)
{
    float4 g_color;
};

float4 PSSolid(VSOut i) : SV_Target
{
    return g_color;
}

// ---------------------------------------------------------------------------
// 高品質スケーリング（バイキュービック / ランツォシュ-3 / NIS 風）
// ---------------------------------------------------------------------------

// Catmull-Rom（a = -0.5）の 1 次元重み
float CubicWeight(float x)
{
    x = abs(x);
    if (x < 1.0)
    {
        return (1.5 * x - 2.5) * x * x + 1.0;
    }
    if (x < 2.0)
    {
        return (((x - 5.0) * x + 8.0) * x - 4.0) * -0.5;
    }
    return 0.0;
}

// 4x4 のバイキュービック（Catmull-Rom）
float3 SampleCatmullRom(float2 uv, float2 texel)
{
    float2 size = 1.0 / texel;
    float2 pos = uv * size - 0.5; // テクセル中心が整数になる座標
    float2 base = floor(pos);
    float2 frac = pos - base;

    float3 sum = float3(0.0, 0.0, 0.0);
    float sumW = 0.0;

    [unroll]
    for (int j = -1; j <= 2; ++j)
    {
        float wy = CubicWeight(frac.y - float(j));
        [unroll]
        for (int i = -1; i <= 2; ++i)
        {
            float wx = CubicWeight(frac.x - float(i));
            float w = wx * wy;
            float2 sampleUv = (base + float2(float(i), float(j)) + float2(0.5, 0.5)) * texel;
            sum += SamplePoint(sampleUv, texel) * w;
            sumW += w;
        }
    }

    // 重みの合計で正規化（負の重みによるオーバーシュートは呼び出し側で saturate）
    if (abs(sumW) < 1e-5)
    {
        return SamplePoint(uv, texel);
    }
    return sum / sumW;
}

float Sinc(float x)
{
    if (abs(x) < 1e-5)
    {
        return 1.0;
    }
    float pix = 3.14159265358979 * x;
    return sin(pix) / pix;
}

// Lanczos-3 の 1 次元重み
float Lanczos3Weight(float x)
{
    x = abs(x);
    if (x >= 3.0)
    {
        return 0.0;
    }
    return Sinc(x) * Sinc(x / 3.0);
}

// 6x6 の Lanczos-3
float3 SampleLanczos3(float2 uv, float2 texel)
{
    float2 size = 1.0 / texel;
    float2 pos = uv * size - 0.5;
    float2 base = floor(pos);
    float2 frac = pos - base;

    float3 sum = float3(0.0, 0.0, 0.0);
    float sumW = 0.0;

    [unroll]
    for (int j = -2; j <= 3; ++j)
    {
        float wy = Lanczos3Weight(frac.y - float(j));
        [unroll]
        for (int i = -2; i <= 3; ++i)
        {
            float wx = Lanczos3Weight(frac.x - float(i));
            float w = wx * wy;
            float2 sampleUv = (base + float2(float(i), float(j)) + float2(0.5, 0.5)) * texel;
            sum += SamplePoint(sampleUv, texel) * w;
            sumW += w;
        }
    }

    if (abs(sumW) < 1e-5)
    {
        return SamplePoint(uv, texel);
    }
    return sum / sumW;
}

float4 PSBicubic(VSOut i) : SV_Target
{
    float2 texel = TexelSize();
    return float4(saturate(SampleCatmullRom(i.uv, texel)), 1.0);
}

float4 PSLanczos3(VSOut i) : SV_Target
{
    float2 texel = TexelSize();
    return float4(saturate(SampleLanczos3(i.uv, texel)), 1.0);
}

// NIS / CAS に着想を得たエッジ適応シャープニング。
// 高品質補間した色に、方向性勾配で重み付けした十字 4 近傍の差分を足し、
// 近傍の最小 / 最大へクランプしてリンギングを抑える。
float4 PSNisSharpen(VSOut i) : SV_Target
{
    float2 texel = TexelSize();

    float3 center = SampleCatmullRom(i.uv, texel);

    float3 n = SamplePoint(i.uv + float2(0.0, -texel.y), texel);
    float3 s = SamplePoint(i.uv + float2(0.0, texel.y), texel);
    float3 e = SamplePoint(i.uv + float2(texel.x, 0.0), texel);
    float3 w = SamplePoint(i.uv + float2(-texel.x, 0.0), texel);

    float3 lumaW = float3(0.299, 0.587, 0.114);
    float gx = abs(dot(e - w, lumaW)); // 横方向の変化（縦エッジ）の強さ
    float gy = abs(dot(n - s, lumaW)); // 縦方向の変化（横エッジ）の強さ

    float total = gx + gy;
    float invTotal = rcp(max(total, 1e-4));
    float2 dir = float2(gx, gy) * invTotal; // 勾配の強い軸ほど 1 に近づく

    // 勾配の強い軸に沿ってエッジを強調する（平坦な方向の差分は控えめになる）
    float3 delta = (e - w) * dir.x + (n - s) * dir.y;

    // 平坦な場所では補正しない（ノイズを増やさない）
    float amount = saturate(total * 4.0) * 0.35;
    float3 result = center + delta * amount;

    // 近傍の最小 / 最大に収めて、白飛び・黒沈み（リンギング）を防ぐ
    float3 mn = min(min(n, s), min(min(e, w), center));
    float3 mx = max(max(n, s), max(max(e, w), center));
    result = clamp(result, mn, mx);

    return float4(saturate(result), 1.0);
}
)";

bool CompileShader(char const* entryPoint, char const* target, ID3DBlob** blob, std::string& errorText) {
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    winrt::com_ptr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(
        kShaderSource,
        sizeof(kShaderSource) - 1,
        "mcv_shaders.hlsl",
        nullptr,
        nullptr,
        entryPoint,
        target,
        flags,
        0,
        blob,
        errors.put());

    if (FAILED(hr)) {
        if (errors) {
            errorText.assign(
                static_cast<char const*>(errors->GetBufferPointer()),
                static_cast<char const*>(errors->GetBufferPointer()) + errors->GetBufferSize());
        } else {
            errorText = "D3DCompile failed.";
        }
        return false;
    }
    return true;
}

// 補間モード用のサンプラー（CLAMP・ミップなしの点 / 線形）。
bool CreateScaleSampler(ID3D11Device* device, D3D11_FILTER filter, ID3D11SamplerState** out) {
    D3D11_SAMPLER_DESC desc{};
    desc.Filter = filter;
    desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.MipLODBias = 0.0f;
    desc.MaxAnisotropy = 1;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.BorderColor[0] = 0.0f;
    desc.BorderColor[1] = 0.0f;
    desc.BorderColor[2] = 0.0f;
    desc.BorderColor[3] = 0.0f;
    desc.MinLOD = 0.0f;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device->CreateSamplerState(&desc, out));
}

bool CreateConstantBuffer(ID3D11Device* device, UINT byteWidth, ID3D11Buffer** out) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = byteWidth;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;
    desc.StructureByteStride = 0;
    return SUCCEEDED(device->CreateBuffer(&desc, nullptr, out));
}

} // namespace

Renderer::~Renderer() {
    Shutdown();
}

bool Renderer::Initialize(HWND hwnd) {
    // 作り直しの経路（Shutdown → Initialize）でも使えるよう、消失の印を消す。
    m_deviceRemoved = false;
    m_deviceRemovedReason = S_OK;

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) {
        return false;
    }
    const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    if (!CreateDeviceAndSwapChain(hwnd, width, height)) {
        return false;
    }
    if (!CreatePipeline()) {
        return false;
    }
    if (!CreateRenderTarget()) {
        return false;
    }
    return true;
}

void Renderer::Shutdown() {
    if (m_context) {
        m_context->ClearState();
        m_context->Flush();
    }
    m_samplerLinear = nullptr;
    m_samplerPoint = nullptr;
    m_blend = nullptr;
    m_blendPremultiplied = nullptr;
    m_raster = nullptr;
    m_colorCB = nullptr;
    m_rectCB = nullptr;
    m_psSolid = nullptr;
    m_psTexture = nullptr;
    m_psTextureAlpha = nullptr;
    m_psBicubic = nullptr;
    m_psLanczos3 = nullptr;
    m_psNisSharpen = nullptr;
    m_vs = nullptr;
    ReleaseRenderTarget();
    m_swapChain = nullptr;
    m_context = nullptr;
    m_device = nullptr;
    m_width = 0;
    m_height = 0;
    m_scaleMode = ScaleMode::Bilinear;
}

bool Renderer::CreateDeviceAndSwapChain(HWND hwnd, UINT width, UINT height) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT; // Windows.Graphics.Capture に必須
    D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL obtained{};

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        _countof(levels),
        D3D11_SDK_VERSION,
        m_device.put(),
        &obtained,
        m_context.put());
    if (FAILED(hr) || !m_device || !m_context) {
        return false;
    }

    // Windows.Graphics.Capture のフリースレッドなフレームプール（および Recreate）は
    // キャプチャ用の別スレッドからこの D3D11 デバイスにアクセスする。
    // デバイスをマルチスレッド保護しておかないと、別スレッドからの操作が失敗したり
    // デバイスが壊れたりするので、ここで必ず有効にする。
    winrt::com_ptr<ID3D11Multithread> multithread;
    if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(multithread.put()))) && multithread) {
        multithread->SetMultithreadProtected(TRUE);
    } else {
        OutputDebugStringW(L"[MCV] ID3D11Multithread を取得できませんでした（マルチスレッド保護なしで続行）\n");
    }

    winrt::com_ptr<IDXGIDevice> dxgiDevice;
    hr = m_device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()));
    if (FAILED(hr)) {
        return false;
    }

    // Present のキューに溜められるフレーム数を 1 に絞り、表示遅延を減らす。
    // これはデバイス側（IDXGIDevice1）の設定で、スワップチェーンの
    // FRAME_LATENCY_WAITABLE_OBJECT フラグや待ちハンドルの処理は要らないため、
    // 既存の Present(1, 0)（vsync 同期）のまま使える。設定できなくても
    // 従来どおり動くので、失敗はログだけ出して続ける。
    winrt::com_ptr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(dxgiDevice1.put()))) && dxgiDevice1) {
        if (FAILED(dxgiDevice1->SetMaximumFrameLatency(1))) {
            OutputDebugStringW(L"[MCV] SetMaximumFrameLatency(1) に失敗しました（既定のまま続行）\n");
        }
    }

    winrt::com_ptr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(adapter.put());
    if (FAILED(hr)) {
        return false;
    }

    winrt::com_ptr<IDXGIFactory2> factory;
    hr = adapter->GetParent(IID_PPV_ARGS(factory.put()));
    if (FAILED(hr)) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = 0;

    hr = factory->CreateSwapChainForHwnd(m_device.get(), hwnd, &desc, nullptr, nullptr, m_swapChain.put());
    if (FAILED(hr)) {
        return false;
    }

    // Alt+Enter での排他フルスクリーン切り替えは無効化する
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    m_width = width;
    m_height = height;
    return true;
}

bool Renderer::CreatePipeline() {
    std::string errorText;
    winrt::com_ptr<ID3DBlob> vsBlob;
    winrt::com_ptr<ID3DBlob> psTextureBlob;
    winrt::com_ptr<ID3DBlob> psSolidBlob;

    if (!CompileShader("VSMain", "vs_5_0", vsBlob.put(), errorText)) {
        MessageBoxA(nullptr, errorText.c_str(), "MultiCapView - vertex shader", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!CompileShader("PSTexture", "ps_5_0", psTextureBlob.put(), errorText)) {
        MessageBoxA(nullptr, errorText.c_str(), "MultiCapView - pixel shader", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!CompileShader("PSSolid", "ps_5_0", psSolidBlob.put(), errorText)) {
        MessageBoxA(nullptr, errorText.c_str(), "MultiCapView - pixel shader (solid)", MB_OK | MB_ICONERROR);
        return false;
    }

    HRESULT hr = m_device->CreateVertexShader(
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, m_vs.put());
    if (FAILED(hr)) {
        return false;
    }
    hr = m_device->CreatePixelShader(
        psTextureBlob->GetBufferPointer(), psTextureBlob->GetBufferSize(), nullptr, m_psTexture.put());
    if (FAILED(hr)) {
        return false;
    }
    hr = m_device->CreatePixelShader(
        psSolidBlob->GetBufferPointer(), psSolidBlob->GetBufferSize(), nullptr, m_psSolid.put());
    if (FAILED(hr)) {
        return false;
    }

    // 字幕（アルファ付き）用のピクセルシェーダー。コンパイルできなかったときは
    // nullptr のままにし、DrawTextureAlpha は通常の描画（不透明）に落とす。
    {
        std::string alphaError;
        winrt::com_ptr<ID3DBlob> alphaBlob;
        if (CompileShader("PSTextureAlpha", "ps_5_0", alphaBlob.put(), alphaError)) {
            if (FAILED(m_device->CreatePixelShader(
                    alphaBlob->GetBufferPointer(), alphaBlob->GetBufferSize(), nullptr, m_psTextureAlpha.put()))) {
                m_psTextureAlpha = nullptr;
            }
        } else {
            m_psTextureAlpha = nullptr;
        }
    }

    // --- 高品質スケーリング用のピクセルシェーダー ---
    // どれか 1 つがコンパイルできない環境でもアプリは起動できるようにする
    // （そのモードを選んだときはバイリニアで描画する）。
    std::string scaleErrors;
    auto compileScaleShader = [this, &scaleErrors](char const* entryPoint, winrt::com_ptr<ID3D11PixelShader>& out) {
        std::string optionalError;
        winrt::com_ptr<ID3DBlob> optionalBlob;
        if (!CompileShader(entryPoint, "ps_5_0", optionalBlob.put(), optionalError)) {
            scaleErrors += "[";
            scaleErrors += entryPoint;
            scaleErrors += "]\n";
            scaleErrors += optionalError;
            scaleErrors += "\n\n";
            out = nullptr;
            return;
        }
        if (FAILED(m_device->CreatePixelShader(
                optionalBlob->GetBufferPointer(), optionalBlob->GetBufferSize(), nullptr, out.put()))) {
            out = nullptr;
        }
    };
    compileScaleShader("PSBicubic", m_psBicubic);
    compileScaleShader("PSLanczos3", m_psLanczos3);
    compileScaleShader("PSNisSharpen", m_psNisSharpen);
    if (!scaleErrors.empty()) {
        std::wstring message =
            L"高品質スケーリング用のシェーダーをコンパイルできませんでした。\n"
            L"該当のモードはバイリニアで表示します。\n\n";
        for (char ch : scaleErrors) {
            message.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        }
        MessageBoxW(nullptr, message.c_str(), L"MultiCapView - scale shaders", MB_OK | MB_ICONWARNING);
    }

    // 矩形 + UV 矩形（2 x float4 = 32 バイト）
    if (!CreateConstantBuffer(m_device.get(), 32, m_rectCB.put())) {
        return false;
    }
    if (!CreateConstantBuffer(m_device.get(), 16, m_colorCB.put())) {
        return false;
    }

    // 補間モード用のサンプラー：バイリニア（既定）とニアレスト（ドット絵向け）
    if (!CreateScaleSampler(m_device.get(), D3D11_FILTER_MIN_MAG_MIP_LINEAR, m_samplerLinear.put())) {
        return false;
    }
    if (!CreateScaleSampler(m_device.get(), D3D11_FILTER_MIN_MAG_MIP_POINT, m_samplerPoint.put())) {
        return false;
    }

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.AlphaToCoverageEnable = FALSE;
    blendDesc.IndependentBlendEnable = FALSE;
    auto& rt = blendDesc.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = m_device->CreateBlendState(&blendDesc, m_blend.put());
    if (FAILED(hr)) {
        return false;
    }

    // プリマルチプライドのアルファ用のブレンド（字幕ソース）。
    D3D11_BLEND_DESC premultipliedDesc{};
    premultipliedDesc.AlphaToCoverageEnable = FALSE;
    premultipliedDesc.IndependentBlendEnable = FALSE;
    auto& preRt = premultipliedDesc.RenderTarget[0];
    preRt.BlendEnable = TRUE;
    preRt.SrcBlend = D3D11_BLEND_ONE;
    preRt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    preRt.BlendOp = D3D11_BLEND_OP_ADD;
    preRt.SrcBlendAlpha = D3D11_BLEND_ONE;
    preRt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    preRt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    preRt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = m_device->CreateBlendState(&premultipliedDesc, m_blendPremultiplied.put());
    if (FAILED(hr)) {
        return false;
    }

    D3D11_RASTERIZER_DESC rasterDesc{};
    rasterDesc.FillMode = D3D11_FILL_SOLID;
    rasterDesc.CullMode = D3D11_CULL_NONE; // 4 頂点の巻き順に依存しない
    rasterDesc.FrontCounterClockwise = FALSE;
    rasterDesc.DepthBias = 0;
    rasterDesc.DepthBiasClamp = 0.0f;
    rasterDesc.SlopeScaledDepthBias = 0.0f;
    rasterDesc.DepthClipEnable = TRUE;
    rasterDesc.ScissorEnable = FALSE;
    rasterDesc.MultisampleEnable = FALSE;
    rasterDesc.AntialiasedLineEnable = FALSE;
    hr = m_device->CreateRasterizerState(&rasterDesc, m_raster.put());
    if (FAILED(hr)) {
        return false;
    }

    return true;
}

bool Renderer::CreateRenderTarget() {
    if (!m_swapChain || !m_device) {
        return false;
    }
    winrt::com_ptr<ID3D11Texture2D> backBuffer;
    HRESULT hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()));
    if (FAILED(hr)) {
        NotePossibleDeviceRemoval(hr);
        return false;
    }
    hr = m_device->CreateRenderTargetView(backBuffer.get(), nullptr, m_rtv.put());
    if (FAILED(hr)) {
        NotePossibleDeviceRemoval(hr);
        return false;
    }
    return true;
}

void Renderer::ReleaseRenderTarget() {
    m_rtv = nullptr;
}

bool Renderer::NotePossibleDeviceRemoval(HRESULT hr) noexcept {
    if (m_deviceRemoved) {
        return true;
    }
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET &&
        hr != DXGI_ERROR_DEVICE_HUNG && hr != DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        return false;
    }

    m_deviceRemoved = true;
    // 理由はデバイスから取り直す（DEVICE_HUNG 等の内訳が分かる）。
    m_deviceRemovedReason = m_device ? m_device->GetDeviceRemovedReason() : hr;
    if (SUCCEEDED(m_deviceRemovedReason)) {
        m_deviceRemovedReason = hr;
    }

    wchar_t message[128]{};
    swprintf_s(
        message,
        L"[MCV] GPU デバイスが失われました (reason=0x%08X)\n",
        static_cast<unsigned int>(m_deviceRemovedReason));
    OutputDebugStringW(message);
    return true;
}

void Renderer::Resize(UINT width, UINT height) {
    if (!m_swapChain || !m_context) {
        return;
    }
    if (width == 0 || height == 0) {
        return; // 最小化中
    }
    if (width == m_width && height == m_height) {
        return;
    }

    ReleaseRenderTarget();
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->Flush();

    HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        NotePossibleDeviceRemoval(hr);
        return;
    }
    m_width = width;
    m_height = height;
    CreateRenderTarget();
}

bool Renderer::BeginFrame(float r, float g, float b, float a) {
    if (!m_rtv || !m_context) {
        return false;
    }
    if (m_deviceRemoved) {
        return false;
    }
    // Present を待たずに消失に気付けるよう、フレームの頭でも確認する。
    // 失われたデバイスへ描画やコピーを続けても何も出ないため、ここで止める。
    if (m_device) {
        const HRESULT reason = m_device->GetDeviceRemovedReason();
        if (FAILED(reason)) {
            NotePossibleDeviceRemoval(reason);
            return false;
        }
    }

    ID3D11RenderTargetView* rtv = m_rtv.get();
    m_context->OMSetRenderTargets(1, &rtv, nullptr);

    const float clearColor[4] = { r, g, b, a };
    m_context->ClearRenderTargetView(rtv, clearColor);

    D3D11_VIEWPORT viewport{};
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = static_cast<float>(m_width);
    viewport.Height = static_cast<float>(m_height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &viewport);

    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_context->VSSetShader(m_vs.get(), nullptr, 0);
    m_context->RSSetState(m_raster.get());

    ID3D11SamplerState* sampler = m_samplerLinear.get();
    m_context->PSSetSamplers(0, 1, &sampler);

    const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    m_context->OMSetBlendState(m_blend.get(), blendFactor, 0xFFFFFFFF);
    return true;
}

void Renderer::UpdateRectConstant(RectF const& dest, RectF const& uv) {
    const float width = static_cast<float>(std::max<UINT>(1, m_width));
    const float height = static_cast<float>(std::max<UINT>(1, m_height));
    const float values[8] = {
        dest.left / width * 2.0f - 1.0f,
        1.0f - dest.top / height * 2.0f,
        dest.right / width * 2.0f - 1.0f,
        1.0f - dest.bottom / height * 2.0f,
        uv.left,
        uv.top,
        uv.right,
        uv.bottom,
    };
    m_context->UpdateSubresource(m_rectCB.get(), 0, nullptr, values, 0, 0);
}

void Renderer::UpdateColorConstant(float const color[4]) {
    m_context->UpdateSubresource(m_colorCB.get(), 0, nullptr, color, 0, 0);
}

void Renderer::DrawTexture(ID3D11ShaderResourceView* srv, RectF const& dest, RectF const& uv) {
    DrawTextureInternal(srv, dest, uv, false);
}

void Renderer::DrawTextureAlpha(ID3D11ShaderResourceView* srv, RectF const& dest, RectF const& uv) {
    DrawTextureInternal(srv, dest, uv, true);
}

void Renderer::DrawTextureInternal(
    ID3D11ShaderResourceView* srv,
    RectF const& dest,
    RectF const& uv,
    bool alpha) {
    if (!m_context || !srv) {
        return;
    }
    if (dest.Width() <= 0.0f || dest.Height() <= 0.0f) {
        return;
    }
    // UV の高さが負なのは上下反転（ボトムアップのテクスチャ）の指定なので通す。
    // シェーダー側の ClampUvToCrop は min/max で範囲を正規化している。
    if (uv.Width() <= 0.0f || uv.Height() == 0.0f) {
        return;
    }
    // アルファ付きの描画は専用のピクセルシェーダーとブレンドが要る。
    // 用意できていない環境では、従来の不透明な描画に落とす（何も映らないよりはよい）。
    if (alpha && (!m_psTextureAlpha || !m_blendPremultiplied)) {
        alpha = false;
    }

    UpdateRectConstant(dest, uv);

    ID3D11Buffer* rectCB = m_rectCB.get();
    m_context->VSSetConstantBuffers(0, 1, &rectCB);
    m_context->PSSetConstantBuffers(0, 1, &rectCB);

    ID3D11ShaderResourceView* resources[1] = { srv };
    m_context->PSSetShaderResources(0, 1, resources);

    // 補間モードに応じてピクセルシェーダーとサンプラーを選ぶ。
    // 手動でテクセルを拾うモード（バイキュービック / ランツォシュ-3 / NIS）は
    // 正確な点サンプルが必要なので、必ず POINT サンプラーと組み合わせる。
    // アルファ付き（字幕）は、アルファを保つシェーダーとバイリニアに固定する
    // （文字は拡大しても十分滑らかで、透明部分を黒ずませないため）。
    ID3D11PixelShader* pixelShader = alpha ? m_psTextureAlpha.get() : m_psTexture.get();
    ID3D11SamplerState* sampler = m_samplerLinear.get();
    if (!alpha) {
        switch (m_scaleMode) {
        case ScaleMode::NearestNeighbor:
            sampler = m_samplerPoint.get();
            break;
        case ScaleMode::Bicubic:
            if (m_psBicubic) {
                pixelShader = m_psBicubic.get();
                sampler = m_samplerPoint.get();
            }
            break;
        case ScaleMode::Lanczos3:
            if (m_psLanczos3) {
                pixelShader = m_psLanczos3.get();
                sampler = m_samplerPoint.get();
            }
            break;
        case ScaleMode::NisSharpen:
            if (m_psNisSharpen) {
                pixelShader = m_psNisSharpen.get();
                sampler = m_samplerPoint.get();
            }
            break;
        case ScaleMode::Bilinear:
        default:
            break;
        }
    }
    if (!sampler) {
        sampler = m_samplerLinear.get();
    }
    if (sampler) {
        m_context->PSSetSamplers(0, 1, &sampler);
    }

    // プリマルチプライドのアルファは ONE / INV_SRC_ALPHA で重ねる。
    const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (alpha && m_blendPremultiplied) {
        m_context->OMSetBlendState(m_blendPremultiplied.get(), blendFactor, 0xFFFFFFFF);
    }

    m_context->PSSetShader(pixelShader, nullptr, 0);
    m_context->Draw(4, 0);

    if (alpha) {
        // 後続の描画のために元のブレンドへ戻す。
        m_context->OMSetBlendState(m_blend.get(), blendFactor, 0xFFFFFFFF);
    }

    // 後続の描画のために SRV を外しておく
    ID3D11ShaderResourceView* none[1] = { nullptr };
    m_context->PSSetShaderResources(0, 1, none);
}

void Renderer::DrawSolid(RectF const& dest, float const color[4]) {
    if (!m_context || !m_colorCB) {
        return;
    }
    if (dest.Width() <= 0.0f || dest.Height() <= 0.0f) {
        return;
    }

    UpdateRectConstant(dest, MakeRect(0.0f, 0.0f, 1.0f, 1.0f));
    UpdateColorConstant(color);

    ID3D11Buffer* rectCB = m_rectCB.get();
    m_context->VSSetConstantBuffers(0, 1, &rectCB);

    ID3D11Buffer* colorCB = m_colorCB.get();
    m_context->PSSetConstantBuffers(1, 1, &colorCB);
    m_context->PSSetShader(m_psSolid.get(), nullptr, 0);
    m_context->Draw(4, 0);
}

HRESULT Renderer::EndFrame() {
    if (!m_swapChain) {
        return E_FAIL;
    }
    if (m_deviceRemoved) {
        return m_deviceRemovedReason; // Present せず、理由をそのまま返す
    }
    const HRESULT hr = m_swapChain->Present(1, 0);
    NotePossibleDeviceRemoval(hr);
    return hr;
}

} // namespace mcv
