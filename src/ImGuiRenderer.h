#pragma once

struct ImVec2;

namespace ImGuiRenderer
{
	void Init();
	void InitVulkan();
	void ShutdownVulkan();
	void Shutdown();
	bool IsMenuOpen();
	void RefreshToggleKey();

	bool InitWindow(HWND window);
	bool DrawFrame(ImVec2 bufferSize, void (*newFrame)());
	void ShutdownWindow();
}
