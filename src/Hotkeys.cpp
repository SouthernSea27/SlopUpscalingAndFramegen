#include "Config.h"
#include "OptiScalerBridge.h"
#include "OptiScalerIni.h"

#include <unordered_set>

namespace Hotkeys
{
	namespace
	{
		constexpr std::uint32_t kMouseBase = 0x100;
		constexpr std::uint32_t kEscape = 0x01;

		void NotifyText(std::string a_text)
		{
			if (const auto* task = SKSE::GetTaskInterface()) {
				task->AddTask([text = std::move(a_text)]() { RE::DebugNotification(text.c_str()); });
			}
		}

		void Notify(const char* a_what, bool a_on)
		{
			NotifyText(std::format("FSR4: {} {}", a_what, a_on ? "ON" : "OFF"));
		}

		// Returns OptiScaler's configured [Menu] ShortcutKey VK (default VK_INSERT, -1 if disabled).
		int CurrentOptiMenuVk()
		{
			if (OptiScalerIni::IsLoaded()) {
				if (const auto* e = OptiScalerIni::Find("Menu", "ShortcutKey")) {
					std::string v = e->value;
					std::ranges::transform(v, v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (v.empty() || v == "auto")
						return VK_INSERT;
					char* end = nullptr;
					const long code = std::strtol(v.c_str(), &end, 0);
					if (end != v.c_str())
						return static_cast<int>(code);
				}
			}
			return OptiScalerBridge::StartupShortcutKeyVk();
		}

		class Sink final : public RE::BSTEventSink<RE::InputEvent*>
		{
		public:
			static Sink* GetSingleton()
			{
				static Sink s;
				return std::addressof(s);
			}

			void BeginCapture(Config::Hotkey* a_target)
			{
				std::lock_guard lock(_mutex);
				_target = a_target;
				_captured.clear();
				_lastError.clear();
			}

			bool IsCapturing()
			{
				std::lock_guard lock(_mutex);
				return _target != nullptr;
			}

			std::string LastCaptureError()
			{
				std::lock_guard lock(_mutex);
				return _lastError;
			}

			void ClearCaptureError()
			{
				std::lock_guard lock(_mutex);
				_lastError.clear();
			}

			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_event) {
					return RE::BSEventNotifyControl::kContinue;
				}
				for (auto* e = *a_event; e; e = e->next) {
					if (e->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) {
						continue;
					}
					const auto* btn = e->AsButtonEvent();
					if (!btn) {
						continue;
					}

					std::uint32_t code;
					switch (btn->GetDevice()) {
					case RE::INPUT_DEVICE::kKeyboard:
						code = btn->GetIDCode();
						break;
					case RE::INPUT_DEVICE::kMouse:
						if (btn->GetIDCode() >= 8) {  // wheel pseudo-buttons
							continue;
						}
						code = kMouseBase + btn->GetIDCode();
						break;
					default:
						continue;
					}

					if (btn->IsPressed()) {
						if (_pressed.insert(code).second) {  // false -> auto-repeat of a held key
							OnDown(code);
						}
					} else {
						_pressed.erase(code);
						OnUp();
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			static bool IsHeld(const std::unordered_set<std::uint32_t>& a_set, std::uint32_t a_code)
			{
				return a_set.contains(a_code);
			}

			// True when a_code completes the binding: it is one of the binding's keys and the other is held.
			bool Matches(const Config::Hotkey& a_hk, std::uint32_t a_code) const
			{
				const auto hk = Config::ReadHotkey(a_hk);
				if (hk.key1 == 0) {
					return false;
				}
				if (hk.key2 == 0) {
					return a_code == hk.key1;
				}
				if (a_code == hk.key1) {
					return IsHeld(_pressed, hk.key2);
				}
				if (a_code == hk.key2) {
					return IsHeld(_pressed, hk.key1);
				}
				return false;
			}

			void OnDown(std::uint32_t a_code)
			{
				{
					std::lock_guard lock(_mutex);
					if (_target) {
						if (a_code == kEscape) {  // cancel, binding unchanged
							_target = nullptr;
							_captured.clear();
						} else if (_captured.empty()) {
							_captured.push_back(a_code);
						} else if (_captured.size() == 1 && _captured[0] != a_code && _pressed.contains(_captured[0])) {
							_captured.push_back(a_code);
						}
						return;  // bindings never fire while capturing
					}
				}

				auto* ui = RE::UI::GetSingleton();
				if (ui && ui->IsMenuOpen("Console")) {
					return;
				}

				auto& s = Config::Get();
				if (Matches(s.openOptiScalerWindow, a_code)) {
					if (OptiScalerBridge::IsActive() && !Menu::IsSmfMainMenuOpen()) {
						const int startupOptiVk = OptiScalerBridge::StartupShortcutKeyVk();
						if (startupOptiVk > 0 && Config::HotkeyContainsVk(s.openOptiScalerWindow, startupOptiVk)) {
							// OptiScaler still owns this key until restart; avoid opening two menus on top of each other.
						} else {
							Menu::ToggleOptiScalerWindow();
						}
					}
				} else if (Matches(s.toggleFrameGeneration, a_code)) {
					if (OptiScalerBridge::IsActive()) {
						NotifyText("Slop Upscaling: Managed by OptiScaler");
					} else {
						const bool v = !s.frameGeneration.load();
						s.frameGeneration = v;
						Notify("Frame generation", v);
						Config::MarkDirty();
					}
				} else if (Matches(s.toggleUpscaling, a_code)) {
					if (OptiScalerBridge::IsActive()) {
						NotifyText("Slop Upscaling: Managed by OptiScaler");
					} else {
						const bool v = !s.upscaling.load();
						s.upscaling = v;
						Notify("Upscaling", v);
						Config::MarkDirty();
					}
				} else if (Matches(s.toggleOverlay, a_code)) {
					const bool v = !s.showOverlay.load();
					s.showOverlay = v;
					Notify("FPS overlay", v);
					Config::MarkDirty();
				}
			}

			void OnUp()
			{
				bool finished = false;
				{
					std::lock_guard lock(_mutex);
					if (!_target || _captured.empty()) {
						return;
					}
					// Capture ends once every captured key has been released.
					for (auto c : _captured) {
						if (_pressed.contains(c)) {
							return;
						}
					}
					const std::uint32_t k1 = _captured[0];
					const std::uint32_t k2 = _captured.size() > 1 ? _captured[1] : 0;
					auto& s = Config::Get();
					if (_target == &s.openOptiScalerWindow) {
						const int optiVk = CurrentOptiMenuVk();
						const Config::Hotkey candidate{ k1, k2 };
						if (optiVk > 0 && Config::HotkeyContainsVk(candidate, optiVk)) {
							_lastError = std::format("Cannot use {} - OptiScaler's own menu already uses {}.",
								Config::HotkeyName(candidate), OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(optiVk)));
							_target = nullptr;
							_captured.clear();
							return;
						}
					}
					Config::WriteHotkey(*_target, k1, k2);
					_target = nullptr;
					_captured.clear();
					finished = true;
				}
				if (finished) {
					Config::MarkDirty();
				}
			}

			std::unordered_set<std::uint32_t> _pressed;  // main thread only
			std::mutex                        _mutex;    // guards _target / _captured (menu thread calls BeginCapture)
			Config::Hotkey*                   _target{ nullptr };
			std::vector<std::uint32_t>        _captured;
			std::string                       _lastError;
		};
	}

	void Install()
	{
		auto* mgr = RE::BSInputDeviceManager::GetSingleton();
		if (!mgr) {
			logger::error("Hotkeys: BSInputDeviceManager not available");
			return;
		}
		mgr->AddEventSink(Sink::GetSingleton());
		logger::info("Hotkeys: input sink registered");
	}

	void BeginCapture(Config::Hotkey* a_target)
	{
		Sink::GetSingleton()->BeginCapture(a_target);
	}

	bool IsCapturing()
	{
		return Sink::GetSingleton()->IsCapturing();
	}

	std::string LastCaptureError()
	{
		return Sink::GetSingleton()->LastCaptureError();
	}

	void ClearCaptureError()
	{
		Sink::GetSingleton()->ClearCaptureError();
	}
}
