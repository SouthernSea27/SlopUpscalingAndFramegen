#pragma once
// FSR upscaling in place of the game's TAA, plus the per-frame inputs frame generation needs.
//
// Frame flow (render thread):
//   Main_UpdateJitter      -> pick render size, write sub-pixel jitter + dynamic-resolution ratio
//   ...scene renders at render size into the top-left of full-size targets (engine DRS)...
//   Main_PostProcessing    -> copy colour/depth/motion to shared textures, FSR on D3D12,
//                             copy result back to kMAIN, upscale depth, then image space runs
//                             at full resolution with vanilla TAA switched off
//   DrawInterfaceStart     -> restore the engine's camera state, capture HUD-less scene for FG

namespace Upscaler
{
	// Engine hooks. Call once from SKSEPlugin_Load after the trampoline is allocated.
	void InstallHooks();
	// Clears the upscaler's history on the next frame (ENB reset / reload).
	void RequestHistoryReset();
	// Logs the draws of the next upscaled frame from the upscale to the UI (Diagnostics).
	void RequestPassDump();
	// Diagnostics: skip full-screen pass N after the upscale (0 = none); passes counted last frame.
	void SetSkipPostPass(int a_index);
	int GetSkipPostPass();
	int PostPassCount();
	void SetIgnoreReactive(bool a_on);
	bool GetIgnoreReactive();
}
