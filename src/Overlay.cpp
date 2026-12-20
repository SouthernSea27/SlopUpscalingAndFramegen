#include "Overlay.h"
#include "Interop.h"

// SKSE Menu Framework-styled D3D11 performance overlay.
// Rasterizes Windows Segoe UI via GDI into an anti-aliased R8_UNORM atlas at exact pixel size
// (falls back to a minimal built-in 8x8 font if GDI is unavailable). One instanced draw per frame.

namespace Overlay
{
	namespace
	{
		// Fallback 8x8 bitmap font: font8x8_basic by Daniel Hepper (public domain).
		// Only used if GDI TrueType rasterization fails.
		constexpr std::uint8_t kFallbackFont[95 * 8] = {
			0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x18,0x3c,0x3c,0x18,0x18,0x00,0x18,0x00,
			0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00, 0x36,0x36,0x7f,0x36,0x7f,0x36,0x36,0x00,
			0x0c,0x3e,0x03,0x1e,0x30,0x1f,0x0c,0x00, 0x00,0x63,0x33,0x18,0x0c,0x66,0x63,0x00,
			0x1c,0x36,0x1c,0x6e,0x3b,0x33,0x6e,0x00, 0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00,
			0x18,0x0c,0x06,0x06,0x06,0x0c,0x18,0x00, 0x06,0x0c,0x18,0x18,0x18,0x0c,0x06,0x00,
			0x00,0x66,0x3c,0xff,0x3c,0x66,0x00,0x00, 0x00,0x0c,0x0c,0x3f,0x0c,0x0c,0x00,0x00,
			0x00,0x00,0x00,0x00,0x00,0x0c,0x0c,0x06, 0x00,0x00,0x00,0x3f,0x00,0x00,0x00,0x00,
			0x00,0x00,0x00,0x00,0x00,0x0c,0x0c,0x00, 0x60,0x30,0x18,0x0c,0x06,0x03,0x01,0x00,
			0x3e,0x63,0x73,0x7b,0x6f,0x67,0x3e,0x00, 0x0c,0x0e,0x0c,0x0c,0x0c,0x0c,0x3f,0x00,
			0x1e,0x33,0x30,0x1c,0x06,0x33,0x3f,0x00, 0x1e,0x33,0x30,0x1c,0x30,0x33,0x1e,0x00,
			0x38,0x3c,0x36,0x33,0x7f,0x30,0x78,0x00, 0x3f,0x03,0x1f,0x30,0x30,0x33,0x1e,0x00,
			0x1c,0x06,0x03,0x1f,0x33,0x33,0x1e,0x00, 0x3f,0x33,0x30,0x18,0x0c,0x0c,0x0c,0x00,
			0x1e,0x33,0x33,0x1e,0x33,0x33,0x1e,0x00, 0x1e,0x33,0x33,0x3e,0x30,0x18,0x0e,0x00,
			0x00,0x0c,0x0c,0x00,0x00,0x0c,0x0c,0x00, 0x00,0x0c,0x0c,0x00,0x00,0x0c,0x0c,0x06,
			0x18,0x0c,0x06,0x03,0x06,0x0c,0x18,0x00, 0x00,0x00,0x3f,0x00,0x00,0x3f,0x00,0x00,
			0x06,0x0c,0x18,0x30,0x18,0x0c,0x06,0x00, 0x1e,0x33,0x30,0x18,0x0c,0x00,0x0c,0x00,
			0x3e,0x63,0x7b,0x7b,0x7b,0x03,0x1e,0x00, 0x0c,0x1e,0x33,0x33,0x3f,0x33,0x33,0x00,
			0x3f,0x66,0x66,0x3e,0x66,0x66,0x3f,0x00, 0x3c,0x66,0x03,0x03,0x03,0x66,0x3c,0x00,
			0x1f,0x36,0x66,0x66,0x66,0x36,0x1f,0x00, 0x7f,0x46,0x16,0x1e,0x16,0x46,0x7f,0x00,
			0x7f,0x46,0x16,0x1e,0x16,0x06,0x0f,0x00, 0x3c,0x66,0x03,0x03,0x73,0x66,0x7c,0x00,
			0x33,0x33,0x33,0x3f,0x33,0x33,0x33,0x00, 0x1e,0x0c,0x0c,0x0c,0x0c,0x0c,0x1e,0x00,
			0x78,0x30,0x30,0x30,0x33,0x33,0x1e,0x00, 0x67,0x66,0x36,0x1e,0x36,0x66,0x67,0x00,
			0x0f,0x06,0x06,0x06,0x46,0x66,0x7f,0x00, 0x63,0x77,0x7f,0x7f,0x6b,0x63,0x63,0x00,
			0x63,0x67,0x6f,0x7b,0x73,0x63,0x63,0x00, 0x1c,0x36,0x63,0x63,0x63,0x36,0x1c,0x00,
			0x3f,0x66,0x66,0x3e,0x06,0x06,0x0f,0x00, 0x1e,0x33,0x33,0x33,0x3b,0x1e,0x38,0x00,
			0x3f,0x66,0x66,0x3e,0x36,0x66,0x67,0x00, 0x1e,0x33,0x07,0x0e,0x38,0x33,0x1e,0x00,
			0x3f,0x2d,0x0c,0x0c,0x0c,0x0c,0x1e,0x00, 0x33,0x33,0x33,0x33,0x33,0x33,0x3f,0x00,
			0x33,0x33,0x33,0x33,0x33,0x1e,0x0c,0x00, 0x63,0x63,0x63,0x6b,0x7f,0x77,0x63,0x00,
			0x63,0x63,0x36,0x1c,0x1c,0x36,0x63,0x00, 0x33,0x33,0x33,0x1e,0x0c,0x0c,0x1e,0x00,
			0x7f,0x63,0x31,0x18,0x4c,0x66,0x7f,0x00, 0x1e,0x06,0x06,0x06,0x06,0x06,0x1e,0x00,
			0x03,0x06,0x0c,0x18,0x30,0x60,0x40,0x00, 0x1e,0x18,0x18,0x18,0x18,0x18,0x1e,0x00,
			0x08,0x1c,0x36,0x63,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,
			0x0c,0x0c,0x18,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x1e,0x30,0x3e,0x33,0x6e,0x00,
			0x07,0x06,0x06,0x3e,0x66,0x66,0x3b,0x00, 0x00,0x00,0x1e,0x33,0x03,0x33,0x1e,0x00,
			0x38,0x30,0x30,0x3e,0x33,0x33,0x6e,0x00, 0x00,0x00,0x1e,0x33,0x3f,0x03,0x1e,0x00,
			0x1c,0x36,0x06,0x0f,0x06,0x06,0x0f,0x00, 0x00,0x00,0x6e,0x33,0x33,0x3e,0x30,0x1f,
			0x07,0x06,0x36,0x6e,0x66,0x66,0x67,0x00, 0x0c,0x00,0x0e,0x0c,0x0c,0x0c,0x1e,0x00,
			0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1e, 0x07,0x06,0x66,0x36,0x1e,0x36,0x67,0x00,
			0x0e,0x0c,0x0c,0x0c,0x0c,0x0c,0x1e,0x00, 0x00,0x00,0x33,0x7f,0x7f,0x6b,0x63,0x00,
			0x00,0x00,0x1f,0x33,0x33,0x33,0x33,0x00, 0x00,0x00,0x1e,0x33,0x33,0x33,0x1e,0x00,
			0x00,0x00,0x3b,0x66,0x66,0x3e,0x06,0x0f, 0x00,0x00,0x6e,0x33,0x33,0x3e,0x30,0x78,
			0x00,0x00,0x3b,0x6e,0x66,0x06,0x0f,0x00, 0x00,0x00,0x3e,0x03,0x1e,0x30,0x1f,0x00,
			0x08,0x0c,0x3e,0x0c,0x0c,0x2c,0x18,0x00, 0x00,0x00,0x33,0x33,0x33,0x33,0x6e,0x00,
			0x00,0x00,0x33,0x33,0x33,0x1e,0x0c,0x00, 0x00,0x00,0x63,0x6b,0x7f,0x7f,0x36,0x00,
			0x00,0x00,0x63,0x36,0x1c,0x36,0x63,0x00, 0x00,0x00,0x33,0x33,0x33,0x3e,0x30,0x1f,
			0x00,0x00,0x3f,0x19,0x0c,0x26,0x3f,0x00, 0x38,0x0c,0x0c,0x07,0x0c,0x0c,0x38,0x00,
			0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00, 0x07,0x0c,0x0c,0x38,0x0c,0x0c,0x07,0x00,
			0x6e,0x3b,0x00,0x00,0x00,0x00,0x00,0x00,
		};

