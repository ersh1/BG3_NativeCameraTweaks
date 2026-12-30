#pragma once

#include <d3d11.h>
#include <dxgi1_4.h>
#include <imgui.h>

namespace ImGuiDisplay
{
	enum class Output { SDR, HDR10, ScRGB };

	// DXGI has no GetColorSpace1. Remember successful changes on the chain itself.
	inline constexpr GUID ColorSpaceKey{ 0xe9a33d82, 0x7ab1, 0x449a, { 0x8e, 0x0b, 0x91, 0x94, 0x79, 0x00, 0x45, 0x26 } };
	Output SelectOutput(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE space);
	bool UpdateLayout(ImVec2 bufferSize);
	bool Render(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, Output output);
	void Shutdown();
}
