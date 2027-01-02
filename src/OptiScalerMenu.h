#pragma once
// Build B OptiScaler UI: 1:1 copy of OptiScaler 0.9.5's menu layout + Slop handover controls,
// rendered both inside the SMF OptiScaler tab and as a standalone Insert-key window.

#include "Config.h"

#include <cstdint>
#include <string>
#include <vector>

namespace OptiScalerMenu
{
	struct StatusView
	{
		std::string gpu;
		std::string upscalerProvider;
		std::string optiScalerStatus;
		std::string optiScalerRoles;
		std::string scaleRefusalReason;
		std::vector<std::string> versions;
		Config::OptiScalerState optiScalerState = Config::OptiScalerState::kNone;
		bool optiScalerLoaded = false;
		bool optiScalerFromGameFolder = false;
		bool optiScalerFeedFsrFg = false;
		bool optiScalerFgActive = false;
		bool optiScalerAmdFgDirectWarn = false;
		bool enb = false;
		std::uint32_t vendor = 0;
		std::uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
		double refresh = 60.0;
	};

	struct LayoutScale
	{
		float uiScale = 1.0f;
		float fontFactor = 1.0f;
	};

	// Shared scale calculation from current viewport size and [Menu] Scale.
	LayoutScale ComputeLayoutScale(float a_viewportW, float a_viewportH);

	// RAII scope applying OptiScaler 0.9.5 theme colours and style vars (dark and light).
	// Pass a_applyFontScale=false before ImGui::Begin for the standalone window,
	// and true when scoped inside an existing window.
	struct ScopedTheme
	{
		ScopedTheme(float a_viewportW, float a_viewportH, bool a_applyFontScale);
		~ScopedTheme();
		ScopedTheme(const ScopedTheme&) = delete;
		ScopedTheme& operator=(const ScopedTheme&) = delete;

		int pushedColors = 0;
		int pushedVars = 0;
		bool appliedFontScale = false;
		bool prevLightTheme = false;
	};

	// Renders the shared OptiScaler UI. When a_standaloneWindow is true, draws the Close button
	// and calls a_onClose when the user clicks Close or presses Escape/hotkey.
	void RenderBody(const StatusView& a_st, bool a_standaloneWindow, bool* a_requestClose = nullptr);

	// Poll OptiScaler's own keybind capture (menu shortcut, keybinds rows, full editor) once per ImGui frame
	// BEFORE drawing any widgets, so a cancelling click is swallowed before widgets can react.
	void PollCaptureForFrame(int a_frameCount);
	bool IsSwallowingMouse();
	bool IsSwallowingEscape();

	// True while any OptiScaler keybind button is actively capturing a key press.
	bool IsCapturingKey();

	// Cancel any active OptiScaler keybind capture (safe to call from main or render thread).
	void CancelCapture();

	// Helper for Overlay & Hotkeys tab: renders OptiScaler's own menu hotkey row (synced with [Menu] ShortcutKey).
	void RenderOptiMenuHotkeyRow();

	// Helper for checking whether [Menu] ShortcutKey is currently enabled (not -1) and its effective VK.
	bool IsOptiOwnMenuEnabled();
	int CurrentOptiMenuVk();
}
