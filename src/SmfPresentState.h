#pragma once

#include <atomic>
#include <cstdint>

namespace Menu
{
	// Tracks presented frames for legacy SMF builds that expose neither
	// GetMainWindow() nor AddHudElement(). When either of those signals is
	// available, closing is left to them and presented frames are ignored.
	struct SmfPresentState
	{
		static constexpr std::uint32_t kMissedFramesToClose = 3;

		std::atomic<std::uint64_t> presentFrame{ 0 };
		std::atomic<std::uint64_t> lastMenuPresentFrame{ 0 };
		std::atomic<std::uint64_t> lastSettingsPresentFrame{ 0 };
		std::atomic<std::uint32_t> missedMenuFrames{ 0 };
		std::atomic<std::uint32_t> missedSettingsFrames{ 0 };
		std::atomic<bool> menuOpen{ false };

		bool HasPresentFrames() const
		{
			return presentFrame.load(std::memory_order_acquire) > 0;
		}

		bool IsMenuOpen() const
		{
			return menuOpen.load(std::memory_order_acquire);
		}

		void OnMenuRendered(bool a_isSettings)
		{
			const std::uint64_t curPresent = presentFrame.load(std::memory_order_acquire);
			if (curPresent == 0)
				return;
			lastMenuPresentFrame.store(curPresent, std::memory_order_release);
			missedMenuFrames.store(0, std::memory_order_release);
			if (a_isSettings) {
				lastSettingsPresentFrame.store(curPresent, std::memory_order_release);
				missedSettingsFrames.store(0, std::memory_order_release);
			}
			menuOpen.store(true, std::memory_order_release);
		}

		// Advances the presented-frame counter when neither SMF open flag nor
		// HUD frames are available. Returns true when an active Settings key
		// capture should be cancelled after kMissedFramesToClose consecutive
		// presented frames without Settings rendering.
		bool OnPresentFrame(bool a_hasSmfOpenFlag, bool a_hasSmfHud, bool a_settingsCaptureActive)
		{
			if (a_hasSmfOpenFlag || a_hasSmfHud)
				return false;

			const std::uint64_t cur = presentFrame.fetch_add(1, std::memory_order_acq_rel);
			if (cur == 0)
				return false;

			const bool menuRendered = (lastMenuPresentFrame.load(std::memory_order_acquire) == cur);
			if (menuRendered) {
				missedMenuFrames.store(0, std::memory_order_release);
				menuOpen.store(true, std::memory_order_release);
			} else if (menuOpen.load(std::memory_order_acquire)) {
				const auto missed = missedMenuFrames.fetch_add(1, std::memory_order_acq_rel) + 1;
				if (missed >= kMissedFramesToClose)
					menuOpen.store(false, std::memory_order_release);
			}

			const bool settingsRendered = (lastSettingsPresentFrame.load(std::memory_order_acquire) == cur);
			if (settingsRendered) {
				missedSettingsFrames.store(0, std::memory_order_release);
				return false;
			}
			if (!a_settingsCaptureActive) {
				missedSettingsFrames.store(0, std::memory_order_release);
				return false;
			}
			const auto missed = missedSettingsFrames.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (missed >= kMissedFramesToClose) {
				missedSettingsFrames.store(0, std::memory_order_release);
				return true;
			}
			return false;
		}
	};
}
