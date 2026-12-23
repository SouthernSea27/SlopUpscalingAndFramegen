#include "Config.h"
#include "Diagnostics.h"
#include "Upscaler.h"
#include "Interop.h"
#include "OptiScalerIni.h"

#include "SKSEMenuFramework.h"

#include <thread>

// In-game menu & HUD overlay widget (SKSE Menu Framework).
// Three tabs inside Settings: General (essentials + collapsible Advanced sections), Overlay & Hotkeys,
// and Guide (plain-English explanation of every option), plus Log in the SMF sidebar.

namespace Menu
{
	namespace
	{
		constexpr ImVec4 kRed{ 1.0f, 0.35f, 0.35f, 1.0f };
		constexpr ImVec4 kGreen{ 0.4f, 1.0f, 0.4f, 1.0f };
		constexpr ImVec4 kYellow{ 1.0f, 0.85f, 0.3f, 1.0f };
		constexpr ImVec4 kBlue{ 0.45f, 0.78f, 1.0f, 1.0f };
		constexpr ImVec4 kGrey{ 0.65f, 0.65f, 0.65f, 1.0f };
		constexpr ImVec4 kWhite{ 1.0f, 1.0f, 1.0f, 1.0f };

		constexpr std::uint32_t kVendorNvidia = 0x10DE;
		constexpr float kControlWidth = 260.0f;

		std::atomic<std::uint64_t> lastRenderMs{ 0 };  // GetTickCount64 of the last menu frame
		std::atomic<bool> smfHudActive{ false };
		SKSEMenuFramework::Model::HudElement* hudElement = nullptr;

		const char* QualityName(std::uint32_t a_quality)
		{
			static const char* const kNames[] = { "Native AA", "Quality", "Balanced", "Performance", "Ultra Perf." };
			return kNames[std::min<std::uint32_t>(a_quality, 4)];
		}

		// Snapshot of the status, so the mutex is not held across ImGui calls.
		struct StatusCopy
		{
			std::string upscalerProvider, frameGenProvider, frameGenState, frameGenRequested, neuralRendering, notes, error, gpu, capPacer, optiScalerStatus, optiScalerRoles;
			std::vector<std::string> versions;
			bool ffxLoaded = false, proxyActive = false, generating = false, streamlineLoaded = false, optiScalerLoaded = false, optiScalerFeedFsrFg = false, enb = false, presentUpscaling = false, antiLag2 = false;
			Config::OptiScalerState optiScalerState = Config::OptiScalerState::kNone;
			std::uint32_t vendor = 0, maxGenerated = 1, rw = 0, rh = 0, dw = 0, dh = 0;
			float textureLodBias = 0.0f;
			double refresh = 0.0;
		};

		StatusCopy CopyStatus()
		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			StatusCopy c;
			c.upscalerProvider = st.upscalerProvider;
			c.frameGenProvider = st.frameGenProvider;
			c.frameGenState = st.frameGenState;
			c.frameGenRequested = st.frameGenRequested;
			c.neuralRendering = st.neuralRenderingStatus;
			c.notes = st.backendNotes;
			c.error = st.lastError;
			c.gpu = st.gpuName;
			c.capPacer = st.capPacer;
			c.versions = st.upscalerVersions;
			c.ffxLoaded = st.ffxLoaded;
			c.proxyActive = st.proxyActive;
			c.generating = st.frameGenerationRunning;
			c.streamlineLoaded = st.streamlineLoaded;
			c.optiScalerLoaded = st.optiScalerLoaded;
			c.optiScalerFeedFsrFg = st.optiScalerFeedFsrFg;
			c.optiScalerState = st.optiScalerState;
			c.optiScalerStatus = st.optiScalerStatus;
			c.optiScalerRoles = st.optiScalerRoles;
			c.enb = st.enbDetected;
			c.presentUpscaling = st.presentUpscaling;
			c.antiLag2 = st.antiLag2Available;
			c.vendor = st.vendorId;
			c.maxGenerated = std::max(1u, st.frameGenMaxGenerated);
			c.rw = st.renderWidth;
			c.rh = st.renderHeight;
			c.dw = st.displayWidth;
			c.dh = st.displayHeight;
			c.textureLodBias = st.textureLodBias;
			c.refresh = st.refreshRate;
			return c;
		}

		ImVec4 OptiScalerStateColor(Config::OptiScalerState a_state)
		{
			switch (a_state) {
			case Config::OptiScalerState::kOk: return kGreen;
			case Config::OptiScalerState::kWarn: return kYellow;
			case Config::OptiScalerState::kError: return kRed;
			default: return kGrey;
			}
		}

		// NVIDIA features need an NVIDIA GPU, or the spoof (experimental, with a DLSS-on-AMD layer).
		bool NvidiaUsable(const StatusCopy& a_st) { return a_st.vendor == kVendorNvidia || Config::Get().spoofNvidia.load(); }

		void RestartTag(bool a_restart)
		{
			if (!a_restart)
				return;
			ImGui::SameLine();
			ImGui::TextColored(kYellow, "[restart]");
		}

