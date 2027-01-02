#pragma once
// Minimal stand-in PCH for compiling the real src/OptiScalerIni.cpp in standalone unit tests.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <optional>
#include <string>
#include <string_view>

namespace stl
{
	inline std::optional<std::string> utf16_to_utf8(std::wstring_view a_in)
	{
		if (a_in.empty())
			return std::string{};
		const int needed = WideCharToMultiByte(CP_UTF8, 0, a_in.data(), static_cast<int>(a_in.size()), nullptr, 0, nullptr, nullptr);
		if (needed <= 0)
			return std::nullopt;
		std::string out(static_cast<std::size_t>(needed), '\0');
		if (WideCharToMultiByte(CP_UTF8, 0, a_in.data(), static_cast<int>(a_in.size()), out.data(), needed, nullptr, nullptr) <= 0)
			return std::nullopt;
		return out;
	}
}

namespace logger
{
	template <class... Args>
	inline void info(Args&&...)
	{}

	template <class... Args>
	inline void warn(Args&&...)
	{}
}
