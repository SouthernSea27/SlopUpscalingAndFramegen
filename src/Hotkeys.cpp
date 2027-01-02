#include "Config.h"
#include "OptiScalerBridge.h"
#include "OptiScalerIni.h"

#include <unordered_set>

namespace Hotkeys
{
	namespace
	{
		constexpr std::uint32_t kMouseBase = 0x100;
		constexpr std::uint32_t kMouseLeft = kMouseBase + 0;
		constexpr std::uint32_t kMouseRight = kMouseBase + 1;
		constexpr std::uint32_t kEscape = 0x01;
		constexpr std::uint64_t kClashErrorTimeoutMs = 4500;
		constexpr std::uint64_t kCaptureDrawTimeoutMs = 350;

		constexpr bool IsCancelMouseButton(std::uint32_t a_code)
		{
			return a_code == kMouseLeft || a_code == kMouseRight;
		}

		// Virtual keys polled for transition latching (re-trigger guard) and menu-open rebind capture.
		// Uses left/right-specific modifiers instead of generic VK_SHIFT/CONTROL/MENU to avoid double hits.
		struct VkMouseMap
		{
			int vk;
			std::uint32_t code;
		};
		constexpr VkMouseMap kMouseButtons[] = {
			{ VK_LBUTTON, kMouseBase + 0 },
			{ VK_RBUTTON, kMouseBase + 1 },
			{ VK_MBUTTON, kMouseBase + 2 },
			{ VK_XBUTTON1, kMouseBase + 3 },
			{ VK_XBUTTON2, kMouseBase + 4 },
		};

		constexpr int kPollKeyboardVks[] = {
			VK_BACK, VK_TAB, VK_RETURN, VK_PAUSE, VK_CAPITAL, VK_SPACE,
			VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN,
			VK_SNAPSHOT, VK_INSERT, VK_DELETE,
			'0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
			'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
			'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
			VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4,
			VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9,
			VK_MULTIPLY, VK_ADD, VK_SUBTRACT, VK_DECIMAL, VK_DIVIDE,
			VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
			VK_NUMLOCK, VK_SCROLL,
			VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
			VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS, VK_OEM_PERIOD,
			VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_8, VK_OEM_102
		};

		bool IsCodePhysicallyDown(std::uint32_t a_code)
		{
			if (a_code == 0)
				return false;
			if (a_code >= kMouseBase) {
				for (const auto& m : kMouseButtons) {
					if (m.code == a_code)
						return (GetAsyncKeyState(m.vk) & 0x8000) != 0;
				}
				return false;
			}
			const int vk = Config::DirectInputToVk(a_code);
			return vk > 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
		}

		std::unordered_set<std::uint32_t> SnapshotPhysicallyDownCodes(bool a_includeMouse)
		{
			std::unordered_set<std::uint32_t> down;
			for (int vk : kPollKeyboardVks) {
				if (GetAsyncKeyState(vk) & 0x8000) {
					if (const auto dik = Config::VkToDirectInput(vk); dik != 0)
						down.insert(dik);
				}
			}
			if (a_includeMouse) {
				for (const auto& m : kMouseButtons) {
					if (GetAsyncKeyState(m.vk) & 0x8000)
						down.insert(m.code);
				}
			}
			return down;
		}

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
				_lastErrorMs = 0;
				_lastCaptureDrawMs = GetTickCount64();
				_captureIgnoreUntilUp = SnapshotPhysicallyDownCodes(true);
				if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
					_captureIgnoreUntilUp.insert(kEscape);
			}

			void CancelCapture()
			{
				bool wasCapturing = false;
				{
					std::lock_guard lock(_mutex);
					wasCapturing = CancelCaptureLocked();
				}
				if (wasCapturing)
					NotifyTransition();
			}

