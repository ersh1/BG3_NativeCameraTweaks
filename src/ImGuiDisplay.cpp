#include "ImGuiDisplay.h"
#include "ImGuiMenu.h"

#include <d3dcompiler.h>
#include <imgui_impl_dx11.h>
#include <wrl/client.h>

namespace ImGuiDisplay
{
	using Microsoft::WRL::ComPtr;

	static ImVec2 lastDisplaySize;
	static ComPtr<ID3D11PixelShader> hdrShader;
	static ComPtr<ID3D11Buffer> hdrConstants;
	static bool triedShader = false;

	Output SelectOutput(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE space)
	{
		if (space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return Output::HDR10;
		if (space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) return Output::ScRGB;
		if (space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) return Output::SDR;

		if (format == DXGI_FORMAT_R10G10B10A2_UNORM) return Output::HDR10;
		if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) return Output::ScRGB;
		return Output::SDR;
	}

	bool UpdateLayout(ImVec2 bufferSize)
	{
		auto& io = ImGui::GetIO();
		const auto size = io.DisplaySize;
		const ImVec2 ratio(bufferSize.x / size.x, bufferSize.y / size.y);
		io.DisplayFramebufferScale = ratio;
		if (lastDisplaySize.x == size.x && lastDisplaySize.y == size.y) {
			return false;
		}

		const float scale = std::clamp(size.y / 1080.f, 1.f, 4.f);
		ImGuiMenu::ApplyBG3Theme(scale);
		ImGui::GetStyle().FontSizeBase = std::round(18.f * scale);
		if (io.Fonts->Fonts.empty()) {
			wchar_t windows[MAX_PATH]{};
			const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
			if (length && length < MAX_PATH) {
				const auto path = std::filesystem::path(windows) / L"Fonts" / L"segoeui.ttf";
				if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
					io.Fonts->AddFontFromFileTTF(path.string().c_str(), 18.f);
				}
			}
			if (io.Fonts->Fonts.empty()) {
				io.Fonts->AddFontDefault();
			}
		}
		lastDisplaySize = size;
		return true;
	}

	static constexpr char pixelShader[] = R"hlsl(
		cbuffer MenuOutput : register(b0) { float paperWhite; uint hdr10; };
		Texture2D atlas : register(t0);
		SamplerState atlasSampler : register(s0);

		float3 ToPQ(float3 nits)
		{
			// SMPTE ST 2084
			float3 p = pow(saturate(nits / 10000.0), 2610.0 / 16384.0);
			return pow((3424.0 + 2413.0 * 32.0 * p) / (4096.0 + 2392.0 * 32.0 * p), 2523.0 / 32.0);
		}

		float4 main(float4 pos : SV_POSITION, float4 color : COLOR0, float2 uv : TEXCOORD0) : SV_Target
		{
			float4 ui = color * atlas.Sample(atlasSampler, uv);
			float3 srgb = saturate(ui.rgb);
			float3 rgb = lerp(srgb / 12.92, pow((srgb + 0.055) / 1.055, 2.4), step(0.04045, srgb));
			if (hdr10) {
				const float3x3 to2020 = float3x3(
					0.627404, 0.329283, 0.043313,
					0.069097, 0.919540, 0.011363,
					0.016391, 0.088013, 0.895596);
				return float4(ToPQ(mul(to2020, rgb) * paperWhite), ui.a);
			}
			return float4(rgb * (paperWhite / 80.0), ui.a);
		}
	)hlsl";

	struct alignas(16) Constants
	{
		float paperWhite;
		UINT hdr10;
	};

	static bool CreateShader(ID3D11DeviceContext* context)
	{
		ComPtr<ID3D11Device> device;
		context->GetDevice(&device);
		ComPtr<ID3DBlob> code, errors;
		HRESULT hr = D3DCompile(pixelShader, sizeof(pixelShader) - 1, nullptr, nullptr, nullptr,
			"main", "ps_4_0", 0, 0, &code, &errors);
		if (FAILED(hr)) {
			WARN("Menu HDR shader compilation failed: {}", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown error")
			return false;
		}
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(Constants);
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		return SUCCEEDED(device->CreateBuffer(&desc, nullptr, &hdrConstants)) &&
			SUCCEEDED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &hdrShader));
	}

	bool Render(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, Output output)
	{
		ComPtr<ID3D11Buffer> previousConstants;
		if (output != Output::SDR) {
			if (!triedShader) {
				triedShader = true;
				if (!CreateShader(context)) {
					WARN("HDR menu disabled because the color conversion shader could not be created")
				}
			}
			if (!hdrShader) {
				ImGui::EndFrame();
				return false;
			}
			constexpr float paperWhiteNits = 203.f;
			const Constants params{ paperWhiteNits, output == Output::HDR10 ? 1u : 0u };
			context->UpdateSubresource(hdrConstants.Get(), 0, nullptr, &params, 0, 0);
			context->PSGetConstantBuffers(0, 1, &previousConstants);
			ImGui::GetBackgroundDrawList()->AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
				auto* ctx = static_cast<ID3D11DeviceContext*>(cmd->UserCallbackData);
				ctx->PSSetShader(hdrShader.Get(), nullptr, 0);
				ctx->PSSetConstantBuffers(0, 1, hdrConstants.GetAddressOf());
			}, context);
		}
		ImGui::Render();
		auto& data = *ImGui::GetDrawData();

		ID3D11RenderTargetView* previous[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ComPtr<ID3D11DepthStencilView> depth;
		context->OMGetRenderTargets(std::size(previous), previous, &depth);
		context->OMSetRenderTargets(1, &target, nullptr);
		ImGui_ImplDX11_RenderDrawData(&data);
		context->OMSetRenderTargets(std::size(previous), previous, depth.Get());
		for (auto* view : previous) {
			if (view) view->Release();
		}
		if (output != Output::SDR) {
			context->PSSetConstantBuffers(0, 1, previousConstants.GetAddressOf());
		}
		return true;
	}

	void Shutdown()
	{
		hdrShader.Reset();
		hdrConstants.Reset();
		triedShader = false;
		lastDisplaySize = {};
	}
}
