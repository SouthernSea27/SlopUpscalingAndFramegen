#pragma once
// Lossless reader/editor/writer for Data\OptiScaler\OptiScaler.ini.
// Preserves UTF-8 BOM, per-line CRLF/LF endings, blank lines, comments, inline comments,
// and original casing. Uses MO2-safe in-place writes with a one-time .bak backup and
// external-modification detection.

#include "OptiScalerBool.h"

#include <cstdint>
#include <string>
#include <vector>

namespace OptiScalerIni
{
	enum class WidgetKind : std::uint8_t
	{
		kText = 0,
		kBoolAuto = 1,
		kEnum = 2,
		kHotkey = 3,
	};

	struct EnumChoice
	{
		const char* value;
		const char* label;
	};

	struct Entry
	{
		std::string section;
		std::string key;
		std::string value;
		std::string originalValue;
		std::string comment;       // contiguous ';' comment block above the key
		std::string sectionLower;  // precomputed for zero-alloc search
		std::string keyLower;
		std::string commentLower;
		std::size_t lineIndex = 0;
		WidgetKind kind = WidgetKind::kText;
		bool acceptsAuto = false;
		bool isDuplicate = false;
		bool isLastOccurrence = true;  // only the last occurrence in a section is edited
	};

	struct Section
	{
		std::string name;
		std::string nameLower;
		std::vector<std::size_t> entryIndices;  // indices into Entries() (last occurrences only)
	};

	enum class SaveResult : std::uint8_t
	{
		kOk = 0,
		kNotLoaded = 1,
		kChangedOnDisk = 2,
		kWriteError = 3,
	};

	// Loads Data\OptiScaler\OptiScaler.ini (or reloads from disk). Returns true if found & readable.
	bool Load();
	bool IsLoaded();
	bool IsDirty();
	bool SavedThisSession();
	bool HasDualIni();  // true if both Data\OptiScaler\OptiScaler.ini and <Game Root>\OptiScaler.ini exist

	std::string ResolvedPath();
	std::string LastError();

	std::vector<Entry>& Entries();
	const std::vector<Section>& Sections();

	// Case-insensitive lookup of the active (last) occurrence of [section] key. Returns nullptr if absent.
	Entry* Find(std::string_view a_section, std::string_view a_key);
	// Sets an existing entry or queues a new one to be inserted into its section on Save().
	void SetValue(std::string_view a_section, std::string_view a_key, const std::string& a_value);

	// Applies Skyrim-safe defaults (universal stability keys + vendor-aware upscaler/FG output).
	void ApplySkyrimDefaults(std::uint32_t a_vendorId);

	// In-place MO2-safe save. Creates OptiScaler.ini.bak once per session before first write.
	// Returns kChangedOnDisk if the file's mtime or size changed externally since Load() and !a_forceOverwrite.
	SaveResult Save(bool a_forceOverwrite = false);

	// True if a_entry's current value differs from the value captured on the first Load() of the session.
	bool DiffersFromStartup(const Entry& a_entry);
	bool DiffersFromStartup(std::string_view a_section, std::string_view a_key);
	int ParseVkValue(const std::string& a_iniValue, int a_defaultVk);

	// Updates only [a_section] a_key directly on disk (starting from the current file on disk so unsaved
	// edits in the OptiScaler tab are neither saved nor lost), then syncs the in-memory entry for that key.
	// Pass a_markSaved = false for automatic startup patches before OptiScaler loads so the OptiScaler tab
	// does not report "Saved. Restart Skyrim to apply.".
	// Pass a_dropTrailingComment = true only when the caller needs a clean value with no trailing comment.
	bool WriteSingleKeyOnDisk(std::string_view a_section, std::string_view a_key, const std::string& a_value,
		std::string* a_outError = nullptr, bool a_markSaved = true, bool a_dropTrailingComment = false);

	// Curated enum choices for known OptiScaler 0.9.5 keys (empty if not kEnum).
	std::vector<EnumChoice> EnumChoicesFor(const Entry& a_entry);

	// Win32 Virtual-Key helpers for OptiScaler's single-key VK hotkey settings (e.g. "0x2D" <-> "Insert").
	std::string VkDisplayName(const std::string& a_iniValue);
	std::string FormatVkValue(int a_vk);
}
