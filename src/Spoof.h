#pragma once
// Optional GPU spoofing: reports the adapter as an NVIDIA GeForce RTX 4090 to NVIDIA components
// only (Streamline sl.*.dll and NGX nvngx*.dll), so their vendor checks pass when a DLSS-on-AMD
// layer (e.g. DLSS-NR-on-AMD / OptiScaler with fakenvapi) provides the actual runtime.
// The game, the AMD and Intel runtimes, the driver and everything else keep seeing the real GPU.

namespace Spoof
{
	// Patches IDXGIAdapter::GetDesc/GetDesc1/GetDesc2/GetDesc3 once. Call before Streamline loads.
	void Install();
	bool Active();
}
