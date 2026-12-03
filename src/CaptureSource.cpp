// MultiCapView (MCV) - 1 つのウィンドウのキャプチャ実装
#include "CaptureSource.h"

using namespace winrt;

namespace mcv {

namespace {

// IDirect3DSurface（WinRT）から ID3D11Texture2D（D3D11）を取り出す。
com_ptr<ID3D11Texture2D> GetTextureFromSurface(wgdd::IDirect3DSurface const& surface) {
    com_ptr<ID3D11Texture2D> texture;
    if (!surface) {
        return texture;
    }
    auto access = surface.try_as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    if (!access) {
        return texture;
    }
    if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()))) {
        texture = nullptr;
    }
    return texture;
}

} // namespace

CaptureSource::~CaptureSource() {
    Stop();
}

void CaptureSource::Start(wgdd::IDirect3DDevice const& rtDevice, ID3D11Device* d3dDevice, HWND target, std::wstring title) {
    if (!rtDevice || !d3dDevice || !target) {
        throw hresult_error(E_INVALIDARG, L"キャプチャの初期化引数が不正です。");
    }
    if (m_framePool) {
        Stop();
    }

    m_rtDevice = rtDevice;
    m_d3dDevice = d3dDevice;
    m_target = target;
    m_title = std::move(title);
    m_closed.store(false);
    m_stopped.store(false);

    // HWND から GraphicsCaptureItem を作る（Win32 用の interop）。
    auto interop = get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    check_hresult(interop->CreateForWindow(
        target,
        guid_of<wgc::GraphicsCaptureItem>(),
        put_abi(m_item)));

    const auto itemSize = m_item.Size();
    if (itemSize.Width <= 0 || itemSize.Height <= 0) {
        throw hresult_error(E_INVALIDARG, L"対象ウィンドウのサイズが 0 です。");
    }
    m_poolWidth = itemSize.Width;
    m_poolHeight = itemSize.Height;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_aspect = static_cast<float>(itemSize.Width) / static_cast<float>(itemSize.Height);
    }

    // フリースレッドのフレームプール。フレームは専用スレッドに届くので、
    // 描画スレッドとは mutex で受け渡す。
    m_framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        m_rtDevice,
        wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        2,
        itemSize);

    m_session = m_framePool.CreateCaptureSession(m_item);

    // カーソルは映さない（設定できない古い OS では無視する）
    try {
        m_session.IsCursorCaptureEnabled(false);
    } catch (...) {
    }

    // Windows 11 22H2 以降はキャプチャ枠（黄色い枠）を消せる。
    // 使えない OS / アクセスが許可されていない場合は例外を無視して枠付きのまま続ける。
    if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
        try {
            m_session.IsBorderRequired(false);
        } catch (...) {
        }
    }

    m_frameArrivedToken = m_framePool.FrameArrived(
        [this](wgc::Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const& args) {
            OnFrameArrived(sender, args);
        });
    m_handlerRegistered = true;

    m_session.StartCapture();
}

void CaptureSource::Stop() {
    if (m_stopped.exchange(true)) {
        return; // すでに停止済み
    }

    // コールバックが走っていても、この後はフレームを取り込まない。
    if (m_framePool && m_handlerRegistered) {
        try {
            m_framePool.FrameArrived(m_frameArrivedToken);
        } catch (...) {
        }
        m_handlerRegistered = false;
    }
    if (m_framePool) {
        try {
            m_framePool.Close();
        } catch (...) {
        }
    }
    if (m_session) {
        try {
            m_session.Close();
        } catch (...) {
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ClosePendingFrameLocked();
        m_srv = nullptr;
        m_texture = nullptr;
        m_texFormat = DXGI_FORMAT_UNKNOWN;
        m_texWidth = 0;
        m_texHeight = 0;
    }

    m_session = nullptr;
    m_framePool = nullptr;
    m_item = nullptr;
    m_target = nullptr;
    m_d3dDevice = nullptr;
}

float CaptureSource::ContentAspect() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_aspect > 0.0f) {
        return m_aspect;
    }
    return 1.0f;
}

