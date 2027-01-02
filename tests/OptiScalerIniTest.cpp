#include "../src/OptiScalerIni.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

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

	struct TempDir
	{
		std::filesystem::path path;
		TempDir()
		{
			path = std::filesystem::temp_directory_path() / "fsr4standalone_optiscaler_test";
			std::error_code ec;
			std::filesystem::remove_all(path, ec);
			std::filesystem::create_directories(path, ec);
		}
		~TempDir()
		{
			std::error_code ec;
			for (auto& p : std::filesystem::recursive_directory_iterator(path, ec)) {
				std::filesystem::permissions(p.path(), std::filesystem::perms::all, std::filesystem::perm_options::add, ec);
			}
			std::filesystem::remove_all(path, ec);
		}
	};

	void WriteAll(const std::filesystem::path& a_p, const std::string& a_content)
	{
		std::ofstream out(a_p, std::ios::binary | std::ios::trunc);
		out.write(a_content.data(), static_cast<std::streamsize>(a_content.size()));
	}

	std::string ReadAll(const std::filesystem::path& a_p)
	{
		std::ifstream in(a_p, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	}

	struct PatchRunResult
	{
		OptiScalerIni::AgilityPatchAction action = OptiScalerIni::AgilityPatchAction::kNoChange;
		bool wroteFile = false;
		bool writeFailed = false;
		bool verifiedOk = false;
		bool agilityWarningShown = false;
		bool agilityNotExplicitFalse = false;
	};

	// Mirrors EnsureAgilityUpgradeDisabledOnDisk + InspectOptiScalerIni on a target INI file.
	PatchRunResult RunStartupAgilityFlow(const std::filesystem::path& a_iniPath)
	{
		PatchRunResult r{};
		bool found = false;
		std::string wholeVal;
		if (!OptiScalerIni::ReadWholeIniKey(a_iniPath, "FSR", "FsrAgilitySDKUpgrade", found, wholeVal)) {
			return r;
		}

		r.action = OptiScalerIni::AssessAgilityValue(found, wholeVal);
		if (r.action != OptiScalerIni::AgilityPatchAction::kNoChange) {
			const bool targetBool = (r.action == OptiScalerIni::AgilityPatchAction::kPatchToTrue);
			const std::string targetStr = targetBool ? "true" : "false";
			const std::string updated = OptiScalerIni::RewriteSingleKeyInText(
				ReadAll(a_iniPath), "FSR", "FsrAgilitySDKUpgrade", targetStr, true);

			std::ofstream out(a_iniPath, std::ios::binary | std::ios::trunc);
			if (!out.is_open()) {
				r.writeFailed = true;
			} else {
				out.write(updated.data(), static_cast<std::streamsize>(updated.size()));
				out.flush();
				if (!out.good()) {
					r.writeFailed = true;
				} else {
					r.wroteFile = true;
				}
			}

			if (!r.writeFailed) {
				bool vFound = false;
				std::string vVal;
				r.verifiedOk = OptiScalerIni::ReadWholeIniKey(a_iniPath, "FSR", "FsrAgilitySDKUpgrade", vFound, vVal) &&
				               vFound && OptiScalerIni::ParseBool(vVal) == targetBool;
				if (!r.verifiedOk)
					r.writeFailed = true;
			}
		}

		// Post-patch inspection (as InspectOptiScalerIni does):
		bool postFound = false;
		std::string postVal;
		if (OptiScalerIni::ReadWholeIniKey(a_iniPath, "FSR", "FsrAgilitySDKUpgrade", postFound, postVal)) {
			const auto opt = postFound ? OptiScalerIni::ParseBool(postVal) : std::nullopt;
			r.agilityWarningShown = (opt == true);
			r.agilityNotExplicitFalse = (opt != false);
		}
		return r;
	}

	void TestStrictBoolParsing()
	{
		// Only true / false in any letter case count as explicit.
		EXPECT(OptiScalerIni::ParseBool("true") == true);
		EXPECT(OptiScalerIni::ParseBool("TRUE") == true);
		EXPECT(OptiScalerIni::ParseBool("True") == true);
		EXPECT(OptiScalerIni::ParseBool("  tRuE \t ") == true);
		EXPECT(OptiScalerIni::ParseBool("false") == false);
		EXPECT(OptiScalerIni::ParseBool("FALSE") == false);
		EXPECT(OptiScalerIni::ParseBool("False") == false);
		EXPECT(OptiScalerIni::ParseBool("  fAlSe \r\n") == false);

		// Everything else counts as auto (std::nullopt).
		for (const char* s : { "0", "1", "auto", "AUTO", "", "   ", "yes", "no", "on", "off",
		                       "banana", "true ; note", "false ; note", "true # note", "1 ; note" }) {
			EXPECT(!OptiScalerIni::ParseBool(s).has_value());
		}

		// UpscaleRatioOverrideEnabled=1 is ignored; true still works.
		EXPECT(OptiScalerIni::ParseBoolOr("1", false) == false);
		EXPECT(OptiScalerIni::ParseBoolOr("0", true) == true);
		EXPECT(OptiScalerIni::ParseBoolOr("true", false) == true);
		EXPECT(OptiScalerIni::ParseBoolOr("false", true) == false);
		EXPECT(OptiScalerIni::ParseBoolOr("true ; note", false) == false);
	}

	void TestAgilityStartupCases(const TempDir& a_tmp)
	{
		// auto / AUTO / empty / banana / 0 / 1 -> false
		for (const char* val : { "auto", "AUTO", "", "banana", "0", "1" }) {
			const auto p = a_tmp.path / "case_basic.ini";
			WriteAll(p, std::string("[FSR]\r\nFsrAgilitySDKUpgrade=") + val + "\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(!r.agilityWarningShown);
			EXPECT(!r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == "[FSR]\r\nFsrAgilitySDKUpgrade=false\r\n");
		}

		// auto ; note and false ; note -> false, no comment left
		for (const char* val : { "auto ; note", "false ; note", "False;note", "0 ; zero" }) {
			const auto p = a_tmp.path / "case_comment_false.ini";
			WriteAll(p, std::string("[FSR]\r\nFsrAgilitySDKUpgrade=") + val + "\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(!r.agilityWarningShown);
			EXPECT(!r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == "[FSR]\r\nFsrAgilitySDKUpgrade=false\r\n");
		}

		// true ; note -> true, no comment left, warning shown
		{
			const auto p = a_tmp.path / "case_comment_true.ini";
			WriteAll(p, "[FSR]\r\nFsrAgilitySDKUpgrade=true ; note\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToTrue);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(r.agilityWarningShown);
			EXPECT(r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == "[FSR]\r\nFsrAgilitySDKUpgrade=true\r\n");
		}

		// true / false / False -> file unchanged
		for (const char* val : { "true", "false", "False" }) {
			const auto p = a_tmp.path / "case_unchanged.ini";
			const std::string orig = std::string("[FSR]\r\nFsrAgilitySDKUpgrade=") + val + "\r\n";
			WriteAll(p, orig);
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kNoChange);
			EXPECT(!r.wroteFile && !r.writeFailed);
			EXPECT(ReadAll(p) == orig);
			if (std::string(val) == "true") {
				EXPECT(r.agilityWarningShown);
				EXPECT(r.agilityNotExplicitFalse);
			} else {
				EXPECT(!r.agilityWarningShown);
				EXPECT(!r.agilityNotExplicitFalse);
			}
		}

		// key missing (section present) -> false added under [FSR]
		{
			const auto p = a_tmp.path / "case_missing_key.ini";
			WriteAll(p, "[FSR]\r\nUpscalerIndex=0\r\n\r\n[Log]\r\nLogLevel=1\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(ReadAll(p) == "[FSR]\r\nUpscalerIndex=0\r\nFsrAgilitySDKUpgrade=false\r\n\r\n[Log]\r\nLogLevel=1\r\n");
		}

		// [FSR] section missing -> [FSR] and false added at EOF
		{
			const auto p = a_tmp.path / "case_missing_section.ini";
			WriteAll(p, "[Log]\r\nLogLevel=1\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(ReadAll(p) == "[Log]\r\nLogLevel=1\r\n[FSR]\r\nFsrAgilitySDKUpgrade=false\r\n");
		}

		// Stock OptiScaler 0.9.5-style INI -> only this one line changes; second launch -> nothing changes
		{
			const auto p = a_tmp.path / "case_stock.ini";
			const std::string stock =
				"\xEF\xBB\xBF"
				"[Upscalers]\r\n"
				"; Select upscaler\r\n"
				"Dx12Upscaler=auto\r\n"
				"\r\n"
				"[FSR]\r\n"
				"; Upgrade Agility SDK\r\n"
				"FsrAgilitySDKUpgrade=auto\r\n"
				"UpscalerIndex=0\r\n"
				"\r\n"
				"[Log]\r\n"
				"LogLevel=1\r\n";
			const std::string expected =
				"\xEF\xBB\xBF"
				"[Upscalers]\r\n"
				"; Select upscaler\r\n"
				"Dx12Upscaler=auto\r\n"
				"\r\n"
				"[FSR]\r\n"
				"; Upgrade Agility SDK\r\n"
				"FsrAgilitySDKUpgrade=false\r\n"
				"UpscalerIndex=0\r\n"
				"\r\n"
				"[Log]\r\n"
				"LogLevel=1\r\n";
			WriteAll(p, stock);

			const auto first = RunStartupAgilityFlow(p);
			EXPECT(first.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(first.wroteFile && !first.writeFailed && first.verifiedOk);
			EXPECT(ReadAll(p) == expected);

			const auto second = RunStartupAgilityFlow(p);
			EXPECT(second.action == OptiScalerIni::AgilityPatchAction::kNoChange);
			EXPECT(!second.wroteFile && !second.writeFailed);
			EXPECT(ReadAll(p) == expected);
		}

		// Other non-free-text settings move their trailing comment to the line directly above
		// and preserve spacing around '=' (a_dropTrailingComment = false).
		{
			const std::string orig = "[FSRFG]\r\nAllowAsync = false ; user note\r\n";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "FSRFG", "AllowAsync", "true", false);
			EXPECT(saved == "[FSRFG]\r\n; user note\r\nAllowAsync = true\r\n");
		}

		// Read-only INI with auto -> write fails gracefully, loading continues, no "Agility is on" warning,
		// D3D12 failure message points to Agility + read-only.
		{
			const auto p = a_tmp.path / "case_readonly.ini";
			WriteAll(p, "[FSR]\r\nFsrAgilitySDKUpgrade=auto\r\n");
#ifdef _WIN32
			SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_READONLY);
#else
			std::filesystem::permissions(p, std::filesystem::perms::owner_write, std::filesystem::perm_options::remove);
#endif
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.writeFailed);
			EXPECT(!r.wroteFile);
			EXPECT(!r.agilityWarningShown);
			EXPECT(r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == "[FSR]\r\nFsrAgilitySDKUpgrade=auto\r\n");
#ifdef _WIN32
			SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
#endif
		}
	}

	void TestSectionHeaderTrailingText(const TempDir& a_tmp)
	{
		EXPECT(OptiScalerIni::ParseSectionHeader("[FSR]") == "FSR");
		EXPECT(OptiScalerIni::ParseSectionHeader("[FrameGen] ; note") == "FrameGen");
		EXPECT(OptiScalerIni::ParseSectionHeader("[FSR] ; note") == "FSR");
		EXPECT(OptiScalerIni::ParseSectionHeader("[ FSR ] trailing [other]") == "FSR");
		EXPECT(!OptiScalerIni::ParseSectionHeader("[unclosed").has_value());
		EXPECT(!OptiScalerIni::ParseSectionHeader("Key=Val").has_value());

		// Example 1: [FrameGen] ; note with FGInput=fsrfg must be recognised as [FrameGen].
		{
			const auto p = a_tmp.path / "case_sec_framegen_comment.ini";
			WriteAll(p, "[FrameGen] ; note\r\nFGInput=fsrfg\r\nFGOutput=fsrfg\r\n");
			bool found = false;
			std::string val;
			EXPECT(OptiScalerIni::ReadWholeIniKey(p, "FrameGen", "FGInput", found, val));
			EXPECT(found && val == "fsrfg");

			// Rewriting a key under [FrameGen] ; note updates in place instead of appending a duplicate section.
			const std::string updated = OptiScalerIni::RewriteSingleKeyInText(
				ReadAll(p), "FrameGen", "FGOutput", "xefg", false);
			EXPECT(updated == "[FrameGen] ; note\r\nFGInput=fsrfg\r\nFGOutput=xefg\r\n");
		}

		// Example 2: [FSR] ; note with FsrAgilitySDKUpgrade=true must be recognised as explicit true
		// (file untouched, no duplicate [FSR] section added, warning shown).
		{
			const auto p = a_tmp.path / "case_sec_fsr_comment_true.ini";
			const std::string orig = "[FSR] ; note\r\nFsrAgilitySDKUpgrade=true\r\n";
			WriteAll(p, orig);
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kNoChange);
			EXPECT(!r.wroteFile && !r.writeFailed);
			EXPECT(r.agilityWarningShown);
			EXPECT(r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == orig);
		}

		// [FSR] ; note with FsrAgilitySDKUpgrade=auto patches in place without adding a second [FSR].
		{
			const auto p = a_tmp.path / "case_sec_fsr_comment_auto.ini";
			WriteAll(p, "[FSR] ; note\r\nFsrAgilitySDKUpgrade=auto\r\n");
			const auto r = RunStartupAgilityFlow(p);
			EXPECT(r.action == OptiScalerIni::AgilityPatchAction::kPatchToFalse);
			EXPECT(r.wroteFile && !r.writeFailed && r.verifiedOk);
			EXPECT(!r.agilityWarningShown);
			EXPECT(!r.agilityNotExplicitFalse);
			EXPECT(ReadAll(p) == "[FSR] ; note\r\nFsrAgilitySDKUpgrade=false\r\n");
		}

		// Render-size section with trailing comment is also recognised.
		{
			const auto p = a_tmp.path / "case_sec_upscaleratio_comment.ini";
			WriteAll(p, "[UpscaleRatio] ; override\r\nUpscaleRatioOverrideEnabled=true\r\nUpscaleRatioOverrideValue=2.0\r\n");
			bool found = false;
			std::string val;
			EXPECT(OptiScalerIni::ReadWholeIniKey(p, "UpscaleRatio", "UpscaleRatioOverrideEnabled", found, val));
			EXPECT(found && OptiScalerIni::ParseBoolOr(val, false) == true);
			EXPECT(OptiScalerIni::ReadWholeIniKey(p, "UpscaleRatio", "UpscaleRatioOverrideValue", found, val));
			EXPECT(found && val == "2.0");
		}
	}

	void TestStrictShortcutKeyParsing()
	{
		constexpr int kInsert = 0x2D;
		EXPECT(OptiScalerIni::ParseStrictIntOr("0x24", kInsert) == 0x24);
		EXPECT(OptiScalerIni::ParseStrictIntOr("  0x24 \t ", kInsert) == 0x24);
		EXPECT(OptiScalerIni::ParseStrictIntOr("0x2D", kInsert) == 0x2D);
		EXPECT(OptiScalerIni::ParseStrictIntOr("45", kInsert) == 45);
		EXPECT(OptiScalerIni::ParseStrictIntOr("-1", kInsert) == -1);
		// Trailing inline comment or junk -> rejected, falls back to Insert.
		EXPECT(OptiScalerIni::ParseStrictIntOr("0x24 ; home", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("0x24;home", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("0x24 home", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("auto", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("banana", kInsert) == kInsert);
		EXPECT(OptiScalerIni::ParseStrictIntOr("999999999999999999999", kInsert) == kInsert);
	}

	void TestStrictFloatParsing()
	{
		constexpr float kDef = 1.25f;
		const auto nearEq = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };

		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr("2.0", kDef), 2.0f));
		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr("  +0.5 \t ", kDef), 0.5f));
		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr("-0.5", kDef), -0.5f));
		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr("0", kDef), 0.0f));
		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr(".5", kDef), 0.5f));
		EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr("1e-2", kDef), 0.01f));

		// Trailing comments/text, NaN, inf, hex floats, locale commas, and malformed signs -> default.
		for (const char* bad : {
		         "2.0 ; x", "2.0;x", "2.0 # x", "2.0f", "2.0 extra",
		         "nan", "NaN", "-nan", "+nan",
		         "inf", "INF", "+inf", "-inf", "infinity",
		         "0x1.0p0", "0x1p1", "0x24",
		         "2,5", "0,5",
		         "+-0.5", "++0.5", "+", "-", "", "   ", "auto", "AUTO", "banana" }) {
			EXPECT(nearEq(OptiScalerIni::ParseStrictFloatOr(bad, kDef), kDef));
		}
	}

	void TestFreeTextMatching()
	{
		// Exact and case-insensitive free-text settings.
		EXPECT(OptiScalerIni::IsFreeTextSetting("Libraries", "DlssLibraryPath"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("libraries", "xesspath"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("LIBRARIES", "PATH"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("Plugins", "Path"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("plugins", "path"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("Menu", "TTFFontPath"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("menu", "ttffontpath"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("Log", "LogFileName"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("log", "logfilename"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("Spoofing", "SpoofedGPUName"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("spoofing", "dxgiblacklist"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("SPOOFING", "registrydriver"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("ProcessFilter", "TargetProcessName"));
		EXPECT(OptiScalerIni::IsFreeTextSetting("processfilter", "processexclusionlist"));

		// Non-free-text settings.
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Upscalers", "Dx11Upscaler"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Upscalers", "VulkanUpscaler"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Upscalers", "Dx12Upscaler"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("FSR", "VelocityFactor"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Menu", "ShortcutKey"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("FSRFG", "AllowAsync"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Libraries", "PathPrefix"));
		EXPECT(!OptiScalerIni::IsFreeTextSetting("Plugins", "OtherKey"));
	}

	void TestRewriteEdgeCases()
	{
		// BOM-prefixed file with comment moved above the very first line keeps BOM at byte 0.
		{
			const std::string orig = "\xEF\xBB\xBFShortcutKey=0x24 ; home\r\n";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "", "ShortcutKey", "0x23", false);
			EXPECT(saved == "\xEF\xBB\xBF; home\r\nShortcutKey=0x23\r\n");
		}
		// LF file with last line lacking a newline uses LF for the moved comment line.
		{
			const std::string orig = "[Menu]\nShortcutKey=0x24 ; home";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "Menu", "ShortcutKey", "0x23", false);
			EXPECT(saved == "[Menu]\n; home\nShortcutKey=0x23");
		}
		// Single-line file with no line ending at all defaults to CRLF for the moved comment line.
		{
			const std::string orig = "ShortcutKey=0x24 ; home";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "", "ShortcutKey", "0x23", false);
			EXPECT(saved == "; home\r\nShortcutKey=0x23");
		}
		// '#' is NOT treated as an inline comment delimiter.
		{
			const std::string orig = "[FSRFG]\r\nAllowAsync=true # hash note\r\n";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "FSRFG", "AllowAsync", "true", false);
			EXPECT(saved == "[FSRFG]\r\nAllowAsync=true\r\n");
		}
		// Free-text setting keeps ';' on the value line without moving a comment above.
		{
			const std::string orig = "[Log]\r\nLogFileName=a.log ; keep\r\n";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "Log", "LogFileName", "b.log ; keep", false);
			EXPECT(saved == "[Log]\r\nLogFileName=b.log ; keep\r\n");
		}
	}

#ifdef _WIN32
	std::filesystem::path ExeOptiScalerIniPath()
	{
		wchar_t buf[MAX_PATH]{};
		const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
		std::wstring dir(buf, n);
		const auto slash = dir.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
			dir.resize(slash + 1);
		return std::filesystem::path(dir) / L"Data" / L"OptiScaler" / L"OptiScaler.ini";
	}

	struct ScopedExeDataDir
	{
		std::filesystem::path dataDir;
		std::filesystem::path iniPath;
		ScopedExeDataDir()
		{
			iniPath = ExeOptiScalerIniPath();
			dataDir = iniPath.parent_path().parent_path();
			std::error_code ec;
			std::filesystem::remove_all(dataDir, ec);
			std::filesystem::create_directories(iniPath.parent_path(), ec);
		}
		~ScopedExeDataDir()
		{
			std::error_code ec;
			std::filesystem::remove_all(dataDir, ec);
		}
	};

	struct ScopedReadOnlyShareLock
	{
		HANDLE h = INVALID_HANDLE_VALUE;
		explicit ScopedReadOnlyShareLock(const std::filesystem::path& a_p)
		{
			// Allow readers (FILE_SHARE_READ) but deny writers so reads succeed and writes fail at OS level.
			h = CreateFileW(a_p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		}
		~ScopedReadOnlyShareLock()
		{
			if (h != INVALID_HANDLE_VALUE)
				CloseHandle(h);
		}
		bool IsLocked() const { return h != INVALID_HANDLE_VALUE; }
	};

	void TestRealOptiScalerIni()
	{
		ScopedExeDataDir env;
		const auto& iniPath = env.iniPath;

		// 1. First Load(): verify startup snapshot, ShortcutKey, AllowAsync, VelocityFactor,
		//    restart markers, and direct write preserving other unsaved edits.
		{
			const std::string initial =
				"[Menu]\r\n"
				"ShortcutKey=0x24 ; home\r\n"
				"\r\n"
				"[FSRFG]\r\n"
				"; true or false\r\n"
				"AllowAsync=true ; x\r\n"
				"OtherBool=auto ; keep auto\r\n"
				"\r\n"
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; vel note\r\n"
				"UntouchedKey=1.0 ; stays untouched\r\n"
				"\r\n"
				"[UpscaleRatio]\r\n"
				"UpscaleRatioOverrideValue=2.0 ; x\r\n";
			WriteAll(iniPath, initial);

			EXPECT(OptiScalerIni::Load());
			EXPECT(OptiScalerIni::IsLoaded());
			EXPECT(!OptiScalerIni::IsDirty());
			EXPECT(ReadAll(iniPath) == initial);

			// ShortcutKey="0x24 ; home" -> VK_INSERT (0x2D).
			auto* sk = OptiScalerIni::Find("Menu", "ShortcutKey");
			EXPECT(sk != nullptr);
			if (sk) {
				EXPECT(sk->value == "0x24 ; home");
				EXPECT(OptiScalerIni::ParseVkValue(sk->value, VK_INSERT) == VK_INSERT);
				EXPECT(OptiScalerIni::ParseStrictIntOr(sk->value, VK_INSERT) == VK_INSERT);
				EXPECT(!OptiScalerIni::DiffersFromStartup(*sk));
			}

			// AllowAsync="true ; x" -> auto (nullopt), still kBoolAuto dropdown.
			auto* aa = OptiScalerIni::Find("FSRFG", "AllowAsync");
			EXPECT(aa != nullptr);
			if (aa) {
				EXPECT(aa->value == "true ; x");
				EXPECT(aa->kind == OptiScalerIni::WidgetKind::kBoolAuto);
				EXPECT(!OptiScalerIni::ParseBool(aa->value).has_value());
			}

			// OtherBool="auto ; keep auto" -> acceptsAuto stays true.
			auto* ob = OptiScalerIni::Find("FSRFG", "OtherBool");
			EXPECT(ob != nullptr && ob->acceptsAuto);

			// UpscaleRatioOverrideValue="2.0 ; x" -> strict float returns default.
			auto* ur = OptiScalerIni::Find("UpscaleRatio", "UpscaleRatioOverrideValue");
			EXPECT(ur != nullptr && std::fabs(OptiScalerIni::ParseStrictFloatOr(ur->value, 1.5f) - 1.5f) < 1e-5f);

			// VelocityFactor is WidgetKind::kText.
			auto* vf = OptiScalerIni::Find("FSR", "VelocityFactor");
			EXPECT(vf != nullptr && vf->kind == OptiScalerIni::WidgetKind::kText);

			// Edit VelocityFactor in tab (unsaved), then do a direct write to ShortcutKey -> End (0x23).
			OptiScalerIni::SetValue("FSR", "VelocityFactor", "0.8");
			EXPECT(OptiScalerIni::IsDirty());

			std::string err;
			EXPECT(OptiScalerIni::WriteSingleKeyOnDisk("Menu", "ShortcutKey", "0x23", &err));

			// Direct write cleared dirty only for ShortcutKey; VelocityFactor is still unsaved!
			EXPECT(OptiScalerIni::IsDirty());
			sk = OptiScalerIni::Find("Menu", "ShortcutKey");
			vf = OptiScalerIni::Find("FSR", "VelocityFactor");
			EXPECT(sk != nullptr && sk->value == "0x23" && sk->originalValue == "0x23");
			EXPECT(vf != nullptr && vf->value == "0.8" && vf->originalValue == "0.5 ; vel note");
			// Restart marker still shows for ShortcutKey after direct write.
			EXPECT(OptiScalerIni::DiffersFromStartup("Menu", "ShortcutKey"));

			// Also change AllowAsync from "true ; x" to "true" and Save().
			OptiScalerIni::SetValue("FSRFG", "AllowAsync", "true");
			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			EXPECT(!OptiScalerIni::IsDirty());
			// Restart markers still show after Save().
			EXPECT(OptiScalerIni::DiffersFromStartup("Menu", "ShortcutKey"));
			EXPECT(OptiScalerIni::DiffersFromStartup("FSRFG", "AllowAsync"));
			EXPECT(OptiScalerIni::DiffersFromStartup("FSR", "VelocityFactor"));
			EXPECT(!OptiScalerIni::DiffersFromStartup("FSR", "UntouchedKey"));

			const std::string expectedAfterSave =
				"[Menu]\r\n"
				"; home\r\n"
				"ShortcutKey=0x23\r\n"
				"\r\n"
				"[FSRFG]\r\n"
				"; true or false\r\n"
				"; x\r\n"
				"AllowAsync=true\r\n"
				"OtherBool=auto ; keep auto\r\n"
				"\r\n"
				"[FSR]\r\n"
				"; vel note\r\n"
				"VelocityFactor=0.8\r\n"
				"UntouchedKey=1.0 ; stays untouched\r\n"
				"\r\n"
				"[UpscaleRatio]\r\n"
				"UpscaleRatioOverrideValue=2.0 ; x\r\n";
			EXPECT(ReadAll(iniPath) == expectedAfterSave);

			// Reloading reads ShortcutKey as End (0x23) and AllowAsync as explicit true.
			EXPECT(OptiScalerIni::Load());
			EXPECT(!OptiScalerIni::IsDirty());
			sk = OptiScalerIni::Find("Menu", "ShortcutKey");
			aa = OptiScalerIni::Find("FSRFG", "AllowAsync");
			EXPECT(sk != nullptr && OptiScalerIni::ParseVkValue(sk->value, VK_INSERT) == VK_END);
			EXPECT(aa != nullptr && OptiScalerIni::ParseBool(aa->value) == true);
		}

		// 2. Saving twice and retrying after a real OS write failure (Save).
		{
			const std::string content =
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; x\r\n"
				"SecondKey=1.0 ; second\r\n";
			WriteAll(iniPath, content);
			EXPECT(OptiScalerIni::Load());
			OptiScalerIni::SetValue("FSR", "VelocityFactor", "0.8");

			{
				ScopedReadOnlyShareLock lock(iniPath);
				EXPECT(lock.IsLocked());
				EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kWriteError);
			}
			// Still dirty, file unchanged, retry succeeds cleanly with comment appearing once.
			EXPECT(OptiScalerIni::IsDirty());
			EXPECT(ReadAll(iniPath) == content);

			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			const std::string expectedOnce =
				"[FSR]\r\n"
				"; x\r\n"
				"VelocityFactor=0.8\r\n"
				"SecondKey=1.0 ; second\r\n";
			EXPECT(ReadAll(iniPath) == expectedOnce);

			// Saving a second time does not duplicate the comment.
			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			EXPECT(ReadAll(iniPath) == expectedOnce);

			// Editing a subsequent key verifies in-memory line positions remained valid.
			OptiScalerIni::SetValue("FSR", "SecondKey", "2.0");
			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			const std::string expectedSecond =
				"[FSR]\r\n"
				"; x\r\n"
				"VelocityFactor=0.8\r\n"
				"; second\r\n"
				"SecondKey=2.0\r\n";
			EXPECT(ReadAll(iniPath) == expectedSecond);
		}

		// 3. Direct write twice and retrying after a real OS write failure (WriteSingleKeyOnDisk).
		{
			const std::string content =
				"[Menu]\r\n"
				"ShortcutKey=0x24 ; home\r\n"
				"\r\n"
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; vel\r\n";
			WriteAll(iniPath, content);
			EXPECT(OptiScalerIni::Load());

			std::string err;
			{
				ScopedReadOnlyShareLock lock(iniPath);
				EXPECT(lock.IsLocked());
				EXPECT(!OptiScalerIni::WriteSingleKeyOnDisk("Menu", "ShortcutKey", "0x23", &err));
			}
			EXPECT(ReadAll(iniPath) == content);

			// Retry succeeds once.
			EXPECT(OptiScalerIni::WriteSingleKeyOnDisk("Menu", "ShortcutKey", "0x23", &err));
			const std::string expectedOnce =
				"[Menu]\r\n"
				"; home\r\n"
				"ShortcutKey=0x23\r\n"
				"\r\n"
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; vel\r\n";
			EXPECT(ReadAll(iniPath) == expectedOnce);

			// Direct write again does not duplicate the comment.
			EXPECT(OptiScalerIni::WriteSingleKeyOnDisk("Menu", "ShortcutKey", "0x2E", &err));
			const std::string expectedTwice =
				"[Menu]\r\n"
				"; home\r\n"
				"ShortcutKey=0x2E\r\n"
				"\r\n"
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; vel\r\n";
			EXPECT(ReadAll(iniPath) == expectedTwice);

			// Follow-up Save on a later key verifies in-memory line positions stayed valid.
			OptiScalerIni::SetValue("FSR", "VelocityFactor", "0.9");
			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			const std::string expectedBoth =
				"[Menu]\r\n"
				"; home\r\n"
				"ShortcutKey=0x2E\r\n"
				"\r\n"
				"[FSR]\r\n"
				"; vel\r\n"
				"VelocityFactor=0.9\r\n";
			EXPECT(ReadAll(iniPath) == expectedBoth);
		}

		// 4. Editing a text box that still holds a comment: non-free-text vs free-text.
		{
			const std::string content =
				"[FSR]\r\n"
				"VelocityFactor=0.5 ; old note\r\n"
				"Sharpness=0.3 ; keep old\r\n"
				"\r\n"
				"[Log]\r\n"
				"LogFileName=a.log ; keep inline\r\n";
			WriteAll(iniPath, content);
			EXPECT(OptiScalerIni::Load());

			// Non-free-text with new comment in text box -> moves new comment once, memory becomes clean.
			OptiScalerIni::SetValue("FSR", "VelocityFactor", "0.8 ; new note");
			// Non-free-text with same comment still in text box -> moves it once, memory becomes clean.
			OptiScalerIni::SetValue("FSR", "Sharpness", "0.6 ; keep old");
			// Free-text with comment in text box -> writes verbatim on value line, no comment line above.
			OptiScalerIni::SetValue("Log", "LogFileName", "b.log ; keep inline");

			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			const std::string expected =
				"[FSR]\r\n"
				"; new note\r\n"
				"VelocityFactor=0.8\r\n"
				"; keep old\r\n"
				"Sharpness=0.6\r\n"
				"\r\n"
				"[Log]\r\n"
				"LogFileName=b.log ; keep inline\r\n";
			EXPECT(ReadAll(iniPath) == expected);

			auto* vf = OptiScalerIni::Find("FSR", "VelocityFactor");
			auto* sh = OptiScalerIni::Find("FSR", "Sharpness");
			auto* lf = OptiScalerIni::Find("Log", "LogFileName");
			EXPECT(vf != nullptr && vf->value == "0.8" && vf->originalValue == "0.8");
			EXPECT(sh != nullptr && sh->value == "0.6" && sh->originalValue == "0.6");
			EXPECT(lf != nullptr && lf->value == "b.log ; keep inline" && lf->originalValue == "b.log ; keep inline");
		}

		// 5. LF file, BOM-prefixed file, and last line without a line ending.
		{
			const std::string content =
				"\xEF\xBB\xBF"
				"[Menu]\n"
				"ShortcutKey=0x24 ; home\n"
				"[FSR]\n"
				"VelocityFactor=0.5 ; eof note";
			WriteAll(iniPath, content);
			EXPECT(OptiScalerIni::Load());

			OptiScalerIni::SetValue("FSR", "VelocityFactor", "0.7");
			EXPECT(OptiScalerIni::Save(false) == OptiScalerIni::SaveResult::kOk);
			const std::string expected =
				"\xEF\xBB\xBF"
				"[Menu]\n"
				"ShortcutKey=0x24 ; home\n"
				"[FSR]\n"
				"; eof note\n"
				"VelocityFactor=0.7";
			EXPECT(ReadAll(iniPath) == expected);
		}
	}
#endif

	void TestSwapChainFailedMessages()
	{
		// Data\OptiScaler + INI exists + auto + patch failed -> Agility + read-only hint
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(false, true, false, true, true);
			EXPECT(msg.find("Agility SDK Upgrade") != std::string::npos);
			EXPECT(msg.find("read-only") != std::string::npos);
		}
		// Data\OptiScaler + INI exists + explicit true (patch not failed) -> Agility hint, no read-only
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(false, true, true, true, false);
			EXPECT(msg == "D3D12 setup failed - set Agility SDK Upgrade to false in the OptiScaler tab and restart.");
		}
		// Data\OptiScaler + INI exists + explicit false -> current message
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(false, true, false, false, false);
			EXPECT(msg == "D3D12 setup failed - disable OptiScaler and restart (see log)");
		}
		// Data\OptiScaler + no INI -> current message
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(false, false, false, false, false);
			EXPECT(msg == "D3D12 setup failed - disable OptiScaler and restart (see log)");
		}
		// Game folder + explicit true -> current Agility message
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(true, true, true, true, false);
			EXPECT(msg == "D3D12 setup failed - set Agility SDK Upgrade to false in the OptiScaler tab and restart.");
		}
		// Game folder + auto (not explicit true) -> current game-folder message
		{
			const auto msg = OptiScalerBridge::FormatSwapChainFailedMessage(true, true, false, true, false);
			EXPECT(msg == "D3D12 setup failed - remove OptiScaler from game folder (see log)");
		}
	}
}

int main()
{
	TempDir tmp;
	TestStrictBoolParsing();
	TestAgilityStartupCases(tmp);
	TestSectionHeaderTrailingText(tmp);
	TestStrictShortcutKeyParsing();
	TestStrictFloatParsing();
	TestFreeTextMatching();
	TestRewriteEdgeCases();
#ifdef _WIN32
	TestRealOptiScalerIni();
#endif
	TestSwapChainFailedMessages();

	if (g_failures != 0) {
		std::fprintf(stderr, "OptiScalerIniTest: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("OptiScalerIniTest: all tests passed\n");
	return EXIT_SUCCESS;
}