		void Hint(const char* a_text)
		{
			if (a_text && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("%s", a_text);
		}

		void SubNote(const char* a_text)
		{
			if (!a_text)
				return;
			ImGui::PushStyleColor(ImGuiCol_Text, kGrey);
			ImGui::TextWrapped("%s", a_text);
			ImGui::PopStyleColor();
		}

		bool BoolRow(const char* a_label, std::atomic<bool>& a_value, bool a_restart = false, const char* a_hint = nullptr)
		{
			bool v = a_value.load();
			const bool changed = ImGui::Checkbox(a_label, &v);
			Hint(a_hint);
			if (changed) {
				a_value = v;
				Config::MarkDirty();
			}
			RestartTag(a_restart);
			return changed;
		}

		struct Option
		{
			const char* label;
			bool available = true;
			const char* reason = nullptr;
		};

		void OptionCombo(const char* a_label, std::atomic<std::uint32_t>& a_value, const std::vector<Option>& a_options,
			bool a_restart = false, const char* a_hint = nullptr)
		{
			const auto current = std::min<std::uint32_t>(a_value.load(), static_cast<std::uint32_t>(a_options.size() - 1));
			ImGui::SetNextItemWidth(kControlWidth);
			if (ImGui::BeginCombo(a_label, a_options[current].label)) {
				for (std::uint32_t i = 0; i < a_options.size(); ++i) {
					const auto& o = a_options[i];
					if (ImGui::Selectable(o.label, i == current, o.available ? 0 : ImGuiSelectableFlags_Disabled)) {
						a_value = i;
						Config::MarkDirty();
					}
					if (!o.available && o.reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
						ImGui::SetTooltip("%s", o.reason);
				}
				ImGui::EndCombo();
			}
			Hint(a_hint);
			RestartTag(a_restart);
		}

		void HotkeyRow(const char* a_label, Config::Hotkey& a_hotkey)
		{
			ImGui::PushID(a_label);
			ImGui::Text("%s:", a_label);
			ImGui::SameLine();
			ImGui::TextColored(kGreen, "%s", Config::HotkeyName(a_hotkey).c_str());
			ImGui::SameLine();
			if (ImGui::Button("Rebind"))
				Hotkeys::BeginCapture(&a_hotkey);
			ImGui::SameLine();
			if (ImGui::Button("Clear")) {
				a_hotkey = {};
				Config::MarkDirty();
			}
			ImGui::PopID();
		}

		const char* const kUpscalerNames[] = { "AMD FSR", "Intel XeSS", "NVIDIA DLSS" };

		// Cached periodic scans (avoid re-reading INI files every frame).
		const std::vector<Diagnostics::Limiter>& CachedLimiters()
		{
			static std::vector<Diagnostics::Limiter> limiters;
			static std::uint64_t scannedMs = 0;
			if (GetTickCount64() - scannedMs > 1000) {
				limiters = Diagnostics::OtherLimiters();
				scannedMs = GetTickCount64();
			}
			return limiters;
		}

		const std::vector<std::string>& CachedEnbWarnings()
		{
			static std::vector<std::string> warnings;
			static std::uint64_t scannedMs = 0;
			if (GetTickCount64() - scannedMs > 2000) {
				warnings = Diagnostics::EnbSettingWarnings();
				scannedMs = GetTickCount64();
			}
			return warnings;
		}

		// ---- restart banner -------------------------------------------------------------------
		void RenderPending(const StatusCopy& a_st)
		{
			auto& s = Config::Get();
			const auto& start = Config::Startup();
			std::vector<std::string> pending;
			if (s.frameGenBackend.load() == 2 && !a_st.streamlineLoaded && start.frameGenBackend != 2)
				pending.push_back("DLSS-G frame generator (NVIDIA Streamline loads at startup)");
			if (s.replaceSwapChain.load() != start.replaceSwapChain)
				pending.push_back(std::format("Replace swap chain: {}", s.replaceSwapChain.load() ? "on" : "off"));
			if (s.renderSmallerWithEnb.load() != start.renderSmallerWithEnb)
				pending.push_back(std::format("Render smaller for more FPS: {}", s.renderSmallerWithEnb.load() ? "on" : "off"));
			else if (s.renderSmallerWithEnb.load() && s.enbQuality.load() != start.enbQuality)
				pending.push_back("Render size (ENB)");
			if (s.enbTextureSharpening.load() != start.enbTextureSharpening)
				pending.push_back(std::format("Texture sharpening: {}", s.enbTextureSharpening.load() ? "on" : "off"));
			if (s.spoofNvidia.load() != start.spoofNvidia)
				pending.push_back(std::format("GPU spoof: {}", s.spoofNvidia.load() ? "on" : "off"));
			if (s.optiScaler.load() != start.optiScaler)
				pending.push_back(std::format("OptiScaler passthrough: {}", s.optiScaler.load() ? "on" : "off"));
			if (s.upscalerBackend.load() == 2 && !a_st.streamlineLoaded && start.upscalerBackend != 2)
				pending.push_back("DLSS upscaler (NVIDIA Streamline loads at startup)");
			if (pending.empty())
				return;
			ImGui::TextColored(kYellow, "Restart Skyrim to apply:");
			for (const auto& p : pending)
				ImGui::BulletText("%s", p.c_str());
			ImGui::Spacing();
		}

		// ---- compact top status strip ---------------------------------------------------------
		void RenderHeader(const StatusCopy& a_st)
		{
			auto& s = Config::Get();
			ImGui::Text("Slop Upscaling and Framegen %s", Config::kVersion);
			ImGui::SameLine();
			ImGui::TextColored(kGrey, "|");
			ImGui::SameLine();
			ImGui::Text("Mode:");
			ImGui::SameLine();
			ImGui::TextColored(kGreen, "%s", a_st.enb ? "ENB" : "Non-ENB");
			ImGui::SameLine();
			ImGui::TextColored(kGrey, "|");
			ImGui::SameLine();
			if (ImGui::Button("Save"))
				Config::Save();
			ImGui::SameLine();
			if (Config::dirty.load())
				ImGui::TextColored(kYellow, "Unsaved (auto-saves on close)");
			else
				ImGui::TextColored(kGrey, "Saved");

			const auto diag = Diagnostics::Current();
			const bool optiOk = (a_st.optiScalerState == Config::OptiScalerState::kOk);
			const bool optiFg = optiOk && a_st.optiScalerRoles.find("+ FG") != std::string::npos;
			if (!s.upscaling.load()) {
				ImGui::TextColored(kGrey, "Upscaler: off (game TAA)");
			} else if (optiOk) {
				ImGui::TextColored(kGreen, "Upscaler: OptiScaler (%ux%u -> %ux%u)", a_st.rw, a_st.rh, a_st.dw, a_st.dh);
			} else {
				const auto kind = a_st.enb ? std::min(s.enbUpscalerBackend.load(), 1u) : std::min(s.upscalerBackend.load(), 2u);
				const bool match = a_st.upscalerProvider.find(kind == 0 ? "FSR" : kind == 1 ? "XeSS" : "DLSS") != std::string::npos;
				ImGui::TextColored(match ? kGreen : kYellow, "Upscaler: %s (%ux%u -> %ux%u)",
					a_st.upscalerProvider.c_str(), a_st.rw, a_st.rh, a_st.dw, a_st.dh);
			}
			ImGui::SameLine();
			ImGui::TextColored(kGrey, "|");
			ImGui::SameLine();
			if (!a_st.proxyActive)
				ImGui::TextColored(kRed, "FG: unavailable");
			else
				ImGui::TextColored(a_st.generating ? kGreen : kYellow, "FG: %s (%s)",
					optiFg ? "OptiScaler" : a_st.frameGenProvider.c_str(), a_st.frameGenState.c_str());

			ImGui::Text("FPS: %.1f real -> %.1f shown%s (1%% low %.1f)",
				diag.realFps, diag.shownFps, diag.shownMeasured ? "" : " est.", diag.lowFps);
			ImGui::SameLine();
			ImGui::TextColored(kGrey, "|  %s (%.0f Hz)", a_st.gpu.c_str(), a_st.refresh);

			ImGui::TextColored(kGrey, "All settings apply live unless marked [restart]. Hover any option or open Guide for help.");

			if (!a_st.notes.empty())
				ImGui::TextColored(kYellow, "%s", a_st.notes.c_str());
			if (!a_st.error.empty())
				ImGui::TextColored(kRed, "%s", a_st.error.c_str());

			RenderPending(a_st);
		}

		// ---- Tab 1: General (everyday controls + collapsible Advanced sections) ---------------
		void Row(const char* a_name, const ImVec4& a_color, const std::string& a_value)
		{
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextColored(kGrey, "%s", a_name);
			ImGui::TableNextColumn();
			ImGui::TextColored(a_color, "%s", a_value.c_str());
		}

		void RenderAdvancedSections(const StatusCopy& a_st);

		void RenderGeneralTab(const StatusCopy& a_st)
		{
			auto& s = Config::Get();

			ImGui::SeparatorText(a_st.enb ? "Upscaling & Anti-Aliasing (ENB)" : "Upscaling & Anti-Aliasing");
			SubNote("Smooths jagged edges and can render at lower resolution for higher FPS.");
			BoolRow("Enable upscaling / anti-aliasing", s.upscaling, false,
				"Replaces Skyrim's built-in TAA with the selected upscaler.");

			if (s.upscaling.load()) {
				if (a_st.optiScalerLoaded)
					ImGui::TextColored(kBlue, "OptiScaler active: Slop feeds this upscaler into OptiScaler (pick OptiScaler's output in the OptiScaler tab).");
				if (a_st.enb) {
					OptionCombo("Upscaler##enb", s.enbUpscalerBackend, { { "AMD FSR" }, { "Intel XeSS" } }, false,
						"AMD FSR (FSR 3/4) or Intel XeSS. Switches live.");
					if (s.enbUpscalerBackend.load() == 1u && !a_st.upscalerProvider.starts_with("XeSS") && a_st.upscalerProvider != "not created")
						ImGui::TextColored(kYellow, "Intel XeSS unavailable; running %s instead.", a_st.upscalerProvider.c_str());

					BoolRow("Render smaller for more FPS", s.renderSmallerWithEnb, true,
						"Renders Skyrim and ENB at a lower resolution, then upscales to full display size.\n"
						"Off: runs at native 100% resolution as anti-aliasing.");
					if (s.renderSmallerWithEnb.load()) {
						OptionCombo("Render size##enb", s.enbQuality,
							{ { "Native (100%)", false, "Turn 'Render smaller' off for native" }, { "Quality (67%)" }, { "Balanced (59%)" }, { "Performance (50%)" }, { "Ultra Performance (33%)" } },
							true, "Internal resolution for Skyrim and ENB when 'Render smaller' is enabled.");
						SubNote("67% (Quality) = best balance of FPS and clarity; lower % = more FPS. Turn 'Render smaller' off for native 100%.");
					}

					float sharp = s.enbSharpness.load();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::SliderFloat("Sharpness##enb", &sharp, 0.0f, 1.0f, "%.2f")) {
						s.enbSharpness = std::clamp(sharp, 0.0f, 1.0f);
						Config::MarkDirty();
					}
					Hint("Contrast-adaptive sharpening (0 = off, 0.50-0.65 = crisp). Works for both FSR and XeSS.");

					for (const auto& w : CachedEnbWarnings())
						ImGui::TextColored(kYellow, "%s", w.c_str());
				} else {
					const bool nv = NvidiaUsable(a_st);
					OptionCombo("Upscaler##nonenb", s.upscalerBackend,
						{ { "AMD FSR", a_st.ffxLoaded, "AMD runtime DLLs not found" },
							{ "Intel XeSS (any GPU)" },
							{ "NVIDIA DLSS / DLAA", nv, "Needs an NVIDIA RTX GPU (or GPU spoof below)" } },
						s.upscalerBackend.load() == 2 && !a_st.streamlineLoaded,
						"FSR and XeSS switch live. DLSS needs a restart the first time it is selected.");

					static const char* const kQualities[] = { "Native AA (100%)", "Quality (67%)", "Balanced (59%)", "Performance (50%)", "Ultra Performance (33%)" };
					int q = static_cast<int>(std::min<std::uint32_t>(s.quality.load(), 4));
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::Combo("Quality##nonenb", &q, kQualities, 5)) {
						s.quality = static_cast<std::uint32_t>(std::clamp(q, 0, 4));
						Config::MarkDirty();
					}
					Hint("Lower percentage = higher FPS. Native AA renders at 100% for maximum sharpness.");
					SubNote("100% (Native AA) = sharpest; 67% (Quality) = best FPS/quality balance.");

					float sharp = s.sharpness.load();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::SliderFloat("Sharpness##nonenb", &sharp, 0.0f, 1.0f, "%.2f")) {
						s.sharpness = std::clamp(sharp, 0.0f, 1.0f);
						Config::MarkDirty();
					}
					Hint("Contrast-adaptive sharpening (0 = off, 0.50-0.65 = crisp). Works for FSR and XeSS (ignored by DLSS).");
				}
			}

			ImGui::Spacing();
			ImGui::SeparatorText("Frame Generation");
			SubNote("Generates extra frames between real ones for smoother motion (e.g. 40 real -> 80 shown at 2x).");
			const bool fgBackendLockedByOpti = a_st.optiScalerLoaded;
			const bool fgPassthroughByOpti = a_st.optiScalerLoaded && !a_st.optiScalerFeedFsrFg;
			if (fgPassthroughByOpti)
				ImGui::TextColored(kBlue, "Controlled by OptiScaler (passthrough mode; FPS readout shows real FPS, not OptiFG).");
			else if (fgBackendLockedByOpti)
				ImGui::TextColored(kBlue, "Controlled by OptiScaler (Slop feeds frame data + HUD-less to OptiScaler).");
			ImGui::BeginDisabled(!a_st.proxyActive || fgPassthroughByOpti);
			BoolRow("Enable frame generation", s.frameGeneration, false,
				"Generates intermediate frames to multiply displayed smoothness.");
			ImGui::EndDisabled();
			if (!a_st.proxyActive)
				ImGui::TextColored(kRed, "Unavailable this session: %s", a_st.frameGenState.c_str());

			ImGui::BeginDisabled(fgBackendLockedByOpti);
			const bool nv = NvidiaUsable(a_st);
			OptionCombo("Frame generator", s.frameGenBackend,
				{ { "AMD FSR FG (any GPU, 2x)" },
					{ "Intel XeFG (best on Intel Arc)" },
					{ "NVIDIA DLSS-G (RTX 40/50)", nv, "Needs an NVIDIA RTX 40/50 GPU" } },
				s.frameGenBackend.load() == 2 && !a_st.streamlineLoaded,
				"FSR FG and XeFG switch live. DLSS-G needs a restart the first time it is selected.");

			const auto wantedFg = std::min(s.frameGenBackend.load(), 2u);
			const bool restartPending = wantedFg == 2 && !a_st.streamlineLoaded;
			const bool activeIsFsr = a_st.frameGenProvider.starts_with("FSR");
			if (wantedFg != 0 && (restartPending || !activeIsFsr)) {
				const std::uint32_t maxGen = restartPending ? 3u : std::min(3u, a_st.maxGenerated);
				std::vector<std::string> labels;
				for (std::uint32_t i = 1; i <= maxGen; ++i)
					labels.push_back(std::format("{}x", i + 1));
				int m = static_cast<int>(std::clamp<std::uint32_t>(s.dlssgGenerated.load(), 1, maxGen)) - 1;
				ImGui::SetNextItemWidth(kControlWidth);
				if (ImGui::BeginCombo("Multiplier", labels[static_cast<std::size_t>(m)].c_str())) {
					for (int i = 0; i < static_cast<int>(labels.size()); ++i) {
						if (ImGui::Selectable(labels[static_cast<std::size_t>(i)].c_str(), i == m)) {
							s.dlssgGenerated = static_cast<std::uint32_t>(i + 1);
							Config::MarkDirty();
						}
					}
					ImGui::EndCombo();
				}
				Hint("Total frames displayed per real rendered frame (2x = 1 generated, 3x = 2, 4x = 3).");
			}
			ImGui::EndDisabled();

			ImGui::Spacing();
			ImGui::SeparatorText("OptiScaler");
			SubNote("Optional wrapper for FSR 4 / OptiFG and extra tweaks. Leave off unless you installed OptiScaler.");
			BoolRow("Enable OptiScaler", s.optiScaler, true,
				"Loads Data\\OptiScaler\\OptiScaler.asi (rename OptiScaler's DLL to OptiScaler.asi) and hands upscaling & frame generation to OptiScaler.\n"
				"Configure OptiScaler in the OptiScaler tab, or press Insert in-game.");
			const bool optiChanged = s.optiScaler.load() != Config::Startup().optiScaler;
			if (optiChanged) {
				ImGui::TextColored(kYellow, "OptiScaler: restart required (currently: %s)", a_st.optiScalerStatus.c_str());
			} else if (a_st.optiScalerLoaded || s.optiScaler.load()) {
				ImGui::TextColored(OptiScalerStateColor(a_st.optiScalerState), "OptiScaler: %s", a_st.optiScalerStatus.c_str());
			} else {
				ImGui::TextColored(kGrey, "OptiScaler: off (place OptiScaler.asi + OptiScaler.ini in Data\\OptiScaler\\)");
			}

