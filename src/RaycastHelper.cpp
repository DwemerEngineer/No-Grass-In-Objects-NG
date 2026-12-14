#include "GrassControl/RaycastHelper.h"
#include "GrassControl/Engine.h"

namespace GrassControl
{
	RaycastHelper::RaycastHelper(float rayHeight, float rayDepth, const std::string& layers, std::unique_ptr<Util::CachedFormList> ignored, std::unique_ptr<Util::CachedFormList> textures, std::unique_ptr<Util::CachedFormList> cliffs, std::unique_ptr<Util::CachedFormList> grassTypes) :
		RayHeight(rayHeight), RayDepth(rayDepth), Ignore(std::move(ignored)), Textures(std::move(textures)), Cliffs(std::move(cliffs)), Grasses(std::move(grassTypes))
	{
		for (const auto& token : Util::StringHelpers::SplitAtAny(layers, " ,\t+", true)) {
			if (const auto layer = Util::ParseCollisionLayer(token))
				RaycastMask |= 1ULL << *layer;
			else
				logger::warn("Invalid raycast collision layer: {}", token);
		}

		Valid = PhysicsRaycast::ValidateSettings(*this);
		if (!Valid)
			logger::error("Invalid raycast settings: mode {}, height {}, depth {}, width {}, multiplier {}, texture width {}. Physics filtering will be skipped.", Mode, RayHeight, RayDepth, Width, WidthMultiplier, TextureWidth);
	}

	bool RaycastHelper::IsExempt(RE::TESObjectLAND* land, float x, float y, float z, const RE::GrassParam* param) const
	{
		if (!Valid || !PhysicsRaycast::ValidPoint(x, y, z))
			return true;

		const auto* cell = land ? land->GetSaveParentCell() : nullptr;
		if (!cell || cell->IsInteriorCell())
			return true;

		return param && Grasses && Grasses->Contains(param->grassFormID);
	}

	bool RaycastHelper::OnBlockedTexture(RE::TESObjectLAND* land, float x, float y, float z) const
	{
		auto* tes = RE::TES::GetSingleton();
		if (!Textures || !tes)
			return false;

		const auto width = static_cast<float>(TextureWidth);
		const std::array points = { RE::NiPoint3{ x, y, z }, RE::NiPoint3{ x + width, y, z }, RE::NiPoint3{ x - width, y, z }, RE::NiPoint3{ x, y + width, z }, RE::NiPoint3{ x, y - width, z } };
		const std::size_t count = width > 0 ? points.size() : 1;

		for (std::size_t i = 0; i < count; ++i) {
			// Distant terrain may be outside the loaded grid
			auto* texture = tes->GetLandTexture(points[i]);
			if (!texture && land && land->loadedData)
				texture = RE::GetLandTexture(land, &points[i]);

			if (texture && Textures->Contains(texture->GetFormID()))
				return true;
		}

		return false;
	}

	bool RaycastHelper::IsCliff(RE::FormID formID) const
	{
		return (Cliffs && Cliffs->Contains(formID)) || cliffObjects.contains(formID);
	}

	const CliffObject* RaycastHelper::CliffShapeRule(RE::FormID formID) const
	{
		const auto rule = cliffObjects.find(formID);
		if (rule == cliffObjects.end() || (rule->second.allowedShapes.empty() && rule->second.blockedShapes.empty()))
			return nullptr;
		return &rule->second;
	}

	bool RaycastHelper::IsCliffAt(const PhysicsRaycast::HitResult& hit, const RE::NiPoint3& point) const
	{
		if (!hit.hitCliff)
			return false;

		const auto* rule = CliffShapeRule(hit.formID);
		return !rule || PhysicsRaycast::GetSingleton().IsCliffShapeAllowed(hit, point, *rule);
	}

	bool RaycastHelper::CanPlaceGrass(RE::TESObjectCELL* cell, float x, float y, float z, RE::GrassParam* param, bool onCliff, float surfaceNormalZ) const
	{
		if (!Valid || !cell || cell->IsInteriorCell() || !PhysicsRaycast::ValidPoint(x, y, z))
			return true;

		const bool filterGrass = Config::RayCast && !(param && Grasses && Grasses->Contains(param->grassFormID));
		if (!filterGrass && !onCliff)
			return true;

		auto& physics = PhysicsRaycast::GetSingleton();
		
		// Cliff grass starts above its own surface to avoid self-hits
		const float lift = onCliff ? RayDepth + 1.0f : 0.0f;
		const glm::vec4 end(x, y, z + lift + RayHeight, 0);
		
		const float nz = std::clamp(surfaceNormalZ, 0.1f, 1.0f);
		const float slope = std::sqrt(std::max(0.0f, 1.0f - nz * nz)) / nz;
		
		const float volumeRadius = Width > 0 ? static_cast<float>(Width * 0.5) : 16.0f * static_cast<float>(WidthMultiplier);
		const float volumeClearance = onCliff ? std::min(RayHeight * 0.5f, 4.0f + volumeRadius * slope) : 0.0f;
	

		const auto clear = [&](bool volume) {
			const glm::vec4 begin(x, y, z + lift - RayDepth + (volume ? volumeClearance : 0.0f), 0);
			const auto result = volume ? physics.CastVolume(begin, end, cell, param, *this, onCliff) : physics.CastRay(begin, end, cell, *this, onCliff);
			if (result.status != PhysicsRaycast::QueryStatus::Success)
				return true;

			for (const auto& hit : result.hits) {
				const auto at = volume ? glm::vec4(x, y, z, 0) : begin + (end - begin) * hit.hitFraction;
				const RE::NiPoint3 point{ at.x, at.y, at.z };
				if (onCliff && IsCliffAt(hit, point))
					continue;

				const auto rule = partIgnoredObjects.find(hit.formID);
				if (rule != partIgnoredObjects.end() && physics.IsIgnoredShapeHit(hit, point, { begin.x, begin.y, begin.z }, { end.x, end.y, end.z }, rule->second, result.capsuleRadius))
					continue;

				return false;
			}

			return true;
		};

		if (onCliff && !clear(false))
			return false;

		return !filterGrass || (onCliff && Mode == 0) || clear(Mode >= 1);
	}
}
