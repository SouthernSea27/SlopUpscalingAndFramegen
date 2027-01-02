#include "OptiScalerMenu.h"

#include "OptiScalerBridge.h"
#include "OptiScalerIni.h"
#include "SKSEMenuFramework.h"

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace OptiScalerMenu
{
	namespace
	{
		constexpr ImVec4 kRed{ 1.0f, 0.35f, 0.35f, 1.0f };
		constexpr ImVec4 kGreen{ 0.30f, 0.95f, 0.35f, 1.0f };
		constexpr ImVec4 kYellow{ 1.0f, 0.85f, 0.25f, 1.0f };
		constexpr ImVec4 kLightRed{ 0.72f, 0.10f, 0.10f, 1.0f };
		constexpr ImVec4 kLightGreen{ 0.08f, 0.46f, 0.14f, 1.0f };
		constexpr ImVec4 kLightYellow{ 0.62f, 0.40f, 0.00f, 1.0f };
		constexpr ImVec4 kLightGrey{ 0.25f, 0.28f, 0.33f, 1.0f };
		constexpr ImVec4 kBlue{ 0.45f, 0.78f, 1.0f, 1.0f };
		constexpr ImVec4 kGrey{ 0.65f, 0.65f, 0.65f, 1.0f };

		bool g_activeLightTheme = false;

		ImVec4 StatusRed() { return g_activeLightTheme ? kLightRed : kRed; }
		ImVec4 StatusGreen() { return g_activeLightTheme ? kLightGreen : kGreen; }
		ImVec4 StatusYellow() { return g_activeLightTheme ? kLightYellow : kYellow; }
		ImVec4 StatusGrey() { return g_activeLightTheme ? kLightGrey : kGrey; }

		// Shared UI state (shared between the SMF OptiScaler tab and the standalone Insert window).
		bool g_externalConflict = false;
		std::string g_statusMsg;
		bool g_statusIsErr = false;
		char g_fullEditorFilter[128]{};
		std::mutex g_captureMutex;
		int g_fullEditorCapturingIdx = -1;
		std::string g_capturingKeybind;       // e.g. "ShortcutKey", "FpsShortcutKey", ...
		bool g_capturingDirectDisk = false;   // true when capturing ShortcutKey from top strip / Overlay tab
		std::unordered_set<int> g_optiCaptureIgnoreUntilUp;
		std::uint32_t g_optiSwallowMouseMask = 0;  // bit 0 = LMB, bit 1 = RMB
		bool g_optiSwallowMouseFresh = false;
		bool g_optiSwallowEsc = false;
		bool g_optiSwallowEscFresh = false;
		int g_optiLastPollFrame = -1;
		std::string g_hotkeyCollisionMsg;
		std::uint64_t g_hotkeyCollisionMs = 0;
		constexpr std::uint64_t kClashAutoClearMs = 4500;
		constexpr std::uint64_t kCaptureDrawTimeoutMs = 350;
		std::uint64_t g_lastCaptureDrawMs = 0;
		int g_lastCaptureFrame = -1;

		// Pending-choice buffers (matching OptiScaler's Change Upscaler / Apply Change / Apply Limit buttons).
		std::string g_pendingDx12Upscaler;
		std::string g_pendingUpscalerIndex;
		std::string g_pendingDownscaler;
		float g_pendingFpsLimit = 0.0f;
		bool g_pendingInitialized = false;
		int g_vrrRefreshRate = 120;

		// Active font scale for tooltips inside this frame.
		float g_activeFontScale = 1.0f;
		float g_uiScale = 1.0f;
		float g_fontFactor = 1.0f;
		ImVec4 g_activeWindowBg{ 0.09f, 0.09f, 0.10f, 0.99f };

		std::string LowerStr(std::string_view a_s)
		{
			std::string out(a_s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}

		std::string TrimStr(std::string_view a_s)
		{
			const auto isWs = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
			std::size_t b = 0;
			while (b < a_s.size() && isWs(static_cast<unsigned char>(a_s[b])))
				++b;
			std::size_t e = a_s.size();
			while (e > b && isWs(static_cast<unsigned char>(a_s[e - 1])))
				--e;
			return std::string(a_s.substr(b, e - b));
		}

		// Locale-independent float formatting (always uses '.' decimal point).
		std::string FormatFloatC(float a_val, int a_decimals = 3)
		{
			char buf[64]{};
			if (a_decimals <= 0)
				std::snprintf(buf, sizeof(buf), "%.0f", static_cast<double>(a_val));
			else if (a_decimals == 1)
				std::snprintf(buf, sizeof(buf), "%.1f", static_cast<double>(a_val));
			else if (a_decimals == 2)
				std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(a_val));
			else
				std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(a_val));
			for (char* p = buf; *p; ++p) {
				if (*p == ',')
					*p = '.';
			}
			return buf;
		}

		// Read raw INI value (returns "auto" if missing).
		std::string RawVal(std::string_view a_sec, std::string_view a_key)
		{
			if (const auto* e = OptiScalerIni::Find(a_sec, a_key))
				return TrimStr(e->value);
			return "auto";
		}

		bool IsAutoVal(std::string_view a_sec, std::string_view a_key)
		{
			const auto v = LowerStr(RawVal(a_sec, a_key));
			return v.empty() || v == "auto";
		}

		bool ReadBool(std::string_view a_sec, std::string_view a_key, bool a_default)
		{
			const auto v = LowerStr(RawVal(a_sec, a_key));
			if (v.empty() || v == "auto")
				return a_default;
			if (v == "true" || v == "1")
				return true;
			if (v == "false" || v == "0")
				return false;
			return a_default;
		}

		float ReadFloat(std::string_view a_sec, std::string_view a_key, float a_default)
		{
			const auto v = LowerStr(RawVal(a_sec, a_key));
			if (v.empty() || v == "auto")
				return a_default;
			char* end = nullptr;
			const float f = std::strtof(v.c_str(), &end);
			return (end == v.c_str() || !std::isfinite(f)) ? a_default : f;
		}

		int ReadInt(std::string_view a_sec, std::string_view a_key, int a_default)
		{
			const auto v = LowerStr(RawVal(a_sec, a_key));
			if (v.empty() || v == "auto")
				return a_default;
			char* end = nullptr;
			const long n = std::strtol(v.c_str(), &end, 0);
			return (end == v.c_str()) ? a_default : static_cast<int>(n);
		}

		void ShowScaledTooltip(const char* a_text)
		{
			if (!a_text || a_text[0] == '\0')
				return;
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
				ImGui::BeginTooltip();
				ImGui::SetWindowFontScale(g_activeFontScale);
				ImGui::PushTextWrapPos(360.0f * g_uiScale);
				ImGui::TextUnformatted(a_text);
				ImGui::PopTextWrapPos();
				ImGui::EndTooltip();
			}
		}

		void HelpMarker(const char* a_tip)
		{
			if (!a_tip || a_tip[0] == '\0')
				return;
			ImGui::SameLine(0.0f, 4.0f * g_uiScale);
			ImGui::TextDisabled("(?)");
			ShowScaledTooltip(a_tip);
		}

		void RestartMarker(std::string_view a_sec, std::string_view a_key)
		{
			if (OptiScalerIni::DiffersFromStartup(a_sec, a_key)) {
				ImGui::SameLine(0.0f, 6.0f * g_uiScale);
				ImGui::TextColored(StatusYellow(), "restart");
			}
		}

		void HandleRightClickReset(std::string_view a_sec, std::string_view a_key)
		{
			if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
				OptiScalerIni::SetValue(a_sec, a_key, "auto");
			}
		}

		struct ScopedFontScale
		{
			explicit ScopedFontScale(float a_scale) { ImGui::SetWindowFontScale(a_scale); }
			~ScopedFontScale() { ImGui::SetWindowFontScale(1.0f); }
			ScopedFontScale(const ScopedFontScale&) = delete;
			ScopedFontScale& operator=(const ScopedFontScale&) = delete;
		};

		struct ScopedDisabled
		{
			bool active = false;
			explicit ScopedDisabled(bool a_disabled) : active(a_disabled)
			{
				if (active)
					ImGui::BeginDisabled(true);
			}
			~ScopedDisabled()
			{
				if (active)
					ImGui::EndDisabled();
			}
			ScopedDisabled(const ScopedDisabled&) = delete;
			ScopedDisabled& operator=(const ScopedDisabled&) = delete;
		};

		struct ScopedEndChild
		{
			~ScopedEndChild() { ImGui::EndChild(); }
			ScopedEndChild() = default;
			ScopedEndChild(const ScopedEndChild&) = delete;
			ScopedEndChild& operator=(const ScopedEndChild&) = delete;
		};

		float CalcTextW(const char* a_text)
		{
			if (!a_text || a_text[0] == '\0')
				return 0.0f;
			ImVec2 sz{};
			ImGui::CalcTextSize(&sz, a_text, nullptr, true, -1.0f);
			return sz.x;
		}

		float CalcTrailingReserve(const char* a_label, bool a_hasHelp, bool a_reserveRestart)
		{
			const ImGuiStyle* st = ImGui::GetStyle();
			const float innerGap = st ? st->ItemInnerSpacing.x : (4.0f * g_uiScale);
			float w = 0.0f;
			const float labelW = CalcTextW(a_label);
			if (labelW > 0.0f)
				w += innerGap + labelW;
			if (a_hasHelp)
				w += 4.0f * g_uiScale + CalcTextW("(?)");
			if (a_reserveRestart)
				w += 6.0f * g_uiScale + CalcTextW("restart");
			return std::ceil(w + 2.0f);
		}

		float CalcButtonW(const char* a_label)
		{
			return CalcTextW(a_label) + 12.0f * g_uiScale;
		}

		float CalcCheckboxW(const char* a_label, bool a_withHelpMarker = false)
		{
			const float frameH = ImGui::GetFontSize() + 6.0f * g_uiScale;
			float w = frameH + 6.0f * g_uiScale + CalcTextW(a_label);
			if (a_withHelpMarker)
				w += 4.0f * g_uiScale + CalcTextW("(?)");
			return w;
		}

		void SameLineIfFits(float a_neededW, float a_spacing = -1.0f)
		{
			const float sp = (a_spacing >= 0.0f) ? a_spacing : (8.0f * g_uiScale);
			ImGui::SameLine(0.0f, sp);
			ImVec2 rem{};
			ImGui::GetContentRegionAvail(&rem);
			if (rem.x < a_neededW)
				ImGui::NewLine();
		}

		float ClampItemWidth(float a_desiredPx)
		{
			ImVec2 avail{};
			ImGui::GetContentRegionAvail(&avail);
			const float scaled = a_desiredPx * g_uiScale;
			if (avail.x <= 40.0f)
				return scaled;
			return std::min(scaled, std::max(60.0f, avail.x * 0.62f));
		}

		// ---- Widget Helpers (Section 6) -------------------------------------------------------
		bool OptiCheckbox(std::string_view a_sec, std::string_view a_key, const char* a_label,
			bool a_default, const char* a_tip = nullptr, bool a_showAutoReset = false, bool a_disabled = false)
		{
			bool v = ReadBool(a_sec, a_key, a_default);
			const bool isAuto = IsAutoVal(a_sec, a_key);
			ImGui::BeginDisabled(a_disabled);
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			bool changed = ImGui::Checkbox(id.c_str(), &v);
			if (changed)
				OptiScalerIni::SetValue(a_sec, a_key, v ? "true" : "false");
			HandleRightClickReset(a_sec, a_key);
			ImGui::EndDisabled();

			if (a_showAutoReset) {
				if (isAuto) {
					ImGui::SameLine(0.0f, 4.0f * g_uiScale);
					ImGui::TextDisabled("Auto");
				} else {
					ImGui::SameLine(0.0f, 4.0f * g_uiScale);
					if (ImGui::SmallButton(std::format("R##rst_{}_{}", a_sec, a_key).c_str()))
						OptiScalerIni::SetValue(a_sec, a_key, "auto");
				}
			}
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			} else {
				const std::string fullTip = std::format("INI: [{}] {} (right-click to reset to auto)", a_sec, a_key);
				ShowScaledTooltip(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		bool OptiSliderFloat(std::string_view a_sec, std::string_view a_key, const char* a_label,
			float a_min, float a_max, float a_default, const char* a_fmt = "%.3f", int a_decimals = 3,
			const char* a_tip = nullptr, float a_width = 0.0f, bool a_disabled = false, float a_minReserve = 0.0f)
		{
			float v = std::clamp(ReadFloat(a_sec, a_key, a_default), a_min, a_max);
			ImGui::BeginDisabled(a_disabled);
			if (a_width > 0.0f) {
				ImGui::SetNextItemWidth(a_width * g_uiScale);
			} else {
				const float measured = CalcTrailingReserve(a_label, a_tip != nullptr && a_tip[0] != '\0', true);
				const float reserve = std::max({ 120.0f * g_uiScale, measured, a_minReserve });
				ImGui::SetNextItemWidth(-reserve);
			}
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			bool changed = ImGui::SliderFloat(id.c_str(), &v, a_min, a_max, a_fmt);
			if (changed)
				OptiScalerIni::SetValue(a_sec, a_key, FormatFloatC(v, a_decimals));
			HandleRightClickReset(a_sec, a_key);
			ImGui::EndDisabled();
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			} else {
				const std::string fullTip = std::format("INI: [{}] {} (right-click to reset to auto)", a_sec, a_key);
				ShowScaledTooltip(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		bool OptiSliderInt(std::string_view a_sec, std::string_view a_key, const char* a_label,
			int a_min, int a_max, int a_default, const char* a_tip = nullptr, float a_width = 0.0f, float a_minReserve = 0.0f)
		{
			int v = std::clamp(ReadInt(a_sec, a_key, a_default), a_min, a_max);
			if (a_width > 0.0f) {
				ImGui::SetNextItemWidth(a_width * g_uiScale);
			} else {
				const float measured = CalcTrailingReserve(a_label, a_tip != nullptr && a_tip[0] != '\0', true);
				const float reserve = std::max({ 120.0f * g_uiScale, measured, a_minReserve });
				ImGui::SetNextItemWidth(-reserve);
			}
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			bool changed = ImGui::SliderInt(id.c_str(), &v, a_min, a_max);
			if (changed)
				OptiScalerIni::SetValue(a_sec, a_key, std::to_string(v));
			HandleRightClickReset(a_sec, a_key);
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		bool OptiInputInt(std::string_view a_sec, std::string_view a_key, const char* a_label,
			int a_min, int a_max, int a_default, const char* a_tip = nullptr, float a_width = 95.0f)
		{
			int v = ReadInt(a_sec, a_key, a_default);
			ImGui::SetNextItemWidth(a_width * g_uiScale);
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			bool changed = ImGui::InputInt(id.c_str(), &v, 1, 10);
			if (changed) {
				v = std::clamp(v, a_min, a_max);
				OptiScalerIni::SetValue(a_sec, a_key, std::to_string(v));
			}
			HandleRightClickReset(a_sec, a_key);
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		bool OptiInputFloat(std::string_view a_sec, std::string_view a_key, const char* a_label,
			float a_min, float a_max, float a_step, float a_default, const char* a_fmt = "%.3f", int a_decimals = 3,
			const char* a_tip = nullptr, float a_width = 110.0f)
		{
			float v = ReadFloat(a_sec, a_key, a_default);
			ImGui::SetNextItemWidth(a_width * g_uiScale);
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			bool changed = ImGui::InputFloat(id.c_str(), &v, a_step, a_step * 5.0f, a_fmt);
			if (changed) {
				v = std::clamp(v, a_min, a_max);
				OptiScalerIni::SetValue(a_sec, a_key, FormatFloatC(v, a_decimals));
			}
			HandleRightClickReset(a_sec, a_key);
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		struct Choice
		{
			const char* value;
			const char* label;
		};

		bool OptiCombo(std::string_view a_sec, std::string_view a_key, const char* a_label,
			const std::vector<Choice>& a_choices, std::string_view a_defaultVal,
			const char* a_tip = nullptr, float a_width = 150.0f, bool a_disabled = false)
		{
			const std::string raw = LowerStr(RawVal(a_sec, a_key));
			const std::string eff = (raw.empty() || raw == "auto") ? LowerStr(a_defaultVal) : raw;
			const char* preview = raw.empty() ? "Auto" : raw.c_str();
			for (const auto& c : a_choices) {
				if (LowerStr(c.value) == eff) {
					preview = c.label;
					break;
				}
			}
			bool changed = false;
			ImGui::BeginDisabled(a_disabled);
			if (a_width > 0.0f)
				ImGui::SetNextItemWidth(ClampItemWidth(a_width));
			const std::string id = std::format("{}##opti_{}_{}", a_label, a_sec, a_key);
			if (ImGui::BeginCombo(id.c_str(), preview)) {
				for (const auto& c : a_choices) {
					const bool sel = (LowerStr(c.value) == eff);
					if (ImGui::Selectable(c.label, sel)) {
						OptiScalerIni::SetValue(a_sec, a_key, c.value);
						changed = true;
					}
				}
				ImGui::EndCombo();
			}
			HandleRightClickReset(a_sec, a_key);
			ImGui::EndDisabled();
			if (a_tip) {
				const std::string fullTip = std::format("{}\nINI: [{}] {} (right-click to reset to auto)", a_tip, a_sec, a_key);
				HelpMarker(fullTip.c_str());
			}
			RestartMarker(a_sec, a_key);
			return changed;
		}

		// ---- Keybind Capture Helper (single Win32 VK, Escape or LMB/RMB cancels, Backspace unbinds) ------
		constexpr int kOptiBindVks[] = {
			VK_INSERT, VK_HOME, VK_END, VK_DELETE, VK_PRIOR, VK_NEXT, VK_PAUSE, VK_SCROLL, VK_TAB, VK_OEM_3,
			VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
			VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9
		};

		std::unordered_set<int> SnapshotOptiCaptureDownVks()
		{
			std::unordered_set<int> down;
			const auto addIfDown = [&](int a_vk) {
				if (GetAsyncKeyState(a_vk) & 0x8000)
					down.insert(a_vk);
			};
			addIfDown(VK_LBUTTON);
			addIfDown(VK_RBUTTON);
			addIfDown(VK_ESCAPE);
			addIfDown(VK_BACK);
			for (int vk : kOptiBindVks)
				addIfDown(vk);
			for (int vk = '0'; vk <= '9'; ++vk)
				addIfDown(vk);
			for (int vk = 'A'; vk <= 'Z'; ++vk)
				addIfDown(vk);
			return down;
		}

		bool IsCapturingKeyLocked()
		{
			return !g_capturingKeybind.empty() || g_fullEditorCapturingIdx >= 0;
		}

		bool CancelOptiKeyCaptureLocked()
		{
			if (!IsCapturingKeyLocked())
				return false;
			g_capturingKeybind.clear();
			g_capturingDirectDisk = false;
			g_fullEditorCapturingIdx = -1;
			g_optiCaptureIgnoreUntilUp.clear();
			g_lastCaptureDrawMs = 0;
			g_lastCaptureFrame = -1;
			return true;
		}

		bool CancelIfMenuClosedOrTimedOutLocked(int a_frameCount, std::uint64_t a_nowMs)
		{
			if (!IsCapturingKeyLocked())
				return false;
			const bool optiOpen = Menu::IsOptiScalerWindowOpen();
			const bool smfOpen = Menu::IsSmfMainMenuOpen();
			if (!smfOpen && !optiOpen) {
				return CancelOptiKeyCaptureLocked();
			}
			if (a_frameCount >= 0 && g_lastCaptureFrame >= 0 && (a_frameCount - g_lastCaptureFrame) >= 2) {
				return CancelOptiKeyCaptureLocked();
			}
			if (!optiOpen && !Menu::HasExactSmfMenuState() &&
			    g_lastCaptureDrawMs != 0 && (a_nowMs - g_lastCaptureDrawMs) > kCaptureDrawTimeoutMs) {
				return CancelOptiKeyCaptureLocked();
			}
			return false;
		}

		void BeginOptiKeyCapture(std::string a_keybind, bool a_directDisk, int a_fullEditorIdx)
		{
			{
				std::lock_guard lock(g_captureMutex);
				g_capturingKeybind = std::move(a_keybind);
				g_capturingDirectDisk = a_directDisk;
				g_fullEditorCapturingIdx = a_fullEditorIdx;
				g_optiCaptureIgnoreUntilUp = SnapshotOptiCaptureDownVks();
				g_lastCaptureDrawMs = GetTickCount64();
				g_lastCaptureFrame = ImGui::GetFrameCount();
			}
			g_hotkeyCollisionMsg.clear();
			g_hotkeyCollisionMs = 0;
		}

		void CancelOptiKeyCapture()
		{
			std::lock_guard lock(g_captureMutex);
			CancelOptiKeyCaptureLocked();
		}

		bool IsCapturingNamedKey(std::string_view a_iniKey, bool a_requireDirectDisk = false)
		{
			std::lock_guard lock(g_captureMutex);
			return g_capturingKeybind == a_iniKey && (!a_requireDirectDisk || g_capturingDirectDisk);
		}

		bool IsCapturingFullEditorIdx(int a_idx)
		{
			std::lock_guard lock(g_captureMutex);
			return g_fullEditorCapturingIdx == a_idx;
		}

		int PollPressedVk()
		{
			if ((GetAsyncKeyState(VK_BACK) & 0x8000) && !g_optiCaptureIgnoreUntilUp.contains(VK_BACK))
				return -1;  // unbind
			for (int vk : kOptiBindVks) {
				if ((GetAsyncKeyState(vk) & 0x8000) && !g_optiCaptureIgnoreUntilUp.contains(vk))
					return vk;
			}
			for (int vk = '0'; vk <= '9'; ++vk)
				if ((GetAsyncKeyState(vk) & 0x8000) && !g_optiCaptureIgnoreUntilUp.contains(vk))
					return vk;
			for (int vk = 'A'; vk <= 'Z'; ++vk)
				if ((GetAsyncKeyState(vk) & 0x8000) && !g_optiCaptureIgnoreUntilUp.contains(vk))
					return vk;
			return 0;
		}

		bool ApplyOptiShortcutKey(int a_newVk, bool a_writeDirectToDisk)
		{
			auto& s = Config::Get();
			if (a_newVk > 0 && Config::HotkeyContainsVk(s.openOptiScalerWindow, a_newVk)) {
				g_hotkeyCollisionMsg = std::format("Cannot use {} - Slop's OptiScaler window already uses {}.",
					OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(a_newVk)),
					Config::HotkeyName(s.openOptiScalerWindow));
				g_hotkeyCollisionMs = GetTickCount64();
				return false;
			}
			g_hotkeyCollisionMsg.clear();
			g_hotkeyCollisionMs = 0;
			const std::string formatted = (a_newVk < 0) ? "-1" : OptiScalerIni::FormatVkValue(a_newVk);
			if (a_newVk > 0) {
				s.optiScalerLastShortcutKey = a_newVk;
				Config::MarkDirty();
			}
			if (a_writeDirectToDisk) {
				std::string err;
				if (!OptiScalerIni::WriteSingleKeyOnDisk("Menu", "ShortcutKey", formatted, &err)) {
					g_statusMsg = err.empty() ? "Could not write ShortcutKey to OptiScaler.ini" : err;
					g_statusIsErr = true;
					return false;
				}
			} else {
				OptiScalerIni::SetValue("Menu", "ShortcutKey", formatted);
			}
			return true;
		}

		void RenderKeybindRow(const char* a_label, const char* a_iniKey, int a_defaultVk, bool a_isMenuShortcut = false)
		{
			const bool capturing = IsCapturingNamedKey(a_iniKey);
			const std::string raw = RawVal("Menu", a_iniKey);
			const int curVk = OptiScalerIni::ParseVkValue(raw, a_defaultVk);
			const std::string keyName = (curVk < 0) ? "Unbound" : OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(curVk));

			if (ImGui::Button(std::format("{}##kb_{}", a_label, a_iniKey).c_str(), ImVec2{ 130.0f * g_uiScale, 0.0f })) {
				if (capturing) {
					CancelOptiKeyCapture();
				} else {
					BeginOptiKeyCapture(a_iniKey, false, -1);
				}
			}
			ImGui::SameLine();
			if (capturing)
				ImGui::TextColored(StatusYellow(), "Press key... (Esc cancel, Backspace unbind)");
			else
				ImGui::TextUnformatted(keyName.c_str());
			ImGui::SameLine();
			if (ImGui::SmallButton(std::format("R##kbr_{}", a_iniKey).c_str())) {
				if (a_isMenuShortcut) {
					OptiScalerIni::SetValue("Menu", "ShortcutKey", "auto");
				} else {
					OptiScalerIni::SetValue("Menu", a_iniKey, "auto");
				}
				if (capturing)
					CancelOptiKeyCapture();
			}
			ShowScaledTooltip("Reset to default (auto)");
			RestartMarker("Menu", a_iniKey);
		}

		// ---- Full Editor entry renderer (kept intact from Build A) ----------------------------
		void RenderFullEditorEntry(std::size_t a_idx)
		{
			auto& entries = OptiScalerIni::Entries();
			if (a_idx >= entries.size())
				return;
			auto& e = entries[a_idx];
			const bool changed = e.value != e.originalValue;
			const std::string id = std::format("{}##optifull_{}", e.key, a_idx);
			std::string tooltip = std::format("INI: [{}] {}", e.section, e.key);
			if (!e.comment.empty())
				tooltip += "\n\n" + e.comment;

			ImVec2 avail{};
			ImGui::GetContentRegionAvail(&avail);
			const float itemW = std::clamp(avail.x * 0.42f, 95.0f * g_uiScale, 165.0f * g_uiScale);

			if (e.kind == OptiScalerIni::WidgetKind::kHotkey) {
				const bool capturing = IsCapturingFullEditorIdx(static_cast<int>(a_idx));
				const std::string btnText = capturing ? "Key? (Esc)" : OptiScalerIni::VkDisplayName(e.value);
				if (ImGui::Button(std::format("{}##fhk_{}", btnText, a_idx).c_str(), ImVec2{ 95.0f * g_uiScale, 0.0f })) {
					if (capturing)
						CancelOptiKeyCapture();
					else
						BeginOptiKeyCapture({}, false, static_cast<int>(a_idx));
				}
				ShowScaledTooltip(tooltip.c_str());
				ImGui::SameLine();
				if (ImGui::SmallButton(std::format("Off##fhko_{}", a_idx).c_str()))
					e.value = "-1";
				ImGui::SameLine();
				if (ImGui::SmallButton(std::format("R##fhkr_{}", a_idx).c_str()))
					e.value = "auto";
				ImGui::SameLine();
				ImGui::TextUnformatted(e.key.c_str());
			} else if (e.kind == OptiScalerIni::WidgetKind::kBoolAuto) {
				std::vector<const char*> opts;
				if (e.acceptsAuto)
					opts.push_back("auto");
				opts.push_back("true");
				opts.push_back("false");
				const std::string vLow = LowerStr(e.value);
				ImGui::SetNextItemWidth(itemW);
				if (ImGui::BeginCombo(id.c_str(), e.value.c_str())) {
					for (const char* opt : opts) {
						if (ImGui::Selectable(opt, vLow == opt))
							e.value = opt;
					}
					ImGui::EndCombo();
				}
				ShowScaledTooltip(tooltip.c_str());
			} else if (e.kind == OptiScalerIni::WidgetKind::kEnum) {
				const auto choices = OptiScalerIni::EnumChoicesFor(e);
				const std::string vLow = LowerStr(e.value);
				const char* preview = e.value.c_str();
				for (const auto& c : choices) {
					if (vLow == c.value) {
						preview = c.label;
						break;
					}
				}
				ImGui::SetNextItemWidth(itemW);
				if (ImGui::BeginCombo(id.c_str(), preview)) {
					for (const auto& c : choices) {
						if (ImGui::Selectable(c.label, vLow == c.value))
							e.value = c.value;
					}
					ImGui::EndCombo();
				}
				ShowScaledTooltip(tooltip.c_str());
			} else {
				char buf[512]{};
				std::strncpy(buf, e.value.c_str(), sizeof(buf) - 1);
				ImGui::SetNextItemWidth(itemW);
				if (ImGui::InputText(id.c_str(), buf, sizeof(buf)))
					e.value = buf;
				ShowScaledTooltip(tooltip.c_str());
			}
			if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && e.acceptsAuto)
				e.value = "auto";
			const bool restartNeeded = OptiScalerIni::DiffersFromStartup(e);
			if (changed && restartNeeded) {
				ImGui::SameLine();
				ImGui::TextColored(StatusYellow(), "* restart");
			} else if (restartNeeded) {
				ImGui::SameLine();
				ImGui::TextColored(StatusYellow(), "restart");
			} else if (changed) {
				ImGui::SameLine();
				ImGui::TextColored(StatusYellow(), "*");
			}
		}

		// ---- Resource Barrier choices ---------------------------------------------------------
		const std::vector<Choice>& BarrierChoices()
		{
			static const std::vector<Choice> kBarriers = {
				{ "auto", "Auto" },
				{ "0", "COMMON" },
				{ "1", "VERTEX_AND_CONSTANT_BUFFER" },
				{ "4", "RENDER_TARGET" },
				{ "8", "UNORDERED_ACCESS" },
				{ "16", "DEPTH_WRITE" },
				{ "32", "DEPTH_READ" },
				{ "64", "NON_PIXEL_SHADER_RESOURCE" },
				{ "128", "PIXEL_SHADER_RESOURCE" },
				{ "192", "ALL_SHADER_RESOURCE" },
				{ "1024", "COPY_DEST" },
				{ "2048", "COPY_SOURCE" }
			};
			return kBarriers;
		}

		const std::vector<Choice>& DlssPresetChoices()
		{
			static const std::vector<Choice> kPresets = {
				{ "auto", "Default" },
				{ "1", "Preset A" }, { "2", "Preset B" }, { "3", "Preset C" },
				{ "4", "Preset D" }, { "5", "Preset E" }, { "6", "Preset F" },
				{ "7", "Preset G" }, { "10", "Preset J" }, { "11", "Preset K" },
				{ "12", "Preset L" }, { "13", "Preset M" }
			};
			return kPresets;
		}

		bool IsAgilityOn()
		{
			if (OptiScalerIni::IsLoaded()) {
				if (const auto* e = OptiScalerIni::Find("FSR", "FsrAgilitySDKUpgrade")) {
					const auto v = LowerStr(e->originalValue);
					return v == "true" || v == "1";
				}
				return false;
			}
			return OptiScalerBridge::IsAgilityUpgradeEnabled();
		}

		void SyncPendingFromIni()
		{
			g_pendingDx12Upscaler = LowerStr(RawVal("Upscalers", "Dx12Upscaler"));
			if (g_pendingDx12Upscaler.empty())
				g_pendingDx12Upscaler = "auto";
			g_pendingUpscalerIndex = LowerStr(RawVal("FSR", "UpscalerIndex"));
			if (g_pendingUpscalerIndex.empty())
				g_pendingUpscalerIndex = "auto";
			g_pendingDownscaler = LowerStr(RawVal("OutputScaling", "Downscaler"));
			if (g_pendingDownscaler.empty())
				g_pendingDownscaler = "auto";
			g_pendingFpsLimit = ReadFloat("Framerate", "FramerateLimit", 0.0f);
			g_pendingInitialized = true;
		}
	}

	LayoutScale ComputeLayoutScale(float a_viewportW, float a_viewportH)
	{
		const float vpW = a_viewportW > 100.0f ? a_viewportW : 1920.0f;
		const float vpH = a_viewportH > 100.0f ? a_viewportH : 1080.0f;
		const float iniScale = ReadFloat("Menu", "Scale", 1.0f);
		const float clampedIniScale = std::clamp(iniScale, 0.5f, 2.0f);
		const float baseScale = std::min(vpW / 1920.0f, vpH / 1080.0f);

		LayoutScale out;
		out.uiScale = std::clamp(baseScale * clampedIniScale, 0.65f, 2.25f);
		const float targetPx = std::max(11.5f, 14.0f * out.uiScale);
		out.fontFactor = targetPx / 14.0f;
		return out;
	}

	// OptiScaler v0.9.5 ApplyThemeStyle() colour formulas (OptiScaler/menu/menu_common.cpp:1824).
	ScopedTheme::ScopedTheme(float a_viewportW, float a_viewportH, bool a_applyFontScale)
	{
		const auto scale = ComputeLayoutScale(a_viewportW, a_viewportH);
		g_uiScale = scale.uiScale;
		g_fontFactor = scale.fontFactor;
		const float curFontSize = std::max(10.0f, ImGui::GetFontSize());
		const float targetPx = 14.0f * g_fontFactor;
		g_activeFontScale = std::clamp(targetPx / curFontSize, 0.50f, 1.50f);

		const bool lightTheme = ReadBool("Menu", "LightTheme", false);
		prevLightTheme = g_activeLightTheme;
		g_activeLightTheme = lightTheme;

		auto Clamp01 = [](float v) { return std::max(0.0f, std::min(v, 1.0f)); };
		auto Mix = [](const ImVec4& a, const ImVec4& b, float t, float alpha = 1.0f) {
			return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, alpha);
		};
		auto Luminance = [](const ImVec4& c) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; };
		auto Saturate = [&](const ImVec4& color, float amount) {
			const float lum = Luminance(color);
			return ImVec4(Clamp01(lum + (color.x - lum) * amount), Clamp01(lum + (color.y - lum) * amount),
				Clamp01(lum + (color.z - lum) * amount), color.w);
		};

		const ImVec4 accent(
			ReadFloat("Menu", "AccentColorR", 0.00f),
			ReadFloat("Menu", "AccentColorG", 0.40f),
			ReadFloat("Menu", "AccentColorB", 0.77f),
			1.0f);
		const ImVec4 bgAccent(
			ReadFloat("Menu", "BGColorR", 0.00f),
			ReadFloat("Menu", "BGColorG", 0.00f),
			ReadFloat("Menu", "BGColorB", 0.00f),
			1.0f);
		const float bgAlpha = ReadFloat("Menu", "BGColorA", 0.99f);
		const float minAlpha = bgAlpha >= 0.5f ? bgAlpha : 0.5f;

		const ImVec4 bgDark = lightTheme ? ImVec4(0.80f, 0.82f, 0.86f, 1.00f) : ImVec4(0.09f, 0.09f, 0.10f, 1.00f);
		const ImVec4 bgMid = lightTheme ? ImVec4(0.89f, 0.91f, 0.95f, 1.00f) : ImVec4(0.11f, 0.11f, 0.12f, 1.00f);
		const ImVec4 bgLight = lightTheme ? ImVec4(0.96f, 0.97f, 0.99f, 1.00f) : ImVec4(0.14f, 0.14f, 0.15f, 1.00f);

		const ImVec4 textPrimary = lightTheme ? ImVec4(0.05f, 0.06f, 0.08f, 1.00f) : ImVec4(0.90f, 0.93f, 0.95f, 1.00f);
		const ImVec4 textDim = lightTheme ? ImVec4(0.22f, 0.25f, 0.31f, 1.00f) : ImVec4(0.54f, 0.58f, 0.62f, 1.00f);

		const ImVec4 borderCol = lightTheme ? ImVec4(0.35f, 0.40f, 0.50f, 1.00f) : ImVec4(0.24f, 0.24f, 0.26f, 1.00f);
		const ImVec4 dimBg = lightTheme ? ImVec4(0.30f, 0.33f, 0.38f, 0.20f) : ImVec4(0.09f, 0.10f, 0.13f, 0.20f);
		const ImVec4 modalDimBg = lightTheme ? ImVec4(0.22f, 0.24f, 0.28f, 0.55f) : ImVec4(0.04f, 0.04f, 0.07f, 0.55f);

		auto BgTint = [&](const ImVec4& base, float strength = 1.0f, float alpha = 1.0f) {
			const float t = lightTheme ? (0.180f * strength) : (0.120f * strength);
			return Mix(base, bgAccent, t, alpha);
		};
		auto AccentSoft = [&](float alpha = 1.0f) {
			return lightTheme ? Mix(bgLight, accent, 0.14f, alpha) : Mix(bgDark, accent, 0.32f, alpha);
		};
		auto AccentMed = [&](float alpha = 1.0f) {
			return lightTheme ? Mix(bgLight, accent, 0.42f, alpha) : Mix(bgDark, accent, 0.55f, alpha);
		};
		auto AccentStrong = [&](float alpha = 1.0f) { return ImVec4(accent.x, accent.y, accent.z, alpha); };

		const ImVec4 bgTitle = AccentSoft();

		auto SurfaceHover = [&](float alpha = 1.0f) {
			return lightTheme ? Mix(bgLight, accent, 0.12f, alpha) : Mix(bgLight, accent, 0.18f, alpha);
		};
		auto SurfaceActive = [&](float alpha = 1.0f) {
			return lightTheme ? Mix(bgLight, accent, 0.20f, alpha) : Mix(bgLight, accent, 0.28f, alpha);
		};
		auto TitleActive = [&](float alpha = 1.0f) {
			return lightTheme ? Mix(bgTitle, accent, 0.18f, alpha) : Mix(bgTitle, accent, 0.16f, alpha);
		};
		auto PlotAccent = [&](float alpha = 1.0f) {
			if (lightTheme)
				return Mix(accent, ImVec4(0.00f, 0.00f, 0.00f, 1.00f), 0.20f, alpha);
			return Mix(accent, ImVec4(1.00f, 1.00f, 1.00f, 1.00f), 0.35f, alpha);
		};
		auto PlotAccentHovered = [&](float alpha = 1.0f) {
			if (lightTheme)
				return Mix(PlotAccent(alpha), ImVec4(0.00f, 0.00f, 0.00f, 1.00f), 0.15f, alpha);
			return Mix(PlotAccent(alpha), ImVec4(1.00f, 1.00f, 1.00f, 1.00f), 0.25f, alpha);
		};
		auto AccentReadable = [&](float alpha = 1.0f) {
			ImVec4 a = Saturate(accent, lightTheme ? 1.35f : 1.25f);
			const float lum = Luminance(a);
			if (lightTheme && lum > 0.72f)
				a = Mix(a, ImVec4(0.0f, 0.0f, 0.0f, 1.0f), 0.35f, 1.0f);
			if (!lightTheme && lum < 0.25f)
				a = Mix(a, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.30f, 1.0f);
			return ImVec4(a.x, a.y, a.z, alpha);
		};

		auto pushCol = [&](ImGuiCol idx, const ImVec4& col) {
			ImGui::PushStyleColor(idx, col);
			++pushedColors;
		};
		auto pushVarF = [&](ImGuiStyleVar idx, float v) {
			ImGui::PushStyleVar(idx, v);
			++pushedVars;
		};
		auto pushVarV = [&](ImGuiStyleVar idx, ImVec2 v) {
			ImGui::PushStyleVar(idx, v);
			++pushedVars;
		};

		const ImVec4 windowBg = BgTint(bgDark, 1.00f, bgAlpha);
		g_activeWindowBg = windowBg;

		pushCol(ImGuiCol_Text, textPrimary);
		pushCol(ImGuiCol_TextDisabled, textDim);

		pushCol(ImGuiCol_WindowBg, windowBg);
		pushCol(ImGuiCol_ChildBg, BgTint(bgMid, 1.10f, minAlpha + 0.1f));
		pushCol(ImGuiCol_PopupBg,
			lightTheme ? BgTint(bgLight, 0.90f) : BgTint(ImVec4(0.09f, 0.10f, 0.13f, 0.97f), 0.90f, 0.97f));
		pushCol(ImGuiCol_MenuBarBg, BgTint(bgDark, 0.85f));
		pushCol(ImGuiCol_DockingEmptyBg, BgTint(bgDark, 0.75f));

		pushCol(ImGuiCol_Border, borderCol);
		pushCol(ImGuiCol_BorderShadow, ImVec4(0.00f, 0.00f, 0.00f, 0.00f));

		pushCol(ImGuiCol_FrameBg, BgTint(bgLight, 0.50f, minAlpha + 0.15f));
		pushCol(ImGuiCol_FrameBgHovered, SurfaceHover());
		pushCol(ImGuiCol_FrameBgActive, SurfaceActive());

		pushCol(ImGuiCol_TitleBg, BgTint(bgTitle, 0.40f));
		pushCol(ImGuiCol_TitleBgActive, TitleActive());
		pushCol(ImGuiCol_TitleBgCollapsed, ImVec4(bgTitle.x, bgTitle.y, bgTitle.z, 0.75f));

		pushCol(ImGuiCol_ScrollbarBg, BgTint(bgDark, 0.60f, minAlpha + 0.2f));
		pushCol(ImGuiCol_ScrollbarGrab, AccentSoft());
		pushCol(ImGuiCol_ScrollbarGrabHovered, AccentMed());
		pushCol(ImGuiCol_ScrollbarGrabActive, AccentStrong());

		pushCol(ImGuiCol_CheckMark, AccentReadable());
		pushCol(ImGuiCol_SliderGrab, AccentMed());
		pushCol(ImGuiCol_SliderGrabActive, AccentReadable());

		pushCol(ImGuiCol_Button, AccentSoft());
		pushCol(ImGuiCol_ButtonHovered, AccentMed());
		pushCol(ImGuiCol_ButtonActive, AccentStrong());

		pushCol(ImGuiCol_Header, AccentSoft(0.90f));
		pushCol(ImGuiCol_HeaderHovered, AccentMed(0.95f));
		pushCol(ImGuiCol_HeaderActive, AccentStrong());

		pushCol(ImGuiCol_Separator, borderCol);
		pushCol(ImGuiCol_SeparatorHovered, AccentMed(0.85f));
		pushCol(ImGuiCol_SeparatorActive, AccentStrong());

		pushCol(ImGuiCol_ResizeGrip, AccentSoft(0.30f));
		pushCol(ImGuiCol_ResizeGripHovered, AccentStrong(0.70f));
		pushCol(ImGuiCol_ResizeGripActive, AccentStrong(0.95f));

		pushCol(ImGuiCol_Tab, AccentSoft());
		pushCol(ImGuiCol_TabHovered, AccentMed());
		pushCol(ImGuiCol_TabActive, AccentSoft());
		pushCol(ImGuiCol_TabUnfocused, BgTint(bgDark, 0.60f));
		pushCol(ImGuiCol_TabUnfocusedActive, AccentSoft(0.75f));

		pushCol(ImGuiCol_DockingPreview, AccentStrong(0.70f));

		pushCol(ImGuiCol_PlotLines, PlotAccent());
		pushCol(ImGuiCol_PlotLinesHovered, PlotAccentHovered());
		pushCol(ImGuiCol_PlotHistogram, PlotAccent(0.85f));
		pushCol(ImGuiCol_PlotHistogramHovered, PlotAccentHovered());

		pushCol(ImGuiCol_TableHeaderBg, BgTint(bgMid, 0.80f, minAlpha + 0.25f));
		pushCol(ImGuiCol_TableBorderStrong, borderCol);
		pushCol(ImGuiCol_TableBorderLight, lightTheme ? ImVec4(0.68f, 0.72f, 0.80f, 1.00f) : AccentSoft());
		pushCol(ImGuiCol_TableRowBg, ImVec4(0.00f, 0.00f, 0.00f, 0.0f));
		pushCol(ImGuiCol_TableRowBgAlt, lightTheme ? ImVec4(0.00f, 0.00f, 0.00f, 0.045f) : ImVec4(1.00f, 1.00f, 1.00f, 0.03f));

		pushCol(ImGuiCol_TextSelectedBg, AccentMed(0.38f));
		pushCol(ImGuiCol_DragDropTarget, AccentStrong(0.90f));
		pushCol(ImGuiCol_NavHighlight, AccentReadable());
		pushCol(ImGuiCol_NavWindowingHighlight, AccentStrong(0.70f));
		pushCol(ImGuiCol_NavWindowingDimBg, dimBg);
		pushCol(ImGuiCol_ModalWindowDimBg, modalDimBg);

		pushVarF(ImGuiStyleVar_WindowRounding, 2.0f);
		pushVarF(ImGuiStyleVar_ChildRounding, 1.0f);
		pushVarF(ImGuiStyleVar_FrameRounding, 2.0f);
		pushVarF(ImGuiStyleVar_PopupRounding, 2.0f);
		pushVarF(ImGuiStyleVar_ScrollbarRounding, 2.0f);
		pushVarF(ImGuiStyleVar_GrabRounding, 2.0f);
		pushVarF(ImGuiStyleVar_TabRounding, 2.0f);
		pushVarF(ImGuiStyleVar_WindowBorderSize, 1.0f);
		pushVarF(ImGuiStyleVar_PopupBorderSize, 1.0f);
		pushVarF(ImGuiStyleVar_FrameBorderSize, lightTheme ? 1.0f : 0.0f);
		pushVarF(ImGuiStyleVar_TabBorderSize, lightTheme ? 1.0f : 0.0f);
		pushVarF(ImGuiStyleVar_ScrollbarSize, 10.0f * g_uiScale);
		pushVarF(ImGuiStyleVar_GrabMinSize, 10.0f * g_uiScale);
		pushVarV(ImGuiStyleVar_FramePadding, ImVec2{ 4.0f * g_uiScale, 3.0f * g_uiScale });
		pushVarV(ImGuiStyleVar_ItemSpacing, ImVec2{ 6.0f * g_uiScale, 4.0f * g_uiScale });
		pushVarV(ImGuiStyleVar_CellPadding, ImVec2{ 6.0f * g_uiScale, 2.0f * g_uiScale });

		if (a_applyFontScale) {
			ImGui::SetWindowFontScale(g_activeFontScale);
			appliedFontScale = true;
		}
	}

	ScopedTheme::~ScopedTheme()
	{
		g_activeLightTheme = prevLightTheme;
		if (appliedFontScale)
			ImGui::SetWindowFontScale(1.0f);
		if (pushedColors > 0)
			ImGui::PopStyleColor(pushedColors);
		if (pushedVars > 0)
			ImGui::PopStyleVar(pushedVars);
	}

	void PollCaptureForFrame(int a_frameCount)
	{
		if (a_frameCount >= 0 && a_frameCount == g_optiLastPollFrame)
			return;
		g_optiLastPollFrame = a_frameCount;

		const bool uiLmbActive = ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left);
		const bool uiRmbActive = ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseReleased(ImGuiMouseButton_Right);
		const bool uiEscActive = ImGui::IsKeyDown(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);

		if (!g_optiSwallowMouseFresh) {
			if ((g_optiSwallowMouseMask & 1u) && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !uiLmbActive)
				g_optiSwallowMouseMask &= ~1u;
			if ((g_optiSwallowMouseMask & 2u) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) && !uiRmbActive)
				g_optiSwallowMouseMask &= ~2u;
		}
		g_optiSwallowMouseFresh = false;

		if (!g_optiSwallowEscFresh) {
			if (g_optiSwallowEsc && !(GetAsyncKeyState(VK_ESCAPE) & 0x8000) && !uiEscActive)
				g_optiSwallowEsc = false;
		}
		g_optiSwallowEscFresh = false;

		const std::uint64_t nowMs = GetTickCount64();
		bool notifyTransition = false;
		int hit = 0;
		std::string capturedKeybind;
		bool capturedDirectDisk = false;
		int capturedFullEditorIdx = -1;
		{
			std::lock_guard lock(g_captureMutex);
			if (CancelIfMenuClosedOrTimedOutLocked(a_frameCount, nowMs)) {
				notifyTransition = true;
			} else if (IsCapturingKeyLocked()) {
				g_lastCaptureDrawMs = nowMs;
				if (a_frameCount >= 0)
					g_lastCaptureFrame = a_frameCount;

				for (auto it = g_optiCaptureIgnoreUntilUp.begin(); it != g_optiCaptureIgnoreUntilUp.end();) {
					if ((GetAsyncKeyState(*it) & 0x8000) == 0)
						it = g_optiCaptureIgnoreUntilUp.erase(it);
					else
						++it;
				}

				const bool escDown = ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) && !g_optiCaptureIgnoreUntilUp.contains(VK_ESCAPE);
				const bool lmbDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) && !g_optiCaptureIgnoreUntilUp.contains(VK_LBUTTON);
				const bool rmbDown = ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) && !g_optiCaptureIgnoreUntilUp.contains(VK_RBUTTON);
				if (escDown || lmbDown || rmbDown) {
					CancelOptiKeyCaptureLocked();
					if (escDown) {
						g_optiSwallowEsc = true;
						g_optiSwallowEscFresh = true;
					}
					if (lmbDown) {
						g_optiSwallowMouseMask |= 1u;
						g_optiSwallowMouseFresh = true;
					}
					if (rmbDown) {
						g_optiSwallowMouseMask |= 2u;
						g_optiSwallowMouseFresh = true;
					}
					notifyTransition = true;
				} else {
					hit = PollPressedVk();
					if (hit != 0) {
						capturedKeybind = g_capturingKeybind;
						capturedDirectDisk = g_capturingDirectDisk;
						capturedFullEditorIdx = g_fullEditorCapturingIdx;
						CancelOptiKeyCaptureLocked();
						notifyTransition = true;
					}
				}
			}
		}

		if (hit != 0) {
			if (!capturedKeybind.empty()) {
				if (capturedKeybind == "ShortcutKey") {
					ApplyOptiShortcutKey(hit, capturedDirectDisk);
				} else {
					OptiScalerIni::SetValue("Menu", capturedKeybind, hit < 0 ? "-1" : OptiScalerIni::FormatVkValue(hit));
				}
			} else if (capturedFullEditorIdx >= 0) {
				auto& entries = OptiScalerIni::Entries();
				if (static_cast<std::size_t>(capturedFullEditorIdx) < entries.size()) {
					auto& e = entries[static_cast<std::size_t>(capturedFullEditorIdx)];
					if (e.sectionLower == "menu" && e.keyLower == "shortcutkey")
						ApplyOptiShortcutKey(hit, false);
					else
						e.value = (hit < 0) ? "-1" : OptiScalerIni::FormatVkValue(hit);
				}
			}
		}
		if (notifyTransition)
			Hotkeys::NotifyMenuTransition();
	}

	bool IsSwallowingMouse()
	{
		return g_optiSwallowMouseMask != 0;
	}

	bool IsSwallowingEscape()
	{
		return g_optiSwallowEsc;
	}

	bool IsOptiOwnMenuEnabled()
	{
		return CurrentOptiMenuVk() >= 0;
	}

	int CurrentOptiMenuVk()
	{
		if (OptiScalerIni::IsLoaded())
			return OptiScalerIni::ParseVkValue(RawVal("Menu", "ShortcutKey"), VK_INSERT);
		return OptiScalerBridge::StartupShortcutKeyVk();
	}

	bool IsCapturingKey()
	{
		bool cancelled = false;
		bool active = false;
		{
			std::lock_guard lock(g_captureMutex);
			if (CancelIfMenuClosedOrTimedOutLocked(-1, GetTickCount64()))
				cancelled = true;
			active = IsCapturingKeyLocked();
		}
		if (cancelled)
			Hotkeys::NotifyMenuTransition();
		return active;
	}

	void CancelCapture()
	{
		bool wasCapturing = false;
		{
			std::lock_guard lock(g_captureMutex);
			wasCapturing = CancelOptiKeyCaptureLocked();
		}
		if (wasCapturing)
			Hotkeys::NotifyMenuTransition();
	}

	void RenderOptiMenuHotkeyRow()
	{
		const bool ownMenuOn = IsOptiOwnMenuEnabled();
		const int optiVk = CurrentOptiMenuVk();
		PollCaptureForFrame(ImGui::GetFrameCount());
		const bool capturing = IsCapturingNamedKey("ShortcutKey", true);
		const bool swallowMouse = Hotkeys::IsSwallowingMouse() || IsSwallowingMouse();

		ImGui::PushID("optiOwnMenuHkRow");
		ImGui::TextUnformatted("OptiScaler's own menu:");
		ImGui::SameLine();
		ImGui::BeginDisabled(!ownMenuOn);
		if (!ownMenuOn) {
			ImGui::TextColored(StatusGrey(), "Off");
		} else {
			ImGui::TextColored(kGreen, "%s", OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(optiVk)).c_str());
		}
		ImGui::SameLine();
		if (ImGui::Button(capturing ? "Press key... (Esc)##optiHkCap" : "Rebind##optiHkReb")) {
			if (capturing)
				CancelOptiKeyCapture();
			else
				BeginOptiKeyCapture("ShortcutKey", true, -1);
		}
		ImGui::EndDisabled();
		if (OptiScalerIni::DiffersFromStartup("Menu", "ShortcutKey")) {
			ImGui::SameLine();
			ImGui::TextColored(kYellow, "[restart]");
		}
		const std::uint64_t nowMs = GetTickCount64();
		if (!g_hotkeyCollisionMsg.empty() && g_hotkeyCollisionMs != 0 && (nowMs - g_hotkeyCollisionMs) >= kClashAutoClearMs) {
			g_hotkeyCollisionMsg.clear();
			g_hotkeyCollisionMs = 0;
		}
		if (!swallowMouse && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) &&
		    !g_hotkeyCollisionMsg.empty() && (nowMs - g_hotkeyCollisionMs) > 250) {
			g_hotkeyCollisionMsg.clear();
			g_hotkeyCollisionMs = 0;
		}

		if (!g_hotkeyCollisionMsg.empty())
			ImGui::TextColored(kRed, "%s", g_hotkeyCollisionMsg.c_str());
		ImGui::PopID();
	}

	void RenderBody(const StatusView& a_st, bool a_standaloneWindow, bool* a_requestClose)
	{
		auto& s = Config::Get();
		const int frame = ImGui::GetFrameCount();
		std::uint32_t uiMouseMask = 0;
		if (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left))
			uiMouseMask |= 1u;
		if (ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseReleased(ImGuiMouseButton_Right))
			uiMouseMask |= 2u;
		const bool uiEscActive = ImGui::IsKeyDown(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);

		PollCaptureForFrame(frame);
		Hotkeys::PollCapture(frame, uiMouseMask, uiEscActive);

		const bool swallowMouse = Hotkeys::IsSwallowingMouse() || IsSwallowingMouse();
		if (swallowMouse)
			ImGui::ClearActiveID();

		const std::uint64_t nowMs = GetTickCount64();

		// Auto-clear hotkey clash messages on timeout (4.5s) or next UI click/interaction.
		if (!g_hotkeyCollisionMsg.empty() && g_hotkeyCollisionMs != 0 && (nowMs - g_hotkeyCollisionMs) >= kClashAutoClearMs) {
			g_hotkeyCollisionMsg.clear();
			g_hotkeyCollisionMs = 0;
		}
		if (!swallowMouse && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
			if (!g_hotkeyCollisionMsg.empty() && (nowMs - g_hotkeyCollisionMs) > 250) {
				g_hotkeyCollisionMsg.clear();
				g_hotkeyCollisionMs = 0;
			}
			Hotkeys::ClearCaptureError();
		}

		// Scale from the actual ImGui draw viewport size (not full monitor height).
		ImVec2 vpSize{ 1920.0f, 1080.0f };
		if (auto* vp = ImGui::GetMainViewport(); vp && vp->Size.x > 100.0f && vp->Size.y > 100.0f) {
			vpSize = vp->Size;
		} else if (auto* io = ImGui::GetIO(); io && io->DisplaySize.x > 100.0f && io->DisplaySize.y > 100.0f) {
			vpSize = io->DisplaySize;
		} else if (a_st.dw > 0 && a_st.dh > 0) {
			vpSize = ImVec2{ static_cast<float>(a_st.dw), static_cast<float>(a_st.dh) };
		}

		// For the standalone window, ScopedTheme was already applied before ImGui::Begin.
		// For the SMF tab, apply ScopedTheme only around the OptiScaler content inside a themed canvas child.
		std::optional<ScopedTheme> tabTheme;
		std::optional<ScopedEndChild> tabChildGuard;
		if (!a_standaloneWindow) {
			tabTheme.emplace(vpSize.x, vpSize.y, false);
			ImGui::PushStyleColor(ImGuiCol_ChildBg, g_activeWindowBg);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{ 8.0f * g_uiScale, 6.0f * g_uiScale });
			const bool childVisible = ImGui::BeginChild("##optiTabCanvas", ImVec2{ 0.0f, 0.0f }, ImGuiChildFlags_AutoResizeY);
			ImGui::PopStyleVar();
			ImGui::PopStyleColor();
			tabChildGuard.emplace();
			if (!childVisible)
				return;
		}

		ScopedFontScale fontScaleGuard(g_activeFontScale);
		ScopedDisabled swallowGuard(a_standaloneWindow && swallowMouse);

		if (!g_pendingInitialized && OptiScalerIni::IsLoaded())
			SyncPendingFromIni();

		// Standalone window keyboard close (Escape when not capturing, not swallowing Escape from a cancel, and not typing).
		if (a_standaloneWindow && a_requestClose && !IsCapturingKey() && !Hotkeys::IsCapturing() &&
		    !Hotkeys::IsSwallowingEscape() && !IsSwallowingEscape() && !ImGui::IsAnyItemActive()) {
			if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
				*a_requestClose = true;
			}
		}

		// =========================================================================
		// TOP STRIP (3 lines, matching _default.png and _expanded.png)
		// =========================================================================
		{
			// Line 1: Enable OptiScaler | Keep OptiScaler's own menu too (?) | Status | [Apply Skyrim Safe Defaults] [Reload]
			bool enableOpti = s.optiScaler.load();
			if (ImGui::Checkbox("Enable OptiScaler##optiEnTop", &enableOpti)) {
				s.optiScaler = enableOpti;
				Config::MarkDirty();
			}
			ShowScaledTooltip("Loads Data\\OptiScaler\\OptiScaler.asi and hands off upscaling & frame generation to OptiScaler (restart required).");

			SameLineIfFits(CalcCheckboxW("Keep OptiScaler's own menu too", true), 12.0f * g_uiScale);
			bool keepOwn = IsOptiOwnMenuEnabled();
			ImGui::BeginDisabled(!OptiScalerIni::IsLoaded());
			if (ImGui::Checkbox("Keep OptiScaler's own menu too##optiKeepOwn", &keepOwn)) {
				if (!keepOwn) {
					const int prevVk = CurrentOptiMenuVk();
					if (prevVk > 0) {
						s.optiScalerLastShortcutKey = prevVk;
						Config::MarkDirty();
					}
					ApplyOptiShortcutKey(-1, true);
				} else {
					int restoreVk = s.optiScalerLastShortcutKey.load();
					if (restoreVk <= 0 || Config::HotkeyContainsVk(s.openOptiScalerWindow, restoreVk))
						restoreVk = VK_HOME;
					if (Config::HotkeyContainsVk(s.openOptiScalerWindow, restoreVk))
						restoreVk = VK_F8;
					ApplyOptiShortcutKey(restoreVk, true);
				}
			}
			ImGui::EndDisabled();
			HelpMarker("OptiScaler's own menu applies many settings instantly. Ours needs a restart. Turn this off to use only ours.\nChanges only [Menu] ShortcutKey (never sets OverlayMenu=false).");

			const bool toggledRestart = (s.optiScaler.load() != Config::Startup().optiScaler);
			std::string statusText;
			ImVec4 statusColor = StatusGrey();
			if (toggledRestart) {
				const char* nowWho = a_st.optiScalerLoaded ? "OptiScaler" : "Slop";
				const char* nextWho = s.optiScaler.load() ? "OptiScaler" : "Slop";
				statusText = std::format("In charge now: {} | After restart: {}", nowWho, nextWho);
				statusColor = StatusYellow();
			} else if (a_st.optiScalerAmdFgDirectWarn) {
				statusText = "Warning: AMD FG running directly (OptiScaler not in FG path)";
				statusColor = StatusYellow();
			} else if (a_st.optiScalerLoaded && a_st.optiScalerState == Config::OptiScalerState::kOk) {
				statusText = "OptiScaler is in charge";
				statusColor = StatusGreen();
			} else if (a_st.optiScalerLoaded) {
				statusText = a_st.optiScalerStatus;
				statusColor = StatusYellow();
			} else {
				statusText = std::format("Slop is in charge ({})", a_st.optiScalerStatus);
				statusColor = StatusGrey();
			}
			SameLineIfFits(CalcTextW(statusText.c_str()) + 4.0f * g_uiScale, 12.0f * g_uiScale);
			ImGui::TextColored(statusColor, "%s", statusText.c_str());

			// Right-aligned buttons: Apply Skyrim Safe Defaults + Reload (wraps cleanly onto next row if narrow)
			if (OptiScalerIni::IsLoaded()) {
				const float btnsW = CalcButtonW("Apply Skyrim Safe Defaults") + 6.0f * g_uiScale + CalcButtonW("Reload");
				ImGui::SameLine(0.0f, 12.0f * g_uiScale);
				ImVec2 rem{};
				ImGui::GetContentRegionAvail(&rem);
				if (rem.x >= btnsW) {
					ImGui::SameLine(ImGui::GetCursorPosX() + (rem.x - btnsW));
				} else {
					ImGui::NewLine();
				}

				if (ImGui::Button("Apply Skyrim Safe Defaults##optiSafeBtn")) {
					OptiScalerIni::ApplySkyrimDefaults(a_st.vendor);
					SyncPendingFromIni();
					g_statusMsg = "Applied Skyrim Safe Defaults. Click Save Settings, then restart Skyrim.";
					g_statusIsErr = false;
				}
				ShowScaledTooltip(
					"Sets Skyrim-safe defaults:\n"
					"  [Upscalers] Dx12Upscaler=fsr31 (AMD/Intel; left unchanged on NVIDIA or unknown GPU)\n"
					"  [FrameGen] Enabled=true, FGInput=fsrfg, FGOutput=fsrfg\n"
					"  [FSRFG] FramePacingTuning=false\n"
					"  [FSR] FsrAgilitySDKUpgrade=false\n"
					"  [Menu] OverlayMenu=true\n"
					"  [Hotfix] ManualInputPolling=true\n"
					"  [Log] LogToFile=true, LogLevel=2");

				ImGui::SameLine(0.0f, 6.0f * g_uiScale);
				if (ImGui::Button("Reload##optiReloadBtn")) {
					OptiScalerIni::Load();
					SyncPendingFromIni();
					g_externalConflict = false;
					CancelOptiKeyCapture();
					g_statusMsg = "Reloaded OptiScaler.ini from disk.";
					g_statusIsErr = false;
				}
				ShowScaledTooltip(std::format("Reload from disk:\n{}", OptiScalerIni::ResolvedPath()).c_str());
			}

			// Line 2: Hotkeys ("This window: [Insert]"  "OptiScaler's own menu: [Home] restart") + inline status
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted("This window:");
			ImGui::SameLine();
			const bool capWin = Hotkeys::IsCapturing();
			const std::string winKeyLabel = capWin ? "Press key... (Esc)" : Config::HotkeyName(s.openOptiScalerWindow);
			if (ImGui::Button(std::format("{}##optiWinHk", winKeyLabel).c_str())) {
				Hotkeys::ClearCaptureError();
				Hotkeys::BeginCapture(&s.openOptiScalerWindow);
			}
			ShowScaledTooltip("Click to rebind Slop's standalone OptiScaler window hotkey (1 or 2 keys, applies immediately).");

			const bool ownOn = IsOptiOwnMenuEnabled();
			const int optiVk = CurrentOptiMenuVk();
			const bool capOpti = (g_capturingKeybind == "ShortcutKey");
			const std::string optiKeyLabel = !ownOn ? "Off"
			                                        : (capOpti ? "Press key... (Esc)" : OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(optiVk)));
			const float optiHkGroupW = CalcTextW("OptiScaler's own menu:") + 6.0f * g_uiScale + CalcButtonW(optiKeyLabel.c_str()) +
			                           (OptiScalerIni::DiffersFromStartup("Menu", "ShortcutKey") ? (6.0f * g_uiScale + CalcTextW("restart")) : 0.0f);
			SameLineIfFits(optiHkGroupW, 14.0f * g_uiScale);
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted("OptiScaler's own menu:");
			ImGui::SameLine();
			ImGui::BeginDisabled(!OptiScalerIni::IsLoaded() || !ownOn);
			if (ImGui::Button(std::format("{}##optiMenuHk", optiKeyLabel).c_str())) {
				if (capOpti)
					CancelOptiKeyCapture();
				else
					BeginOptiKeyCapture("ShortcutKey", true, -1);
			}
			ImGui::EndDisabled();
			ShowScaledTooltip("Single key for OptiScaler's own overlay ([Menu] ShortcutKey). Restart Skyrim to apply.");
			if (OptiScalerIni::DiffersFromStartup("Menu", "ShortcutKey")) {
				ImGui::SameLine(0.0f, 6.0f * g_uiScale);
				ImGui::TextColored(StatusYellow(), "restart");
			}

			// If in tab and startup key still collides with OptiScaler's startup key, offer a button to open standalone window.
			const int startupOptiVk = OptiScalerBridge::StartupShortcutKeyVk();
			const bool startupCollision = a_st.optiScalerLoaded && startupOptiVk > 0 && Config::HotkeyContainsVk(s.openOptiScalerWindow, startupOptiVk);
			if (!a_standaloneWindow && a_st.optiScalerLoaded && startupCollision) {
				SameLineIfFits(CalcButtonW("Open Window"), 12.0f * g_uiScale);
				if (ImGui::SmallButton("Open Window##optiOpenWinFallback"))
					Menu::OpenOptiScalerWindow();
				ShowScaledTooltip("OptiScaler still owns this hotkey until restart; use this button to open the standalone window now.");
			}

			// Line 3: One message at a time (clash / error / external change / same-key / Agility / dual INI / unsaved / status / saved)
			const bool sameKeyNow = ownOn && optiVk > 0 && Config::HotkeyContainsVk(s.openOptiScalerWindow, optiVk);
			const std::string hkErr = Hotkeys::LastCaptureError();
			const bool iniDirty = OptiScalerIni::IsLoaded() && OptiScalerIni::IsDirty();
			if (!g_hotkeyCollisionMsg.empty()) {
				ImGui::TextColored(StatusRed(), "%s", g_hotkeyCollisionMsg.c_str());
			} else if (!hkErr.empty()) {
				ImGui::TextColored(StatusRed(), "%s", hkErr.c_str());
			} else if (g_externalConflict) {
				ImGui::TextColored(StatusYellow(), "OptiScaler.ini changed on disk.");
				ImGui::SameLine();
				if (ImGui::SmallButton("Overwrite##optiOver")) {
					if (OptiScalerIni::Save(true) == OptiScalerIni::SaveResult::kOk) {
						g_externalConflict = false;
						g_statusMsg.clear();
						g_statusIsErr = false;
					} else {
						g_statusMsg = OptiScalerIni::LastError();
						g_statusIsErr = true;
					}
				}
				ImGui::SameLine();
				if (ImGui::SmallButton("Discard##optiDisc")) {
					OptiScalerIni::Load();
					SyncPendingFromIni();
					g_externalConflict = false;
					g_statusMsg = "Reloaded external OptiScaler.ini.";
					g_statusIsErr = false;
				}
			} else if (sameKeyNow) {
				const std::string kname = OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(optiVk));
				ImGui::TextColored(StatusYellow(), "Both menus open with %s.", kname.c_str());
				ImGui::SameLine();
				if (ImGui::SmallButton("Use Home for OptiScaler's menu##optiUseHome")) {
					ApplyOptiShortcutKey(VK_HOME, true);
				}
			} else if ((s.optiScaler.load() || a_st.optiScalerLoaded) && IsAgilityOn()) {
				ImGui::TextColored(StatusYellow(), "Agility SDK Upgrade is on. It can stop D3D12 from starting in Skyrim. Set it to false, save and restart.");
			} else if (a_st.optiScalerFromGameFolder) {
				ImGui::TextColored(StatusYellow(), "Note: OptiScaler is loaded from the game folder. This UI edits Data\\OptiScaler\\OptiScaler.ini.");
			} else if (OptiScalerIni::HasDualIni()) {
				ImGui::TextColored(StatusYellow(), "Warning: two OptiScaler.ini files found (Data\\OptiScaler and game root) - edits may not apply.");
			} else if (g_statusIsErr && !g_statusMsg.empty()) {
				ImGui::TextColored(StatusRed(), "%s", g_statusMsg.c_str());
			} else if (iniDirty) {
				// Strict priority: unsaved edits always replace "Saved".
				ImGui::TextColored(StatusYellow(), "Unsaved changes: save, then restart Skyrim.");
			} else if (!g_statusMsg.empty()) {
				ImGui::TextColored(StatusYellow(), "%s", g_statusMsg.c_str());
			} else if (OptiScalerIni::SavedThisSession()) {
				ImGui::TextColored(StatusYellow(), "Saved. Restart Skyrim to apply. Don't save in OptiScaler's own menu before that, or these changes are overwritten.");
			}
		}

		// If INI not found, show the not-found screen and stop.
		if (!OptiScalerIni::IsLoaded()) {
			ImGui::Separator();
			ImGui::TextColored(StatusGrey(), "INI: %s", OptiScalerIni::ResolvedPath().c_str());
			ImGui::TextColored(StatusYellow(), "%s", OptiScalerIni::LastError().c_str());
			ImGui::TextWrapped("Place OptiScaler files in Data\\OptiScaler\\ (rename OptiScaler.dll to OptiScaler.asi) and click Reload.");
			if (ImGui::Button("Reload OptiScaler.ini")) {
				if (OptiScalerIni::Load())
					SyncPendingFromIni();
				g_externalConflict = false;
				g_statusMsg.clear();
			}
			return;
		}

		ImGui::Separator();

		// Determine active selections for Section 7 visibility rules (updates immediately on edit).
		const std::string dx12UpRaw = LowerStr(RawVal("Upscalers", "Dx12Upscaler"));
		const std::string dx12Up = (dx12UpRaw.empty() || dx12UpRaw == "auto") ? "xess" : dx12UpRaw;
		const bool isXess = (dx12Up == "xess");
		const bool isFsr31 = (dx12Up == "fsr31");
		const bool isFsrAny = isFsr31 || (dx12Up == "fsr22") || (dx12Up == "fsr21");
		const bool isDlss = (dx12Up == "dlss");
		const int upIdx = ReadInt("FSR", "UpscalerIndex", 0);
		const bool isFsr4Selected = isFsr31 && (upIdx == 0);
		const bool isFsr31Selected = isFsr31 && (upIdx == 1);

		const std::string fgInRaw = LowerStr(RawVal("FrameGen", "FGInput"));
		const std::string fgIn = (fgInRaw.empty() || fgInRaw == "auto") ? "nofg" : fgInRaw;
		const std::string fgOutRaw = LowerStr(RawVal("FrameGen", "FGOutput"));
		const std::string fgOut = (fgOutRaw.empty() || fgOutRaw == "auto") ? "nofg" : fgOutRaw;

		const bool extLimits = ReadBool("Menu", "ExtendedLimits", false);

		// =========================================================================
		// MAIN OPTISCALER LAYOUT (2-column when wide enough, 1-column on small viewports)
		// =========================================================================
		ImVec2 mainAvail{};
		ImGui::GetContentRegionAvail(&mainAvail);
		const bool twoCols = (mainAvail.x >= 940.0f * g_fontFactor);
		const bool tableOpen = twoCols && ImGui::BeginTable("##optiMainCols", 2, ImGuiTableFlags_SizingStretchSame);
		if (!twoCols || tableOpen) {
			if (tableOpen) {
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
			}

			// ---- Upscalers ----
			ImGui::SeparatorText("Upscalers");
			if (!a_st.gpu.empty())
				ImGui::TextUnformatted(a_st.gpu.c_str());
			{
				const char* upName = isDlss ? "DLSS" : (isXess ? "XeSS" : (isFsr4Selected ? "FSR 4" : "FSR 3.X"));
				const bool spoofOn = ReadBool("Spoofing", "Dxgi", true);
				ImGui::Text("D3D12 | %s | Input: FSR3.X | Spoof: %s", upName, spoofOn ? "On" : "Off");
			}
			{
				static const std::vector<Choice> kDx12Choices = {
					{ "auto", "Auto (XeSS)" },
					{ "fsr31", "FSR 3.X/4" },
					{ "xess", "XeSS" },
					{ "dlss", "DLSS" },
					{ "fsr22", "FSR 2.2" },
					{ "fsr21", "FSR 2.1" }
				};
				const char* prev = g_pendingDx12Upscaler.c_str();
				for (const auto& c : kDx12Choices) {
					if (LowerStr(c.value) == g_pendingDx12Upscaler) {
						prev = c.label;
						break;
					}
				}
				ImGui::SetNextItemWidth(150.0f * g_uiScale);
				if (ImGui::BeginCombo("##optiDx12Up", prev)) {
					for (const auto& c : kDx12Choices) {
						if (ImGui::Selectable(c.label, LowerStr(c.value) == g_pendingDx12Upscaler))
							g_pendingDx12Upscaler = c.value;
					}
					ImGui::EndCombo();
				}
				if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
					g_pendingDx12Upscaler = "auto";
					OptiScalerIni::SetValue("Upscalers", "Dx12Upscaler", "auto");
				}
				ImGui::SameLine();
				if (ImGui::Button("Change Upscaler##optiChgUp")) {
					OptiScalerIni::SetValue("Upscalers", "Dx12Upscaler", g_pendingDx12Upscaler);
				}
				RestartMarker("Upscalers", "Dx12Upscaler");
			}
			if (isFsrAny) {
				OptiCheckbox("FSR", "UseReactiveMaskForTransparency", "Use Reactive Mask as Transparency Mask", true,
					"Uses the game's reactive mask as transparency mask for FSR.");
			}

			// ---- Upscaler-specific settings (Section 7) ----
			if (isXess) {
				if (ImGui::CollapsingHeader("XeSS Settings##optiXessSec", ImGuiTreeNodeFlags_DefaultOpen)) {
					ImGui::Indent(16.0f * g_uiScale);
					static const std::vector<Choice> kModels = {
						{ "auto", "Auto (KPSS)" }, { "0", "KPSS" }, { "1", "SPLAT" },
						{ "2", "MODEL_3" }, { "3", "MODEL_4" }, { "4", "MODEL_5" }, { "5", "MODEL_6" }
					};
					OptiCombo("XeSS", "NetworkModel", "Network Models", kModels, "0",
						"Selects Intel XeSS neural network model.");
					ImGui::Unindent(16.0f * g_uiScale);
				}
			} else if (isFsrAny) {
				ImGui::SeparatorText("FFX Settings");
				// FFX Upscaler (prefer queried versions where available)
				{
					std::vector<Choice> ffxChoices;
					ffxChoices.push_back({ "auto", "Auto" });
					if (!a_st.versions.empty()) {
						static std::vector<std::string> cachedIdxVals;
						cachedIdxVals.clear();
						for (std::size_t i = 0; i < a_st.versions.size(); ++i)
							cachedIdxVals.push_back(std::to_string(i));
						for (std::size_t i = 0; i < a_st.versions.size(); ++i)
							ffxChoices.push_back({ cachedIdxVals[i].c_str(), a_st.versions[i].c_str() });
					} else {
						ffxChoices.push_back({ "0", "FSR 4" });
						ffxChoices.push_back({ "1", "FSR 3.1.5" });
						ffxChoices.push_back({ "2", "FSR 2.3.4" });
					}
					const char* prev = g_pendingUpscalerIndex.c_str();
					for (const auto& c : ffxChoices) {
						if (LowerStr(c.value) == g_pendingUpscalerIndex) {
							prev = c.label;
							break;
						}
					}
					ImGui::SetNextItemWidth(135.0f * g_uiScale);
					if (ImGui::BeginCombo("FFX Upscaler##optiFfxUp", prev)) {
						for (const auto& c : ffxChoices) {
							if (ImGui::Selectable(c.label, LowerStr(c.value) == g_pendingUpscalerIndex))
								g_pendingUpscalerIndex = c.value;
						}
						ImGui::EndCombo();
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
						g_pendingUpscalerIndex = "auto";
						OptiScalerIni::SetValue("FSR", "UpscalerIndex", "auto");
					}
					HelpMarker("Selects the FidelityFX upscaler backend version.");
					ImGui::SameLine();
					if (ImGui::Button("Change Upscaler##optiChgFfx")) {
						OptiScalerIni::SetValue("FSR", "UpscalerIndex", g_pendingUpscalerIndex);
					}
					RestartMarker("FSR", "UpscalerIndex");
				}

				if (isFsr4Selected) {
					// Input Colour Space (writes 3 keys: FsrNonLinearColorSpace, FsrNonLinearSRGB, FsrNonLinearPQ)
					{
						const bool nl = ReadBool("FSR", "FsrNonLinearColorSpace", false);
						const bool srgb = ReadBool("FSR", "FsrNonLinearSRGB", false);
						const bool pq = ReadBool("FSR", "FsrNonLinearPQ", false);
						int csIdx = 0;
						if (pq) csIdx = 3;
						else if (srgb) csIdx = 2;
						else if (nl) csIdx = 1;
						static const char* const kCsLabels[] = { "Linear (Default)", "Non-Linear", "sRGB", "PQ" };
						const ImGuiStyle* csStyle = ImGui::GetStyle();
						const float csPadX = csStyle ? csStyle->FramePadding.x : (4.0f * g_uiScale);
						const float minCsW = CalcTextW("Linear (Default)") + csPadX * 2.0f + ImGui::GetFrameHeight() + 4.0f;
						ImGui::SetNextItemWidth(std::max(150.0f * g_uiScale, std::ceil(minCsW)));
						if (ImGui::BeginCombo("Input Colour Space##optiFsrCs", kCsLabels[csIdx])) {
							for (int i = 0; i < 4; ++i) {
								if (ImGui::Selectable(kCsLabels[i], i == csIdx)) {
									OptiScalerIni::SetValue("FSR", "FsrNonLinearColorSpace", i == 1 ? "true" : "false");
									OptiScalerIni::SetValue("FSR", "FsrNonLinearSRGB", i == 2 ? "true" : "false");
									OptiScalerIni::SetValue("FSR", "FsrNonLinearPQ", i == 3 ? "true" : "false");
								}
							}
							ImGui::EndCombo();
						}
						if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
							OptiScalerIni::SetValue("FSR", "FsrNonLinearColorSpace", "auto");
							OptiScalerIni::SetValue("FSR", "FsrNonLinearSRGB", "auto");
							OptiScalerIni::SetValue("FSR", "FsrNonLinearPQ", "auto");
						}
						HelpMarker("Input color space flags for FSR 4 (right-click to reset to auto).");
					}

					static const std::vector<Choice> kFsr4Presets = {
						{ "auto", "Default" }, { "0", "Preset 0 (Native AA)" }, { "1", "Preset 1 (Quality)" },
						{ "2", "Preset 2 (Balanced)" }, { "3", "Preset 3 (Performance)" },
						{ "4", "Preset 4 (DRS)" }, { "5", "Preset 5 (Ultra Perf.)" }
					};
					OptiCombo("FSR", "Fsr4Preset", "FSR4 Preset", kFsr4Presets, "auto",
						"Only changes FSR 4's internal model, never the render resolution. Restart to apply from here.");
					ImGui::TextDisabled("Only changes FSR 4's model, not the resolution.");

					static const std::vector<Choice> kFsr4Models = {
						{ "auto", "Auto" }, { "0", "Disabled" }, { "1", "Force INT8" },
						{ "2", "Force INT8 RDNA2" }, { "3", "Force INT8 Lite" }
					};
					OptiCombo("FSR", "Fsr4ForceEnableInt8", "FSR4 Model", kFsr4Models, "0",
						"Selects FSR 4 INT8 model variant.");
				}

				// Upscaler Debug View (+ Fsr4EnableDebugView on FSR 4)
				{
					bool dbg = ReadBool("FSR", "DebugView", false);
					if (ImGui::Checkbox("Upscaler Debug View##optiFsrDbg", &dbg)) {
						OptiScalerIni::SetValue("FSR", "DebugView", dbg ? "true" : "false");
						if (isFsr4Selected)
							OptiScalerIni::SetValue("FSR", "Fsr4EnableDebugView", dbg ? "true" : "false");
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
						OptiScalerIni::SetValue("FSR", "DebugView", "auto");
						if (isFsr4Selected)
							OptiScalerIni::SetValue("FSR", "Fsr4EnableDebugView", "auto");
					}
					HelpMarker("Enables FSR upscaler debug overlay.");
					RestartMarker("FSR", "DebugView");
				}
				if (isFsr4Selected) {
					ImGui::SameLine(0.0f, 12.0f * g_uiScale);
					OptiCheckbox("FSR", "Fsr4EnableWatermark", "Watermark", false, "Displays FSR 4 watermark.");
				}

				if (isFsr31Selected) {
					if (ImGui::CollapsingHeader("FSR 3 Upscaler Manual Tuning##optiFsr3Tune")) {
						ImGui::Indent(16.0f * g_uiScale);
						OptiSliderFloat("FSR", "VelocityFactor", "Velocity Factor", 0.0f, 1.0f, 1.0f, "%.3f", 3);
						OptiSliderFloat("FSR", "ReactiveScale", "Reactive Scale", 0.0f, 2.0f, 1.0f, "%.3f", 3);
						OptiSliderFloat("FSR", "ShadingScale", "Shading Scale", 0.0f, 2.0f, 1.0f, "%.3f", 3);
						OptiSliderFloat("FSR", "AccAddPerFrame", "Acc. Added Per Frame", 0.0f, 1.0f, 0.333f, "%.3f", 3);
						OptiSliderFloat("FSR", "MinDisOccAcc", "Min. Disocclusion Acc.", -1.0f, 1.0f, -0.333f, "%.3f", 3);
						ImGui::Unindent(16.0f * g_uiScale);
					}
				}
			} else if (isDlss) {
				ImGui::SeparatorText("DLSS Settings");
				const bool ovPresets = ReadBool("DLSS", "RenderPresetOverride", false);
				OptiCheckbox("DLSS", "RenderPresetOverride", "Render Presets Override", false,
					"Overrides DLSS render presets per quality level.");
				if (ovPresets) {
					ImGui::Indent(16.0f * g_uiScale);
					const auto& pChoices = DlssPresetChoices();
					OptiCombo("DLSS", "RenderPresetDLAA", "DLAA", pChoices, "auto");
					OptiCombo("DLSS", "RenderPresetUltraQuality", "Ultra Quality", pChoices, "auto");
					OptiCombo("DLSS", "RenderPresetQuality", "Quality", pChoices, "auto");
					OptiCombo("DLSS", "RenderPresetBalanced", "Balanced", pChoices, "auto");
					OptiCombo("DLSS", "RenderPresetPerformance", "Performance", pChoices, "auto");
					OptiCombo("DLSS", "RenderPresetUltraPerformance", "Ultra Performance", pChoices, "auto");
					ImGui::Unindent(16.0f * g_uiScale);
				}
				if (ImGui::CollapsingHeader("Advanced DLSS Settings##optiDlssAdv")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("DLSS", "UseGenericAppIdWithDlss", "Use Generic App Id with DLSS", false,
						"Uses a generic NGX App ID for DLSS.");
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			// ---- Frame Generation ----
			ImGui::SeparatorText("Frame Generation");
			{
				static const std::vector<Choice> kFgInChoices = {
					{ "nofg", "No FG" },
					{ "fsrfg", "FSR 3.1 FG" },
					{ "upscaler", "OptiFG (Upscaler)" },
					{ "dlssg", "DLSSG" },
					{ "nukems", "Nukem's" },
					{ "fsrfg30", "FSR 3.0 FG" }
				};
				static const std::vector<Choice> kFgOutChoices = {
					{ "nofg", "No FG" },
					{ "fsrfg", "FSR FG" },
					{ "xefg", "XeFG" },
					{ "nukems", "Nukem's" }
				};
				OptiCombo("FrameGen", "FGInput", "FG Input", kFgInChoices, "nofg",
					"Frame generation input source (fsrfg recommended for Skyrim).", 120.0f);
				const float fgOutW = ClampItemWidth(120.0f) + 6.0f * g_uiScale + CalcTextW("FG Output") + 4.0f * g_uiScale + CalcTextW("(?)");
				SameLineIfFits(fgOutW, 10.0f * g_uiScale);
				OptiCombo("FrameGen", "FGOutput", "FG Output", kFgOutChoices, "nofg",
					"Frame generation output backend.", 120.0f);

				OptiCheckbox("FrameGen", "DrawUIOverFG", "Draw UI over", false,
					"Draws UI over frame generation output (requires HUD-less + UI texture).");
				const bool drawUiOver = ReadBool("FrameGen", "DrawUIOverFG", false);
				SameLineIfFits(CalcCheckboxW("UI Premult. alpha", true), 10.0f * g_uiScale);
				OptiCheckbox("FrameGen", "UIPremultipliedAlpha", "UI Premult. alpha", true,
					"Sets premultiplied alpha mode for the UI texture.", false, !drawUiOver);
			}

			// ---- Advanced FG Settings (Section 7: fsrfg, fsrfg30, or dlssg) ----
			if (fgIn == "fsrfg" || fgIn == "fsrfg30" || fgIn == "dlssg") {
				if (ImGui::CollapsingHeader("Advanced FG Settings##optiAdvFg")) {
					ImGui::Indent(16.0f * g_uiScale);
					if (twoCols) {
						if (ImGui::BeginTable("##optiAdvFgTbl", 2, ImGuiTableFlags_SizingStretchSame)) {
							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0);
							OptiCheckbox("FrameGen", "DisableUI", "Disable UI texture", false);
							OptiCheckbox("FrameGen", "DepthValidNow", "Depth as ValidNow", false);
							OptiCheckbox("FrameGen", "HudlessValidNow", "HUDless as ValidNow", false);
							OptiCheckbox("FrameGen", "SkipReset", "Skip Reset", false);
							ImGui::TableSetColumnIndex(1);
							OptiCheckbox("FrameGen", "DisableHudless", "Disable HUDless", false);
							OptiCheckbox("FrameGen", "VelocityValidNow", "Velocity as ValidNow", false);
							OptiCheckbox("FrameGen", "OnlyAcceptFirstHudless", "Accept First HUDless", false);
							ImGui::EndTable();
						}
					} else {
						OptiCheckbox("FrameGen", "DisableUI", "Disable UI texture", false);
						OptiCheckbox("FrameGen", "DepthValidNow", "Depth as ValidNow", false);
						OptiCheckbox("FrameGen", "HudlessValidNow", "HUDless as ValidNow", false);
						OptiCheckbox("FrameGen", "SkipReset", "Skip Reset", false);
						OptiCheckbox("FrameGen", "DisableHudless", "Disable HUDless", false);
						OptiCheckbox("FrameGen", "VelocityValidNow", "Velocity as ValidNow", false);
						OptiCheckbox("FrameGen", "OnlyAcceptFirstHudless", "Accept First HUDless", false);
					}
					OptiInputInt("FrameGen", "AllowedFrameAhead", "Frame Ahead", 1, 3, 1,
						"Number of frames FG is allowed to be ahead of the game (1-3).", 85.0f);
					ImGui::SameLine(0.0f, 10.0f * g_uiScale);
					static const std::vector<Choice> kFtChoices = {
						{ "0", "Input" }, { "1", "Present delta" }, { "2", "Zero (XeFG)" }
					};
					OptiCombo("FrameGen", "FTInput", "FT Input", kFtChoices, "0",
						"Frametime source used for pacing.", 110.0f);
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			// ---- Output FG section: FSR FG / XeFG / OptiFG / Nukem's (Section 7) ----
			if (fgOut == "fsrfg" && fgIn != "nofg" && fgIn != "nukems") {
				ImGui::SeparatorText("Frame Generation (FSR FG)");
				static const std::vector<Choice> kFgVerChoices = {
					{ "auto", "Auto" }, { "0", "FSR 4.0.0" }, { "1", "FSR 3.1.6" }
				};
				OptiCombo("FSR", "FGIndex", "FFX FG Version", kFgVerChoices, "0",
					"Selects FidelityFX frame generation version.");
				OptiCheckbox("FrameGen", "Enabled", "Active", false, "Enables or disables OptiScaler frame generation.");
				OptiCheckbox("FSRFG", "AllowAsync", "Allow Async", false, "Runs FSR FG on async compute queue.");
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("FrameGen", "DebugView", "Debug View", false, "Shows FSR FG debug view.");
				OptiCheckbox("FSRFG", "EnableWatermark", "FG Watermark", false, "Shows FSR FG watermark.");
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("FSRFG", "DisableFlipMetering", "Disable HW Flip Metering", false,
					"Disables AMD hardware flip metering.");

				if (ImGui::CollapsingHeader("Extended FSR FG Settings##optiExtFsrFg")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("FSRFG", "DebugResetLines", "Debug Reset Lines", false);
					ImGui::SameLine(0.0f, 10.0f * g_uiScale);
					OptiCheckbox("FSRFG", "DebugTearLines", "Debug Tear Lines", false);
					OptiCheckbox("FSRFG", "DebugPacingLines", "Debug Pacing Lines", false);

					if (ImGui::TreeNode("FG Rectangle Settings##optiFsrRect")) {
						OptiInputInt("FrameGen", "RectLeft", "Rect Left", 0, 16384, 0);
						OptiInputInt("FrameGen", "RectTop", "Rect Top", 0, 16384, 0);
						OptiInputInt("FrameGen", "RectWidth", "Rect Width", 0, 16384, static_cast<int>(a_st.dw));
						OptiInputInt("FrameGen", "RectHeight", "Rect Height", 0, 16384, static_cast<int>(a_st.dh));
						ImGui::TreePop();
					}
					if (ImGui::TreeNode("Frame Pacing Tuning##optiFsrFpt")) {
						OptiCheckbox("FSRFG", "FramePacingTuning", "Enable Tuning", true,
							"Keep false in Skyrim if pacing stutters.");
						OptiInputFloat("FSRFG", "FPTSafetyMarginInMs", "Safety Margins in ms", 0.0f, 5.0f, 0.01f, 0.01f, "%.3f", 3);
						OptiSliderFloat("FSRFG", "FPTVarianceFactor", "Variance Factor", 0.0f, 1.0f, 0.3f, "%.2f", 2);
						OptiCheckbox("FSRFG", "FPTHybridSpin", "Enable Hybrid Spin", false);
						OptiSliderInt("FSRFG", "FPTHybridSpinTime", "Hybrid Spin Time", 0, 10, 2);
						OptiCheckbox("FSRFG", "FPTWaitForSingleObjectOnFence", "Enable WaitForSingleObjectOnFence", false);
						ImGui::TreePop();
					}
					ImGui::Unindent(16.0f * g_uiScale);
				}
			} else if (fgOut == "xefg" && fgIn != "nofg" && fgIn != "nukems") {
				ImGui::SeparatorText("Frame Generation (XeFG)");
				OptiCheckbox("XeFG", "IgnoreInitChecks", "Ignore Init Checks", false);
				OptiCheckbox("FrameGen", "Enabled", "Active", false);
				static const std::vector<Choice> kMfgChoices = {
					{ "1", "2x (1 generated)" }, { "2", "3x (2 generated)" }, { "3", "4x (3 generated)" }
				};
				OptiCombo("XeFG", "InterpolationCount", "MFG", kMfgChoices, "1", "XeFG multi-frame generation count.");
				OptiCheckbox("XeFG", "UIComposition", "UI Composition", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("XeFG", "DebugView", "Debug View", false);
				OptiCheckbox("XeFG", "ForceBorderless", "Force Borderless", false);

				if (ImGui::CollapsingHeader("Extended XeFG Settings##optiExtXefg")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiInputInt("FrameGen", "RectLeft", "Rect Left", 0, 16384, 0);
					OptiInputInt("FrameGen", "RectTop", "Rect Top", 0, 16384, 0);
					OptiInputInt("FrameGen", "RectWidth", "Rect Width", 0, 16384, static_cast<int>(a_st.dw));
					OptiInputInt("FrameGen", "RectHeight", "Rect Height", 0, 16384, static_cast<int>(a_st.dh));
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			if (fgIn == "upscaler") {
				ImGui::SeparatorText("Frame Generation (OptiFG)");
				OptiCheckbox("OptiFG", "HUDFix", "HUDFix", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiInputInt("OptiFG", "HUDLimit", "Limit", 1, 10, 1, nullptr, 80.0f);
				OptiCheckbox("OptiFG", "HUDFixExtended", "Extended", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("OptiFG", "HUDFixImmediate", "Immediate Capture", false);
				OptiCheckbox("OptiFG", "EnableDepthScale", "Scale Depth to fix DLSS RR", false);
				OptiCheckbox("OptiFG", "ResourceFlip", "Flip (Unity)", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("OptiFG", "ResourceFlipOffset", "Flip Use Offset", false);

				if (ImGui::CollapsingHeader("Advanced OptiFG Settings##optiAdvOptiFg")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("OptiFG", "DisableHUDFix", "Disable HUDFix Resource Tracking", false);
					OptiCheckbox("OptiFG", "ResourceBlocking", "Resource Blocking", false);
					OptiCheckbox("OptiFG", "HUDFixRelaxedResolutionCheck", "Relaxed Resource Check", false);
					OptiCheckbox("OptiFG", "AlwaysTrackHeaps", "Always Track Heaps", false);
					OptiCheckbox("OptiFG", "HudfixDisableRTV", "Disable RTV Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableSRV", "Disable SRV Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableUAV", "Disable UAV Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableOM", "Disable OM Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableSCR", "Disable SCR Tracking", true);
					OptiCheckbox("OptiFG", "HudfixDisableSGR", "Disable SGR Tracking", true);
					OptiCheckbox("OptiFG", "HudfixDisableDI", "Disable DI Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableDII", "Disable DII Tracking", false);
					OptiCheckbox("OptiFG", "HudfixDisableDispatch", "Disable Dispatch Tracking", false);
					OptiCheckbox("OptiFG", "MakeMVCopy", "FG Make MV Copies", true);
					OptiCheckbox("OptiFG", "MakeDepthCopy", "FG Make Depth Copies", true);
					OptiInputFloat("OptiFG", "DepthScaleMax", "FG Scale Depth Max", 1.0f, 1000000.0f, 100.0f, 10000.0f, "%.1f", 1);
					OptiCheckbox("FSRFG", "UseMutexForSwapchain", "FG Use Mutex for Present", true);
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			if (fgIn == "nukems" || fgOut == "nukems") {
				ImGui::SeparatorText("Frame Generation (FSR3-FG via Nukem's DLSSG)");
				OptiCheckbox("Nukems", "MakeDepthCopy", "Fix broken visuals", false);
			}

			// ---- FSR-FG Inputs (Section 7: fgIn is fsrfg or fsrfg30) ----
			if (fgIn == "fsrfg" || fgIn == "fsrfg30") {
				ImGui::SeparatorText("Frame Generation (FSR-FG Inputs)");
				ImGui::TextUnformatted("Current FSR-FG state:");
				ImGui::SameLine();
				ImGui::TextColored(a_st.optiScalerFeedFsrFg ? StatusGreen() : StatusGrey(), a_st.optiScalerFeedFsrFg ? "ON" : "OFF");
				OptiCheckbox("FSRFGInputs", "SkipConfigForHudless", "Skip Config for HUDless", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("FSRFGInputs", "SkipDispatchForHudless", "Skip Dispatch for HUDless", false);
			}

			// ---- FSR Common Settings (Section 7: fgOut == fsrfg or FSR upscaler) ----
			if (fgOut == "fsrfg" || isFsrAny) {
				ImGui::SeparatorText("FSR Common Settings");
				OptiCheckbox("FSR", "UseFsrInputValues", "Use FSR Input Values", true);
				if (ImGui::CollapsingHeader("FoV & Camera Values##optiFovCam")) {
					ImGui::Indent(16.0f * g_uiScale);
					const float horzFov = ReadFloat("FSR", "HorizontalFov", 0.0f);
					const bool useHorz = horzFov > 0.0f;
					if (ImGui::RadioButton("Use Vert. Fov##optiVFovR", !useHorz)) {
						OptiScalerIni::SetValue("FSR", "HorizontalFov", "0.0");
						if (ReadFloat("FSR", "VerticalFov", 60.0f) <= 0.0f)
							OptiScalerIni::SetValue("FSR", "VerticalFov", "60.0");
					}
					ImGui::SameLine();
					if (ImGui::RadioButton("Use Horz. Fov##optiHFovR", useHorz)) {
						OptiScalerIni::SetValue("FSR", "VerticalFov", "0.0");
						if (horzFov <= 0.0f)
							OptiScalerIni::SetValue("FSR", "HorizontalFov", "90.0");
					}
					if (!useHorz)
						OptiSliderFloat("FSR", "VerticalFov", "Vert. FOV", 10.0f, 170.0f, 60.0f, "%.1f", 1);
					else
						OptiSliderFloat("FSR", "HorizontalFov", "Horz. FOV", 10.0f, 170.0f, 90.0f, "%.1f", 1);
					OptiSliderFloat("FSR", "CameraNear", "Camera Near", 0.001f, 10.0f, 0.1f, "%.3f", 3);
					OptiSliderFloat("FSR", "CameraFar", "Camera Far", 100.0f, 500000.0f, 100000.0f, "%.1f", 1);
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			// ---- Framerate ----
			ImGui::SeparatorText("Framerate");
			{
				const float maxFps = extLimits ? 500.0f : 360.0f;
				ImGui::SetNextItemWidth(-95.0f * g_uiScale);
				ImGui::SliderFloat("FPS Limit##optiFpsLim", &g_pendingFpsLimit, 0.0f, maxFps, "%.0f");
				if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
					g_pendingFpsLimit = 0.0f;
					OptiScalerIni::SetValue("Framerate", "FramerateLimit", "auto");
				}
				if (ImGui::Button("Apply Limit##optiApplyLim")) {
					OptiScalerIni::SetValue("Framerate", "FramerateLimit", FormatFloatC(g_pendingFpsLimit, 1));
				}
				ImGui::SameLine();
				if (ImGui::Button("Reset Limit##optiRstLim")) {
					g_pendingFpsLimit = 0.0f;
					OptiScalerIni::SetValue("Framerate", "FramerateLimit", "0.0");
				}
				RestartMarker("Framerate", "FramerateLimit");

				if (ImGui::CollapsingHeader("VRR Frame Cap Calculator##optiVrrCalc")) {
					ImGui::Indent(16.0f * g_uiScale);
					static bool vrrInit = false;
					if (!vrrInit && a_st.refresh > 1.0) {
						g_vrrRefreshRate = static_cast<int>(std::lround(a_st.refresh));
						vrrInit = true;
					}
					ImGui::SetNextItemWidth(100.0f * g_uiScale);
					ImGui::InputInt("Refresh Rate##optiVrrHz", &g_vrrRefreshRate, 1, 10);
					g_vrrRefreshRate = std::clamp(g_vrrRefreshRate, 30, 500);
					const double r = static_cast<double>(g_vrrRefreshRate);
					const float vrrCap = static_cast<float>(std::floor(r - (r * r) / 3600.0));
					ImGui::Text("Suggested VRR cap: %.0f FPS", vrrCap);
					ImGui::SameLine();
					if (ImGui::SmallButton("Apply##optiVrrApply")) {
						g_pendingFpsLimit = vrrCap;
						OptiScalerIni::SetValue("Framerate", "FramerateLimit", FormatFloatC(vrrCap, 1));
					}
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}

			// =====================================================================
			// RIGHT COLUMN (or stacked below in single-column mode)
			// =====================================================================
			if (tableOpen) {
				ImGui::TableSetColumnIndex(1);
			} else {
				ImGui::Spacing();
			}

			// ---- Sharpness ----
			ImGui::SeparatorText("Sharpness");
			{
				const bool ovSharp = ReadBool("Sharpness", "OverrideSharpness", false);
				OptiCheckbox("Sharpness", "OverrideSharpness", "Override", false,
					"Overrides the game's sharpness with the value below.");
				OptiSliderFloat("Sharpness", "Sharpness", "Sharpness", 0.0f, extLimits ? 2.0f : 1.3f, 0.4f, "%.3f", 3,
					"Sharpening strength (code default 0.4).", 0.0f, !ovSharp);

				const bool casOn = ReadBool("CAS", "Enabled", false);
				OptiCheckbox("CAS", "Enabled", "Enable RCAS/DA", false,
					"Enables Contrast Adaptive / Depth Aware sharpening.");
				const bool daRcas = ReadBool("CAS", "UseDepthAwareSharpen", false);
				const bool daDas = ReadBool("CAS", "UseDASDepthAwareSharpen", false);
				bool isPlainRcas = !daRcas && !daDas;

				if (ImGui::Checkbox("RCAS##optiCasRcas", &isPlainRcas)) {
					if (isPlainRcas) {
						OptiScalerIni::SetValue("CAS", "UseDepthAwareSharpen", "false");
						OptiScalerIni::SetValue("CAS", "UseDASDepthAwareSharpen", "false");
					}
				}
				HelpMarker("Standard RCAS sharpening.");
				SameLineIfFits(CalcCheckboxW("Depth Aware (RCAS)", true), 8.0f * g_uiScale);
				bool daRcasVal = daRcas;
				if (ImGui::Checkbox("Depth Aware (RCAS)##optiCasDaRcas", &daRcasVal)) {
					OptiScalerIni::SetValue("CAS", "UseDepthAwareSharpen", daRcasVal ? "true" : "false");
					if (daRcasVal)
						OptiScalerIni::SetValue("CAS", "UseDASDepthAwareSharpen", "false");
				}
				HelpMarker("Depth-aware RCAS sharpening.");
				SameLineIfFits(CalcCheckboxW("Depth Aware (DAS)", true), 8.0f * g_uiScale);
				bool daDasVal = daDas;
				if (ImGui::Checkbox("Depth Aware (DAS)##optiCasDaDas", &daDasVal)) {
					OptiScalerIni::SetValue("CAS", "UseDASDepthAwareSharpen", daDasVal ? "true" : "false");
					if (daDasVal)
						OptiScalerIni::SetValue("CAS", "UseDepthAwareSharpen", "false");
				}
				HelpMarker("Depth-aware DAS sharpening.");

				OptiCheckbox("CAS", "MotionSharpnessEnabled", "Enable Motion Adaptive Sharpness", false,
					"Adjusts sharpness based on motion vectors.");

				if (daRcas || daDas) {
					OptiCheckbox("CAS", "DADepthIsLinear", "Linear Depth", false);
					ImGui::SameLine(0.0f, 10.0f * g_uiScale);
					OptiCheckbox("CAS", "SharpenerDebug", "DA Debug", false);
				}

				const bool contrastOn = ReadBool("CAS", "ContrastEnabled", false);
				OptiCheckbox("CAS", "ContrastEnabled", "Contrast Enabled", false, "Enables contrast adjustment.");
				OptiSliderFloat("CAS", "Contrast", "Contrast", -1.0f, 1.0f, 0.0f, "%.2f", 2,
					"Contrast adjustment strength.", 0.0f, !contrastOn);

				if (daRcas || daDas) {
					if (ImGui::CollapsingHeader("Advanced DA Parameters##optiAdvDa")) {
						ImGui::Indent(16.0f * g_uiScale);
						OptiCheckbox("CAS", "DAClampOutput", "Clamp Output", false, nullptr, true);
						OptiSliderFloat("CAS", "DADepthBias", "Depth Bias", -10.0f, 10.0f, 0.0f, "%.3f", 3);
						OptiSliderFloat("CAS", "DADepthScale", "Depth Scale", 0.0f, 10.0f, 1.0f, "%.3f", 3);
						ImGui::Unindent(16.0f * g_uiScale);
					}
				}
				if (ImGui::CollapsingHeader("Motion Adaptive Sharpness##optiMas")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("CAS", "SharpenerDebug", "MAS Debug", false);
					OptiSliderFloat("CAS", "MotionSharpness", "MotionSharpness", -1.0f, 1.0f, 0.2f, "%.2f", 2);
					OptiSliderFloat("CAS", "MotionThreshold", "MotionThreshold", 0.0f, 100.0f, 0.0f, "%.2f", 2);
					OptiSliderFloat("CAS", "MotionScaleLimit", "MotionRange", 0.0f, 100.0f, 10.0f, "%.2f", 2);
					ImGui::Unindent(16.0f * g_uiScale);
				}
				(void)casOn;
			}

			// ---- Upscale Ratio Override + Base preset (Part 1D) ----
			ImGui::SeparatorText("Upscale Ratio Override");
			{
				const bool ovAll = ReadBool("UpscaleRatio", "UpscaleRatioOverrideEnabled", false);
				const bool ovPerQ = ReadBool("QualityOverrides", "QualityRatioOverrideEnabled", false);

				// Base preset dropdown bound directly to Slop's saved Quality setting (Part 1D)
				static const char* const kBasePresets[] = {
					"Native (100%)", "Quality (67%)", "Balanced (59%)", "Performance (50%)", "Ultra Performance (33%)"
				};
				const int curPreset = a_st.enb
				                          ? (s.renderSmallerWithEnb.load() ? static_cast<int>(std::clamp(s.enbQuality.load(), 1u, 4u)) : 0)
				                          : static_cast<int>(std::min<std::uint32_t>(s.quality.load(), 4u));
				ImGui::BeginDisabled(ovAll);
				const float basePresetReserve = std::max(120.0f * g_uiScale, CalcTrailingReserve("Base preset", true, false));
				ImGui::SetNextItemWidth(-basePresetReserve);
				if (ImGui::BeginCombo("Base preset##optiBasePreset", kBasePresets[curPreset])) {
					for (int i = 0; i < 5; ++i) {
						if (ImGui::Selectable(kBasePresets[i], i == curPreset)) {
							if (a_st.enb) {
								if (i == 0) {
									s.renderSmallerWithEnb = false;
								} else {
									s.enbQuality = static_cast<std::uint32_t>(i);
									s.renderSmallerWithEnb = true;
								}
							} else {
								s.quality = static_cast<std::uint32_t>(i);
							}
							Config::MarkDirty();
						}
					}
					ImGui::EndCombo();
				}
				HelpMarker("Slop's base quality preset passed to OptiScaler. Used when 'Override all' is off.");
				ImGui::EndDisabled();
				ImGui::TextDisabled(ovAll ? "Not used while Override all is on." : "Used when Override all is off.");

				bool ovAllV = ovAll;
				if (ImGui::Checkbox("Override all##optiOvAll", &ovAllV)) {
					OptiScalerIni::SetValue("UpscaleRatio", "UpscaleRatioOverrideEnabled", ovAllV ? "true" : "false");
					if (ovAllV)
						OptiScalerIni::SetValue("QualityOverrides", "QualityRatioOverrideEnabled", "false");
				}
				if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
					OptiScalerIni::SetValue("UpscaleRatio", "UpscaleRatioOverrideEnabled", "auto");
				HelpMarker("Applies one fixed upscale ratio to all presets.");
				RestartMarker("UpscaleRatio", "UpscaleRatioOverrideEnabled");

				ImGui::SameLine(0.0f, 12.0f * g_uiScale);
				bool ovPerQV = ovPerQ;
				if (ImGui::Checkbox("Override per quality preset##optiOvPerQ", &ovPerQV)) {
					OptiScalerIni::SetValue("QualityOverrides", "QualityRatioOverrideEnabled", ovPerQV ? "true" : "false");
					if (ovPerQV)
						OptiScalerIni::SetValue("UpscaleRatio", "UpscaleRatioOverrideEnabled", "false");
				}
				if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
					OptiScalerIni::SetValue("QualityOverrides", "QualityRatioOverrideEnabled", "auto");
				HelpMarker("Overrides the upscale ratio individually for each quality preset.");
				RestartMarker("QualityOverrides", "QualityRatioOverrideEnabled");

				const float minR = extLimits ? 0.1f : 1.0f;
				const float maxR = extLimits ? 6.0f : 3.0f;
				if (ovAll) {
					OptiSliderFloat("UpscaleRatio", "UpscaleRatioOverrideValue", "All Ratios", minR, maxR, 1.3f, "%.3f", 3);
				} else if (ovPerQ) {
					const float qReserve = std::max({
						120.0f * g_uiScale,
						CalcTrailingReserve("DLAA", false, true),
						CalcTrailingReserve("Ultra Quality", false, true),
						CalcTrailingReserve("Quality", false, true),
						CalcTrailingReserve("Balanced", false, true),
						CalcTrailingReserve("Performance", false, true),
						CalcTrailingReserve("Ultra Performance", false, true)
					});
					OptiSliderFloat("QualityOverrides", "QualityRatioDLAA", "DLAA", minR, maxR, 1.0f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
					OptiSliderFloat("QualityOverrides", "QualityRatioUltraQuality", "Ultra Quality", minR, maxR, 1.3f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
					OptiSliderFloat("QualityOverrides", "QualityRatioQuality", "Quality", minR, maxR, 1.5f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
					OptiSliderFloat("QualityOverrides", "QualityRatioBalanced", "Balanced", minR, maxR, 1.7f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
					OptiSliderFloat("QualityOverrides", "QualityRatioPerformance", "Performance", minR, maxR, 2.0f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
					OptiSliderFloat("QualityOverrides", "QualityRatioUltraPerformance", "Ultra Performance", minR, maxR, 3.0f, "%.3f", 3, nullptr, 0.0f, false, qReserve);
				}

				// Status line: Rendering now + ENB/non-ENB note + refused render-size reason (Part 1D)
				if (a_st.dw > 0 && a_st.rw > 0) {
					const int pct = static_cast<int>(std::lround(100.0 * static_cast<double>(a_st.rw) / static_cast<double>(a_st.dw)));
					ImGui::TextColored(StatusGreen(), "Rendering now: %ux%u (%d%%)", a_st.rw, a_st.rh, pct);
					const char* noteStr = a_st.enb
						? "With ENB: save and restart to apply"
						: "Restart to apply from here. OptiScaler's own menu applies it live.";
					SameLineIfFits(CalcTextW(noteStr) + 4.0f * g_uiScale, 12.0f * g_uiScale);
				}
				if (a_st.enb)
					ImGui::TextColored(StatusYellow(), "With ENB: save and restart to apply");
				else
					ImGui::TextDisabled("Restart to apply from here. OptiScaler's own menu applies it live.");
				if (!a_st.scaleRefusalReason.empty()) {
					ImGui::PushStyleColor(ImGuiCol_Text, StatusYellow());
					ImGui::TextWrapped("Render smaller inactive: %s", a_st.scaleRefusalReason.c_str());
					ImGui::PopStyleColor();
				}
			}

			// ---- Output Scaling ----
			ImGui::SeparatorText("Output Scaling");
			{
				const bool outScaleOn = ReadBool("OutputScaling", "Enabled", false);
				OptiCheckbox("OutputScaling", "Enabled", "Enable", false, "Enables Output Scaling.");
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				static const std::vector<Choice> kDownscalers = {
					{ "auto", "Auto (FSR1)" }, { "0", "FSR1" }, { "1", "Bicubic" }, { "2", "Catmull-Rom" },
					{ "3", "Lanczos2" }, { "4", "Lanczos3" }, { "5", "Kaiser2" }, { "6", "Kaiser3" }, { "7", "MAGIC" }
				};
				ImGui::BeginDisabled(!outScaleOn);
				const char* dsPrev = g_pendingDownscaler.c_str();
				for (const auto& c : kDownscalers) {
					if (LowerStr(c.value) == g_pendingDownscaler) {
						dsPrev = c.label;
						break;
					}
				}
				ImGui::SetNextItemWidth(135.0f * g_uiScale);
				if (ImGui::BeginCombo("Downscaler##optiDownscaler", dsPrev)) {
					for (const auto& c : kDownscalers) {
						if (ImGui::Selectable(c.label, LowerStr(c.value) == g_pendingDownscaler))
							g_pendingDownscaler = c.value;
					}
					ImGui::EndCombo();
				}
				if (ImGui::Button("Apply Change##optiOutApply")) {
					OptiScalerIni::SetValue("OutputScaling", "Downscaler", g_pendingDownscaler);
				}
				ImGui::EndDisabled();
				OptiSliderFloat("OutputScaling", "Multiplier", "Ratio", 0.5f, 3.0f, 1.5f, "%.2f", 2,
					"Output scaling multiplier (0.5 - 3.0).", 0.0f, !outScaleOn);
			}

			// ---- Init Flags ----
			ImGui::SeparatorText("Init Flags");
			OptiCheckbox("InitFlags", "AutoExposure", "Auto Exposure", false, "Override game Auto Exposure init flag.", true);
			ImGui::SameLine(0.0f, 16.0f * g_uiScale);
			OptiCheckbox("InitFlags", "DisableReactiveMask", "Disable Reactive Mask", false, "Disable reactive mask input.", true);

			if (ImGui::CollapsingHeader("Advanced Init Flags##optiAdvInit")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("InitFlags", "DepthInverted", "Depth Inverted", false, nullptr, true);
				OptiCheckbox("InitFlags", "HDR", "HDR", false, nullptr, true);
				OptiCheckbox("InitFlags", "DisplayResolution", "Display Res. MV", false, nullptr, true);
				OptiCheckbox("InitFlags", "JitterCancellation", "Jitter Cancellation", false, nullptr, true);
				OptiSliderFloat("FSR", "DlssReactiveMaskBias", "React. Mask Bias", 0.0f, 1.0f, 0.45f, "%.2f", 2);
				bool binMask = ReadFloat("FSR", "DlssReactiveMaskBias", 0.45f) >= 0.99f;
				if (ImGui::Checkbox("Use Binary Reactive Mask##optiBinMask", &binMask))
					OptiScalerIni::SetValue("FSR", "DlssReactiveMaskBias", binMask ? "1.0" : "0.45");
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Advanced Settings ----
			if (ImGui::CollapsingHeader("Advanced Settings##optiAdvSet")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("Menu", "ExtendedLimits", "Enable Extended Limits", false, "Unlocks extended slider ranges.");
				OptiCheckbox("Hotfix", "UsePrecompiledShaders", "Use Precompiled Shaders", true);

				ImGui::SeparatorText("DRS (Dynamic Resolution Scaling)");
				OptiCheckbox("DRS", "DrsMinOverrideEnabled", "Override Minimum", false);
				ImGui::SameLine(0.0f, 12.0f * g_uiScale);
				OptiCheckbox("DRS", "DrsMaxOverrideEnabled", "Override Maximum", false);

				if (ImGui::CollapsingHeader("Spoofing/Hooking##optiSpoof")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("Spoofing", "Dxgi", "DXGI Spoofing", true);
					OptiCheckbox("Spoofing", "Vulkan", "VLK Spoofing", false);
					OptiCheckbox("Spoofing", "VulkanExtensionSpoofing", "VLK Extension Spoofing", false);
					OptiCheckbox("Hooks", "UseNtdllHooks", "Ntdll Hooks", true);
					OptiCheckbox("Hotfix", "DisableOverlays", "Disable Overlays", false);
					OptiCheckbox("Hotfix", "ManualInputPolling", "Manual Input Polling", false,
						"Keep true in Skyrim to prevent WndProc crashes with SKSE ImGui mods.");
					ImGui::Unindent(16.0f * g_uiScale);
				}
				if (ImGui::CollapsingHeader("Plugins/Misc##optiPlugMisc")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("Plugins", "LoadAsiPlugins", "Load ASI plugins", false);
					OptiCheckbox("Menu", "DisableSplash", "Disable Splash message", false);
					OptiCheckbox("Hotfix", "CheckForUpdate", "Check for Update", true);
					ImGui::Unindent(16.0f * g_uiScale);
				}
				if (ImGui::CollapsingHeader("Resource Barriers##optiBarriers")) {
					ImGui::Indent(16.0f * g_uiScale);
					const auto& bChoices = BarrierChoices();
					OptiCombo("Hotfix", "ColorResourceBarrier", "Color", bChoices, "auto");
					OptiCombo("Hotfix", "DepthResourceBarrier", "Depth", bChoices, "auto");
					OptiCombo("Hotfix", "MotionVectorResourceBarrier", "Motion", bChoices, "auto");
					OptiCombo("Hotfix", "ExposureResourceBarrier", "Exposure", bChoices, "auto");
					OptiCombo("Hotfix", "ColorMaskResourceBarrier", "Mask", bChoices, "auto");
					OptiCombo("Hotfix", "OutputResourceBarrier", "Output", bChoices, "auto");
					ImGui::Unindent(16.0f * g_uiScale);
				}
				if (ImGui::CollapsingHeader("Root Signatures##optiRootSig")) {
					ImGui::Indent(16.0f * g_uiScale);
					OptiCheckbox("Hotfix", "RestoreComputeSignature", "Restore Compute Root Signature", false);
					OptiCheckbox("Hotfix", "RestoreGraphicSignature", "Restore Graphic Root Signature", false);
					ImGui::Unindent(16.0f * g_uiScale);
				}
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Logging ----
			if (ImGui::CollapsingHeader("Logging##optiLog")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("Log", "LogToFile", "To File", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("Log", "LogToConsole", "To Console", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("Log", "SingleFile", "Single File", true);
				static const std::vector<Choice> kLogLevels = {
					{ "0", "Trace" }, { "1", "Debug" }, { "2", "Info" }, { "3", "Warning" }, { "4", "Error" }
				};
				OptiCombo("Log", "LogLevel", "Log Level", kLogLevels, "0");
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Menu Theme and Colour ----
			if (ImGui::CollapsingHeader("Menu Theme and Colour##optiTheme")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("Menu", "LightTheme", "Light Theme", false);

				ImGui::SeparatorText("Accent Colour");
				{
					float acc[3]{
						ReadFloat("Menu", "AccentColorR", 0.00f),
						ReadFloat("Menu", "AccentColorG", 0.40f),
						ReadFloat("Menu", "AccentColorB", 0.77f)
					};
					ImGui::SetNextItemWidth(180.0f * g_uiScale);
					if (ImGui::ColorEdit3("Accent##optiAccCol", acc, ImGuiColorEditFlags_NoAlpha)) {
						OptiScalerIni::SetValue("Menu", "AccentColorR", FormatFloatC(acc[0], 3));
						OptiScalerIni::SetValue("Menu", "AccentColorG", FormatFloatC(acc[1], 3));
						OptiScalerIni::SetValue("Menu", "AccentColorB", FormatFloatC(acc[2], 3));
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
						OptiScalerIni::SetValue("Menu", "AccentColorR", "auto");
						OptiScalerIni::SetValue("Menu", "AccentColorG", "auto");
						OptiScalerIni::SetValue("Menu", "AccentColorB", "auto");
					}
				}

				ImGui::SeparatorText("Background Colour");
				{
					float bg[3]{
						ReadFloat("Menu", "BGColorR", 0.00f),
						ReadFloat("Menu", "BGColorG", 0.00f),
						ReadFloat("Menu", "BGColorB", 0.00f)
					};
					ImGui::SetNextItemWidth(180.0f * g_uiScale);
					if (ImGui::ColorEdit3("Background##optiBgCol", bg, ImGuiColorEditFlags_NoAlpha)) {
						OptiScalerIni::SetValue("Menu", "BGColorR", FormatFloatC(bg[0], 3));
						OptiScalerIni::SetValue("Menu", "BGColorG", FormatFloatC(bg[1], 3));
						OptiScalerIni::SetValue("Menu", "BGColorB", FormatFloatC(bg[2], 3));
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
						OptiScalerIni::SetValue("Menu", "BGColorR", "auto");
						OptiScalerIni::SetValue("Menu", "BGColorG", "auto");
						OptiScalerIni::SetValue("Menu", "BGColorB", "auto");
					}
					OptiSliderFloat("Menu", "BGColorA", "Background Alpha", 0.1f, 1.0f, 0.99f, "%.2f", 2);
				}
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- FPS Overlay ----
			if (ImGui::CollapsingHeader("FPS Overlay##optiFpsOv")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("Menu", "ShowFps", "FPS Overlay Enabled", false);
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				OptiCheckbox("Menu", "FpsOverlayHorizontal", "Horizontal", false);
				static const std::vector<Choice> kOvPos = {
					{ "0", "Top Left" }, { "1", "Top Right" }, { "2", "Bottom Left" }, { "3", "Bottom Right" }
				};
				static const std::vector<Choice> kOvType = {
					{ "0", "Just FPS" }, { "1", "Simple" }, { "2", "Detailed" },
					{ "3", "Detailed + Graph" }, { "4", "Full" }, { "5", "Full + Graph" }, { "6", "Reflex timings" }
				};
				OptiCombo("Menu", "FpsOverlayPos", "Overlay Position", kOvPos, "0");
				OptiCombo("Menu", "FpsOverlayType", "Overlay Type", kOvType, "0");
				OptiSliderFloat("Menu", "FpsOverlayAlpha", "Background Alpha", 0.0f, 1.0f, 0.4f, "%.2f", 2);
				OptiSliderInt("Menu", "FpsScale", "Scale", 1, 5, 1);
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Upscaler Inputs ----
			if (ImGui::CollapsingHeader("Upscaler Inputs##optiUpIn")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("Inputs", "UseFsr2Inputs", "Use Fsr2 Inputs", true);
				OptiCheckbox("Inputs", "Fsr2Pattern", "Use Fsr2 Pattern Matching", false);
				OptiCheckbox("Inputs", "UseFsr3Inputs", "Use Fsr3 Inputs", true);
				OptiCheckbox("Inputs", "Fsr3Pattern", "Use Fsr3 Pattern Matching", false);
				OptiCheckbox("Inputs", "UseFfxInputs", "Use Ffx Inputs", true);
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- V-Sync Settings ----
			if (ImGui::CollapsingHeader("V-Sync Settings##optiVsync")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiCheckbox("V-Sync", "OverrideVsync", "Override Vsync", false);
				const std::string fvRaw = LowerStr(RawVal("V-Sync", "ForceVsync"));
				bool vsOn = (fvRaw == "true" || fvRaw == "1");
				bool vsOff = (fvRaw == "false" || fvRaw == "0");
				if (ImGui::Checkbox("V-Sync On##optiVsOn", &vsOn))
					OptiScalerIni::SetValue("V-Sync", "ForceVsync", vsOn ? "true" : "auto");
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				if (ImGui::Checkbox("V-Sync Off##optiVsOff", &vsOff))
					OptiScalerIni::SetValue("V-Sync", "ForceVsync", vsOff ? "false" : "auto");
				RestartMarker("V-Sync", "ForceVsync");
				static const std::vector<Choice> kSyncInt = {
					{ "0", "0" }, { "1", "1" }, { "2", "2" }, { "3", "3" }, { "4", "4" }
				};
				OptiCombo("V-Sync", "SyncInterval", "Sync Int.", kSyncInt, "0");
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Mipmap Bias ----
			if (ImGui::CollapsingHeader("Mipmap Bias##optiMip")) {
				ImGui::Indent(16.0f * g_uiScale);
				OptiSliderFloat("Mipmap", "MipmapBiasOverride", "Mipmap Bias", -15.0f, 15.0f, 0.0f, "%.2f", 2);
				bool mbFixed = ReadBool("Mipmap", "MipmapBiasFixedOverride", false);
				bool mbScale = ReadBool("Mipmap", "MipmapBiasScaleOverride", false);
				if (ImGui::Checkbox("MB Fixed Override##optiMbFix", &mbFixed)) {
					OptiScalerIni::SetValue("Mipmap", "MipmapBiasFixedOverride", mbFixed ? "true" : "false");
					if (mbFixed)
						OptiScalerIni::SetValue("Mipmap", "MipmapBiasScaleOverride", "false");
				}
				ImGui::SameLine(0.0f, 10.0f * g_uiScale);
				if (ImGui::Checkbox("MB Scale Override##optiMbScl", &mbScale)) {
					OptiScalerIni::SetValue("Mipmap", "MipmapBiasScaleOverride", mbScale ? "true" : "false");
					if (mbScale)
						OptiScalerIni::SetValue("Mipmap", "MipmapBiasFixedOverride", "false");
				}
				OptiCheckbox("Mipmap", "MipmapBiasOverrideAll", "MB Override All Textures", false);
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Anisotropic Filtering ----
			if (ImGui::CollapsingHeader("Anisotropic Filtering##optiAniso")) {
				ImGui::Indent(16.0f * g_uiScale);
				static const std::vector<Choice> kAniso = {
					{ "auto", "Auto (Off)" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { "16", "16x" }
				};
				OptiCombo("Anisotropy", "AnisotropyOverride", "Force Anisotropic Filtering", kAniso, "auto");
				OptiCheckbox("Anisotropy", "ModifyComparison", "Modify Compare", true);
				OptiCheckbox("Anisotropy", "ModifyMinMax", "Modify Min/Max", true);
				OptiCheckbox("Anisotropy", "SkipPointFilter", "Skip Point Filters", true);
				ImGui::Unindent(16.0f * g_uiScale);
			}

			// ---- Keybinds ----
			if (ImGui::CollapsingHeader("Keybinds##optiKb")) {
				ImGui::Indent(16.0f * g_uiScale);
				ImGui::TextDisabled("Key combinations are currently NOT supported!");
				ImGui::TextDisabled("Escape to cancel, Backspace to unbind");
				RenderKeybindRow("Menu", "ShortcutKey", VK_INSERT, true);
				RenderKeybindRow("FPS Overlay", "FpsShortcutKey", VK_PRIOR);
				RenderKeybindRow("FPS Overlay Cycle", "FpsCycleShortcutKey", VK_NEXT);
				RenderKeybindRow("Frame Generation", "FGShortcutKey", VK_END);
				ImGui::Unindent(16.0f * g_uiScale);
			}

			if (tableOpen)
				ImGui::EndTable();
		}

		// =========================================================================
		// BELOW COLUMNS: All OptiScaler.ini Settings (Full Editor)
		// =========================================================================
		ImGui::Spacing();
		if (ImGui::CollapsingHeader("All OptiScaler.ini Settings (Full Editor)##optiFullEd")) {
			ImGui::SetNextItemWidth(240.0f * g_uiScale);
			ImGui::InputText("Filter settings##optiFullFilt", g_fullEditorFilter, sizeof(g_fullEditorFilter));
			if (g_fullEditorFilter[0] != '\0') {
				ImGui::SameLine();
				if (ImGui::SmallButton("Clear##optiFullClr"))
					g_fullEditorFilter[0] = '\0';
			}
			const std::string filtLower = LowerStr(g_fullEditorFilter);
			const bool filtering = !filtLower.empty();
			auto& entries = OptiScalerIni::Entries();

			for (const auto& sec : OptiScalerIni::Sections()) {
				std::vector<std::size_t> matched;
				if (!filtering) {
					matched = sec.entryIndices;
				} else {
					const bool secHit = sec.nameLower.find(filtLower) != std::string::npos;
					for (const auto idx : sec.entryIndices) {
						const auto& e = entries[idx];
						if (secHit || e.keyLower.find(filtLower) != std::string::npos || e.commentLower.find(filtLower) != std::string::npos)
							matched.push_back(idx);
					}
				}
				if (matched.empty())
					continue;
				if (filtering)
					ImGui::SetNextItemOpen(true, ImGuiCond_Always);
				if (ImGui::CollapsingHeader(std::format("[{}] ({})##optiFullSec", sec.name, matched.size()).c_str())) {
					ImGui::Indent(16.0f * g_uiScale);
					if (twoCols) {
						if (ImGui::BeginTable(std::format("##optiFullTbl_{}", sec.name).c_str(), 2, ImGuiTableFlags_SizingStretchSame)) {
							for (std::size_t i = 0; i < matched.size(); ++i) {
								if ((i % 2) == 0)
									ImGui::TableNextRow();
								ImGui::TableSetColumnIndex(static_cast<int>(i % 2));
								RenderFullEditorEntry(matched[i]);
							}
							ImGui::EndTable();
						}
					} else {
						for (std::size_t i = 0; i < matched.size(); ++i)
							RenderFullEditorEntry(matched[i]);
					}
					ImGui::Unindent(16.0f * g_uiScale);
				}
			}
		}

		// =========================================================================
		// BOTTOM LINE (matching _default.png and _expanded.png, wraps cleanly on small viewports)
		// =========================================================================
		ImGui::Separator();
		{
			bool hasPrev = false;
			if (a_st.dw > 0 && a_st.rw > 0) {
				const float ratio = static_cast<float>(a_st.dw) / static_cast<float>(a_st.rw);
				ImGui::AlignTextToFramePadding();
				ImGui::Text("%ux%u -> %ux%u (%.1f)", a_st.rw, a_st.rh, a_st.dw, a_st.dh, ratio);
				hasPrev = true;
			}

			static const std::vector<Choice> kScales = {
				{ "auto", "Auto" }, { "0.75", "0.75" }, { "0.9", "0.9" }, { "1.0", "1.0" },
				{ "1.1", "1.1" }, { "1.25", "1.25" }, { "1.5", "1.5" }, { "1.75", "1.75" }, { "2.0", "2.0" }
			};
			if (hasPrev)
				SameLineIfFits(ClampItemWidth(90.0f) + 6.0f * g_uiScale + CalcTextW("Menu Scale"), 12.0f * g_uiScale);
			OptiCombo("Menu", "Scale", "Menu Scale", kScales, "auto", nullptr, 90.0f);

			const bool dirty = OptiScalerIni::IsDirty();
			const char* saveLabel = dirty ? "Save Settings *" : "Save Settings";
			SameLineIfFits(CalcButtonW(saveLabel), 10.0f * g_uiScale);
			if (ImGui::Button(dirty ? "Save Settings *##optiSaveBot" : "Save Settings##optiSaveBot")) {
				const auto r = OptiScalerIni::Save(false);
				if (r == OptiScalerIni::SaveResult::kOk) {
					g_externalConflict = false;
					g_statusMsg.clear();
					g_statusIsErr = false;
				} else if (r == OptiScalerIni::SaveResult::kChangedOnDisk) {
					g_externalConflict = true;
					g_statusMsg = "OptiScaler.ini changed on disk since it was loaded.";
					g_statusIsErr = true;
				} else {
					g_statusMsg = OptiScalerIni::LastError();
					g_statusIsErr = true;
				}
			}

			if (a_standaloneWindow && a_requestClose) {
				SameLineIfFits(CalcButtonW("Close"), 8.0f * g_uiScale);
				if (ImGui::Button("Close##optiCloseBot"))
					*a_requestClose = true;
			}

			// Right-aligned Open Wiki (?) (wraps cleanly onto next row if narrow)
			const float wikiW = CalcButtonW("Open Wiki") + 4.0f * g_uiScale + CalcTextW("(?)");
			ImGui::SameLine(0.0f, 10.0f * g_uiScale);
			ImVec2 rem{};
			ImGui::GetContentRegionAvail(&rem);
			if (rem.x >= wikiW) {
				ImGui::SameLine(ImGui::GetCursorPosX() + (rem.x - wikiW));
			} else {
				ImGui::NewLine();
			}
			if (ImGui::Button("Open Wiki##optiWiki")) {
				ShellExecuteA(nullptr, "open", "https://github.com/cdozdil/OptiScaler/wiki", nullptr, nullptr, SW_SHOWNORMAL);
			}
			HelpMarker("Opens the OptiScaler Wiki in your default web browser.");
		}
	}
}