		struct GlyphInfo
		{
			float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
			int w = 0, h = 0;
			int xOffset = 0;
			int advance = 0;
		};

		// One instance = one quad. rect = (left, top, width, height) in NDC (height positive, grows downward).
		// uv.x < 0 means "solid colour".
		struct Instance
		{
			float rect[4];
			float uv[4];
			float color[4];
		};

		constexpr char kShader[] = R"(
struct VSIn { float4 rect : RECT; float4 uv : UV; float4 col : COL; uint vid : SV_VertexID; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
VSOut VSMain(VSIn i)
{
	float2 c = float2(i.vid & 1, i.vid >> 1);   // strip: (0,0) (1,0) (0,1) (1,1)
	VSOut o;
	o.pos = float4(i.rect.x + c.x * i.rect.z, i.rect.y - c.y * i.rect.w, 0, 1);
	o.uv = lerp(i.uv.xy, i.uv.zw, c);
	o.col = i.col;
	return o;
}
Texture2D<float> atlas : register(t0);
SamplerState samp : register(s0);
float4 PSMain(VSOut i) : SV_Target
{
	if (i.uv.x < 0) return i.col;
	return float4(i.col.rgb, i.col.a * atlas.SampleLevel(samp, i.uv, 0));
}
)";

		struct Resources
		{
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11InputLayout> layout;
			winrt::com_ptr<ID3D11ShaderResourceView> atlas;
			winrt::com_ptr<ID3D11SamplerState> sampler;
			winrt::com_ptr<ID3D11BlendState> blend;
			winrt::com_ptr<ID3D11RasterizerState> rs;
			winrt::com_ptr<ID3D11DepthStencilState> depth;
			winrt::com_ptr<ID3D11Buffer> vb;
			std::size_t capacity = 0;
			int atlasFontPx = 0;
			int lineHeight = 16;
			std::array<GlyphInfo, 95> glyphs{};
		};

