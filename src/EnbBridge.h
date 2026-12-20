#pragma once

// ENB integration: resets upscaler/FG history on ENB reloads, exposes a live settings group in ENB's
// editor (Shift+Enter), and optionally overrides enblocal.ini limiter/VSync. Inactive without ENB.
namespace EnbBridge
{
	// Call at plugin load (ENB's d3d11.dll is loaded by then). Returns true if ENB's API was found.
	bool Init();
	bool Active();
	bool LimiterOverridden();
}
