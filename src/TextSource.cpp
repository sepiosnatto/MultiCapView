// MultiCapView (MCV) - 字幕（字幕少女風の透過文字）ソースの実装
#include "TextSource.h"

#include <d2d1helper.h>

#include <cmath>

namespace mcv {

namespace {

// 縁取りがテクスチャの端で切れないようにする余白（縁の太さに足す）。
constexpr float kOutlineMargin = 2.0f;
// テクスチャの最大サイズ（D3D11 の機能レベル 10/11 で保証される上限）。
constexpr int kMaxTextureSize = 8192;
// 初回の測定に使うレイアウトの最大幅（これより長い 1 行は折り返さずに切れる）。
constexpr float kMeasureWidth = 4096.0f;

// タイトル用に 1 行目だけを取り出す（長すぎたら省略）。
std::wstring FirstLine(std::wstring const& text, size_t maxLength) {
    size_t end = text.find_first_of(L"\r\n");
    std::wstring line = (end == std::wstring::npos) ? text : text.substr(0, end);
    if (line.size() > maxLength) {
        line = line.substr(0, maxLength) + L"…";
    }
    return line;
}

bool HasVisibleText(std::wstring const& text) {
    for (wchar_t ch : text) {
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n' && ch != L'\u3000') {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// グリフの輪郭を描く IDWriteTextRenderer
//
// DirectWrite の標準の描画では縁取り（アウトライン）を付けられないため、
// 文字の輪郭（ベジェのパス）を取り出して
//   1) 輪郭を縁取り色の太い線でなぞる（DrawGeometry）
//   2) その内側を文字色で塗る（FillGeometry）
// の順に描く。フォントを問わず、ベクターのアンチエイリアスで綺麗な縁取りになる。
//
// このオブジェクトは layout->Draw() の間だけ使うので、スタックに置いて
// Release では delete しない（Draw は同期的に呼ばれる）。
// ---------------------------------------------------------------------------
class OutlineTextRenderer final : public IDWriteTextRenderer {
public:
    OutlineTextRenderer(
        ID2D1Factory* factory,
        ID2D1RenderTarget* target,
        ID2D1Brush* textBrush,
        ID2D1Brush* outlineBrush,
        float outlineStrokeWidth,
        ID2D1StrokeStyle* strokeStyle) noexcept
        : m_factory(factory),
          m_target(target),
          m_textBrush(textBrush),
          m_outlineBrush(outlineBrush),
          m_outlineStrokeWidth(outlineStrokeWidth),
          m_strokeStyle(strokeStyle) {}

    // ---- IUnknown ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextRenderer) ||
            riid == __uuidof(IDWritePixelSnapping)) {
            *object = static_cast<IDWriteTextRenderer*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        return static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    }

    // ---- IDWritePixelSnapping ----
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void* /*clientDrawingContext*/, BOOL* isDisabled) override {
        if (isDisabled == nullptr) {
            return E_POINTER;
        }
        *isDisabled = TRUE; // サブピクセル位置をそのまま使う
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void* /*clientDrawingContext*/, DWRITE_MATRIX* transform) override {
        if (transform == nullptr) {
            return E_POINTER;
        }
        transform->m11 = 1.0f;
        transform->m12 = 0.0f;
        transform->m21 = 0.0f;
        transform->m22 = 1.0f;
        transform->dx = 0.0f;
        transform->dy = 0.0f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void* /*clientDrawingContext*/, FLOAT* pixelsPerDip) override {
        if (pixelsPerDip == nullptr) {
            return E_POINTER;
        }
        *pixelsPerDip = 1.0f;
        return S_OK;
    }

    // ---- IDWriteTextRenderer ----
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(
        void* /*clientDrawingContext*/,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        DWRITE_MEASURING_MODE /*measuringMode*/,
        DWRITE_GLYPH_RUN const* glyphRun,
        DWRITE_GLYPH_RUN_DESCRIPTION const* /*glyphRunDescription*/,
        IUnknown* /*clientDrawingEffect*/) override {
        if (glyphRun == nullptr || glyphRun->fontFace == nullptr || glyphRun->glyphCount == 0) {
            return S_OK;
        }
        if (m_factory == nullptr || m_target == nullptr || m_textBrush == nullptr) {
            return S_OK;
        }

        winrt::com_ptr<ID2D1PathGeometry> geometry;
        HRESULT hr = m_factory->CreatePathGeometry(geometry.put());
        if (FAILED(hr) || !geometry) {
            return hr;
        }

        winrt::com_ptr<ID2D1GeometrySink> sink;
        hr = geometry->Open(sink.put());
        if (FAILED(hr) || !sink) {
            return hr;
        }

        const bool rightToLeft = (glyphRun->bidiLevel & 1u) != 0;
        hr = glyphRun->fontFace->GetGlyphRunOutline(
            glyphRun->fontEmSize,
            glyphRun->glyphIndices,
            glyphRun->glyphAdvances,
            glyphRun->glyphOffsets,
            glyphRun->glyphCount,
            glyphRun->isSideways,
            rightToLeft ? TRUE : FALSE,
            sink.get());
        const HRESULT closeResult = sink->Close();
        if (FAILED(hr)) {
            return hr;
        }
        if (FAILED(closeResult)) {
            return closeResult;
        }

        // 輪郭は原点 (0,0) のベースライン基準で作られるので、行の位置まで移す。
        // 右から左へ書く行（アラビア語など）は、文字を左右反転してから移す。
        const D2D1::Matrix3x2F transform = rightToLeft
            ? D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) *
                D2D1::Matrix3x2F::Translation(baselineOriginX, baselineOriginY)
            : D2D1::Matrix3x2F::Translation(baselineOriginX, baselineOriginY);

        winrt::com_ptr<ID2D1TransformedGeometry> transformed;
        hr = m_factory->CreateTransformedGeometry(geometry.get(), transform, transformed.put());
        if (FAILED(hr) || !transformed) {
            return hr;
        }

        // 縁取り（線は中心に引かれるので、外側に outlineWidth 出るよう 2 倍の太さで描く）
        if (m_outlineBrush != nullptr && m_outlineStrokeWidth > 0.01f) {
            m_target->DrawGeometry(
                transformed.get(), m_outlineBrush, m_outlineStrokeWidth, m_strokeStyle);
        }
        // 文字本体（輪郭の内側を塗る）
        m_target->FillGeometry(transformed.get(), m_textBrush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(
        void* /*clientDrawingContext*/,
        FLOAT /*baselineOriginX*/,
        FLOAT /*baselineOriginY*/,
        DWRITE_UNDERLINE const* /*underline*/,
        IUnknown* /*clientDrawingEffect*/) override {
        return S_OK; // 下線は使わない
    }

    HRESULT STDMETHODCALLTYPE DrawStrikethrough(
        void* /*clientDrawingContext*/,
        FLOAT /*baselineOriginX*/,
        FLOAT /*baselineOriginY*/,
        DWRITE_STRIKETHROUGH const* /*strikethrough*/,
        IUnknown* /*clientDrawingEffect*/) override {
        return S_OK; // 取り消し線は使わない
    }

    HRESULT STDMETHODCALLTYPE DrawInlineObject(
        void* /*clientDrawingContext*/,
        FLOAT /*originX*/,
        FLOAT /*originY*/,
        IDWriteInlineObject* /*object*/,
        BOOL /*isSideways*/,
        BOOL /*isRightToLeft*/,
        IUnknown* /*clientDrawingEffect*/) override {
        return S_OK; // インライン画像は使わない
    }

private:
    LONG m_refCount = 1;
    ID2D1Factory* m_factory = nullptr;
    ID2D1RenderTarget* m_target = nullptr;
    ID2D1Brush* m_textBrush = nullptr;
    ID2D1Brush* m_outlineBrush = nullptr;
    float m_outlineStrokeWidth = 0.0f;
    ID2D1StrokeStyle* m_strokeStyle = nullptr;
};

D2D1_COLOR_F ToColor(float const rgba[4]) {
    return D2D1::ColorF(rgba[0], rgba[1], rgba[2], rgba[3]);
}

} // namespace

TextSource::~TextSource() {
    Stop();
}

bool TextSource::Start(ID3D11Device* device, TextSettings const& settings) {
    if (device == nullptr) {
        return false;
    }
    m_device = device;
    m_settings = settings;
    m_title = L"字幕: ";
    m_title += FirstLine(settings.text, 24);
    m_dirty = true;
    if (!Rebuild(device)) {
        Stop();
        return false;
    }
    return true;
}

void TextSource::UpdateSettings(TextSettings const& settings) {
    m_settings = settings;
    m_title = L"字幕: ";
    m_title += FirstLine(settings.text, 24);
    m_dirty = true;
    if (m_device != nullptr) {
        Rebuild(m_device);
    }
}

void TextSource::Stop() {
    m_texture = nullptr;
    m_srv = nullptr;
    m_textureWidth = 0;
    m_textureHeight = 0;
    m_device = nullptr;
    m_dirty = true;
}

float TextSource::ContentAspect() const {
    return (m_aspect > 0.01f) ? m_aspect : 4.0f;
}

ID3D11ShaderResourceView* TextSource::AcquireLatest(ID3D11DeviceContext* /*context*/, ID3D11Device* device) {
    if (m_dirty && device != nullptr) {
        Rebuild(device);
    }
    return m_srv.get();
}

bool TextSource::Rebuild(ID3D11Device* device) {
    if (device == nullptr) {
        return false;
    }
    m_dirty = false;

    // --- Direct2D / DirectWrite のファクトリ（初回だけ作る） ---
    if (!m_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.put())) ||
            !m_d2dFactory) {
            return false;
        }
    }
    if (!m_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(m_dwriteFactory.put()))) ||
            !m_dwriteFactory) {
            return false;
        }
    }

    // --- 文字のレイアウト（大きさを測る） ---
    // フォント名が見つからないときは既定の日本語フォントへ順に落とす。
    winrt::com_ptr<IDWriteTextFormat> format;
    HRESULT hr = E_FAIL;
    wchar_t const* fallbackFonts[] = { m_settings.fontFamily.c_str(), L"Meiryo", L"Yu Gothic UI", L"Segoe UI" };
    for (wchar_t const* family : fallbackFonts) {
        if (family == nullptr || family[0] == L'\0') {
            continue;
        }
        hr = m_dwriteFactory->CreateTextFormat(
            family,
            nullptr,
            m_settings.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            m_settings.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            (std::max)(1.0f, m_settings.fontSize),
            L"ja-jp",
            format.put());
        if (SUCCEEDED(hr) && format) {
            break;
        }
        format = nullptr;
    }
    if (!format) {
        return false;
    }

    const DWRITE_TEXT_ALIGNMENT alignment =
        (m_settings.alignment == 0) ? DWRITE_TEXT_ALIGNMENT_LEADING
        : (m_settings.alignment == 2) ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                      : DWRITE_TEXT_ALIGNMENT_CENTER;
    format->SetTextAlignment(alignment);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    winrt::com_ptr<IDWriteTextLayout> layout;
    hr = m_dwriteFactory->CreateTextLayout(
        m_settings.text.c_str(),
        static_cast<UINT32>(m_settings.text.size()),
        format.get(),
        kMeasureWidth,
        kMeasureWidth,
        layout.put());
    if (FAILED(hr) || !layout) {
        return false;
    }

    DWRITE_TEXT_METRICS metrics{};
    hr = layout->GetMetrics(&metrics);
    if (FAILED(hr)) {
        return false;
    }
    // 中央揃え・右揃えが効くように、レイアウトの幅を文字の幅に合わせる。
    float contentWidth = std::ceil(metrics.widthIncludingTrailingWhitespace);
    if (contentWidth < 1.0f) {
        contentWidth = 1.0f;
    }
    layout->SetMaxWidth(contentWidth);
    hr = layout->GetMetrics(&metrics);
    if (FAILED(hr)) {
        return false;
    }
    contentWidth = (std::max)(1.0f, std::ceil(metrics.widthIncludingTrailingWhitespace));
    float contentHeight = std::ceil(metrics.height);
    if (contentHeight < 1.0f) {
        contentHeight = std::ceil((std::max)(1.0f, m_settings.fontSize));
    }

    const float outlineWidth = std::clamp(m_settings.outlineWidth, 0.0f, 16.0f);
    const int padding = static_cast<int>(std::ceil(outlineWidth + kOutlineMargin));
    int textureWidth = static_cast<int>(contentWidth) + padding * 2;
    int textureHeight = static_cast<int>(contentHeight) + padding * 2;
    textureWidth = std::clamp(textureWidth, 1, kMaxTextureSize);
    textureHeight = std::clamp(textureHeight, 1, kMaxTextureSize);

    // --- 描き先のテクスチャ ---
    winrt::com_ptr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC textureDesc{};
    textureDesc.Width = static_cast<UINT>(textureWidth);
    textureDesc.Height = static_cast<UINT>(textureHeight);
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.SampleDesc.Quality = 0;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    textureDesc.CPUAccessFlags = 0;
    textureDesc.MiscFlags = 0;
    hr = device->CreateTexture2D(&textureDesc, nullptr, texture.put());
    if (FAILED(hr) || !texture) {
        return false;
    }

    winrt::com_ptr<IDXGISurface> surface;
    hr = texture->QueryInterface(IID_PPV_ARGS(surface.put()));
    if (FAILED(hr) || !surface) {
        return false;
    }

    // --- Direct2D で描く（アルファはプリマルチプライド） ---
    {
        winrt::com_ptr<IDXGIDevice> dxgiDevice;
        hr = device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()));
        if (FAILED(hr) || !dxgiDevice) {
            return false;
        }

        winrt::com_ptr<ID2D1Device> d2dDevice;
        hr = m_d2dFactory->CreateDevice(dxgiDevice.get(), d2dDevice.put());
        if (FAILED(hr) || !d2dDevice) {
            return false;
        }

        winrt::com_ptr<ID2D1DeviceContext> dc;
        hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.put());
        if (FAILED(hr) || !dc) {
            return false;
        }

        D2D1_BITMAP_PROPERTIES1 bitmapProperties{};
        bitmapProperties.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        bitmapProperties.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        bitmapProperties.dpiX = 96.0f;
        bitmapProperties.dpiY = 96.0f;
        bitmapProperties.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
        bitmapProperties.colorContext = nullptr;

        winrt::com_ptr<ID2D1Bitmap1> targetBitmap;
        hr = dc->CreateBitmapFromDxgiSurface(surface.get(), &bitmapProperties, targetBitmap.put());
        if (FAILED(hr) || !targetBitmap) {
            return false;
        }

        dc->SetDpi(96.0f, 96.0f);
        dc->SetTarget(targetBitmap.get());
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        dc->BeginDraw();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        // 透明で消してから、背景色（半透明可）を敷く。
        dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (m_settings.backgroundColor[3] > 0.001f) {
            winrt::com_ptr<ID2D1SolidColorBrush> backgroundBrush;
            if (SUCCEEDED(dc->CreateSolidColorBrush(ToColor(m_settings.backgroundColor), backgroundBrush.put())) &&
                backgroundBrush) {
                dc->FillRectangle(
                    D2D1::RectF(0.0f, 0.0f, static_cast<float>(textureWidth), static_cast<float>(textureHeight)),
                    backgroundBrush.get());
            }
        }

        if (HasVisibleText(m_settings.text)) {
            winrt::com_ptr<ID2D1SolidColorBrush> textBrush;
            hr = dc->CreateSolidColorBrush(ToColor(m_settings.textColor), textBrush.put());
            if (SUCCEEDED(hr) && textBrush) {
                winrt::com_ptr<ID2D1SolidColorBrush> outlineBrush;
                if (outlineWidth > 0.01f && m_settings.outlineColor[3] > 0.001f) {
                    if (FAILED(dc->CreateSolidColorBrush(ToColor(m_settings.outlineColor), outlineBrush.put()))) {
                        outlineBrush = nullptr;
                    }
                }

                // 縁取りの角を丸めて、とげ（マイター）が出ないようにする。
                // CreateStrokeStyle は ID2D1Factory1 側の宣言（1 系）に隠れているので、
                // 基本の ID2D1Factory として呼ぶ。
                ID2D1Factory* d2dFactory = m_d2dFactory.get();
                winrt::com_ptr<ID2D1StrokeStyle> strokeStyle;
                D2D1_STROKE_STYLE_PROPERTIES strokeProperties{};
                strokeProperties.startCap = D2D1_CAP_STYLE_FLAT;
                strokeProperties.endCap = D2D1_CAP_STYLE_FLAT;
                strokeProperties.dashCap = D2D1_CAP_STYLE_FLAT;
                strokeProperties.lineJoin = D2D1_LINE_JOIN_ROUND;
                strokeProperties.miterLimit = 10.0f;
                strokeProperties.dashStyle = D2D1_DASH_STYLE_SOLID;
                strokeProperties.dashOffset = 0.0f;
                if (FAILED(d2dFactory->CreateStrokeStyle(
                        strokeProperties, nullptr, 0, strokeStyle.put()))) {
                    strokeStyle = nullptr;
                }

                OutlineTextRenderer renderer(
                    m_d2dFactory.get(),
                    dc.get(),
                    textBrush.get(),
                    outlineBrush.get(),
                    outlineWidth * 2.0f, // 線は中心に引かれるので、外側に outlineWidth 出るように
                    strokeStyle.get());

                dc->SetTransform(D2D1::Matrix3x2F::Translation(
                    static_cast<float>(padding), static_cast<float>(padding)));
                layout->Draw(nullptr, &renderer, 0.0f, 0.0f);
            }
        }

        const HRESULT endResult = dc->EndDraw();
        dc->SetTarget(nullptr);
        if (FAILED(endResult)) {
            return false;
        }
    }

    // --- 描画用の SRV ---
    winrt::com_ptr<ID3D11ShaderResourceView> srv;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = textureDesc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;
    hr = device->CreateShaderResourceView(texture.get(), &srvDesc, srv.put());
    if (FAILED(hr) || !srv) {
        return false;
    }

    m_texture = std::move(texture);
    m_srv = std::move(srv);
    m_textureWidth = textureWidth;
    m_textureHeight = textureHeight;
    m_aspect = static_cast<float>(textureWidth) / static_cast<float>(textureHeight);
    return true;
}

} // namespace mcv
