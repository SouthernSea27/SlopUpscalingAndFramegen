#include "OptiScalerBridge.h"

#include "Config.h"
#include "OptiScalerIni.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <vector>

namespace OptiScalerBridge
{
	namespace
	{
		std::mutex g_mutex;
		std::atomic<bool> g_checkedAtomic{ false };
		std::atomic<bool> g_willActivateAtomic{ false };
		std::atomic<bool> g_activeAtomic{ false };
		std::atomic<bool> g_loadedFromGameFolderAtomic{ false };
		std::atomic<bool> g_feedFsrFgAtomic{ false };
		std::atomic<bool> g_iniAgilityUpgrade{ false };
		std::atomic<bool> g_iniExistsAtomic{ false };
		std::atomic<bool> g_iniAgilityNotExplicitFalse{ false };
		std::atomic<bool> g_agilityPatchSaveFailed{ false };
		std::atomic<bool> g_iniExplicitForceVsync{ false };
		std::atomic<bool> g_iniFgActiveAtomic{ false };
		std::atomic<int> g_startupShortcutKeyVk{ VK_INSERT };
		bool g_checked = false;
		bool g_willActivate = false;
		bool g_loadAttempted = false;
		bool g_active = false;
		bool g_existingFound = false;
		bool g_isDllFallback = false;
		bool g_proxySkipped = false;
		bool g_hookVerified = false;
		bool g_amdFgDirectWarn = false;
		HMODULE g_module = nullptr;
		std::wstring g_candidatePath;
		std::wstring g_existingIniPath;
		std::string g_candidateFilename;
		std::string g_existingName;
		std::string g_proxySkipReason;
		Config::OptiScalerState g_state = Config::OptiScalerState::kNone;
		std::string g_statusText = "off";
		std::string g_rolesText;
		bool g_iniFgActive = false;
		std::string g_iniUpscaler = "auto";
		std::string g_iniFgOutput = "auto";

		std::wstring ExeDirectory()
		{
			wchar_t buf[MAX_PATH]{};
			const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
			if (!n || n >= MAX_PATH)
				return {};
			std::wstring dir(buf, n);
			const auto slash = dir.find_last_of(L"\\/");
			return slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash + 1);
		}

		std::wstring LowerW(std::wstring a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
			return a_s;
		}

		std::string LowerA(std::string a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_s;
		}

