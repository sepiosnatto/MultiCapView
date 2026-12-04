// MultiCapView (MCV) - Direct3D 11 レンダラー実装
#include "Renderer.h"

namespace mcv {

namespace {

// 4 頂点（TriangleStrip）を SV_VertexID から組み立て、定数バッファの NDC 矩形に写す。
// テクスチャ用と単色用の 2 つのピクセルシェーダーを持つ。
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

float4 PSTexture(VSOut i) : SV_Target
{
    // ウィンドウキャプチャのアルファは環境によって意味が変わるので、不透明として描く
    float4 c = g_texture.Sample(g_sampler, i.uv);
    return float4(c.rgb, 1.0);
}

cbuffer ColorCB : register(b1)
{
    float4 g_color;
};

float4 PSSolid(VSOut i) : SV_Target
{
    return g_color;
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
    m_sampler = nullptr;
    m_blend = nullptr;
    m_raster = nullptr;
    m_colorCB = nullptr;
    m_rectCB = nullptr;
    m_psSolid = nullptr;
    m_psTexture = nullptr;
    m_vs = nullptr;
    ReleaseRenderTarget();
    m_swapChain = nullptr;
    m_context = nullptr;
    m_device = nullptr;
    m_width = 0;
    m_height = 0;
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

    // 矩形 + UV 矩形（2 x float4 = 32 バイト）
    if (!CreateConstantBuffer(m_device.get(), 32, m_rectCB.put())) {
        return false;
    }
    if (!CreateConstantBuffer(m_device.get(), 16, m_colorCB.put())) {
        return false;
    }

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.MipLODBias = 0.0f;
    samplerDesc.MaxAnisotropy = 1;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samplerDesc.BorderColor[0] = 0.0f;
    samplerDesc.BorderColor[1] = 0.0f;
    samplerDesc.BorderColor[2] = 0.0f;
    samplerDesc.BorderColor[3] = 0.0f;
    samplerDesc.MinLOD = 0.0f;
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = m_device->CreateSamplerState(&samplerDesc, m_sampler.put());
    if (FAILED(hr)) {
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
        return false;
    }
    hr = m_device->CreateRenderTargetView(backBuffer.get(), nullptr, m_rtv.put());
    return SUCCEEDED(hr);
}

void Renderer::ReleaseRenderTarget() {
    m_rtv = nullptr;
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

    ID3D11SamplerState* sampler = m_sampler.get();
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
    if (!m_context || !srv) {
        return;
    }
    if (dest.Width() <= 0.0f || dest.Height() <= 0.0f) {
        return;
    }
    if (uv.Width() <= 0.0f || uv.Height() <= 0.0f) {
        return;
    }

    UpdateRectConstant(dest, uv);

    ID3D11Buffer* rectCB = m_rectCB.get();
    m_context->VSSetConstantBuffers(0, 1, &rectCB);

    ID3D11ShaderResourceView* resources[1] = { srv };
    m_context->PSSetShaderResources(0, 1, resources);
    m_context->PSSetShader(m_psTexture.get(), nullptr, 0);
    m_context->Draw(4, 0);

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
    return m_swapChain->Present(1, 0);
}

} // namespace mcv
