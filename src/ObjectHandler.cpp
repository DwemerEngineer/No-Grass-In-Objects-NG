#include "GrassControl/ObjectHandler.h"
#include "GrassControl/Util.h"

namespace GrassControl::ObjectHandler
{
	static std::optional<RE::FormID> ParseObjectKey(const char* key, const std::string& settingName, std::vector<std::string>& parts)
	{
		parts = Util::StringHelpers::Split(key, '|', false);
		if (parts.empty())
			return std::nullopt;

		for (auto& part : parts)
			part = Util::StringHelpers::Trim(part);

		const auto forms = Util::CachedFormList::TryParse(parts.front(), settingName);
		if (forms->Empty()) {
			logger::warn("Invalid formID {} found, skipping", parts.front());
			return std::nullopt;
		}

		const auto formID = *forms->GetAllFormIDs().begin();
		parts.erase(parts.begin());
		return formID;
	}

	static bool IsSlopeCheckValue(std::string_view value)
	{
		return Util::CaseInsensitiveString::Equal{}(value, "SlopeCheck") || Util::CaseInsensitiveString::Equal{}(value, "-SlopeCheck");
	}

	static std::optional<float> ParseNumber(std::string_view value)
	{
		float number = 0.0f;
		const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
		if (error != std::errc{} || end != value.data() + value.size())
			return std::nullopt;

		return number;
	}

	static bool HasCliffOverrides(std::span<const std::string> fields)
	{
		if (fields.empty())
			return false;
		if (fields.front().contains(','))
			return true;
		return fields.size() > 1 && (fields[1].empty() || fields[1] == "NONE" || IsSlopeCheckValue(fields[1]));
	}

	static void AddCliffShapes(std::string_view field, std::unordered_set<std::string>& allowedShapes, std::unordered_set<std::string>& blockedShapes)
	{
		for (auto str : Util::StringHelpers::Split(field, ',', true)) {
			str = Util::StringHelpers::Trim(str);
			if (str.empty() || str == "NONE" || Util::CaseInsensitiveString::Equal{}(str, "Steep"))
				continue;

			if (str.contains("~")) {
				std::erase(str, '~');
				blockedShapes.insert(std::move(str));
			} else {
				allowedShapes.insert(std::move(str));
			}
		}
	}

	static void ParseCliffOverrides(std::span<const std::string> fields, CliffObject& rule)
	{
		for (std::size_t i = 0; i < fields.size(); ++i) {
			const auto& value = fields[i];
			if (value.empty() || value == "NONE")
				continue;

			bool valid = false;
			if (i == 0) {
				valid = IsSlopeCheckValue(value);
				if (valid)
					rule.slopeCheck = value.front() != '-';
			} else {
				const auto number = ParseNumber(value);
				valid = number && std::isfinite(*number) && *number >= 0.0f && (i != 2 || *number <= 4.0f);
				if (valid) {
					if (i == 1)
						rule.edgeDrop = *number;
					else if (i == 2)
						rule.edgeReach = *number;
					else
						rule.shapeOverlap = *number;
				}
			}

			if (!valid)
				logger::warn("Invalid CliffObjects value '{}' in field {}", value, i + 3);
		}
	}

	static void AddCliffObjects(CSimpleIniA::TNamesDepend& values, std::unordered_map<RE::FormID, CliffObject>& cliffObjects, bool overrides)
	{
		for (const auto& key : values) {
			std::vector<std::string> splitKey;
			const auto formID = ParseObjectKey(key.pItem, "CliffObjects", splitKey);
			if (!formID)
				continue;

			CliffObject rule;

			if (!overrides && !HasCliffOverrides(splitKey)) {
				for (const auto& field : splitKey)
					AddCliffShapes(field, rule.allowedShapes, rule.blockedShapes);
			} else if (splitKey.size() > 5) {
				logger::warn("Too many fields in CliffObjects entry '{}'", key.pItem);
				continue;
			} else if (!splitKey.empty()) {
				AddCliffShapes(splitKey.front(), rule.allowedShapes, rule.blockedShapes);
				ParseCliffOverrides(std::span(splitKey).subspan(1), rule);
			}

			cliffObjects.try_emplace(*formID, std::move(rule));
		}
	}

	static void AddPartIgnoredObjects(CSimpleIniA::TNamesDepend& values, std::unordered_map<RE::FormID, PartIgnoredObject>& partIgnoredObjects)
	{
		for (const auto& key : values) {
			std::vector<std::string> splitKey;
			const auto formID = ParseObjectKey(key.pItem, "IgnoredShapes", splitKey);
			if (!formID)
				continue;

			partIgnoredObjects.try_emplace(*formID, std::unordered_set<std::string>(splitKey.begin(), splitKey.end()));
		}
	}

	void LoadObjectConfigs(std::unordered_map<RE::FormID, CliffObject>& cliffObjects, std::unordered_map<RE::FormID, PartIgnoredObject>& partIgnoredObjects)
	{
		const auto configs = Util::Files::ObjectConfigs();

		if (configs.empty()) {
			logger::warn("No .ini files with _NGIO suffix were found within the Data folder. Overrides will not be loaded");
			return;
		}

		logger::info("{} matching inis found", configs.size());

		for (const auto& config : configs) {
			logger::info("Loading object config {}...", Util::Files::PathForLog(config));

			CSimpleIniA ini;
			ini.SetUnicode();
			ini.SetMultiKey();
			ini.SetAllowKeyOnly();

			std::string contents;
			std::error_code error;
			if (!Util::Files::ReadText(config, contents, error)) {
				logger::error("Failed to read object config: {}", error.message());
				continue;
			}

			if (!Util::Files::LoadIni(contents, ini)) {
				logger::error("Failed to parse object config: {}", Util::Files::PathForLog(config));
				continue;
			}

			CSimpleIniA::TNamesDepend sections;
			ini.GetAllSections(sections);
			sections.sort(CSimpleIniA::Entry::LoadOrder());

			for (const auto& section : sections) {
				const std::string_view name(section.pItem);
				const auto type = name.substr(0, name.find('|'));
				if (type != "CliffObjects" && type != "IgnoredShapes")
					continue;

				CSimpleIniA::TNamesDepend values;
				ini.GetAllKeys(section.pItem, values);
				values.sort(CSimpleIniA::Entry::LoadOrder());
				if (values.empty())
					continue;

				if (type == "CliffObjects") {
					logger::info("{} grass objects found", values.size());
					AddCliffObjects(values, cliffObjects, name == "CliffObjects|Overrides");
				} else {
					logger::info("{} ignored triShapes found", values.size());
					AddPartIgnoredObjects(values, partIgnoredObjects);
				}
			}

			logger::info("... Finished loading object config");
		}

		logger::info("All Object Configs loaded");
	}
}