		Resources res;
		bool created = false;
		bool failed = false;

		bool Fail(const char* a_what, HRESULT a_hr = S_OK)
		{
			failed = true;
			logger::error("[Overlay] {} failed (hr=0x{:08X}); overlay disabled", a_what, static_cast<std::uint32_t>(a_hr));
			return false;
		}

		bool BuildAtlasTexture(ID3D11Device* a_device, UINT a_w, UINT a_h, const std::uint8_t* a_pixels)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = a_w;
			td.Height = a_h;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_IMMUTABLE;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SUBRESOURCE_DATA init{ a_pixels, a_w, 0 };
			winrt::com_ptr<ID3D11Texture2D> tex;
			HRESULT hr = a_device->CreateTexture2D(&td, &init, tex.put());
			if (FAILED(hr))
				return Fail("CreateTexture2D(atlas)", hr);
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			hr = a_device->CreateShaderResourceView(tex.get(), nullptr, srv.put());
			if (FAILED(hr))
				return Fail("CreateShaderResourceView(atlas)", hr);
			res.atlas = srv;
			return true;
		}

		bool BuildFallbackAtlas(ID3D11Device* a_device, int a_fontPx)
		{
			constexpr UINT kCols = 16;
			constexpr UINT kW = kCols * 8;
			constexpr UINT kH = ((95 + kCols - 1) / kCols) * 8;
			std::vector<std::uint8_t> pixels(kW * kH, 0);
			for (UINT g = 0; g < 95; ++g)
				for (UINT y = 0; y < 8; ++y)
					for (UINT x = 0; x < 8; ++x)
						if (kFallbackFont[g * 8 + y] & (1u << x))
							pixels[((g / kCols) * 8 + y) * kW + (g % kCols) * 8 + x] = 255;
			const int scale = std::max(1, a_fontPx / 8);
			for (UINT g = 0; g < 95; ++g) {
				auto& gi = res.glyphs[g];
				gi.u0 = static_cast<float>((g % kCols) * 8) / kW;
				gi.v0 = static_cast<float>((g / kCols) * 8) / kH;
				gi.u1 = gi.u0 + 8.0f / kW;
				gi.v1 = gi.v0 + 8.0f / kH;
				gi.w = 8 * scale;
				gi.h = 8 * scale;
				gi.xOffset = 0;
				gi.advance = 8 * scale;
			}
			if (!BuildAtlasTexture(a_device, kW, kH, pixels.data()))
				return false;
			res.lineHeight = 10 * scale;
			res.atlasFontPx = a_fontPx;
			return true;
		}

