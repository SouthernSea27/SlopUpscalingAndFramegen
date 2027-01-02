#include "../src/OptiScalerBool.h"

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

		// Other settings keep their trailing comments and spacing when saved (a_dropTrailingComment = false)
		{
			const std::string orig = "[FSRFG]\r\nAllowAsync = false ; user note\r\n";
			const std::string saved = OptiScalerIni::RewriteSingleKeyInText(orig, "FSRFG", "AllowAsync", "true", false);
			EXPECT(saved == "[FSRFG]\r\nAllowAsync = true ; user note\r\n");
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
	TestSwapChainFailedMessages();

	if (g_failures != 0) {
		std::fprintf(stderr, "OptiScalerIniTest: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("OptiScalerIniTest: all tests passed\n");
	return EXIT_SUCCESS;
}
