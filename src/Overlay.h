#pragma once
// Minimal D3D11 text overlay (FPS counter). No ImGui, no external font files: a built-in bitmap
// font, one instanced draw per call. Safe to call every frame from the render thread.

namespace Overlay
{
	enum class Corner : std::uint32_t
	{
		kTopLeft = 0,
		kTopRight = 1,
		kBottomLeft = 2,
		kBottomRight = 3,
	};

	struct Line
	{
		std::string text;                       // printable ASCII 32..126; anything else is drawn as '?'
		float color[4]{ 1.0f, 1.0f, 1.0f, 1.0f };  // straight alpha
		std::string label;                      // optional left column; when set, text aligns at a fixed value column
	};

	// Bar graph drawn under the text lines (oldest value left). Bars at or under goodMs are green,
	// up to badMs yellow, above red; a faint line marks goodMs.
	struct Graph
	{
		std::vector<float> values;  // e.g. frame times in ms
		float maxValue = 33.3f;     // top of the graph
		float goodMs = 16.7f;
		float badMs = 33.3f;
	};

	// Draws a translucent dark box with the lines into a_target (a render target of a_width x a_height),
	// anchored at a_corner with a small margin. Text scale follows the target height (readable at 1080p-4K).
	// Saves and restores all D3D11 pipeline state it touches. Creates its resources on first use;
	// returns false (once logged) if that fails.
	bool Draw(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11RenderTargetView* a_target,
		std::uint32_t a_width, std::uint32_t a_height, const std::vector<Line>& a_lines, Corner a_corner,
		const Graph* a_graph = nullptr, std::uint32_t a_size = 1);  // a_size: 0 small, 1 normal, 2 large
}