			void PollCapture(int a_frameCount, std::uint32_t a_uiMouseMask, bool a_uiEscActive)
			{
				bool finished = false;
				bool cancelled = false;
				{
					std::lock_guard lock(_mutex);
					if (a_frameCount >= 0 && a_frameCount == _lastPollFrame)
						return;
					_lastPollFrame = a_frameCount;

					if (!_swallowMouseFresh) {
						if ((_swallowMouseMask & 1u) && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(a_uiMouseMask & 1u))
							_swallowMouseMask &= ~1u;
						if ((_swallowMouseMask & 2u) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) && !(a_uiMouseMask & 2u))
							_swallowMouseMask &= ~2u;
					}
					_swallowMouseFresh = false;

					if (!_swallowEscFresh) {
						if (_swallowEsc && !(GetAsyncKeyState(VK_ESCAPE) & 0x8000) && !a_uiEscActive)
							_swallowEsc = false;
					}
					_swallowEscFresh = false;

					if (!_target)
						return;

					const std::uint64_t nowMs = GetTickCount64();
					if (CancelIfMenuClosedOrTimedOutLocked(nowMs)) {
						cancelled = true;
					} else {
						_lastCaptureDrawMs = nowMs;

						// Release any keys that were already held when capture started (e.g. the click on Rebind).
						for (auto it = _captureIgnoreUntilUp.begin(); it != _captureIgnoreUntilUp.end();) {
							const bool stillDown = (*it == kEscape)
								? ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0)
								: IsCodePhysicallyDown(*it);
							if (!stillDown)
								it = _captureIgnoreUntilUp.erase(it);
							else
								++it;
						}

						// Escape cancels capture cleanly without binding Escape.
						if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) && !_captureIgnoreUntilUp.contains(kEscape)) {
							_target = nullptr;
							_captured.clear();
							_captureIgnoreUntilUp.clear();
							_lastCaptureDrawMs = 0;
							_swallowEsc = true;
							_swallowEscFresh = true;
							cancelled = true;
						} else {
							// Left or right click cancels capture cleanly and keeps the old key.
							const bool lmbDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) && !_captureIgnoreUntilUp.contains(kMouseLeft);
							const bool rmbDown = ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) && !_captureIgnoreUntilUp.contains(kMouseRight);
							if (lmbDown || rmbDown) {
								_target = nullptr;
								_captured.clear();
								_captureIgnoreUntilUp.clear();
								_lastCaptureDrawMs = 0;
								if (lmbDown)
									_swallowMouseMask |= 1u;
								if (rmbDown)
									_swallowMouseMask |= 2u;
								_swallowMouseFresh = true;
								cancelled = true;
							}
						}
					}

					if (!cancelled) {
						const auto downNow = SnapshotPhysicallyDownCodes(true);
						for (const auto code : downNow) {
							if (_captureIgnoreUntilUp.contains(code) || IsCancelMouseButton(code))
								continue;
							if (_captured.empty()) {
								_captured.push_back(code);
							} else if (_captured.size() == 1 && _captured[0] != code && downNow.contains(_captured[0])) {
								_captured.push_back(code);
							}
						}

						if (_captured.empty())
							return;

						// Wait until all captured keys have been released before committing.
						for (const auto c : _captured) {
							if (downNow.contains(c))
								return;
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
								_lastErrorMs = GetTickCount64();
								_target = nullptr;
								_captured.clear();
								_captureIgnoreUntilUp.clear();
								_lastCaptureDrawMs = 0;
								return;
							}
						}
						Config::WriteHotkey(*_target, k1, k2);
						_target = nullptr;
						_captured.clear();
						_captureIgnoreUntilUp.clear();
						_lastCaptureDrawMs = 0;
						finished = true;
					}
				}
				if (cancelled) {
					NotifyTransition();
				} else if (finished) {
					Config::MarkDirty();
					NotifyTransition();
				}
			}

			bool IsCapturing()
			{
				bool cancelled = false;
				bool active = false;
				{
					std::lock_guard lock(_mutex);
					if (CancelIfMenuClosedOrTimedOutLocked(GetTickCount64())) {
						cancelled = true;
					}
					active = (_target != nullptr);
				}
				if (cancelled)
					NotifyTransition();
				return active;
			}

			bool IsSwallowingMouse()
			{
				std::lock_guard lock(_mutex);
				return _swallowMouseMask != 0;
			}

			bool IsSwallowingEscape()
			{
				std::lock_guard lock(_mutex);
				return _swallowEsc;
			}

			std::string LastCaptureError()
			{
				std::lock_guard lock(_mutex);
				if (!_lastError.empty() && _lastErrorMs != 0 && (GetTickCount64() - _lastErrorMs) >= kClashErrorTimeoutMs) {
					_lastError.clear();
					_lastErrorMs = 0;
				}
				return _lastError;
			}

			void ClearCaptureError()
			{
				std::lock_guard lock(_mutex);
				_lastError.clear();
				_lastErrorMs = 0;
			}

			void NotifyTransition()
			{
				_transitionEpoch.fetch_add(1, std::memory_order_release);
			}

			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				SyncMenuTransitions();
				{
					bool cancelled = false;
					{
						std::lock_guard lock(_mutex);
						if (CancelIfMenuClosedOrTimedOutLocked(GetTickCount64())) {
							cancelled = true;
						}
					}
					if (cancelled) {
						NotifyTransition();
					}
				}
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
						if (_suppressedUntilUp.contains(code)) {
							continue;  // held across a menu open/close transition; require physical release first
						}
						if (_pressed.insert(code).second) {  // false -> auto-repeat of a held key
							OnDown(code);
						}
					} else {
						_suppressedUntilUp.erase(code);
						_pressed.erase(code);
						OnUp(code);
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			void SyncMenuTransitions()
			{
				const bool optiOpen = Menu::IsOptiScalerWindowOpen();
				const bool smfOpen = Menu::IsSmfMainMenuOpen();
				const std::uint64_t epoch = _transitionEpoch.load(std::memory_order_acquire);

				if (epoch != _seenTransitionEpoch || optiOpen != _wasOptiWinOpen || smfOpen != _wasSmfOpen) {
					_seenTransitionEpoch = epoch;
					_wasOptiWinOpen = optiOpen;
					_wasSmfOpen = smfOpen;
					_pressed.clear();
					_suppressedUntilUp = SnapshotPhysicallyDownCodes(true);
					return;
				}

				// Prune any latched keys that have since been physically released (in case key-up was eaten).
				for (auto it = _suppressedUntilUp.begin(); it != _suppressedUntilUp.end();) {
					if (!IsCodePhysicallyDown(*it))
						it = _suppressedUntilUp.erase(it);
					else
						++it;
				}
			}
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
				bool handledCapture = false;
				bool cancelled = false;
				{
					std::lock_guard lock(_mutex);
					if (_target) {
						if (!Menu::IsSmfMainMenuOpen() && !Menu::IsOptiScalerWindowOpen()) {
							cancelled = CancelCaptureLocked();
						} else {
							handledCapture = true;
							for (auto it = _captureIgnoreUntilUp.begin(); it != _captureIgnoreUntilUp.end();) {
								const bool stillDown = (*it == kEscape)
									? ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0)
									: IsCodePhysicallyDown(*it);
								if (!stillDown)
									it = _captureIgnoreUntilUp.erase(it);
								else
									++it;
							}
							if (_captureIgnoreUntilUp.contains(a_code)) {
								// Held when BeginCapture started (e.g. the click that started capture).
							} else if (a_code == kEscape || IsCancelMouseButton(a_code)) {  // cancel, binding unchanged
								CancelCaptureLocked();
								if (a_code == kMouseLeft) {
									_swallowMouseMask |= 1u;
									_swallowMouseFresh = true;
								} else if (a_code == kMouseRight) {
									_swallowMouseMask |= 2u;
									_swallowMouseFresh = true;
								} else if (a_code == kEscape) {
									_swallowEsc = true;
									_swallowEscFresh = true;
								}
								cancelled = true;
							} else if (_captured.empty()) {
								_captured.push_back(a_code);
							} else if (_captured.size() == 1 && _captured[0] != a_code && _pressed.contains(_captured[0])) {
								_captured.push_back(a_code);
							}
						}
					}
				}
				if (cancelled) {
					NotifyTransition();
				}
				if (handledCapture) {
					return;  // bindings never fire while capturing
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

			void OnUp(std::uint32_t a_code)
			{
				bool finished = false;
				bool cancelled = false;
				{
					std::lock_guard lock(_mutex);
					_captureIgnoreUntilUp.erase(a_code);
					if (!_target) {
						return;
					}
					if (!Menu::IsSmfMainMenuOpen() && !Menu::IsOptiScalerWindowOpen()) {
						cancelled = CancelCaptureLocked();
					} else if (!_captured.empty()) {
						// Capture ends once every captured key has been released.
						bool anyStillPressed = false;
						for (auto c : _captured) {
							if (_pressed.contains(c)) {
								anyStillPressed = true;
								break;
							}
						}
						if (!anyStillPressed) {
							const std::uint32_t k1 = _captured[0];
							const std::uint32_t k2 = _captured.size() > 1 ? _captured[1] : 0;
							auto& s = Config::Get();
							if (_target == &s.openOptiScalerWindow) {
								const int optiVk = CurrentOptiMenuVk();
								const Config::Hotkey candidate{ k1, k2 };
								if (optiVk > 0 && Config::HotkeyContainsVk(candidate, optiVk)) {
									_lastError = std::format("Cannot use {} - OptiScaler's own menu already uses {}.",
										Config::HotkeyName(candidate), OptiScalerIni::VkDisplayName(OptiScalerIni::FormatVkValue(optiVk)));
									_lastErrorMs = GetTickCount64();
									CancelCaptureLocked();
									return;
								}
							}
							Config::WriteHotkey(*_target, k1, k2);
							CancelCaptureLocked();
							finished = true;
						}
					}
				}
				if (cancelled) {
					NotifyTransition();
				} else if (finished) {
					Config::MarkDirty();
					NotifyTransition();
				}
			}

			std::unordered_set<std::uint32_t> _pressed;               // main thread only
			std::unordered_set<std::uint32_t> _suppressedUntilUp;     // main thread only: keys physically held across menu transitions
			bool                              _wasOptiWinOpen{ false };
			bool                              _wasSmfOpen{ false };
			std::uint64_t                     _seenTransitionEpoch{ 0 };
			std::atomic<std::uint64_t>        _transitionEpoch{ 0 };

			bool CancelCaptureLocked()
			{
				if (!_target)
					return false;
				_target = nullptr;
				_captured.clear();
				_captureIgnoreUntilUp.clear();
				_lastCaptureDrawMs = 0;
				return true;
			}

			bool CancelIfMenuClosedOrTimedOutLocked(std::uint64_t a_nowMs)
			{
				if (!_target)
					return false;
				const bool optiOpen = Menu::IsOptiScalerWindowOpen();
				const bool smfOpen = Menu::IsSmfMainMenuOpen();
				if (!smfOpen && !optiOpen) {
					return CancelCaptureLocked();
				}
				if (!optiOpen && !Menu::HasExactSmfMenuState() &&
				    _lastCaptureDrawMs != 0 && (a_nowMs - _lastCaptureDrawMs) > kCaptureDrawTimeoutMs) {
					return CancelCaptureLocked();
				}
				return false;
			}

			std::mutex                        _mutex;                 // guards capture state (shared with menu thread)
			Config::Hotkey*                   _target{ nullptr };
			std::vector<std::uint32_t>        _captured;
			std::unordered_set<std::uint32_t> _captureIgnoreUntilUp;  // keys/buttons held when BeginCapture started
			std::uint64_t                     _lastCaptureDrawMs{ 0 };
			std::uint32_t                     _swallowMouseMask{ 0 }; // bit 0 = LMB, bit 1 = RMB
			bool                              _swallowMouseFresh{ false };
			bool                              _swallowEsc{ false };
			bool                              _swallowEscFresh{ false };
			int                               _lastPollFrame{ -1 };
			std::string                       _lastError;
			std::uint64_t                     _lastErrorMs{ 0 };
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

	void CancelCapture()
	{
		Sink::GetSingleton()->CancelCapture();
	}

	void PollCapture(int a_frameCount, std::uint32_t a_uiMouseMask, bool a_uiEscActive)
	{
		Sink::GetSingleton()->PollCapture(a_frameCount, a_uiMouseMask, a_uiEscActive);
	}

	bool IsCapturing()
	{
		return Sink::GetSingleton()->IsCapturing();
	}

	bool IsSwallowingMouse()
	{
		return Sink::GetSingleton()->IsSwallowingMouse();
	}

	bool IsSwallowingEscape()
	{
		return Sink::GetSingleton()->IsSwallowingEscape();
	}

	std::string LastCaptureError()
	{
		return Sink::GetSingleton()->LastCaptureError();
	}

	void ClearCaptureError()
	{
		Sink::GetSingleton()->ClearCaptureError();
	}

	void NotifyMenuTransition()
	{
		Sink::GetSingleton()->NotifyTransition();
	}
}
