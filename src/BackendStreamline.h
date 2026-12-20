#pragma once
// NVIDIA Streamline 2.14.16 backends (DLSS Super Resolution, DLSS Frame Generation, Reflex/PCL).
// The public contract is in Backends.h; this header only adds what the core needs beyond it.

#include "Backends.h"

namespace Backends
{
	// slShutdown(). Call after the GPU is idle and the swap chain / frame generator / upscaler objects
	// were destroyed, but BEFORE the D3D12 device and DXGI factory are released. Safe to call twice.
	void ShutdownStreamline();

	// One line describing the last Streamline init / support result ("ok", "sl.interposer.dll not found",
	// "DLSS: eErrorNoSupportedAdapterFound", ...). Meant for Config::Status::backendNotes.
	std::string StreamlineStatusText();
}
