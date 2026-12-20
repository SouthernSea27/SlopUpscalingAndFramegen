#pragma once
// Two hook styles:
//   WriteCall<T>(addr)  - redirects one CALL instruction (SKSE trampoline)
//   Detour<T>(addr)     - hooks a function entry (Microsoft Detours), for functions with many callers
// T provides: static R thunk(Args...); static inline decltype(&thunk) original;

#include <detours/detours.h>

namespace Hooks
{
	inline bool IsCallTo(std::uintptr_t a_site, std::uintptr_t a_target)
	{
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
		if (bytes[0] != 0xE8)
			return false;
		const auto rel = *reinterpret_cast<const std::int32_t*>(a_site + 1);
		return a_site + 5 + rel == a_target;
	}

	template <class T>
	bool WriteCall(std::uintptr_t a_site, const char* a_name)
	{
		if (*reinterpret_cast<const std::uint8_t*>(a_site) != 0xE8) {
			logger::error("[Hooks] {}: no CALL at {:X}, hook skipped", a_name, a_site - REL::Module::get().base());
			return false;
		}
		T::original = reinterpret_cast<decltype(T::original)>(SKSE::GetTrampoline().write_call<5>(a_site, reinterpret_cast<std::uintptr_t>(&T::thunk)));
		logger::info("[Hooks] {} installed", a_name);
		return true;
	}

	template <class T>
	bool Detour(std::uintptr_t a_function, const char* a_name)
	{
		T::original = reinterpret_cast<decltype(T::original)>(a_function);
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(reinterpret_cast<PVOID*>(&T::original), reinterpret_cast<PVOID>(&T::thunk));
		const LONG rc = DetourTransactionCommit();
		if (rc != NO_ERROR) {
			logger::error("[Hooks] {}: detour failed ({})", a_name, rc);
			return false;
		}
		logger::info("[Hooks] {} installed", a_name);
		return true;
	}
}