			ImGui::Spacing();
			ImGui::SeparatorText("FPS Limit");
			SubNote("Caps displayed FPS. On FreeSync/G-Sync monitors, click the (VRR) button.");
			if (s.forceUnlockFramerate.load()) {
				ImGui::TextColored(kYellow, "Force override VSync & FPS cap is enabled (see VSync, Overrides & Other Limiters below).");
			} else {
				int cap = static_cast<int>(s.fpsCap.load());
				ImGui::SetNextItemWidth(140.0f);
				if (ImGui::InputInt("FPS cap (0 = off)", &cap, 1, 10)) {
					s.fpsCap = static_cast<std::uint32_t>(std::clamp(cap, 0, 1000));
					Config::MarkDirty();
				}
				Hint("Caps displayed frames (with 2x FG, 140 cap = 70 real FPS).");
				if (a_st.refresh > 1.0) {
					const int vrr = std::max(30, static_cast<int>(a_st.refresh) - 3);
					ImGui::SameLine();
					if (ImGui::Button(std::format("{} (VRR)", vrr).c_str())) {
						s.fpsCap = static_cast<std::uint32_t>(vrr);
						Config::MarkDirty();
					}
					Hint("Sets cap to monitor refresh minus 3 FPS (recommended for FreeSync/G-Sync).");
					ImGui::SameLine();
					if (ImGui::Button("Off")) {
						s.fpsCap = 0;
						Config::MarkDirty();
					}
				}
				const auto ourCap = static_cast<double>(s.fpsCap.load());
				for (const auto& l : CachedLimiters()) {
					if (l.active && l.fps > 0.0 && (ourCap == 0.0 || l.fps < ourCap - 0.5)) {
						ImGui::TextColored(kYellow, "Note: %s is limiting FPS to %.0f (see VSync, Overrides & Other Limiters below).", l.name.c_str(), l.fps);
						break;
					}
				}
			}

