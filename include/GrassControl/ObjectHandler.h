#pragma once

namespace GrassControl
{
	struct CliffObject
	{
		std::unordered_set<std::string> allowedShapes;
		std::unordered_set<std::string> blockedShapes;
		bool slopeCheck = true;
		float edgeDrop = 30.0f;
		float edgeReach = 1.0f;
		float shapeOverlap = 0.0f;
	};

	struct PartIgnoredObject
	{
		const std::unordered_set<std::string> ignoredShapes;
	};

	namespace ObjectHandler
	{
		void LoadObjectConfigs(std::unordered_map<RE::FormID, CliffObject>& cliffObjects, std::unordered_map<RE::FormID, PartIgnoredObject>& partIgnoredObjects);
	}
}