		// Builds an anti-aliased Segoe UI font atlas at exact native pixel height using Win32 GDI.
		bool BuildFontAtlas(ID3D11Device* a_device, int a_fontPx)
		{
			if (res.atlas && res.atlasFontPx == a_fontPx)
				return true;

			HDC hdc = CreateCompatibleDC(nullptr);
			if (!hdc)
				return BuildFallbackAtlas(a_device, a_fontPx);

			HFONT font = CreateFontW(-a_fontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
				DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
				DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
			if (!font) {
				DeleteDC(hdc);
				return BuildFallbackAtlas(a_device, a_fontPx);
			}
			HGDIOBJ oldFont = SelectObject(hdc, font);

			TEXTMETRICW tm{};
			GetTextMetricsW(hdc, &tm);
			const int cellH = std::max<int>(a_fontPx + 4, tm.tmHeight + 2);
			int maxCellW = a_fontPx + 4;
			std::array<int, 95> adv{};
			std::array<int, 95> padL{};
			std::array<int, 95> glyphW{};
			std::array<ABC, 95> abc{};
			const bool hasAbc = GetCharABCWidthsA(hdc, 32, 126, abc.data()) != 0;
			for (int g = 0; g < 95; ++g) {
				if (hasAbc) {
					const int a = abc[g].abcA;
					const int b = static_cast<int>(abc[g].abcB);
					const int c = abc[g].abcC;
					adv[g] = std::max(1, a + b + c);
					const int minX = std::min(0, a);
					const int maxX = std::max(adv[g], a + b);
					padL[g] = 1 - minX;
					glyphW[g] = (maxX - minX) + 2;
				} else {
					char ch = static_cast<char>(32 + g);
					SIZE sz{};
					GetTextExtentPoint32A(hdc, &ch, 1, &sz);
					adv[g] = std::max<int>(1, sz.cx);
					padL[g] = 1;
					glyphW[g] = adv[g] + 2;
				}
				maxCellW = std::max(maxCellW, glyphW[g] + 2);
			}
			const int cellW = maxCellW;
			constexpr UINT kCols = 16;
			constexpr UINT kRows = (95 + kCols - 1) / kCols;
			const UINT atlasW = kCols * static_cast<UINT>(cellW);
			const UINT atlasH = kRows * static_cast<UINT>(cellH);

			BITMAPINFO bmi{};
			bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bmi.bmiHeader.biWidth = static_cast<LONG>(atlasW);
			bmi.bmiHeader.biHeight = -static_cast<LONG>(atlasH);  // top-down
			bmi.bmiHeader.biPlanes = 1;
			bmi.bmiHeader.biBitCount = 32;
			bmi.bmiHeader.biCompression = BI_RGB;

			void* bits = nullptr;
			HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
			if (!bmp || !bits) {
				SelectObject(hdc, oldFont);
				DeleteObject(font);
				DeleteDC(hdc);
				return BuildFallbackAtlas(a_device, a_fontPx);
			}
			HGDIOBJ oldBmp = SelectObject(hdc, bmp);
			std::memset(bits, 0, static_cast<std::size_t>(atlasW) * atlasH * 4);
			SetBkMode(hdc, TRANSPARENT);
			SetTextColor(hdc, RGB(255, 255, 255));

			for (UINT g = 0; g < 95; ++g) {
				const int cx = static_cast<int>((g % kCols) * static_cast<UINT>(cellW));
				const int cy = static_cast<int>((g / kCols) * static_cast<UINT>(cellH));
				char ch = static_cast<char>(32 + g);
				TextOutA(hdc, cx + padL[g], cy + 1, &ch, 1);

				auto& gi = res.glyphs[g];
				const int gw = glyphW[g];
				const int gh = cellH;
				gi.u0 = static_cast<float>(cx) / static_cast<float>(atlasW);
				gi.v0 = static_cast<float>(cy) / static_cast<float>(atlasH);
				gi.u1 = static_cast<float>(cx + gw) / static_cast<float>(atlasW);
				gi.v1 = static_cast<float>(cy + gh) / static_cast<float>(atlasH);
				gi.w = gw;
				gi.h = gh;
				gi.xOffset = -padL[g];
				gi.advance = adv[g];
			}
			GdiFlush();

			std::vector<std::uint8_t> pixels(static_cast<std::size_t>(atlasW) * atlasH);
			const auto* src = static_cast<const std::uint8_t*>(bits);
			for (std::size_t i = 0; i < pixels.size(); ++i)
				pixels[i] = src[i * 4 + 1];  // green channel of white-on-black anti-aliased glyph

			SelectObject(hdc, oldBmp);
			DeleteObject(bmp);
			SelectObject(hdc, oldFont);
			DeleteObject(font);
			DeleteDC(hdc);

			if (!BuildAtlasTexture(a_device, atlasW, atlasH, pixels.data()))
				return false;
			res.lineHeight = tm.tmHeight + std::max(2, a_fontPx / 6);
			res.atlasFontPx = a_fontPx;
			return true;
		}

		bool Create(ID3D11Device* a_device)
		{
			const auto vsBlob = Interop::Compile(kShader, "VSMain", "vs_5_0", "OverlayVS");
			const auto psBlob = Interop::Compile(kShader, "PSMain", "ps_5_0", "OverlayPS");
			if (!vsBlob || !psBlob)
				return Fail("shader compile");

			HRESULT hr = a_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, res.vs.put());
			if (FAILED(hr))
				return Fail("CreateVertexShader", hr);
			hr = a_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, res.ps.put());
			if (FAILED(hr))
				return Fail("CreatePixelShader", hr);