			ImGui::Spacing();
			ImGui::SeparatorText("Advanced");
			RenderAdvancedSections(a_st);
		}

		// ---- Tab 2: Overlay & Hotkeys ---------------------------------------------------------
		void RenderOverlayHotkeysTab()
		{
			auto& s = Config::Get();

			ImGui::SeparatorText("Performance Overlay");
			BoolRow("Show performance overlay", s.showOverlay, false,
				"Displays a compact live stats widget in the corner of the screen.");
			OptionCombo("Position", s.overlayCorner, { { "Top left" }, { "Top right" }, { "Bottom left" }, { "Bottom right" } }, false);
			OptionCombo("Size", s.overlaySize, { { "Small" }, { "Normal" }, { "Large" } }, false);

			ImGui::Spacing();
			ImGui::Text("Displayed metrics:");
			if (ImGui::BeginTable("overlayItems", 2, ImGuiTableFlags_SizingStretchProp)) {
				auto item = [](const char* a_label, std::atomic<bool>& a_value) {
					ImGui::TableNextColumn();
					bool v = a_value.load();
					if (ImGui::Checkbox(a_label, &v)) {
						a_value = v;
						Config::MarkDirty();
					}
				};
				item("Version header", s.overlayVersion);
				item("Real FPS", s.overlayRealFps);
				item("Shown FPS (with generated)", s.overlayShownFps);
				item("Frame time (ms)", s.overlayFrameTime);
				item("1% low FPS", s.overlayLows);
				item("Frame-time graph", s.overlayGraph);
				item("Upscaler + resolution", s.overlayUpscaler);
				item("Frame generator + state", s.overlayFrameGen);
				item("Low latency mode", s.overlayLatency);
				item("GPU name", s.overlayGpu);
				item("VRAM usage", s.overlayVram);
				item("CPU usage (system + game)", s.overlayCpu);
				item("RAM usage (game + system)", s.overlayRam);
				item("GPU time (AA / FG)", s.overlayGpuTime);
				ImGui::EndTable();
			}

			ImGui::Spacing();
			ImGui::SeparatorText("Hotkeys");
			if (Hotkeys::IsCapturing())
				ImGui::TextColored(kYellow, "Press one or two keys... (Esc cancels)");
			HotkeyRow("Toggle frame generation", s.toggleFrameGeneration);
			HotkeyRow("Toggle upscaling", s.toggleUpscaling);
			HotkeyRow("Toggle overlay", s.toggleOverlay);
		}

		// ---- Advanced collapsible sections (shown at the bottom of General) -------------------
		void RenderAdvancedSections(const StatusCopy& a_st)
		{
			auto& s = Config::Get();
			const bool nv = NvidiaUsable(a_st);

			ImGui::TextColored(kGrey, "Smart defaults are already set. Most players never need to change anything here.");
			ImGui::Spacing();

			if (ImGui::CollapsingHeader("Detailed Status")) {
				if (ImGui::BeginTable("advStatus", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
					if (!s.upscaling.load()) {
						Row("Upscaler", kGrey, "off (game TAA)");
					} else {
						const auto kind = a_st.enb ? std::min(s.enbUpscalerBackend.load(), 1u) : std::min(s.upscalerBackend.load(), 2u);
						const std::string wanted = kUpscalerNames[kind];
						const bool match = a_st.upscalerProvider.find(kind == 0 ? "FSR" : kind == 1 ? "XeSS" : "DLSS") != std::string::npos;
						Row("Upscaler", match ? kGreen : kYellow, match ? a_st.upscalerProvider : std::format("{} (selected: {})", a_st.upscalerProvider, wanted));
						Row("Resolution", kWhite, std::format("{}x{} -> {}x{}", a_st.rw, a_st.rh, a_st.dw, a_st.dh));
					}
					if (!a_st.proxyActive) {
						Row("Frame generator", kRed, "none");
						Row("Frame generation", kRed, a_st.frameGenState);
					} else {
						Row("Frame generator", kGreen, a_st.frameGenProvider);
						Row("Frame generation", a_st.generating ? kGreen : kYellow, a_st.frameGenState);
						const auto diag = Diagnostics::Current();
						Row("Frames shown per real", kWhite, diag.generating ? std::format("{}x", diag.generatedPerReal + 1) : std::string("1x"));
					}
					Row("GPU time", kWhite, std::format("upscaling/AA {:.2f} ms, frame gen {:.2f} ms",
						Interop::GpuMs(Interop::kScopeUpscale), Interop::GpuMs(Interop::kScopeFrameGen)));
					Row("Display", kWhite, std::format("{:.0f} Hz", a_st.refresh));
					Row("GPU", kWhite, a_st.gpu);
					if (a_st.enb)
						Row("ENB session", kWhite, a_st.presentUpscaling ? std::format("render smaller (LOD bias {:.2f})", a_st.textureLodBias) : std::string("native AA"));
					if (s.neuralRendering.load())
						Row("Neural Rendering", kWhite, a_st.neuralRendering);
					ImGui::EndTable();
				}
			}

			if (ImGui::CollapsingHeader("Upscaler Fine-Tuning")) {
				if (a_st.enb) {
					const auto current = Config::GetEnbUpscalerVersion();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::BeginCombo("FSR version (ENB)", current.c_str())) {
						for (const char* v : { "FSR 3", "FSR 4", "Auto" }) {
							const std::string sv = v;
							if (ImGui::Selectable(sv == "FSR 3" ? "FSR 3 (newest 3.x, fast)" : sv == "FSR 4" ? "FSR 4 (newest 4.x, best quality)" : "Auto", current == v)) {
								Config::SetEnbUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						for (const auto& v : a_st.versions) {
							if (ImGui::Selectable(v.c_str(), current == v)) {
								Config::SetEnbUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						ImGui::EndCombo();
					}
					Hint("FSR 4 looks cleanest; FSR 3 is faster on older GPUs. Used when AMD FSR is selected.");

					BoolRow("Native-resolution UI (ENB)", s.enbSharpUI, false,
						"Draws HUD and menus at full display resolution on top of the upscaled world when rendering smaller.");
					BoolRow("Texture sharpening (ENB)", s.enbTextureSharpening, true,
						"Applies negative texture LOD bias so world textures stay crisp.");
				} else {
					const auto current = Config::GetUpscalerVersion();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::BeginCombo("FSR version", current.c_str())) {
						if (ImGui::Selectable("Auto (newest supported)", current == "Auto")) {
							Config::SetUpscalerVersion("Auto");
							Config::MarkDirty();
						}
						for (const auto& v : a_st.versions) {
							if (ImGui::Selectable(v.c_str(), current == v)) {
								Config::SetUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						ImGui::EndCombo();
					}
					Hint("Auto picks the newest FSR version supported by your GPU/driver.");

					static const char* const kPresets[] = { "Default", "J", "K", "L", "M" };
					int p = static_cast<int>(std::min<std::uint32_t>(s.dlssPreset.load(), 4));
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::Combo("DLSS preset", &p, kPresets, 5)) {
						s.dlssPreset = static_cast<std::uint32_t>(std::clamp(p, 0, 4));
						Config::MarkDirty();
					}
					Hint("NVIDIA DLSS model preset (Default lets the driver pick).");

					ImGui::BeginDisabled(!nv);
					BoolRow("DLSS 5 Neural Rendering", s.neuralRendering, false, "Experimental NVIDIA-only post-upscale pass (requires nvngx_dlssnr.dll).");
					if (s.neuralRendering.load()) {
						float intensity = s.neuralRenderingIntensity.load();
						ImGui::SetNextItemWidth(kControlWidth);
						if (ImGui::SliderFloat("Neural Rendering intensity", &intensity, 0.0f, 1.0f, "%.2f")) {
							s.neuralRenderingIntensity = std::clamp(intensity, 0.0f, 1.0f);
							Config::MarkDirty();
						}
					}
					ImGui::EndDisabled();
				}
			}

			if (ImGui::CollapsingHeader("Frame Generation & Latency")) {
				SubNote("Controls input lag reduction and when frame generation stays active.");
				const auto wantedFg = std::min(s.frameGenBackend.load(), 2u);
				const char* llLabel = wantedFg == 2 ? "Low latency (NVIDIA Reflex)" :
				                      wantedFg == 1 ? "Low latency (Intel XeLL)" :
				                                      "Low latency (AMD Anti-Lag 2)";
				ImGui::BeginDisabled(a_st.optiScalerLoaded);
				OptionCombo(llLabel, s.reflexMode,
					{ { "Off" }, { "On" }, { "On + boost", wantedFg == 2, "Boost is NVIDIA Reflex only" } },
					false, "Reduces input lag, especially helpful with frame generation.");
				ImGui::EndDisabled();
				if (a_st.optiScalerLoaded)
					ImGui::TextColored(kBlue, "Low latency handled by OptiScaler.");
				else if (wantedFg != 0 && s.frameGeneration.load() && s.reflexMode.load() == 0)
					ImGui::TextColored(kGrey, "XeFG/DLSS-G keep low latency active while generating frames.");
				else if (wantedFg == 0)
					ImGui::TextColored(a_st.antiLag2 ? kGreen : kGrey,
						a_st.antiLag2 ? "AMD Anti-Lag 2 active." : "AMD Anti-Lag 2 unavailable on this GPU/driver.");

				ImGui::BeginDisabled(!a_st.proxyActive);
				BoolRow("Allow in menus", s.frameGenerationInMenus, false,
					"Keep interpolating while pause/inventory menus are open (without motion vectors).");
				BoolRow("Allow in loading screens", s.frameGenerationInLoading, false,
					"Keep generating frames during loading screens.");
				BoolRow("Allow below 120 Hz", s.frameGenerationLowRefresh, false,
					"Permits FG on monitors below 120 Hz (adds more noticeable input latency).");
				BoolRow("VRR pacing (refresh - 3 when VSync is off)", s.frameLimiter, false,
					"Automatically paces shown frames just below monitor refresh rate for smooth VRR.");
				ImGui::EndDisabled();
				BoolRow("Replace swap chain (required for frame generation)", s.replaceSwapChain, true,
					"Lets ENB/ReShade render into this plugin's swap chain. Turn off to disable FG while keeping upscaling.");
			}

			if (ImGui::CollapsingHeader("VSync, Overrides & Other Limiters")) {
				SubNote("Manages VSync and checks if another mod, ENB, or GPU driver is capping your FPS.");
				ImGui::BeginDisabled(s.forceUnlockFramerate.load());
				OptionCombo("VSync", s.vsyncOverride, { { "Auto (off during FG)" }, { "Force off" }, { "Force on" } }, false,
					"Auto disables VSync during frame generation to prevent stutter and latency.");
				ImGui::EndDisabled();
				ImGui::TextColored(kGrey, "Active pacer: %s", a_st.capPacer.empty() ? "off" : a_st.capPacer.c_str());

				BoolRow("Force override VSync & FPS cap", s.forceUnlockFramerate, false,
					"Forces VSync off (ALLOW_TEARING), clears Skyrim's iVSyncPresentInterval, and disables plugin/XeLL caps.");
				ImGui::Spacing();
				ImGui::Text("Other active limiters:");
				const auto ourCap = static_cast<double>(s.fpsCap.load());
				for (const auto& l : CachedLimiters()) {
					ImVec4 color = kGrey;
					std::string value = l.active ? (l.fps > 0.0 ? std::format("{:.0f} fps", l.fps) : std::string("active, value unknown")) : std::string("off");
					if (l.active && l.fps > 0.0 && (ourCap == 0.0 || l.fps < ourCap - 0.5)) {
						color = kRed;
						value += ourCap > 0.0 ? " - lower than your cap, it wins" : " - limits the frame rate";
					} else if (l.active && l.fps <= 0.0) {
						color = kYellow;
					} else if (l.active) {
						color = kGreen;
						value += " - higher than your cap, no effect";
					}
					ImGui::BulletText("%s:", l.name.c_str());
					ImGui::SameLine();
					ImGui::TextColored(color, "%s", value.c_str());
					if (!l.how.empty() && ImGui::IsItemHovered())
						ImGui::SetTooltip("%s", l.how.c_str());
				}
			}

			if (ImGui::CollapsingHeader("Inactive Profile & GPU Spoof")) {
				SubNote("Pre-configure the mode you aren't using right now (ENB vs Non-ENB), or enable NVIDIA GPU spoof.");
				BoolRow("Report GPU as NVIDIA to DLSS components", s.spoofNvidia, true,
					"For third-party DLSS-on-AMD translation layers only. Does nothing on its own.");
				ImGui::Spacing();
				ImGui::TextColored(kGrey, "Pre-configure %s profile (not active right now):", a_st.enb ? "Non-ENB" : "ENB");
				if (a_st.enb) {
					OptionCombo("Non-ENB Upscaler", s.upscalerBackend,
						{ { "AMD FSR", a_st.ffxLoaded, "AMD runtime DLLs not found" }, { "Intel XeSS (any GPU)" }, { "NVIDIA DLSS / DLAA", nv, "Needs NVIDIA RTX" } }, false);
					static const char* const kQualities[] = { "Native AA (100%)", "Quality (67%)", "Balanced (59%)", "Performance (50%)", "Ultra Performance (33%)" };
					int q = static_cast<int>(std::min<std::uint32_t>(s.quality.load(), 4));
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::Combo("Non-ENB Quality", &q, kQualities, 5)) {
						s.quality = static_cast<std::uint32_t>(std::clamp(q, 0, 4));
						Config::MarkDirty();
					}
					float sharp = s.sharpness.load();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::SliderFloat("Non-ENB Sharpness", &sharp, 0.0f, 1.0f, "%.2f")) {
						s.sharpness = std::clamp(sharp, 0.0f, 1.0f);
						Config::MarkDirty();
					}
					const auto current = Config::GetUpscalerVersion();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::BeginCombo("Non-ENB FSR version", current.c_str())) {
						if (ImGui::Selectable("Auto (newest supported)", current == "Auto")) {
							Config::SetUpscalerVersion("Auto");
							Config::MarkDirty();
						}
						for (const auto& v : a_st.versions) {
							if (ImGui::Selectable(v.c_str(), current == v)) {
								Config::SetUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						ImGui::EndCombo();
					}
					static const char* const kPresets[] = { "Default", "J", "K", "L", "M" };
					int p = static_cast<int>(std::min<std::uint32_t>(s.dlssPreset.load(), 4));
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::Combo("Non-ENB DLSS preset", &p, kPresets, 5)) {
						s.dlssPreset = static_cast<std::uint32_t>(std::clamp(p, 0, 4));
						Config::MarkDirty();
					}
					ImGui::BeginDisabled(!nv);
					BoolRow("Non-ENB DLSS 5 Neural Rendering", s.neuralRendering, false,
						"Experimental NVIDIA-only post-upscale pass (requires nvngx_dlssnr.dll).");
					if (s.neuralRendering.load()) {
						float intensity = s.neuralRenderingIntensity.load();
						ImGui::SetNextItemWidth(kControlWidth);
						if (ImGui::SliderFloat("Non-ENB Neural Rendering intensity", &intensity, 0.0f, 1.0f, "%.2f")) {
							s.neuralRenderingIntensity = std::clamp(intensity, 0.0f, 1.0f);
							Config::MarkDirty();
						}
					}
					ImGui::EndDisabled();
				} else {
					OptionCombo("ENB Upscaler", s.enbUpscalerBackend, { { "AMD FSR" }, { "Intel XeSS" } }, false);
					BoolRow("ENB Render smaller for more FPS", s.renderSmallerWithEnb, true);
					ImGui::BeginDisabled(!s.renderSmallerWithEnb.load());
					OptionCombo("ENB Render size", s.enbQuality,
						{ { "Native (100%)", false, "Turn 'Render smaller' off" }, { "Quality (67%)" }, { "Balanced (59%)" }, { "Performance (50%)" }, { "Ultra Performance (33%)" } }, true);
					ImGui::EndDisabled();
					float sharp = s.enbSharpness.load();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::SliderFloat("ENB Sharpness", &sharp, 0.0f, 1.0f, "%.2f")) {
						s.enbSharpness = std::clamp(sharp, 0.0f, 1.0f);
						Config::MarkDirty();
					}
					const auto current = Config::GetEnbUpscalerVersion();
					ImGui::SetNextItemWidth(kControlWidth);
					if (ImGui::BeginCombo("ENB FSR version", current.c_str())) {
						for (const char* v : { "FSR 3", "FSR 4", "Auto" }) {
							const std::string sv = v;
							if (ImGui::Selectable(sv == "FSR 3" ? "FSR 3 (newest 3.x, fast)" : sv == "FSR 4" ? "FSR 4 (newest 4.x, best quality)" : "Auto", current == v)) {
								Config::SetEnbUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						for (const auto& v : a_st.versions) {
							if (ImGui::Selectable(v.c_str(), current == v)) {
								Config::SetEnbUpscalerVersion(v);
								Config::MarkDirty();
							}
						}
						ImGui::EndCombo();
					}
					BoolRow("ENB Native-resolution UI", s.enbSharpUI, false,
						"Draws HUD and menus at full display resolution on top of the upscaled world when rendering smaller.");
					BoolRow("ENB Texture sharpening", s.enbTextureSharpening, true,
						"Applies negative texture LOD bias so world textures stay crisp.");
				}
			}

			if (ImGui::CollapsingHeader("Conflicting Mods")) {
				const auto conflicts = Diagnostics::Conflicts();
				if (conflicts.empty())
					ImGui::TextColored(kGreen, "None detected");
				for (const auto& c : conflicts) {
					ImGui::TextColored(c.blocking ? kRed : (c.area == "Info" ? kGreen : kYellow), "%s  [%s]", c.name.c_str(), c.area.c_str());
					ImGui::TextWrapped("    %s", c.effect.c_str());
				}
				if (ImGui::Button("Rescan"))
					Diagnostics::ScanConflicts();
			}

			if (ImGui::CollapsingHeader("Diagnostics & Bug Reports")) {
				BoolRow("Log frame statistics every second", s.diagnosticsLog, false,
					"Writes periodic FPS and frame-time lines to FSR4Standalone.log.");
				static std::string exported;
				if (ImGui::Button("Export diagnostics")) {
					exported = Diagnostics::Export();
					if (exported.empty())
						exported = "Export failed - see FSR4Standalone.log";
				}
				if (!exported.empty())
					ImGui::TextWrapped("%s", exported.c_str());

				ImGui::Spacing();
				if (ImGui::CollapsingHeader("Developer debugging (leave at default)")) {
					ImGui::TextColored(kGrey, "Only for troubleshooting visual bugs with the mod author; not saved.");
					if (ImGui::Button("Log full-screen passes (next frame)"))
						Upscaler::RequestPassDump();
					ImGui::SameLine();
					ImGui::TextDisabled("Close menu after clicking ([PassDump] in log)");
					{
						int skip = Upscaler::GetSkipPostPass();
						ImGui::SetNextItemWidth(180.0f);
						if (ImGui::SliderInt("Skip post-processing pass", &skip, 0, 20))
							Upscaler::SetSkipPostPass(skip);
						ImGui::SameLine();
						ImGui::TextDisabled("0 = none (last frame: %d passes)", Upscaler::PostPassCount());
					}
					{
						bool ignore = Upscaler::GetIgnoreReactive();
						if (ImGui::Checkbox("FSR without reactive mask", &ignore))
							Upscaler::SetIgnoreReactive(ignore);
					}
				}
			}
		}

		// ---- Tab: OptiScaler (OptiScaler-style 2-column layout + full INI editor) -------------
		void RenderOptiScalerEntry(std::size_t a_idx, const char* a_idSuffix, int& a_capturingIdx, float a_maxWidth = 152.0f,
			const char* a_displayLabel = nullptr, const char* a_plainHint = nullptr)
		{
			auto& entries = OptiScalerIni::Entries();
			if (a_idx >= entries.size())
				return;
			auto& e = entries[a_idx];
			const bool changed = e.value != e.originalValue;
			const char* visibleLabel = (a_displayLabel && a_displayLabel[0] != '\0') ? a_displayLabel : e.key.c_str();
			const std::string id = std::format("{}##opti_{}_{}", visibleLabel, a_idx, a_idSuffix);
			std::string tooltip;
			if (a_plainHint && a_plainHint[0] != '\0')
				tooltip = a_plainHint;
			if (a_displayLabel && a_displayLabel[0] != '\0') {
				if (!tooltip.empty())
					tooltip += '\n';
				tooltip += std::format("INI: [{}] {}", e.section, e.key);
			}
			if (!e.comment.empty()) {
				if (!tooltip.empty())
					tooltip += "\n\n";
				tooltip += e.comment;
			}
			const char* tipPtr = tooltip.empty() ? nullptr : tooltip.c_str();

			ImVec2 avail{};
			ImGui::GetContentRegionAvail(&avail);
			const float itemW = std::clamp(avail.x * 0.40f, 100.0f, a_maxWidth);

			if (e.kind == OptiScalerIni::WidgetKind::kHotkey) {
				const bool capturing = (a_capturingIdx == static_cast<int>(a_idx));
				if (capturing) {
					if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
						a_capturingIdx = -1;
					} else {
						static constexpr int kCandidateVks[] = {
							VK_INSERT, VK_HOME, VK_END, VK_DELETE, VK_PRIOR, VK_NEXT, VK_PAUSE, VK_SCROLL, VK_BACK, VK_TAB, VK_OEM_3,
							VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
							VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9
						};
						int hit = 0;
						for (int vk : kCandidateVks) {
							if (GetAsyncKeyState(vk) & 0x8000) { hit = vk; break; }
						}
						if (!hit) {
							for (int vk = '0'; vk <= '9'; ++vk)
								if (GetAsyncKeyState(vk) & 0x8000) { hit = vk; break; }
						}
						if (!hit) {
							for (int vk = 'A'; vk <= 'Z'; ++vk)
								if (GetAsyncKeyState(vk) & 0x8000) { hit = vk; break; }
						}
						if (hit) {
							e.value = OptiScalerIni::FormatVkValue(hit);
							a_capturingIdx = -1;
						}
					}
				}
				const std::string btnText = capturing ? "Key? (Esc)" : OptiScalerIni::VkDisplayName(e.value);
				const float hkReserve = e.acceptsAuto ? 148.0f : 112.0f;
				const float hkBtnW = std::clamp(avail.x - hkReserve, 74.0f, 108.0f);
				if (ImGui::Button(std::format("{}##hk_{}_{}", btnText, a_idx, a_idSuffix).c_str(), ImVec2{ hkBtnW, 0.0f }))
					a_capturingIdx = capturing ? -1 : static_cast<int>(a_idx);
				Hint(tipPtr ? (tooltip + "\n\nNote: OptiScaler accepts a single key only; pressing its active key may also toggle its overlay.").c_str()
				            : "Single-key OptiScaler hotkey (two-key combos are not supported; pressing OptiScaler's active key may also toggle its overlay).");
				ImGui::SameLine();
				if (ImGui::SmallButton(std::format("Off##hkd_{}_{}", a_idx, a_idSuffix).c_str())) {
					e.value = "-1";
					if (capturing)
						a_capturingIdx = -1;
				}
				if (e.acceptsAuto) {
					ImGui::SameLine();
					if (ImGui::SmallButton(std::format("Auto##hka_{}_{}", a_idx, a_idSuffix).c_str())) {
						e.value = "auto";
						if (capturing)
							a_capturingIdx = -1;
					}
				}
				ImGui::SameLine();
				ImGui::Text("%s", visibleLabel);
			} else if (e.kind == OptiScalerIni::WidgetKind::kBoolAuto) {
				std::vector<const char*> opts;
				if (e.acceptsAuto)
					opts.push_back("auto");
				opts.push_back("true");
				opts.push_back("false");
				std::string vLow = e.value;
				std::ranges::transform(vLow, vLow.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				const char* preview = e.value.c_str();
				ImGui::SetNextItemWidth(itemW);
				if (ImGui::BeginCombo(id.c_str(), preview)) {
					for (const char* opt : opts) {
						const bool sel = (vLow == opt);
						if (ImGui::Selectable(opt, sel))
							e.value = opt;
					}
					ImGui::EndCombo();
				}
				Hint(tipPtr);
			} else if (e.kind == OptiScalerIni::WidgetKind::kEnum) {
				const auto choices = OptiScalerIni::EnumChoicesFor(e);
				std::string vLow = e.value;
				std::ranges::transform(vLow, vLow.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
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
						const bool sel = (vLow == c.value);
						if (ImGui::Selectable(c.label, sel))
							e.value = c.value;
					}
					ImGui::EndCombo();
				}
				Hint(tipPtr);
			} else {
				char buf[1024]{};
				std::strncpy(buf, e.value.c_str(), sizeof(buf) - 1);
				ImGui::SetNextItemWidth(itemW);
				if (ImGui::InputText(id.c_str(), buf, sizeof(buf)))
					e.value = buf;
				Hint(tipPtr);
			}

			if (e.acceptsAuto && e.kind != OptiScalerIni::WidgetKind::kHotkey && e.value != "auto") {
				ImGui::SameLine();
				if (ImGui::SmallButton(std::format("auto##rst_{}_{}", a_idx, a_idSuffix).c_str()))
					e.value = "auto";
			}
			if (changed) {
				ImGui::SameLine();
				ImGui::TextColored(kYellow, "*");
			}
			if (e.isDuplicate) {
				ImGui::SameLine();
				ImGui::TextColored(kYellow, "[dup]");
			}
		}

		void RenderOptiScalerTab(const StatusCopy& a_st)
		{
			auto& s = Config::Get();
			static bool initTried = false;
			static bool externalConflict = false;
			static std::string saveMsg;
			static bool saveMsgErr = false;
			static char filterBuf[128]{};
			static int capturingIdx = -1;
			static std::uint64_t lastDrawMs = 0;

			const std::uint64_t nowMs = GetTickCount64();
			if (capturingIdx >= 0 && lastDrawMs != 0 && (nowMs - lastDrawMs) > 250)
				capturingIdx = -1;  // menu closed or tab switched away (e.g. via Esc)
			lastDrawMs = nowMs;

			if (!initTried) {
				initTried = true;
				OptiScalerIni::Load();
			}

			// ---- Dark compact OptiScaler panel ------------------------------------------------
			ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{ 0.06f, 0.06f, 0.08f, 0.94f });
			ImGui::PushStyleColor(ImGuiCol_Border, ImVec4{ 0.24f, 0.27f, 0.34f, 0.85f });
			ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{ 0.13f, 0.14f, 0.18f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4{ 0.20f, 0.22f, 0.28f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4{ 0.26f, 0.29f, 0.36f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4{ 0.09f, 0.10f, 0.13f, 0.98f });
			ImGui::PushStyleColor(ImGuiCol_Header, ImVec4{ 0.16f, 0.18f, 0.24f, 0.90f });
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4{ 0.22f, 0.25f, 0.33f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{ 0.17f, 0.20f, 0.26f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{ 0.25f, 0.29f, 0.38f, 1.00f });
			ImGui::PushStyleColor(ImGuiCol_TableRowBg, ImVec4{ 0.08f, 0.08f, 0.11f, 0.55f });
			ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImVec4{ 0.11f, 0.11f, 0.15f, 0.55f });

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2{ 4.0f, 2.0f });
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{ 6.0f, 3.0f });
			ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2{ 5.0f, 2.0f });
			ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);

			if (ImGui::BeginChild("##optiPanel", ImVec2{ 0.0f, 0.0f }, ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY)) {
				// ---- Compact top toolbar (OptiScaler-style header bar) ------------------------
				BoolRow("Enable OptiScaler##optitab", s.optiScaler, true,
					"Loads Data\\OptiScaler\\OptiScaler.asi and hands off D3D12 upscaling / FSR FG + HUD-less to OptiScaler.");
				ImGui::SameLine();
				ImGui::TextColored(kGrey, "|");
				ImGui::SameLine();
				const bool optiChanged = s.optiScaler.load() != Config::Startup().optiScaler;
				if (optiChanged) {
					ImGui::TextColored(kYellow, "Restart required (%s)", a_st.optiScalerStatus.c_str());
				} else if (a_st.optiScalerState == Config::OptiScalerState::kOk) {
					ImGui::TextColored(OptiScalerStateColor(a_st.optiScalerState), "%s",
						a_st.optiScalerRoles.empty() ? a_st.optiScalerStatus.c_str() : a_st.optiScalerRoles.c_str());
				} else if (a_st.optiScalerState == Config::OptiScalerState::kWarn) {
					ImGui::TextColored(OptiScalerStateColor(a_st.optiScalerState), "%s", a_st.optiScalerStatus.c_str());
					if (a_st.optiScalerLoaded && !a_st.optiScalerRoles.empty()) {
						ImGui::SameLine();
						ImGui::TextColored(kBlue, "[%s]", a_st.optiScalerRoles.c_str());
					}
				} else {
					ImGui::TextColored(OptiScalerStateColor(a_st.optiScalerState), "%s", a_st.optiScalerStatus.c_str());
				}

				if (!OptiScalerIni::IsLoaded()) {
					ImGui::TextColored(kGrey, "INI: %s", OptiScalerIni::ResolvedPath().c_str());
					ImGui::Spacing();
					ImGui::TextColored(kYellow, "%s", OptiScalerIni::LastError().c_str());
					ImGui::TextWrapped("Place OptiScaler files in Data\\OptiScaler\\ (rename OptiScaler.dll to OptiScaler.asi) and click Reload.");
					if (ImGui::Button("Reload OptiScaler.ini")) {
						OptiScalerIni::Load();
						externalConflict = false;
						saveMsg.clear();
					}
				} else {
					if (ImGui::Button("Apply Skyrim Safe Defaults")) {
						OptiScalerIni::ApplySkyrimDefaults(a_st.vendor);
						saveMsg = "Applied Skyrim defaults (click Save OptiScaler.ini, then restart Skyrim).";
						saveMsgErr = false;
					}
					Hint("Sets Skyrim-safe defaults:\n"
					     "  [Upscalers] Dx12Upscaler=fsr31 (AMD/Intel; left unchanged on NVIDIA or unknown GPU)\n"
					     "  [FrameGen] Enabled=true, FGInput=fsrfg, FGOutput=fsrfg\n"
					     "  [FSRFG] AllowAsync=false, FramePacingTuning=false\n"
					     "  [FSR] FsrAgilitySDKUpgrade=false\n"
					     "  [Menu] OverlayMenu=true\n"
					     "  [Hotfix] ManualInputPolling=true\n"
					     "  [Log] LogToFile=true, LogLevel=2");
					ImGui::SameLine();
					const bool dirty = OptiScalerIni::IsDirty();
					if (ImGui::Button(dirty ? "Save OptiScaler.ini *" : "Save OptiScaler.ini")) {
						const auto r = OptiScalerIni::Save(false);
						if (r == OptiScalerIni::SaveResult::kOk) {
							externalConflict = false;
							saveMsg = "Saved OptiScaler.ini - restart Skyrim to apply changes.";
							saveMsgErr = false;
						} else if (r == OptiScalerIni::SaveResult::kChangedOnDisk) {
							externalConflict = true;
							saveMsg = "OptiScaler.ini changed on disk since it was loaded.";
							saveMsgErr = true;
						} else {
							saveMsg = OptiScalerIni::LastError();
							saveMsgErr = true;
						}
					}
					ImGui::SameLine();
					if (ImGui::Button("Reload")) {
						OptiScalerIni::Load();
						externalConflict = false;
						capturingIdx = -1;
						saveMsg = "Reloaded OptiScaler.ini from disk.";
						saveMsgErr = false;
					}
					ImGui::TextColored(kGrey, "File: %s", OptiScalerIni::ResolvedPath().c_str());

					if (OptiScalerIni::HasDualIni())
						ImGui::TextColored(kYellow, "Warning: two OptiScaler.ini files found (Data\\OptiScaler and game root) - edits may not apply.");

					if (externalConflict) {
						ImGui::TextColored(kYellow, "OptiScaler.ini was modified externally (e.g. by OptiScaler's overlay).");
						if (ImGui::Button("Overwrite Disk File")) {
							if (OptiScalerIni::Save(true) == OptiScalerIni::SaveResult::kOk) {
								externalConflict = false;
								saveMsg = "Overwrote OptiScaler.ini - restart Skyrim to apply changes.";
								saveMsgErr = false;
							} else {
								saveMsg = OptiScalerIni::LastError();
								saveMsgErr = true;
							}
						}
						ImGui::SameLine();
						if (ImGui::Button("Discard & Reload")) {
							OptiScalerIni::Load();
							externalConflict = false;
							capturingIdx = -1;
							saveMsg = "Reloaded external OptiScaler.ini.";
							saveMsgErr = false;
						}
					}

					if (!saveMsg.empty())
						ImGui::TextColored(saveMsgErr ? kRed : kYellow, "%s", saveMsg.c_str());
					else if (dirty)
						ImGui::TextColored(kYellow, "Unsaved edits to OptiScaler.ini (changes take effect after restarting Skyrim).");
					else if (OptiScalerIni::SavedThisSession())
						ImGui::TextColored(kYellow, "OptiScaler.ini saved this session - restart Skyrim to apply.");

					SubNote("Edits Data\\OptiScaler\\OptiScaler.ini (hover any field for its INI key and description). Click Save, then restart Skyrim.");

					// ---- OptiScaler-style compact 2-column main dashboard ---------------------
					auto& entries = OptiScalerIni::Entries();
					auto drawKey = [&](const char* a_sec, const char* a_key, const char* a_label, const char* a_hint) {
						if (auto* e = OptiScalerIni::Find(a_sec, a_key)) {
							const auto idx = static_cast<std::size_t>(e - entries.data());
							RenderOptiScalerEntry(idx, "q", capturingIdx, 152.0f, a_label, a_hint);
						}
					};

					if (ImGui::BeginTable("##optiDashboard", 2,
						ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_PadOuterX)) {
						ImGui::TableNextRow();

						// Left column: Upscalers & FSR, Sharpness & RCAS
						ImGui::TableSetColumnIndex(0);
						ImGui::SeparatorText("Upscalers & FSR");
						drawKey("Upscalers", "Dx12Upscaler", "Output Upscaler", "DX12 upscaler backend (fsr31 also handles FSR 4; auto = xess).");
						drawKey("FSR", "Fsr4Update", "FSR 4 Upgrade", "Updates FSR 3.X to FSR 4 (auto = true on RDNA2/3/4).");
						drawKey("FSR", "UpscalerIndex", "FSR Backend Version", "0 = FSR 4.0.2, 1 = FSR 3.1.5, 2 = FSR 2.3.4 (auto depends on GPU).");
						drawKey("FSR", "Fsr4Preset", "FSR 4 Quality Preset", "Internal FSR 4 preset (0 = Native AA .. 5 = Ultra Perf; auto = game default).");

						ImGui::SeparatorText("Sharpness & RCAS");
						drawKey("Sharpness", "OverrideSharpness", "Override Sharpness", "Overrides the game's sharpness parameter with the fixed value below.");
						drawKey("Sharpness", "Sharpness", "Sharpness Amount", "Sharpening strength (0.0 - 1.0, or up to 1.3 with RCAS; auto = 0.3).");
						drawKey("CAS", "Enabled", "Enable RCAS", "Enables RCAS sharpening.");

						// Right column: Frame Generation, Overlay & Hotkeys
						ImGui::TableSetColumnIndex(1);
						ImGui::SeparatorText("Frame Generation");
						drawKey("FrameGen", "Enabled", "Enable OptiScaler FG", "Enables OptiScaler frame generation (auto = false).");
						drawKey("FrameGen", "FGInput", "FG Input Source", "fsrfg = Slop feeds FSR FG + HUD-less; upscaler = requires HUDFix.");
						drawKey("FrameGen", "FGOutput", "FG Output Engine", "fsrfg = AMD FSR FG, xefg = Intel XeFG, nukems = DLSSG-to-FSR3.");

						ImGui::SeparatorText("Overlay & Hotkeys");
						drawKey("Menu", "OverlayMenu", "Show OptiScaler Overlay", "Enables OptiScaler's ImGui overlay menu (off disables all OptiScaler FG features).");
						drawKey("Menu", "ShortcutKey", "Overlay Hotkey", "Single key to open/close OptiScaler's overlay (auto = Insert).");
						drawKey("Menu", "FGShortcutKey", "FG Toggle Hotkey", "Single key to toggle OptiScaler FG on/off (auto = End).");

						ImGui::EndTable();
					}

					// ---- Advanced OptiScaler tweaks (Skyrim stability & niche extras) ---------
					ImGui::Spacing();
					if (ImGui::CollapsingHeader("Advanced OptiScaler Tweaks (Skyrim Stability & Extras)##optiAdv")) {
						SubNote("Most players do not need to change these. 'Apply Skyrim Safe Defaults' already sets the stability keys.");
						if (ImGui::BeginTable("##optiAdvTbl", 2,
							ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_PadOuterX)) {
							ImGui::TableNextRow();

							// Left column: FSR & Sharpening Extras, Output Scaling
							ImGui::TableSetColumnIndex(0);
							ImGui::SeparatorText("FSR & Sharpening Extras");
							drawKey("FSR", "Fsr4ForceEnableInt8", "Force FSR 4 INT8", "Forces INT8 model (0 = off, 1 = INT8, 2 = INT8 RDNA2, 3 = INT8 Lite).");
							drawKey("FSR", "FsrAgilitySDKUpgrade", "Agility SDK Upgrade", "Keep false in Skyrim; true makes D3D12 init fail (0x887E0003).");
							drawKey("CAS", "MotionSharpnessEnabled", "Motion Sharpness", "Adds or removes sharpening by motion length (see MotionSharpness; auto = +0.4 adds).");
							drawKey("CAS", "UseDepthAwareSharpen", "Depth-Aware Sharpen", "Reduces sharpening across object boundaries; applies more to distant objects (max 1.0).");

							ImGui::SeparatorText("Output Scaling");
							drawKey("OutputScaling", "Enabled", "Enable Output Scaling", "Enables Output Scaling for DX12 (and DX11-on-DX12) backends.");
							drawKey("OutputScaling", "Multiplier", "Scale Multiplier", "Output scaling ratio (0.5 - 3.0; auto = 1.5).");
							drawKey("OutputScaling", "Downscaler", "Downscaler Filter", "0 = FSR1, 1 = Bicubic, 2 = Catmull-Rom, 3 = Lanczos2, 4 = Lanczos3, 5 = Kaiser2, 6 = Kaiser3, 7 = MAGIC.");

							// Right column: Frame Gen Stability, Input, FPS Overlay & Logging
							ImGui::TableSetColumnIndex(1);
							ImGui::SeparatorText("Frame Gen Stability");
							drawKey("FrameGen", "FTInput", "Frame Time Input", "Frametime source for pacing (0 = FG input, 1 = Present interval, 2 = Zero/XeFG).");
							drawKey("FSRFG", "AllowAsync", "Async Compute FG", "Keep false in Skyrim; enables async FSR 3.1 frame generation.");
							drawKey("FSRFG", "FramePacingTuning", "Frame Pacing Tuning", "Keep false in Skyrim; enables custom frame pace tuning.");
							drawKey("FSRFG", "DisableFlipMetering", "Disable Flip Metering", "Disables AMD hardware flip metering requested by the FSR FG swapchain.");
							drawKey("OptiFG", "HUDFix", "OptiFG HUD Fix", "Enables HUDFix HUD-less tracking (might cause crashes, especially with Async).");

							ImGui::SeparatorText("Input, FPS Overlay & Logging");
							drawKey("Hotfix", "ManualInputPolling", "Manual Input Polling", "Keep true in Skyrim; polls input directly instead of hooking WndProc.");
							drawKey("Menu", "ShowFps", "OptiScaler FPS Counter", "Enables OptiScaler's built-in FPS overlay.");
							drawKey("Menu", "FpsOverlayPos", "FPS Counter Position", "0 = Top Left, 1 = Top Right, 2 = Bottom Left, 3 = Bottom Right.");
							drawKey("Menu", "FpsOverlayType", "FPS Counter Detail", "0 = Just FPS .. 6 = Reflex timings.");
							drawKey("Log", "LogToFile", "Write OptiScaler.log", "Saves OptiScaler's log file to disk.");
							drawKey("Log", "LogLevel", "Log Detail Level", "0 = Trace, 1 = Debug, 2 = Info, 3 = Warning, 4 = Error (auto = 0).");

							ImGui::EndTable();
						}
					}

					// ---- Full OptiScaler.ini browser (collapsible, 2-column grid per section) -
					ImGui::Spacing();
					if (ImGui::CollapsingHeader("All OptiScaler.ini Settings (Full Editor)##optiAll")) {
						ImGui::SetNextItemWidth(kControlWidth);
						ImGui::InputText("Filter settings", filterBuf, sizeof(filterBuf));
						if (filterBuf[0] != '\0') {
							ImGui::SameLine();
							if (ImGui::SmallButton("Clear##optifilter"))
								filterBuf[0] = '\0';
						}

						std::string filterLower(filterBuf);
						std::ranges::transform(filterLower, filterLower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
						const bool filtering = !filterLower.empty();

						for (const auto& sec : OptiScalerIni::Sections()) {
							std::vector<std::size_t> matched;
							if (!filtering) {
								matched = sec.entryIndices;
							} else {
								const bool secHit = sec.nameLower.find(filterLower) != std::string::npos;
								for (const auto idx : sec.entryIndices) {
									const auto& e = entries[idx];
									if (secHit || e.keyLower.find(filterLower) != std::string::npos || e.commentLower.find(filterLower) != std::string::npos)
										matched.push_back(idx);
								}
							}
							if (matched.empty())
								continue;
							if (filtering)
								ImGui::SetNextItemOpen(true, ImGuiCond_Always);
							if (ImGui::CollapsingHeader(std::format("[{}] ({})##optisec", sec.name, matched.size()).c_str())) {
								if (ImGui::BeginTable(std::format("##optisecTbl_{}", sec.name).c_str(), 2,
									ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg)) {
									for (std::size_t i = 0; i < matched.size(); ++i) {
										if ((i % 2) == 0)
											ImGui::TableNextRow();
										ImGui::TableSetColumnIndex(static_cast<int>(i % 2));
										RenderOptiScalerEntry(matched[i], "all", capturingIdx, 152.0f);
									}
									ImGui::EndTable();
								}
							}
						}
					}
				}
			}
			ImGui::EndChild();
			ImGui::PopStyleVar(4);
			ImGui::PopStyleColor(12);
		}

		// ---- Tab 3: Guide (plain-English explanation of every option) -------------------------
		void GuideEntry(const char* a_name, const char* a_desc, bool a_restart = false)
		{
			ImGui::TextColored(kBlue, "%s", a_name);
			if (a_restart) {
				ImGui::SameLine();
				ImGui::TextColored(kYellow, "[restart]");
			}
			ImGui::TextWrapped("%s", a_desc);
			ImGui::Spacing();
		}

		void RenderGuideTab()
		{
			ImGui::TextWrapped("Plain-English guide to every option in Slop Upscaling and Framegen. "
			                   "Options marked [restart] apply the next time you launch Skyrim; everything else applies immediately.");
			ImGui::Spacing();

			if (ImGui::CollapsingHeader("Quick Start (Recommended Settings)", ImGuiTreeNodeFlags_DefaultOpen)) {
				ImGui::BulletText("Non-ENB: Pick AMD FSR (or DLSS on NVIDIA RTX, XeSS on any GPU), Quality (67%%) or Native AA (100%%), Sharpness 0.50-0.65.");
				ImGui::BulletText("ENB: Leave 'Render smaller' off for crisp Native AA, or turn it on at Quality (67%%) for a big FPS boost.");
				ImGui::BulletText("Frame Generation: AMD FSR FG works on every GPU (2x). RTX 40/50 users can pick DLSS-G.");
				ImGui::BulletText("VRR / FreeSync / G-Sync monitors: Click the '<refresh - 3> (VRR)' button next to FPS cap for tear-free smoothness.");
				ImGui::Spacing();
			}

			if (ImGui::CollapsingHeader("General: Upscaling & Anti-Aliasing")) {
				GuideEntry("Enable upscaling / anti-aliasing",
					"Replaces Skyrim's built-in TAA with a modern temporal upscaler. Turn off to return to the game's default TAA.");
				GuideEntry("Upscaler (AMD FSR / Intel XeSS / NVIDIA DLSS)",
					"Chooses which upscaling engine runs. AMD FSR and Intel XeSS work on any modern GPU and switch live. "
					"NVIDIA DLSS / DLAA requires an RTX GPU (Non-ENB only) and needs a restart the first time it is enabled.");
				GuideEntry("Quality (Non-ENB)",
					"Controls internal render resolution: Native AA (100%) = sharpest with no upscaling; Quality (67%) and Balanced (59%) = best FPS/quality balance; "
					"Performance (50%) and Ultra Performance (33%) = maximum FPS.");
				GuideEntry("ENB: Render smaller for more FPS & Render size",
					"Renders both Skyrim and ENB at the chosen smaller percentage, then upscales to full display size for much higher FPS. "
					"Leave off for native 100% resolution anti-aliasing.", true);
				GuideEntry("Sharpness",
					"Contrast-adaptive sharpening (RCAS) applied after upscaling (0.00 = off, 0.50-0.65 = natural crispness, 1.00 = strong). "
					"Works for both AMD FSR and Intel XeSS. Ignored by NVIDIA DLSS.");
			}

			if (ImGui::CollapsingHeader("General: Frame Generation & FPS Limit")) {
				GuideEntry("Enable frame generation",
					"Inserts generated frames between real rendered frames for smoother motion. Requires borderless/windowed mode.");
				GuideEntry("Frame generator (FSR FG / XeFG / DLSS-G)",
					"AMD FSR FG works on any GPU (2x) and is recommended on AMD. Intel XeFG is best on Intel Arc. "
					"NVIDIA DLSS-G is for RTX 40/50 GPUs and needs a restart the first time it is enabled.");
				GuideEntry("Multiplier (2x / 3x / 4x)",
					"Total frames displayed per real frame (2x = 1 generated frame, 3x = 2, 4x = 3). FSR FG is always 2x; XeFG and DLSS-G can go higher if supported.");
				GuideEntry("FPS cap (0 = off)",
					"Caps displayed frames right before presentation. With 2x FG, a 140 cap = 70 real FPS + 70 generated frames. "
					"Click '<refresh - 3> (VRR)' on FreeSync/G-Sync monitors. Lower driver caps (AMD Chill/FRTC, RTSS) take priority.");
			}

			if (ImGui::CollapsingHeader("Overlay Metrics & Hotkeys")) {
				GuideEntry("Real FPS vs Shown FPS",
					"Real FPS is how many frames Skyrim actually renders per second. Shown FPS includes generated frames (e.g. 68 real -> 136 shown at 2x).");
				GuideEntry("Frame time (ms) & 1% low FPS",
					"Frame time is milliseconds per real frame (16.7 ms = 60 FPS). 1% low tracks your worst stutter moments; closer to Real FPS means smoother gameplay.");
				GuideEntry("Frame-time graph",
					"Scrolling history of frame times. Green bars = on target, yellow = elevated, red = stutter/drop; faint line marks the target frame time.");
				GuideEntry("GPU time (AA / FG)",
					"Milliseconds your GPU spends specifically on upscaling/AA and frame generation each frame.");
				GuideEntry("Hotkeys",
					"Click 'Rebind' then press 1 or 2 keys (e.g. LShift + F9) to toggle frame generation, upscaling, or the overlay without opening the menu.");
			}

			if (ImGui::CollapsingHeader("General: Advanced Settings")) {
				GuideEntry("FSR version / DLSS preset",
					"Default ('Auto' / 'Default') is best for most users. Pick FSR 4 for maximum quality or FSR 3 for lighter GPU cost on older cards.");
				GuideEntry("DLSS 5 Neural Rendering & Intensity",
					"Experimental NVIDIA-only post-upscale pass (requires nvngx_dlssnr.dll). Leave off unless testing it.");
				GuideEntry("ENB: Native-resolution UI & Texture sharpening",
					"Both default to On. Native-resolution UI keeps HUD/text razor sharp when rendering smaller; Texture sharpening [restart] keeps world textures crisp.");
				GuideEntry("Low latency (Anti-Lag 2 / XeLL / Reflex)",
					"Defaults to On. Reduces input lag, especially with frame generation. 'On + boost' is NVIDIA Reflex only.");
				GuideEntry("Allow in menus / loading screens / below 120 Hz",
					"Fine-tunes when FG stays active. 'Allow below 120 Hz' is off by default because low base refresh rates add noticeable input lag.");
				GuideEntry("VRR pacing & VSync",
					"VSync 'Auto' turns VSync off during FG (recommended). VRR pacing automatically caps shown FPS to refresh - 3 when VSync is off.");
				GuideEntry("Replace swap chain",
					"Required for frame generation (compatible with ENB/ReShade). Turn off only if troubleshooting a third-party overlay conflict.", true);
				GuideEntry("Force override VSync & FPS cap / Other active limiters",
					"Emergency unlock if Skyrim/ENB/driver caps are fighting your settings. 'Other active limiters' warns you if another mod/INI is capping FPS.");
				GuideEntry("Report GPU as NVIDIA",
					"Experimental spoof for third-party DLSS-on-AMD translation layers only. Leave off unless you use one.", true);
				GuideEntry("Conflicting mods, Diagnostics & Developer debugging",
					"Conflicting mods lists incompatible upscaler/FG plugins. Use 'Export diagnostics' for bug reports. "
					"Developer debugging tools (Pass dump, Skip post-processing pass, FSR without reactive mask) are strictly for bug hunting—leave at default.");
			}
		}

		// ---- SKSE Menu Framework HUD Overlay Widget -------------------------------------------
		void __stdcall RenderOverlayHud()
		{
			auto& s = Config::Get();
			if (!s.showOverlay.load())
				return;

			const bool showVersion = s.overlayVersion.load();
			const bool showReal = s.overlayRealFps.load();
			const bool showShown = s.overlayShownFps.load();
			const bool showFrame = s.overlayFrameTime.load();
			const bool showLows = s.overlayLows.load();
			const bool showUpscaler = s.overlayUpscaler.load();
			const bool showFg = s.overlayFrameGen.load();
			const bool showLatency = s.overlayLatency.load();
			const bool showGpu = s.overlayGpu.load();
			const bool showVram = s.overlayVram.load();
			const bool showGpuTime = s.overlayGpuTime.load();
			const bool showCpu = s.overlayCpu.load();
			const bool showRam = s.overlayRam.load();
			const bool showGraph = s.overlayGraph.load();

			const auto diag = Diagnostics::Current();
			const auto st = CopyStatus();
			const bool showOpti = st.optiScalerLoaded && !st.optiScalerRoles.empty();

			const bool hasRows = showReal || showShown || showFrame || showLows || showFg || showOpti ||
			                     showLatency || showVram || showGpuTime || showCpu || showRam;
			const bool hasBody = showUpscaler || hasRows || showGpu || showGraph;
			if (!showVersion && !hasBody)
				return;

			const double refresh = st.refresh > 1.0 ? st.refresh : 60.0;

			// Compact font scales relative to SMF's base ImGui font.
			const std::uint32_t sizeIdx = std::min<std::uint32_t>(s.overlaySize.load(), 2);
			const float scale = sizeIdx == 0 ? 0.58f : (sizeIdx == 2 ? 0.95f : 0.75f);

			ImVec2 vpPos{ 0.0f, 0.0f };
			ImVec2 vpSize{ 1920.0f, 1080.0f };
			if (auto* vp = ImGui::GetMainViewport()) {
				vpPos = vp->Pos;
				vpSize = vp->Size;
			} else if (auto* io = ImGui::GetIO()) {
				vpSize = io->DisplaySize;
			}

			const float margin = 10.0f;
			const std::uint32_t corner = std::min<std::uint32_t>(s.overlayCorner.load(), 3);
			const bool right = (corner == 1 || corner == 3);
			const bool bottom = (corner == 2 || corner == 3);
			const ImVec2 pos{
				right ? (vpPos.x + vpSize.x - margin) : (vpPos.x + margin),
				bottom ? (vpPos.y + vpSize.y - margin) : (vpPos.y + margin)
			};
			const ImVec2 pivot{ right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f };

			ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
			ImGui::SetNextWindowBgAlpha(0.84f);

			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{ 7.0f * scale, 5.0f * scale });
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{ 5.0f * scale, 1.5f * scale });
			ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2{ 6.0f * scale, 1.0f * scale });
			ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2{ 1.0f, 1.0f });

			constexpr ImGuiWindowFlags kHudFlags =
				ImGuiWindowFlags_NoDecoration |
				ImGuiWindowFlags_AlwaysAutoResize |
				ImGuiWindowFlags_NoSavedSettings |
				ImGuiWindowFlags_NoFocusOnAppearing |
				ImGuiWindowFlags_NoNav |
				ImGuiWindowFlags_NoMove |
				ImGuiWindowFlags_NoInputs;

			if (ImGui::Begin("##SlopPerfOverlay", nullptr, kHudFlags)) {
				ImGui::SetWindowFontScale(scale);

				if (showVersion) {
					ImGui::TextColored(kBlue, "Slop Upscaling and Framegen %s", Config::kVersion);
					if (hasBody)
						ImGui::Separator();
				}

				const bool optiOk = (st.optiScalerState == Config::OptiScalerState::kOk);
				const bool optiFg = optiOk && st.optiScalerRoles.find("+ FG") != std::string::npos;
				if (showUpscaler) {
					if (s.upscaling.load()) {
						const char* qName = (st.rw == st.dw && st.rh == st.dh) ? "Native AA" : QualityName(st.enb ? s.enbQuality.load() : s.quality.load());
						ImGui::TextColored(ImVec4{ 0.85f, 0.85f, 0.85f, 1.0f }, "%s %s %ux%u>%ux%u",
							optiOk ? "OptiScaler" : st.upscalerProvider.c_str(), qName, st.rw, st.rh, st.dw, st.dh);
					} else {
						ImGui::TextColored(ImVec4{ 0.85f, 0.85f, 0.85f, 1.0f }, "Upscaling off (game TAA)");
					}
				}

				if (hasRows && ImGui::BeginTable("##ovRows", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings | ImGuiTableFlags_NoBordersInBody)) {
					ImGui::TableSetupColumn("L", ImGuiTableColumnFlags_WidthFixed);
					ImGui::TableSetupColumn("V", ImGuiTableColumnFlags_WidthFixed);
					auto ovRow = [](const char* a_label, const ImVec4& a_col, const std::string& a_val) {
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						ImGui::TextColored(kGrey, "%s", a_label);
						ImGui::TableNextColumn();
						ImGui::TextColored(a_col, "%s", a_val.c_str());
					};

					constexpr ImVec4 kDim{ 0.78f, 0.78f, 0.78f, 1.0f };
					if (showReal)
						ovRow("Real", kWhite, std::format("{:.1f} fps", diag.realFps));
					if (showShown)
						ovRow("Shown", diag.generating ? kGreen : kWhite,
							std::format("{:.1f} fps  {}x{}", diag.shownFps, diag.generating ? diag.generatedPerReal + 1 : 1, diag.shownMeasured ? "" : " est."));
					if (showFrame)
						ovRow("Frame", kWhite, std::format("{:.2f} ms  worst {:.1f}", diag.frameTimeMs, diag.worstFrameMs));
					if (showLows)
						ovRow("1% low", kWhite, std::format("{:.1f} fps", diag.lowFps));
					if (showFg)
						ovRow("FG", st.generating ? kGreen : kYellow, std::format("{}: {}", optiFg ? "OptiScaler" : st.frameGenProvider.c_str(), st.frameGenState));
					if (showOpti)
						ovRow("OptiScaler", kBlue, st.optiScalerRoles);
					if (showLatency) {
						static const char* const kModes[] = { "off", "on", "on + boost" };
						const char* tech = st.frameGenProvider.starts_with("DLSS-G") ? "Reflex" :
						                   st.frameGenProvider.starts_with("XeFG")   ? "XeLL" :
						                   st.antiLag2                               ? "Anti-Lag 2" : nullptr;
						const std::uint32_t m = std::min(s.reflexMode.load(), 2u);
						const bool fgForced = tech && st.generating && m == 0 && (std::string_view(tech) == "Reflex" || std::string_view(tech) == "XeLL");
						const char* modeText = fgForced ? "on (FG)" :
						                       (tech && std::string_view(tech) != "Reflex" && m == 2) ? "on" : kModes[m];
						ovRow("Latency", ImVec4{ 0.85f, 0.85f, 0.85f, 1.0f }, tech ? std::format("{} {}", tech, modeText) : std::string("unavailable"));
					}
					if (showVram)
						ovRow("VRAM", kDim, std::format("{:.1f} / {:.1f} GB", diag.vramUsedGB, diag.vramBudgetGB));
					if (showGpuTime)
						ovRow("GPU", kDim, std::format("AA {:.2f} ms  FG {:.2f} ms",
							Interop::GpuMs(Interop::kScopeUpscale), Interop::GpuMs(Interop::kScopeFrameGen)));
					if (showCpu)
						ovRow("CPU", kDim, std::format("{:.0f}%  game {:.0f}%", diag.cpuSystem, diag.cpuGame));
					if (showRam)
						ovRow("RAM", kDim, std::format("game {:.1f} GB  {:.1f} / {:.1f} GB", diag.ramGameGB, diag.ramUsedGB, diag.ramTotalGB));

					ImGui::EndTable();
				}

				if (showGpu) {
					const auto gpuShort = st.gpu.substr(0, std::min<std::size_t>(st.gpu.size(), 44));
					ImGui::TextColored(ImVec4{ 0.75f, 0.75f, 0.75f, 1.0f }, "%s", gpuShort.c_str());
				}

				if (showGraph) {
					const auto values = Diagnostics::FrameTimes();
					if (!values.empty()) {
						const double shownPerReal = diag.generating ? static_cast<double>(diag.generatedPerReal + 1) : 1.0;
						const float goodMs = static_cast<float>(1000.0 / std::max(20.0, refresh / shownPerReal));
						const float badMs = goodMs * 2.0f;
						float peak = 0.0f;
						for (float v : values)
							peak = std::max(peak, v);
						const float top = std::clamp(std::max(badMs * 1.25f, peak * 1.1f), 10.0f, 100.0f);

						ImVec2 avail{};
						ImGui::GetContentRegionAvail(&avail);
						const float graphW = std::max(150.0f * scale, avail.x);
						const float graphH = std::max(22.0f, 34.0f * scale);
						ImVec2 p0{};
						ImGui::GetCursorScreenPos(&p0);
						const ImVec2 p1{ p0.x + graphW, p0.y + graphH };
						ImGui::Dummy(ImVec2{ graphW, graphH });

						if (auto* dl = ImGui::GetWindowDrawList()) {
							const ImU32 bgCol = ImGui::GetColorU32(ImVec4{ 0.04f, 0.045f, 0.06f, 0.92f });
							const ImU32 borderCol = ImGui::GetColorU32(ImVec4{ 0.28f, 0.30f, 0.38f, 0.70f });
							const ImU32 goodCol = ImGui::GetColorU32(ImVec4{ 0.35f, 0.90f, 0.45f, 0.90f });
							const ImU32 warnCol = ImGui::GetColorU32(ImVec4{ 0.98f, 0.80f, 0.25f, 0.90f });
							const ImU32 badCol = ImGui::GetColorU32(ImVec4{ 0.96f, 0.32f, 0.32f, 0.90f });
							const ImU32 lineCol = ImGui::GetColorU32(ImVec4{ 0.75f, 0.82f, 0.95f, 0.45f });

							ImGui::ImDrawListManager::AddRectFilled(dl, p0, p1, bgCol, 2.0f, 0);
							ImGui::ImDrawListManager::AddRect(dl, p0, p1, borderCol, 2.0f, 0, 1.0f);

							const float innerX = p0.x + 1.0f;
							const float innerY = p0.y + 1.0f;
							const float innerW = std::max(1.0f, graphW - 2.0f);
							const float innerH = std::max(1.0f, graphH - 2.0f);
							const std::size_t n = values.size();
							for (std::size_t i = 0; i < n; ++i) {
								const float x0 = innerX + static_cast<float>(i) * innerW / static_cast<float>(n);
								const float x1 = innerX + static_cast<float>(i + 1) * innerW / static_cast<float>(n);
								const float raw = values[i];
								const float v = std::clamp(raw, 0.0f, top);
								const float bh = std::max(1.0f, (v / top) * innerH);
								const ImU32 col = raw <= goodMs ? goodCol : (raw <= badMs ? warnCol : badCol);
								ImGui::ImDrawListManager::AddRectFilled(dl,
									ImVec2{ x0, innerY + innerH - bh },
									ImVec2{ std::max(x0 + 1.0f, x1), innerY + innerH },
									col, 0.0f, 0);
							}
							if (goodMs > 0.0f && goodMs < top) {
								const float ly = innerY + innerH - (goodMs / top) * innerH;
								ImGui::ImDrawListManager::AddLine(dl, ImVec2{ innerX, ly }, ImVec2{ innerX + innerW, ly }, lineCol, 1.0f);
							}
						}
					}
				}
			}
			ImGui::End();
			ImGui::PopStyleVar(6);
		}

		void Touch() { lastRenderMs = GetTickCount64(); }

		void __stdcall RenderLog()
		{
			Touch();
			ImGui::SeparatorText("Recent log (newest last)");
			for (const auto& line : Diagnostics::RecentLog(200)) {
				const bool bad = line.find("[error]") != std::string::npos || line.find("[critical]") != std::string::npos;
				const bool warn = line.find("[warning]") != std::string::npos;
				if (bad)
					ImGui::TextColored(kRed, "%s", line.c_str());
				else if (warn)
					ImGui::TextColored(kYellow, "%s", line.c_str());
				else
					ImGui::Text("%s", line.c_str());
			}
		}

		void __stdcall RenderSettings()
		{
			Touch();
			const auto st = CopyStatus();

			RenderHeader(st);
			ImGui::Spacing();

			if (ImGui::BeginTabBar("mainTabs")) {
				if (ImGui::BeginTabItem("General")) {
					ImGui::Spacing();
					RenderGeneralTab(st);
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Overlay & Hotkeys")) {
					ImGui::Spacing();
					RenderOverlayHotkeysTab();
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("OptiScaler")) {
					ImGui::Spacing();
					RenderOptiScalerTab(st);
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Guide")) {
					ImGui::Spacing();
					RenderGuideTab();
					ImGui::EndTabItem();
				}
				ImGui::EndTabBar();
			}
		}

		// Saves pending edits once the menu has not been drawn for a moment (closed or switched away).
		void SaveOnCloseLoop()
		{
			for (;;) {
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
				const auto last = lastRenderMs.load();
				if (last && Config::dirty.load() && GetTickCount64() - last > 500) {
					Config::Save();
					logger::info("Menu: settings saved on close");
				}
			}
		}
	}

	bool IsSmfHudActive()
	{
		return smfHudActive.load();
	}

	void Register()
	{
		if (!SKSEMenuFramework::IsInstalled()) {
			logger::info("Menu: SKSEMenuFramework.dll not installed, in-game menu disabled");
			return;
		}
		SKSEMenuFramework::SetSection("Slop Upscaling and Framegen");
		SKSEMenuFramework::AddSectionItem("Settings", RenderSettings);
		SKSEMenuFramework::AddSectionItem("Log", RenderLog);
		hudElement = SKSEMenuFramework::AddHudElement(RenderOverlayHud);
		smfHudActive = (hudElement != nullptr && hudElement->IsRegistered());
		std::thread(SaveOnCloseLoop).detach();
		logger::info("Menu: registered with SKSE Menu Framework (HUD overlay widget: {})",
			smfHudActive.load() ? "SMF" : "D3D11 fallback");
	}
}