		std::string QueryProductName(const std::wstring& a_path)
		{
			DWORD handle = 0;
			const DWORD size = GetFileVersionInfoSizeW(a_path.c_str(), &handle);
			if (!size)
				return {};
			std::vector<std::uint8_t> data(size);
			if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data()))
				return {};
			struct Translation
			{
				WORD language, codePage;
			}* translation = nullptr;
			UINT len = 0;
			if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &len) || !translation)
				return {};
			const auto key = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\ProductName", translation->language, translation->codePage);
			wchar_t* value = nullptr;
			if (!VerQueryValueW(data.data(), key.c_str(), reinterpret_cast<void**>(&value), &len) || !value)
				return {};
			return stl::utf16_to_utf8(value).value_or("");
		}

		bool HasOptiScalerExport(HMODULE a_mod)
		{
			if (!a_mod)
				return false;
			// Known exports present in OptiScaler builds (never exported by ReShade or generic ASI loaders).
			static constexpr std::array<const char*, 4> kExports = {
				"OptiScaler_Init",
				"NVSDK_NGX_D3D12_Init",
				"NVSDK_NGX_D3D12_Init_Ext",
				"NVSDK_NGX_D3D12_CreateFeature",
			};
			for (const char* sym : kExports) {
				if (GetProcAddress(a_mod, sym) != nullptr)
					return true;
			}
			return false;
		}

		bool HasSiblingOptiScalerFile(const std::filesystem::path& a_dir)
		{
			std::error_code ec;
			return std::filesystem::exists(a_dir / L"OptiScaler.ini", ec) ||
			       std::filesystem::exists(a_dir / L"OptiScaler.log", ec);
		}

		std::filesystem::path CanonicalOrLexical(const std::filesystem::path& a_path)
		{
			std::error_code ec;
			auto c = std::filesystem::weakly_canonical(a_path, ec);
			return ec ? a_path.lexically_normal() : c;
		}

		// Validates that a_path is a readable 64-bit PE DLL without loading it.
		bool IsValidPe64Dll(const std::wstring& a_path)
		{
			std::ifstream f(std::filesystem::path(a_path), std::ios::binary);
			if (!f.is_open())
				return false;
			IMAGE_DOS_HEADER dos{};
			if (!f.read(reinterpret_cast<char*>(&dos), sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE)
				return false;
			if (dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) || dos.e_lfanew > 0x1000000)
				return false;
			f.seekg(dos.e_lfanew, std::ios::beg);
			DWORD sig = 0;
			IMAGE_FILE_HEADER fh{};
			if (!f.read(reinterpret_cast<char*>(&sig), sizeof(sig)) || sig != IMAGE_NT_SIGNATURE)
				return false;
			if (!f.read(reinterpret_cast<char*>(&fh), sizeof(fh)))
				return false;
			return fh.Machine == IMAGE_FILE_MACHINE_AMD64 && (fh.Characteristics & IMAGE_FILE_DLL) != 0;
		}

		bool IsReadableMemory(const void* a_addr, std::size_t a_size)
		{
			if (!a_addr)
				return false;
			MEMORY_BASIC_INFORMATION mbi{};
			if (!VirtualQuery(a_addr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
				return false;
			const DWORD p = mbi.Protect & 0xFF;
			const bool readable = p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
			                      p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
			if (!readable)
				return false;
			const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
			const auto ptr = reinterpret_cast<std::uintptr_t>(a_addr);
			return ptr >= base && (ptr + a_size) <= (base + mbi.RegionSize);
		}

		// Follows up to 2 x64 trampoline jumps (E9 rel32, FF 25 [rip+disp32], or 48 B8 imm64 FF E0)
		// to resolve the module that actually owns a vtable slot.
		HMODULE ResolveTargetModule(const void* a_fn)
		{
			const auto* p = static_cast<const std::uint8_t*>(a_fn);
			for (int hop = 0; hop < 2 && p; ++hop) {
				if (!IsReadableMemory(p, 12))
					break;
				if (p[0] == 0xE9) {
					std::int32_t rel = 0;
					std::memcpy(&rel, p + 1, sizeof(rel));
					p = p + 5 + rel;
				} else if (p[0] == 0xFF && p[1] == 0x25) {
					std::int32_t disp = 0;
					std::memcpy(&disp, p + 2, sizeof(disp));
					const auto* slot = p + 6 + disp;
					if (!IsReadableMemory(slot, sizeof(void*)))
						break;
					const void* target = nullptr;
					std::memcpy(&target, slot, sizeof(target));
					p = static_cast<const std::uint8_t*>(target);
				} else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) {
					const void* target = nullptr;
					std::memcpy(&target, p + 2, sizeof(target));
					p = static_cast<const std::uint8_t*>(target);
				} else {
					break;
				}
			}
			HMODULE mod = nullptr;
			if (p) {
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(p), &mod);
			}
			return mod;
		}

		// Detects an already-loaded OptiScaler instance (either as OptiScaler.asi/.dll or as a
		// root-folder proxy DLL). Filename alone is never sufficient for proxy DLL names:
		// any 2 of 3 signals (ProductName, known export, sibling OptiScaler.ini/.log) must match.
		bool DetectExistingLocked(const std::wstring& a_dataOptiDir, std::string& a_outName, HMODULE& a_outMod)
		{
			const auto dataOptiCanon = CanonicalOrLexical(a_dataOptiDir);

			// 1. Direct OptiScaler.asi / OptiScaler.dll already loaded in the process.
			for (const wchar_t* name : { L"OptiScaler.asi", L"OptiScaler.dll" }) {
				HMODULE mod = GetModuleHandleW(name);
				if (!mod)
					continue;
				wchar_t path[MAX_PATH]{};
				if (!GetModuleFileNameW(mod, path, MAX_PATH))
					continue;
				const auto modDir = CanonicalOrLexical(std::filesystem::path(path).parent_path());
				const auto fileUtf8 = stl::utf16_to_utf8(std::filesystem::path(path).filename().wstring()).value_or("OptiScaler");
				if (LowerW(modDir.wstring()) == LowerW(dataOptiCanon.wstring()))
					a_outName = "Data\\OptiScaler\\" + fileUtf8;
				else
					a_outName = fileUtf8;
				g_existingIniPath = (modDir / L"OptiScaler.ini").wstring();
				a_outMod = mod;
				return true;
			}

			// 2. Non-System32 proxy DLLs: require any 2 of 3 signals (filename alone is never sufficient).
			wchar_t sysDir[MAX_PATH]{};
			const bool haveSys = GetSystemDirectoryW(sysDir, MAX_PATH) != 0;
			const std::size_t sysLen = haveSys ? wcslen(sysDir) : 0;

			static constexpr std::array<const wchar_t*, 7> kProxyNames = {
				L"dxgi.dll", L"version.dll", L"winmm.dll", L"d3d12.dll",
				L"dbghelp.dll", L"wininet.dll", L"winhttp.dll"
			};
			for (const wchar_t* proxy : kProxyNames) {
				HMODULE mod = GetModuleHandleW(proxy);
				if (!mod)
					continue;
				wchar_t path[MAX_PATH]{};
				if (!GetModuleFileNameW(mod, path, MAX_PATH))
					continue;
				if (haveSys && _wcsnicmp(path, sysDir, sysLen) == 0)
					continue;

				int signals = 0;
				const std::string product = QueryProductName(path);
				if (LowerA(product).find("optiscaler") != std::string::npos)
					++signals;
				if (HasOptiScalerExport(mod))
					++signals;
				if (HasSiblingOptiScalerFile(std::filesystem::path(path).parent_path()))
					++signals;

				if (signals >= 2) {
					a_outName = stl::utf16_to_utf8(proxy).value_or("proxy");
					g_existingIniPath = (std::filesystem::path(path).parent_path() / L"OptiScaler.ini").wstring();
					a_outMod = mod;
					return true;
				}
			}
			return false;
		}

		void PublishStatus(bool a_loaded, Config::OptiScalerState a_state, const std::string& a_text)
		{
			g_state = a_state;
			g_statusText = a_text;
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			st.optiScalerLoaded = a_loaded;
			st.optiScalerFromGameFolder = a_loaded && g_loadedFromGameFolderAtomic.load(std::memory_order_relaxed);
			st.optiScalerFeedFsrFg = a_loaded && g_feedFsrFgAtomic.load(std::memory_order_relaxed);
			st.optiScalerFgActive = a_loaded && (a_state == Config::OptiScalerState::kOk) && g_iniFgActive;
			st.optiScalerAmdFgDirectWarn = a_loaded && g_amdFgDirectWarn;
			st.optiScalerState = a_state;
			st.optiScalerStatus = a_text;
			st.optiScalerRoles = a_loaded ? g_rolesText : std::string();
		}

		std::wstring TargetIniPathLocked()
		{
			if (g_existingFound) {
				if (!g_existingIniPath.empty())
					return g_existingIniPath;
				return ExeDirectory() + L"OptiScaler.ini";
			}
			if (!g_candidatePath.empty())
				return (std::filesystem::path(g_candidatePath).parent_path() / L"OptiScaler.ini").wstring();
			return ExeDirectory() + L"Data\\OptiScaler\\OptiScaler.ini";
		}

		std::string TrimA(std::string a_s)
		{
			const auto isWs = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
			while (!a_s.empty() && isWs(a_s.back()))
				a_s.pop_back();
			std::size_t i = 0;
			while (i < a_s.size() && isWs(a_s[i]))
				++i;
			return a_s.substr(i);
		}

		float ParseOptiRatio(const std::string& a_val, float a_default, const char* a_keyName)
		{
			const auto v = LowerA(TrimA(a_val));
			if (v.empty() || v == "auto")
				return a_default;
			char* end = nullptr;
			const float parsed = std::strtof(v.c_str(), &end);
			if (end == v.c_str() || !std::isfinite(parsed)) {
				logger::warn("[OptiScaler] Ignoring non-numeric {}='{}'; using default {:.2f}", a_keyName, a_val, a_default);
				return a_default;
			}
			// Check trailing junk
			while (*end == ' ' || *end == '\t')
				++end;
			if (*end != '\0') {
				logger::warn("[OptiScaler] Ignoring non-numeric {}='{}'; using default {:.2f}", a_keyName, a_val, a_default);
				return a_default;
			}
			if (parsed > 4.0f) {
				logger::warn("[OptiScaler] Clamping {}={:.2f} to 4.00", a_keyName, parsed);
				return 4.0f;
			}
			return parsed;
		}

		// Startup guard for Data\OptiScaler\OptiScaler.ini:
		// OptiScaler <= 0.9.5 accepts only "true" and "false" (case-insensitive, with no trailing
		// comment) for on/off settings; everything else (including 0, 1, empty, "auto", or a value
		// followed by a "; comment") counts as auto, and on Windows 10 auto can enable Agility SDK
		// upgrade in memory. Patch anything other than clean true/false before InspectOptiScalerIni()
		// and LoadLibraryExW(): write a clean "false" (dropping any trailing comment), except for
		// "true ; ..." which keeps the user's choice by writing a clean "true". Leave clean true and
		// clean false untouched, never create a missing INI, and never block startup on failure.
		void EnsureAgilityUpgradeDisabledOnDisk(const std::wstring& a_iniPath)
		{
			g_agilityPatchSaveFailed.store(false, std::memory_order_release);

			const std::string iniUtf8 = stl::utf16_to_utf8(a_iniPath).value_or("?");
			std::error_code ec;
			if (!std::filesystem::exists(a_iniPath, ec)) {
				logger::info("[OptiScaler] OptiScaler.ini not found at {}; skipping FsrAgilitySDKUpgrade startup check", iniUtf8);
				return;
			}

			bool keyFound = false;
			std::string wholeVal;
			if (!OptiScalerIni::ReadWholeIniKey(std::filesystem::path(a_iniPath), "FSR", "FsrAgilitySDKUpgrade", keyFound, wholeVal)) {
				logger::warn("[OptiScaler] Could not read {} to check [FSR] FsrAgilitySDKUpgrade; continuing load", iniUtf8);
				return;
			}

			const auto action = OptiScalerIni::AssessAgilityValue(keyFound, wholeVal);
			if (action == OptiScalerIni::AgilityPatchAction::kNoChange)
				return;

			const bool targetBool = (action == OptiScalerIni::AgilityPatchAction::kPatchToTrue);
			const char* targetStr = targetBool ? "true" : "false";
			const std::string oldDesc = !keyFound ? "<missing>" : (wholeVal.empty() ? "<empty>" : wholeVal);

			std::string err;
			if (!OptiScalerIni::WriteSingleKeyOnDisk("FSR", "FsrAgilitySDKUpgrade", targetStr, &err, false, true)) {
				g_agilityPatchSaveFailed.store(true, std::memory_order_release);
				logger::warn("[OptiScaler] Could not patch [FSR] FsrAgilitySDKUpgrade (was {}) to {} in {}: {}; continuing load",
					oldDesc, targetStr, iniUtf8, err.empty() ? "write failed" : err);
				return;
			}

			bool verifiedFound = false;
			std::string verifiedWholeVal;
			if (!OptiScalerIni::ReadWholeIniKey(std::filesystem::path(a_iniPath), "FSR", "FsrAgilitySDKUpgrade", verifiedFound, verifiedWholeVal) ||
			    !verifiedFound || OptiScalerIni::ParseBool(verifiedWholeVal) != targetBool) {
				g_agilityPatchSaveFailed.store(true, std::memory_order_release);
				logger::warn("[OptiScaler] Verification failed after patching [FSR] FsrAgilitySDKUpgrade (was {}) to {} in {} (disk value is now {}); continuing load",
					oldDesc, targetStr, iniUtf8, !verifiedFound ? "<missing>" : (verifiedWholeVal.empty() ? "<empty>" : verifiedWholeVal));
				return;
			}

			logger::info("[OptiScaler] Patched [FSR] FsrAgilitySDKUpgrade from {} to {} in {} before load", oldDesc, targetStr, iniUtf8);
		}

		// Read-only startup inspection of OptiScaler.ini:
		// 1. Determines whether to feed FFX FG + HUD-less (FGInput=fsrfg / nofg / none, or auto when
		//    FGOutput is also nofg/auto) or use a plain passthrough swap chain (FGInput=upscaler / other / unreadable).
		// 2. Logs the inspected path, warns if two OptiScaler.ini files exist, and warns if FsrAgilitySDKUpgrade != false.
		bool InspectOptiScalerIni(const std::wstring& a_iniPath, bool a_checkRootDuplicate)
		{
			const std::string iniUtf8 = stl::utf16_to_utf8(a_iniPath).value_or("?");
			if (a_checkRootDuplicate) {
				std::error_code ec;
				const std::wstring rootIni = ExeDirectory() + L"OptiScaler.ini";
				if (std::filesystem::exists(rootIni, ec) &&
				    LowerW(CanonicalOrLexical(rootIni).wstring()) != LowerW(CanonicalOrLexical(a_iniPath).wstring())) {
					logger::warn("[OptiScaler] Two OptiScaler.ini files found (Data\\OptiScaler and game root); mode chosen from {}", iniUtf8);
				}
			}

			std::ifstream in{ std::filesystem::path(a_iniPath) };
			if (!in.is_open()) {
				g_iniExistsAtomic.store(false, std::memory_order_release);
				g_iniAgilityUpgrade.store(false, std::memory_order_release);
				g_iniAgilityNotExplicitFalse.store(false, std::memory_order_release);
				logger::info("[OptiScaler] OptiScaler.ini not found at {}; using plain passthrough swap chain", iniUtf8);
				return false;
			}
			g_iniExistsAtomic.store(true, std::memory_order_release);
			logger::info("[OptiScaler] Inspecting {}", iniUtf8);

			std::string section, line;
			std::string dx12Upscaler = "auto";
			std::string fgEnabled = "auto";
			std::string fgInput = "auto";
			std::string fgOutput = "auto";
			std::string agilityUpgrade = "auto";
			std::string overlayMenu = "auto";
			std::string manualPolling = "auto";
			std::string forceVsync = "auto";
			std::string shortcutKey = "auto";
			bool firstLine = true;
			while (std::getline(in, line)) {
				if (firstLine) {
					firstLine = false;
					if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
					    static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
						line.erase(0, 3);
					}
				}
				const std::string trimmed = TrimA(line);
				if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
					continue;
				if (trimmed.front() == '[' && trimmed.back() == ']') {
					section = LowerA(TrimA(trimmed.substr(1, trimmed.size() - 2)));
					continue;
				}
				const auto eq = line.find('=');
				if (eq == std::string::npos)
					continue;
				const auto key = LowerA(TrimA(line.substr(0, eq)));
				const auto val = LowerA(TrimA(line.substr(eq + 1)));
				if (section == "upscalers" && key == "dx12upscaler")
					dx12Upscaler = val;
				else if (section == "framegen" && key == "enabled")
					fgEnabled = val;
				else if (section == "framegen" && key == "fginput")
					fgInput = val;
				else if (section == "framegen" && key == "fgoutput")
					fgOutput = val;
				else if (section == "fsr" && key == "fsragilitysdkupgrade")
					agilityUpgrade = val;
				else if (section == "menu" && key == "overlaymenu")
					overlayMenu = val;
				else if (section == "menu" && key == "shortcutkey")
					shortcutKey = val;
				else if (section == "hotfix" && key == "manualinputpolling")
					manualPolling = val;
				else if (section == "v-sync" && key == "forcevsync")
					forceVsync = val;
			}

			const auto agilityOpt = OptiScalerIni::ParseBool(agilityUpgrade);
			const auto forceVsyncOpt = OptiScalerIni::ParseBool(forceVsync);
			const auto overlayMenuOpt = OptiScalerIni::ParseBool(overlayMenu);
			const auto manualPollingOpt = OptiScalerIni::ParseBool(manualPolling);
			const auto fgEnabledOpt = OptiScalerIni::ParseBool(fgEnabled);

			g_iniAgilityUpgrade.store(agilityOpt == true, std::memory_order_release);
			g_iniAgilityNotExplicitFalse.store(agilityOpt != false, std::memory_order_release);
			g_iniExplicitForceVsync.store(forceVsyncOpt.has_value(), std::memory_order_release);
			if (shortcutKey.empty() || shortcutKey == "auto") {
				g_startupShortcutKeyVk.store(VK_INSERT, std::memory_order_release);
			} else {
				char* end = nullptr;
				const long vk = std::strtol(shortcutKey.c_str(), &end, 0);
				if (end != shortcutKey.c_str())
					g_startupShortcutKeyVk.store(static_cast<int>(vk), std::memory_order_release);
				else
					g_startupShortcutKeyVk.store(VK_INSERT, std::memory_order_release);
			}
			if (agilityOpt != false) {
				logger::warn("[OptiScaler] OptiScaler.ini has FsrAgilitySDKUpgrade={}; if D3D12 init fails with 0x887E0003, set FsrAgilitySDKUpgrade=false",
					agilityUpgrade.empty() ? "<empty>" : agilityUpgrade);
			}
			if (overlayMenuOpt != false && manualPollingOpt != true) {
				logger::warn("[OptiScaler] OverlayMenu={} with ManualInputPolling={}; WndProc hook may crash with other SKSE ImGui mods (set ManualInputPolling=true)",
					overlayMenu, manualPolling);
			}

			g_iniUpscaler = dx12Upscaler.empty() ? "auto" : dx12Upscaler;
			g_iniFgOutput = fgOutput.empty() ? "auto" : fgOutput;
			const bool fgOffByIni = (fgEnabledOpt == false) ||
			                        fgOutput.empty() || fgOutput == "auto" || fgOutput == "nofg" || fgOutput == "none";
			g_iniFgActive = !fgOffByIni;
			g_iniFgActiveAtomic.store(g_iniFgActive, std::memory_order_release);
			const std::string upLabel = (g_iniUpscaler == "auto") ? "Upscaling" : std::format("Upscaling ({})", g_iniUpscaler);
			g_rolesText = fgOffByIni ? upLabel : std::format("{} + FG ({})", upLabel, g_iniFgOutput);

			const auto fgInLabel = fgInput.empty() ? "empty" : fgInput;
			const auto fgOutLabel = fgOutput.empty() ? "empty" : fgOutput;

			// Part 1B.3: ONLY FGInput=fsrfg feeds FFX FG + HUD-less.
			// nofg, none, empty, auto, or any other value uses the plain passthrough swap chain (no Slop/AMD FG).
			if (fgInput == "fsrfg") {
				logger::info("[OptiScaler] OptiScaler.ini FGInput=fsrfg, FGOutput={}: feeding FFX FG + real HUD-less buffer to OptiScaler", fgOutLabel);
				return true;
			}
			logger::info("[OptiScaler] OptiScaler.ini FGInput={}, FGOutput={}: using plain passthrough swap chain (no Slop/AMD direct FG)", fgInLabel, fgOutLabel);
			return false;
		}
	}

	bool WillActivate()
	{
		if (g_checkedAtomic.load(std::memory_order_acquire))
			return g_willActivateAtomic.load(std::memory_order_relaxed);

		std::scoped_lock lock(g_mutex);
		if (g_checked)
			return g_willActivate;
		g_checked = true;

		auto finish = [&](bool a_result) {
			g_willActivate = a_result;
			g_willActivateAtomic.store(a_result, std::memory_order_relaxed);
			g_checkedAtomic.store(true, std::memory_order_release);
			return a_result;
		};

		if (!Config::Startup().optiScaler) {
			PublishStatus(false, Config::OptiScalerState::kNone, "off");
			return finish(false);
		}

		const std::wstring exeDir = ExeDirectory();
		const std::wstring optiDir = exeDir + L"Data\\OptiScaler\\";

		if (DetectExistingLocked(optiDir, g_existingName, g_module)) {
			g_existingFound = true;
			logger::info("[OptiScaler] Existing instance already loaded ({}); will use passthrough swap chain", g_existingName);
			return finish(true);
		}

		std::error_code ec;
		const std::wstring asiPath = optiDir + L"OptiScaler.asi";
		const std::wstring dllPath = optiDir + L"OptiScaler.dll";
		auto tryCandidate = [&](const std::wstring& a_path, const char* a_name, bool a_fallback) -> bool {
			if (!std::filesystem::exists(a_path, ec))
				return false;
			if (!IsValidPe64Dll(a_path)) {
				const std::string msg = std::format("{} is not a valid 64-bit DLL", a_name);
				PublishStatus(false, Config::OptiScalerState::kWarn, msg);
				logger::warn("[OptiScaler] {}; running normally without OptiScaler", msg);
				return false;
			}
			g_candidatePath = a_path;
			g_candidateFilename = a_name;
			g_isDllFallback = a_fallback;
			return true;
		};
		if (tryCandidate(asiPath, "OptiScaler.asi", false))
			return finish(true);
		if (g_statusText.find("not a valid 64-bit DLL") != std::string::npos)
			return finish(false);
		if (tryCandidate(dllPath, "OptiScaler.dll", true))
			return finish(true);
		if (g_statusText.find("not a valid 64-bit DLL") != std::string::npos)
			return finish(false);

		PublishStatus(false, Config::OptiScalerState::kWarn, "Data\\OptiScaler\\OptiScaler.asi not found");
		logger::warn("[OptiScaler] Enabled in settings, but neither Data\\OptiScaler\\OptiScaler.asi nor OptiScaler.dll was found; running normally without OptiScaler");
		return finish(false);
	}

	void SetProxySkipped(const std::string& a_reason)
	{
		std::scoped_lock lock(g_mutex);
		g_proxySkipped = true;
		g_proxySkipReason = a_reason.empty() ? "D3D12 swap chain proxy not created" : a_reason;
	}

	bool LoadIfEnabled()
	{
		if (!WillActivate())
			return false;

		std::scoped_lock lock(g_mutex);
		if (g_loadAttempted)
			return g_active;
		g_loadAttempted = true;

		if (g_existingFound) {
			const std::wstring iniPath = TargetIniPathLocked();
			const bool feedFg = !g_proxySkipped && InspectOptiScalerIni(iniPath, false);
			g_feedFsrFgAtomic.store(feedFg, std::memory_order_relaxed);
			g_loadedFromGameFolderAtomic.store(true, std::memory_order_relaxed);
			g_active = true;
			g_activeAtomic.store(true, std::memory_order_release);
			const std::string msg = g_proxySkipped
			                            ? std::format("already loaded by game folder ({}); plugin swap chain not created: {}", g_existingName, g_proxySkipReason)
			                            : std::format("already loaded by game folder ({})", g_existingName);
			PublishStatus(true, Config::OptiScalerState::kWarn, msg);
			logger::info("[OptiScaler] Using existing instance: {}", msg);
			return true;
		}

		if (g_proxySkipped) {
			g_active = false;
			g_loadedFromGameFolderAtomic.store(false, std::memory_order_relaxed);
			g_activeAtomic.store(false, std::memory_order_release);
			const std::string msg = std::format("not loaded: {}", g_proxySkipReason);
			PublishStatus(false, Config::OptiScalerState::kWarn, msg);
			logger::warn("[OptiScaler] Skipping load because D3D12 swap chain proxy was not created ({})", g_proxySkipReason);
			return false;
		}

		if (g_isDllFallback) {
			logger::warn("[OptiScaler] Loading fallback Data\\OptiScaler\\OptiScaler.dll; renaming to OptiScaler.asi is recommended (documented non-proxy mode)");
		}

		const std::wstring iniPath = (std::filesystem::path(g_candidatePath).parent_path() / L"OptiScaler.ini").wstring();
		EnsureAgilityUpgradeDisabledOnDisk(iniPath);
		const bool feedFg = InspectOptiScalerIni(iniPath, true);

		const std::string pathUtf8 = stl::utf16_to_utf8(g_candidatePath).value_or(g_candidateFilename);
		logger::info("[OptiScaler] Calling LoadLibraryExW(\"{}\")", pathUtf8);
		HMODULE mod = LoadLibraryExW(g_candidatePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		const DWORD err = mod ? 0 : GetLastError();
		logger::info("[OptiScaler] LoadLibraryExW returned {} (lastError {})", static_cast<const void*>(mod), err);

		if (!mod) {
			g_active = false;
			g_loadedFromGameFolderAtomic.store(false, std::memory_order_relaxed);
			g_feedFsrFgAtomic.store(false, std::memory_order_relaxed);
			g_activeAtomic.store(false, std::memory_order_release);
			const std::string msg = std::format("{} found but failed to load (error {}) - running without it; swap chain replacement stays on until restart", g_candidateFilename, err);
			PublishStatus(false, Config::OptiScalerState::kError, msg);
			logger::error("[OptiScaler] {}", msg);
			return false;
		}

		g_module = mod;
		g_loadedFromGameFolderAtomic.store(false, std::memory_order_relaxed);
		g_feedFsrFgAtomic.store(feedFg, std::memory_order_relaxed);
		g_active = true;
		g_activeAtomic.store(true, std::memory_order_release);
		PublishStatus(true, Config::OptiScalerState::kOk, "active (press Insert)");
		logger::info("[OptiScaler] Loaded {} successfully; {} (press Insert for OptiScaler menu)",
			g_candidateFilename, feedFg ? "feeding FFX FG + HUD-less" : "plain passthrough D3D12 swap chain enabled");
		return true;
	}

	bool IsActive()
	{
		return g_activeAtomic.load(std::memory_order_acquire);
	}

	bool IsLoadedFromGameFolder()
	{
		return IsActive() && g_loadedFromGameFolderAtomic.load(std::memory_order_acquire);
	}

	bool ShouldFeedFsrFg()
	{
		return IsActive() && g_feedFsrFgAtomic.load(std::memory_order_acquire);
	}

	void SetFeedFsrFg(bool a_feed)
	{
		std::scoped_lock lock(g_mutex);
		g_feedFsrFgAtomic.store(a_feed, std::memory_order_release);
		PublishStatus(g_active, g_state, g_statusText);
	}

	void VerifyHooked(IDXGISwapChain* a_swapChain, IDXGIFactory2* a_factory)
	{
		std::scoped_lock lock(g_mutex);
		if (g_hookVerified || !g_active || !g_module)
			return;
		g_hookVerified = true;

		const bool feedMode = g_feedFsrFgAtomic.load(std::memory_order_relaxed);
		bool hooked = false;
		HMODULE presentMod = nullptr;
		if (a_swapChain) {
			auto** vtable = *reinterpret_cast<void***>(a_swapChain);
			if (IsReadableMemory(vtable, sizeof(void*) * 9)) {
				// IDXGISwapChain::Present is vtable slot 8.
				presentMod = ResolveTargetModule(vtable[8]);
				if (presentMod == g_module)
					hooked = true;
			}
		}
		// In feed mode, decide on Present alone (OptiScaler always hooks the factory, so a factory
		// check would mask whether Present resolved to amd_fidelityfx_framegeneration_dx12.dll).
		if (!feedMode && !hooked && a_factory) {
			auto** vtable = *reinterpret_cast<void***>(a_factory);
			if (IsReadableMemory(vtable, sizeof(void*) * 16)) {
				// IDXGIFactory2::CreateSwapChainForHwnd is vtable slot 15.
				if (ResolveTargetModule(vtable[15]) == g_module)
					hooked = true;
			}
		}

		std::string presentOwner = "unknown";
		if (presentMod) {
			wchar_t buf[MAX_PATH]{};
			if (GetModuleFileNameW(presentMod, buf, MAX_PATH))
				presentOwner = stl::utf16_to_utf8(std::filesystem::path(buf).filename().wstring()).value_or("unknown");
		}

		if (hooked) {
			logger::info("[OptiScaler] Verified swap chain / DXGI hooks are owned by OptiScaler (Present -> {})", presentOwner);
		} else if (feedMode && LowerA(presentOwner) == "amd_fidelityfx_framegeneration_dx12.dll") {
			g_amdFgDirectWarn = true;
			const std::string upLabel = (g_iniUpscaler == "auto") ? "Upscaling" : std::format("Upscaling ({})", g_iniUpscaler);
			g_rolesText = upLabel + " only (Warning: AMD FG direct)";
			const std::string msg = "Warning: AMD FG is running directly without OptiScaler in the FG path";
			PublishStatus(true, Config::OptiScalerState::kWarn, msg);
			logger::warn("[OptiScaler] Present resolves to {} (AMD FG is running directly without OptiScaler in the FG path; check OptiScaler FGInput/FGOutput)", presentOwner);
		} else {
			const std::string msg = "OptiScaler hooks not detected - if Insert does nothing, check Data\\OptiScaler\\OptiScaler.log";
			PublishStatus(true, Config::OptiScalerState::kWarn, msg);
			logger::warn("[OptiScaler] {} (Present currently resolves to {})", msg, presentOwner);
		}
	}

	void NotifySwapChainFailed()
	{
		if (!IsActive())
			return;
		std::scoped_lock lock(g_mutex);
		const std::string msg = FormatSwapChainFailedMessage(
			g_existingFound,
			g_iniExistsAtomic.load(std::memory_order_acquire),
			g_iniAgilityUpgrade.load(std::memory_order_acquire),
			g_iniAgilityNotExplicitFalse.load(std::memory_order_acquire),
			g_agilityPatchSaveFailed.load(std::memory_order_acquire));
		PublishStatus(true, Config::OptiScalerState::kError, msg);
		logger::error("[OptiScaler] {}", msg);
	}

	bool IsAgilityUpgradeEnabled()
	{
		return g_iniAgilityUpgrade.load(std::memory_order_acquire);
	}

	bool HasExplicitForceVsync()
	{
		return g_iniExplicitForceVsync.load(std::memory_order_acquire);
	}

	bool IsIniFgActive()
	{
		return g_iniFgActiveAtomic.load(std::memory_order_acquire);
	}

	int StartupShortcutKeyVk()
	{
		return g_startupShortcutKeyVk.load(std::memory_order_acquire);
	}

	RenderSizeResolution ResolveStartupRenderSize(std::uint32_t a_basePreset)
	{
		static constexpr float kBaseRatios[] = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };
		const std::uint32_t preset = std::min<std::uint32_t>(a_basePreset, 4u);
		RenderSizeResolution out;
		out.upscaleRatio = kBaseRatios[preset];
		out.source = "Base preset";
		out.fromOverride = false;

		if (!WillActivate())
			return out;

		std::wstring iniPath;
		{
			std::scoped_lock lock(g_mutex);
			iniPath = TargetIniPathLocked();
		}

		std::ifstream in{ std::filesystem::path(iniPath) };
		if (!in.is_open()) {
			logger::info("[OptiScaler] Startup ratio check: {} not found; using Base preset ({:.2f}x)",
				stl::utf16_to_utf8(iniPath).value_or("OptiScaler.ini"), out.upscaleRatio);
			return out;
		}

		std::string section, line;
		std::string overrideAllEn = "auto";
		std::string overrideAllVal = "auto";
		std::string qualityOvEn = "auto";
		std::string qDlaa = "auto";
		std::string qQuality = "auto";
		std::string qBalanced = "auto";
		std::string qPerf = "auto";
		std::string qUltraPerf = "auto";
		bool firstLine = true;
		while (std::getline(in, line)) {
			if (firstLine) {
				firstLine = false;
				if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
				    static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
					line.erase(0, 3);
				}
			}
			const std::string trimmed = TrimA(line);
			if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
				continue;
			if (trimmed.front() == '[' && trimmed.back() == ']') {
				section = LowerA(TrimA(trimmed.substr(1, trimmed.size() - 2)));
				continue;
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const auto key = LowerA(TrimA(line.substr(0, eq)));
			const auto val = TrimA(line.substr(eq + 1));
			if (section == "upscaleratio") {
				if (key == "upscaleratiooverrideenabled")
					overrideAllEn = val;
				else if (key == "upscaleratiooverridevalue")
					overrideAllVal = val;
			} else if (section == "qualityoverrides") {
				if (key == "qualityratiooverrideenabled")
					qualityOvEn = val;
				else if (key == "qualityratiodlaa")
					qDlaa = val;
				else if (key == "qualityratioquality")
					qQuality = val;
				else if (key == "qualityratiobalanced")
					qBalanced = val;
				else if (key == "qualityratioperformance")
					qPerf = val;
				else if (key == "qualityratioultraperformance")
					qUltraPerf = val;
			}
		}

		// Precedence: 1) Override all, 2) Override per quality preset, 3) Base preset.
		if (OptiScalerIni::ParseBoolOr(overrideAllEn, false)) {
			const float r = ParseOptiRatio(overrideAllVal, 1.3f, "UpscaleRatioOverrideValue");
			out.upscaleRatio = (r <= 1.0f) ? 1.0f : r;
			out.source = "Override all";
			out.fromOverride = true;
			return out;
		}
		if (OptiScalerIni::ParseBoolOr(qualityOvEn, false)) {
			float r = kBaseRatios[preset];
			switch (preset) {
			case 0: r = ParseOptiRatio(qDlaa, 1.0f, "QualityRatioDLAA"); break;
			case 1: r = ParseOptiRatio(qQuality, 1.5f, "QualityRatioQuality"); break;
			case 2: r = ParseOptiRatio(qBalanced, 1.7f, "QualityRatioBalanced"); break;
			case 3: r = ParseOptiRatio(qPerf, 2.0f, "QualityRatioPerformance"); break;
			case 4: r = ParseOptiRatio(qUltraPerf, 3.0f, "QualityRatioUltraPerformance"); break;
			default: break;
			}
			out.upscaleRatio = (r <= 1.0f) ? 1.0f : r;
			out.source = "Quality override";
			out.fromOverride = true;
			return out;
		}
		return out;
	}

	std::string StatusText()
	{
		std::scoped_lock lock(g_mutex);
		return g_statusText;
	}
}
