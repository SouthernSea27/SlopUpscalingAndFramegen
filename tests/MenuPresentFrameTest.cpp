#include "../src/SmfPresentState.h"

#include <cstdio>
#include <cstdlib>

namespace
{
	int g_failures = 0;

	void Expect(bool a_cond, const char* a_expr, int a_line)
	{
		if (!a_cond) {
			std::fprintf(stderr, "FAIL (line %d): %s\n", a_line, a_expr);
			++g_failures;
		}
	}

#define EXPECT(expr) Expect((expr), #expr, __LINE__)

	void TestIgnoredWhenSmfHasOpenFlagOrHud()
	{
		// Current SMF (open flag + HUD): extra presented frames never cancel capture.
		{
			Menu::SmfPresentState st;
			for (int i = 0; i < 20; ++i) {
				EXPECT(!st.OnPresentFrame(true, true, true));
			}
			EXPECT(!st.HasPresentFrames());
		}

		// SMF with open flag only: extra presented frames never cancel capture.
		{
			Menu::SmfPresentState st;
			for (int i = 0; i < 20; ++i) {
				EXPECT(!st.OnPresentFrame(true, false, true));
			}
			EXPECT(!st.HasPresentFrames());
		}

		// Older SMF with HUD frames only: extra presented frames never cancel capture.
		{
			Menu::SmfPresentState st;
			for (int i = 0; i < 20; ++i) {
				EXPECT(!st.OnPresentFrame(false, true, true));
			}
			EXPECT(!st.HasPresentFrames());
		}
	}

	void TestExtraPresentedFramesBetweenMenuDraws()
	{
		// Legacy SMF (neither open flag nor HUD): 1 or 2 extra presented frames
		// between menu draws (e.g. another frame generator) must keep rebind waiting.
		Menu::SmfPresentState st;

		// Initial present activates frame tracking.
		EXPECT(!st.OnPresentFrame(false, false, false));
		EXPECT(st.HasPresentFrames());

		// Settings renders and user starts rebinding.
		st.OnMenuRendered(true);
		EXPECT(st.IsMenuOpen());
		EXPECT(!st.OnPresentFrame(false, false, true));

		// Repeated cycles with 1 extra presented frame between menu draws.
		for (int cycle = 0; cycle < 10; ++cycle) {
			EXPECT(!st.OnPresentFrame(false, false, true));  // 1 extra presented frame
			EXPECT(st.IsMenuOpen());

			st.OnMenuRendered(true);
			EXPECT(!st.OnPresentFrame(false, false, true));  // menu draw frame
			EXPECT(st.IsMenuOpen());
		}

		// Repeated cycles with 2 extra presented frames between menu draws.
		for (int cycle = 0; cycle < 10; ++cycle) {
			EXPECT(!st.OnPresentFrame(false, false, true));  // extra frame 1
			EXPECT(st.IsMenuOpen());
			EXPECT(!st.OnPresentFrame(false, false, true));  // extra frame 2
			EXPECT(st.IsMenuOpen());

			st.OnMenuRendered(true);
			EXPECT(!st.OnPresentFrame(false, false, true));  // menu draw frame
			EXPECT(st.IsMenuOpen());
		}
	}

	void TestCancelsAfterThreeConsecutiveMissedFrames()
	{
		// Legacy SMF: closing the menu (3 missed presented frames in a row)
		// marks the menu closed and cancels the waiting rebind on the 3rd miss.
		Menu::SmfPresentState st;

		EXPECT(!st.OnPresentFrame(false, false, false));
		st.OnMenuRendered(true);
		EXPECT(!st.OnPresentFrame(false, false, true));
		EXPECT(st.IsMenuOpen());

		// Miss 1: still waiting.
		EXPECT(!st.OnPresentFrame(false, false, true));
		EXPECT(st.IsMenuOpen());

		// Miss 2: still waiting.
		EXPECT(!st.OnPresentFrame(false, false, true));
		EXPECT(st.IsMenuOpen());

		// Miss 3: cancels capture and marks menu closed.
		EXPECT(st.OnPresentFrame(false, false, true));
		EXPECT(!st.IsMenuOpen());
	}

	void TestCancelsWhenSwitchingAwayFromSettings()
	{
		// Legacy SMF: menu remains open (e.g., Guide/Log or another page renders),
		// but Settings stops rendering -> cancels capture on the 3rd missed frame.
		Menu::SmfPresentState st;

		EXPECT(!st.OnPresentFrame(false, false, false));
		st.OnMenuRendered(true);
		EXPECT(!st.OnPresentFrame(false, false, true));

		for (int miss = 1; miss <= 2; ++miss) {
			st.OnMenuRendered(false);
			EXPECT(!st.OnPresentFrame(false, false, true));
			EXPECT(st.IsMenuOpen());
		}

		st.OnMenuRendered(false);
		EXPECT(st.OnPresentFrame(false, false, true));
		EXPECT(st.IsMenuOpen());
	}
}

int main()
{
	TestIgnoredWhenSmfHasOpenFlagOrHud();
	TestExtraPresentedFramesBetweenMenuDraws();
	TestCancelsAfterThreeConsecutiveMissedFrames();
	TestCancelsWhenSwitchingAwayFromSettings();

	if (g_failures != 0) {
		std::fprintf(stderr, "MenuPresentFrameTest: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("MenuPresentFrameTest: all tests passed\n");
	return EXIT_SUCCESS;
}