void CaptureSource::ClosePendingFrameLocked() {
    if (m_pending) {
        try {
            m_pending.Close();
        } catch (...) {
        }
        m_pending = nullptr;
    }
}

void CaptureSource::OnFrameArrived(wgc::Direct3D11CaptureFramePool const& pool, winrt::Windows::Foundation::IInspectable const&) {
    if (m_stopped.load()) {
        return;
    }
    if (m_target && !IsWindow(m_target)) {
        m_closed.store(true); // キャプチャ元のウィンドウが閉じられた
        return;
    }

    wgc::Direct3D11CaptureFrame frame{ nullptr };
    try {
        frame = pool.TryGetNextFrame();
    } catch (...) {
        return;
    }
    if (!frame) {
        return;
    }

    const auto contentSize = frame.ContentSize();
    if (contentSize.Width <= 0 || contentSize.Height <= 0) {
        try {
            frame.Close();
        } catch (...) {
        }
        return;
    }

    // フレームプールのサーフェスはプール作成時のサイズ固定なので、
    // ウィンドウがリサイズされたらプールを作り直す必要がある。
    const bool needsRecreate = (contentSize.Width != m_poolWidth || contentSize.Height != m_poolHeight);

    if (needsRecreate) {
        try {
            frame.Close();
        } catch (...) {
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ClosePendingFrameLocked(); // Recreate は既存フレームを無効化するので先に手放す
            m_aspect = static_cast<float>(contentSize.Width) / static_cast<float>(contentSize.Height);
        }
        try {
            m_framePool.Recreate(
                m_rtDevice,
                wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                contentSize);
            m_poolWidth = contentSize.Width;
            m_poolHeight = contentSize.Height;
        } catch (...) {
            // 失敗したらサイズを更新せず、次のフレームでもう一度試す
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopped.load()) {
            try {
                frame.Close();
            } catch (...) {
            }
            return;
        }
        ClosePendingFrameLocked(); // 描画されなかった古いフレームを返却
        m_pending = frame;
        m_aspect = static_cast<float>(contentSize.Width) / static_cast<float>(contentSize.Height);
    }
}

ID3D11ShaderResourceView* CaptureSource::AcquireLatest(ID3D11DeviceContext* context, ID3D11Device* device) {
    if (!context || !device) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_pending) {
        return m_srv.get();
    }

    auto frameTexture = GetTextureFromSurface(m_pending.Surface());
    if (frameTexture) {
        D3D11_TEXTURE2D_DESC desc{};
        frameTexture->GetDesc(&desc);

        const bool needNewTexture =
            !m_texture ||
            m_texWidth != static_cast<int>(desc.Width) ||
            m_texHeight != static_cast<int>(desc.Height) ||
            m_texFormat != desc.Format;

        if (needNewTexture) {
            m_srv = nullptr;
            m_texture = nullptr;

            D3D11_TEXTURE2D_DESC copyDesc = desc;
            copyDesc.Usage = D3D11_USAGE_DEFAULT;
            copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            copyDesc.CPUAccessFlags = 0;
            copyDesc.MiscFlags = 0;
            copyDesc.MipLevels = 1;
            copyDesc.ArraySize = 1;
            copyDesc.SampleDesc.Count = 1;
            copyDesc.SampleDesc.Quality = 0;

            if (SUCCEEDED(device->CreateTexture2D(&copyDesc, nullptr, m_texture.put()))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                srvDesc.Format = copyDesc.Format;
                srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Texture2D.MipLevels = 1;
                srvDesc.Texture2D.MostDetailedMip = 0;
                if (FAILED(device->CreateShaderResourceView(m_texture.get(), &srvDesc, m_srv.put()))) {
                    m_srv = nullptr;
                    m_texture = nullptr;
                } else {
                    m_texWidth = static_cast<int>(desc.Width);
                    m_texHeight = static_cast<int>(desc.Height);
                    m_texFormat = desc.Format;
                }
            }
        }

        if (m_texture) {
            // フレームのテクスチャは Close すると無効になるので、自前のテクスチャへ複製する。
            context->CopyResource(m_texture.get(), frameTexture.get());
        }
    }

    ClosePendingFrameLocked();
    return m_srv.get();
}

} // namespace mcv