			const D3D11_INPUT_ELEMENT_DESC elems[] = {
				{ "RECT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
				{ "UV", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
				{ "COL", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
			};
			hr = a_device->CreateInputLayout(elems, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), res.layout.put());
			if (FAILED(hr))
				return Fail("CreateInputLayout", hr);

			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			hr = a_device->CreateSamplerState(&sd, res.sampler.put());
			if (FAILED(hr))
				return Fail("CreateSamplerState", hr);

			D3D11_BLEND_DESC bd{};
			auto& rt = bd.RenderTarget[0];
			rt.BlendEnable = TRUE;
			rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
			rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
			rt.DestBlendAlpha = D3D11_BLEND_ONE;  // keep destination alpha
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			hr = a_device->CreateBlendState(&bd, res.blend.put());
			if (FAILED(hr))
				return Fail("CreateBlendState", hr);

			D3D11_RASTERIZER_DESC rd{};
			rd.FillMode = D3D11_FILL_SOLID;
			rd.CullMode = D3D11_CULL_NONE;
			rd.DepthClipEnable = TRUE;
			hr = a_device->CreateRasterizerState(&rd, res.rs.put());
			if (FAILED(hr))
				return Fail("CreateRasterizerState", hr);

			D3D11_DEPTH_STENCIL_DESC dd{};
			hr = a_device->CreateDepthStencilState(&dd, res.depth.put());
			if (FAILED(hr))
				return Fail("CreateDepthStencilState", hr);

			created = true;
			return true;
		}

		bool EnsureBuffer(ID3D11Device* a_device, std::size_t a_count)
		{
			if (res.vb && res.capacity >= a_count)
				return true;
			std::size_t cap = std::max<std::size_t>(256, res.capacity);
			while (cap < a_count)
				cap *= 2;
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(cap * sizeof(Instance));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			winrt::com_ptr<ID3D11Buffer> vb;
			const HRESULT hr = a_device->CreateBuffer(&bd, nullptr, vb.put());
			if (FAILED(hr))
				return Fail("CreateBuffer(instances)", hr);
			res.vb = vb;
			res.capacity = cap;
			return true;
		}

		int MeasureText(const std::string& a_text)
		{
			int w = 0;
			for (char c : a_text) {
				if (c < 32 || c > 126)
					c = '?';
				w += res.glyphs[static_cast<std::size_t>(c - 32)].advance;
			}
			return w;
		}
	}

	bool Draw(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11RenderTargetView* a_target,
		std::uint32_t a_width, std::uint32_t a_height, const std::vector<Line>& a_lines, Corner a_corner,
		const Graph* a_graph, std::uint32_t a_size)
	{
		if (failed)
			return false;
		if (!a_device || !a_context || !a_target || !a_width || !a_height)
			return false;
		const bool hasGraph = a_graph && !a_graph->values.empty();
		if (a_lines.empty() && !hasGraph)
			return true;
		if (!created && !Create(a_device))
			return false;

		const int h = static_cast<int>(a_height);
		const int fontPx = a_size == 0 ? std::clamp(h / 120, 10, 16) :
		                   a_size == 2 ? std::clamp(h / 64, 15, 26) :
		                                 std::clamp(h / 88, 12, 20);
		if (!BuildFontAtlas(a_device, fontPx))
			return false;

		const int pitch = res.lineHeight;
		const int padX = std::max(7, fontPx / 2);
		const int padY = std::max(5, fontPx / 3);
		const int margin = std::max(10, fontPx * 2 / 3);
		const int accentH = std::max(2, fontPx / 9);
		const int border = 1;

		// Treat line 0 as a title header if it is the version watermark and followed by stats.
		const bool hasHeader = a_lines.size() > 1 &&
			(a_lines[0].text.starts_with("Slop ") || a_lines[0].text.starts_with("FSR4"));
		const int headerGap = hasHeader ? std::max(6, fontPx / 3) : 0;

		int maxLabelW = 0;
		for (const auto& l : a_lines)
			if (!l.label.empty())
				maxLabelW = std::max(maxLabelW, MeasureText(l.label));
		const int colGap = maxLabelW > 0 ? std::max(10, fontPx * 2 / 3) : 0;
		const int valueOffset = maxLabelW + colGap;

		int maxTextW = 0;
		std::size_t glyphCount = 0;
		for (const auto& l : a_lines) {
			const int lineW = l.label.empty() ? MeasureText(l.text) : valueOffset + MeasureText(l.text);
			maxTextW = std::max(maxTextW, lineW);
			glyphCount += static_cast<std::size_t>(std::ranges::count_if(l.label, [](char c) { return c != ' '; }));
			glyphCount += static_cast<std::size_t>(std::ranges::count_if(l.text, [](char c) { return c != ' '; }));
		}
		if (hasGraph)
			maxTextW = std::max(maxTextW, fontPx * 16);

		const int textH = a_lines.empty() ? 0 : static_cast<int>(a_lines.size()) * pitch + headerGap;
		const int graphH = hasGraph ? std::max(22, pitch * 2) : 0;
		const int graphGap = (hasGraph && !a_lines.empty()) ? padY : 0;
		const int boxW = maxTextW + 2 * padX;
		const int boxH = accentH + textH + graphGap + graphH + 2 * padY;

		const bool right = a_corner == Corner::kTopRight || a_corner == Corner::kBottomRight;
		const bool bottom = a_corner == Corner::kBottomLeft || a_corner == Corner::kBottomRight;
		const int boxX = right ? static_cast<int>(a_width) - margin - boxW : margin;
		const int boxY = bottom ? static_cast<int>(a_height) - margin - boxH : margin;

		const float invW = 2.0f / static_cast<float>(a_width);
		const float invH = 2.0f / static_cast<float>(a_height);
		auto setRect = [&](Instance& i, int x, int y, int w, int hh) {
			i.rect[0] = static_cast<float>(x) * invW - 1.0f;
			i.rect[1] = 1.0f - static_cast<float>(y) * invH;
			i.rect[2] = static_cast<float>(w) * invW;
			i.rect[3] = static_cast<float>(hh) * invH;
		};
		auto pushSolid = [&](std::vector<Instance>& out, int x, int y, int w, int hh, float r, float g, float b, float a) {
			Instance i{};
			setRect(i, x, y, w, hh);
			i.uv[0] = i.uv[1] = i.uv[2] = i.uv[3] = -1.0f;
			i.color[0] = r; i.color[1] = g; i.color[2] = b; i.color[3] = a;
			out.push_back(i);
		};

		std::vector<Instance> inst;
		inst.reserve(glyphCount * 2 + 24);

		// SKSE Menu Framework dark panel: charcoal body, subtle 1px border, top blue accent bar.
		pushSolid(inst, boxX, boxY, boxW, boxH, 0.07f, 0.075f, 0.095f, 0.88f);
		pushSolid(inst, boxX, boxY, boxW, accentH, 0.26f, 0.59f, 0.98f, 0.85f);
		// Border (left, right, bottom, plus top below accent)
		pushSolid(inst, boxX, boxY + accentH, border, boxH - accentH, 0.32f, 0.34f, 0.42f, 0.72f);
		pushSolid(inst, boxX + boxW - border, boxY + accentH, border, boxH - accentH, 0.32f, 0.34f, 0.42f, 0.72f);
		pushSolid(inst, boxX, boxY + boxH - border, boxW, border, 0.32f, 0.34f, 0.42f, 0.72f);

		auto drawRun = [&](const std::string& a_text, int a_x, int a_y, const float a_color[4]) {
			int curX = a_x;
			for (char c : a_text) {
				if (c < 32 || c > 126)
					c = '?';
				const auto& gi = res.glyphs[static_cast<std::size_t>(c - 32)];
				if (c != ' ') {
					// Subtle 1px drop shadow for readability over bright scenes.
					Instance sh{};
					setRect(sh, curX + gi.xOffset + 1, a_y + 1, gi.w, gi.h);
					sh.uv[0] = gi.u0; sh.uv[1] = gi.v0; sh.uv[2] = gi.u1; sh.uv[3] = gi.v1;
					sh.color[0] = 0.0f; sh.color[1] = 0.0f; sh.color[2] = 0.0f; sh.color[3] = 0.55f * a_color[3];
					inst.push_back(sh);

					Instance i{};
					setRect(i, curX + gi.xOffset, a_y, gi.w, gi.h);
					i.uv[0] = gi.u0; i.uv[1] = gi.v0; i.uv[2] = gi.u1; i.uv[3] = gi.v1;
					std::copy_n(a_color, 4, i.color);
					inst.push_back(i);
				}
				curX += gi.advance;
			}
		};

		int curY = boxY + accentH + padY;
		for (std::size_t li = 0; li < a_lines.size(); ++li) {
			const auto& line = a_lines[li];
			if (!line.label.empty()) {
				drawRun(line.label, boxX + padX, curY, line.color);
				drawRun(line.text, boxX + padX + valueOffset, curY, line.color);
			} else {
				drawRun(line.text, boxX + padX, curY, line.color);
			}
			curY += pitch;
			if (hasHeader && li == 0) {
				const int divY = curY + headerGap / 2 - 1;
				pushSolid(inst, boxX + padX, divY, boxW - 2 * padX, 1, 0.32f, 0.35f, 0.44f, 0.60f);
				curY += headerGap;
			}
		}

		if (hasGraph) {
			const auto& g = *a_graph;
			const int gx = boxX + padX;
			const int gy = curY + graphGap;
			const int gw = boxW - 2 * padX;
			const float top = std::max(g.maxValue, 1.0f);

			// Recessed ImGui-style plot well with 1px frame.
			pushSolid(inst, gx, gy, gw, graphH, 0.04f, 0.045f, 0.06f, 0.92f);
			pushSolid(inst, gx, gy, gw, 1, 0.28f, 0.30f, 0.38f, 0.70f);
			pushSolid(inst, gx, gy + graphH - 1, gw, 1, 0.28f, 0.30f, 0.38f, 0.70f);
			pushSolid(inst, gx, gy, 1, graphH, 0.28f, 0.30f, 0.38f, 0.70f);
			pushSolid(inst, gx + gw - 1, gy, 1, graphH, 0.28f, 0.30f, 0.38f, 0.70f);

			const int innerX = gx + 1;
			const int innerY = gy + 1;
			const int innerW = std::max(1, gw - 2);
			const int innerH = std::max(1, graphH - 2);
			const std::size_t n = g.values.size();
			for (std::size_t i = 0; i < n; ++i) {
				const int x0 = innerX + static_cast<int>(i * static_cast<std::size_t>(innerW) / n);
				const int x1 = innerX + static_cast<int>((i + 1) * static_cast<std::size_t>(innerW) / n);
				const float v = std::clamp(g.values[i], 0.0f, top);
				const int bh = std::max(1, static_cast<int>(v / top * static_cast<float>(innerH)));
				const float raw = g.values[i];
				float r, gr, b;
				if (raw <= g.goodMs) {
					r = 0.35f; gr = 0.90f; b = 0.45f;
				} else if (raw <= g.badMs) {
					r = 0.98f; gr = 0.80f; b = 0.25f;
				} else {
					r = 0.96f; gr = 0.32f; b = 0.32f;
				}
				pushSolid(inst, x0, innerY + innerH - bh, std::max(1, x1 - x0), bh, r, gr, b, 0.90f);
			}
			if (g.goodMs > 0.0f && g.goodMs < top) {
				const int ly = innerY + innerH - static_cast<int>(g.goodMs / top * static_cast<float>(innerH));
				pushSolid(inst, innerX, ly, innerW, 1, 0.75f, 0.82f, 0.95f, 0.40f);
			}
		}

		if (!EnsureBuffer(a_device, inst.size()))
			return false;
		D3D11_MAPPED_SUBRESOURCE map{};
		const HRESULT hr = a_context->Map(res.vb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
		if (FAILED(hr))
			return Fail("Map(instances)", hr);
		std::memcpy(map.pData, inst.data(), inst.size() * sizeof(Instance));
		a_context->Unmap(res.vb.get(), 0);

		// Save what StateBackup does not cover: IA vertex buffer 0 and GS/HS/DS.
		Interop::StateBackup backup(a_context);
		ID3D11Buffer* oldVB = nullptr;
		UINT oldStride = 0, oldOffset = 0;
		a_context->IAGetVertexBuffers(0, 1, &oldVB, &oldStride, &oldOffset);
		ID3D11GeometryShader* oldGS = nullptr;
		ID3D11HullShader* oldHS = nullptr;
		ID3D11DomainShader* oldDS = nullptr;
		a_context->GSGetShader(&oldGS, nullptr, nullptr);
		a_context->HSGetShader(&oldHS, nullptr, nullptr);
		a_context->DSGetShader(&oldDS, nullptr, nullptr);

		a_context->GSSetShader(nullptr, nullptr, 0);
		a_context->HSSetShader(nullptr, nullptr, 0);
		a_context->DSSetShader(nullptr, nullptr, 0);
		a_context->OMSetRenderTargets(1, &a_target, nullptr);
		const float blendFactor[4]{};
		a_context->OMSetBlendState(res.blend.get(), blendFactor, 0xFFFFFFFF);
		a_context->OMSetDepthStencilState(res.depth.get(), 0);
		a_context->RSSetState(res.rs.get());
		const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f };
		a_context->RSSetViewports(1, &vp);
		a_context->IASetInputLayout(res.layout.get());
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		ID3D11Buffer* vb = res.vb.get();
		const UINT stride = sizeof(Instance), offset = 0;
		a_context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
		a_context->VSSetShader(res.vs.get(), nullptr, 0);
		a_context->PSSetShader(res.ps.get(), nullptr, 0);
		ID3D11ShaderResourceView* srv = res.atlas.get();
		a_context->PSSetShaderResources(0, 1, &srv);
		ID3D11SamplerState* samp = res.sampler.get();
		a_context->PSSetSamplers(0, 1, &samp);

		a_context->DrawInstanced(4, static_cast<UINT>(inst.size()), 0, 0);

		a_context->IASetVertexBuffers(0, 1, &oldVB, &oldStride, &oldOffset);
		a_context->GSSetShader(oldGS, nullptr, 0);
		a_context->HSSetShader(oldHS, nullptr, 0);
		a_context->DSSetShader(oldDS, nullptr, 0);
		if (oldVB) oldVB->Release();
		if (oldGS) oldGS->Release();
		if (oldHS) oldHS->Release();
		if (oldDS) oldDS->Release();
		return true;
	}
}
