#include "GrassControl/GrassPatchCreation.h"

#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/Config.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"
#include "GrassControl/RaycastHelper.h"
#include "GrassControl/SceneGeometry.h"
#include "GrassControl/Util.h"

namespace GrassControl
{
	struct GrassFootprint
	{
		float reach = 64.0f;
		float maxDrop = std::numeric_limits<float>::infinity();
	};

	// Unscaled horizontal reach of a grass mesh and drop cap for wide short groundcovers
	static GrassFootprint GrassReach(const RE::TESGrass& grass)
	{
		static std::mutex cacheMutex;
		static std::unordered_map<RE::FormID, GrassFootprint> cache;
		const auto formID = grass.GetFormID();
		{
			std::scoped_lock lock(cacheMutex);
			if (const auto it = cache.find(formID); it != cache.end())
				return it->second;
		}

		constexpr float MinRadius = 6.0f;
		constexpr float MissingRadius = 64.0f;

		std::vector<RE::NiPoint3> vertices;
		if (const char* model = grass.GetModel(); model && *model) {
			const std::string path = Util::StringHelpers::NormalizePath(model);
			RE::NiPointer<RE::NiNode> root;
			RE::BSModelDB::DBTraits::ArgsType args{};
			
			if (RE::BSModelDB::Demand(path.c_str(), root, args) == RE::BSResource::ErrorCode::kNone && root) {
				SceneGeometry::VisitScene(root.get(), 64, true, [&](RE::NiAVObject& object, const RE::NiTransform& toModel) {
					if (auto* tri = object.AsTriShape()) {
						if (auto mesh = SceneGeometry::CaptureMesh(*tri, toModel))
							vertices.insert(vertices.end(), mesh->vertices.begin(), mesh->vertices.end());
					}
					return true;
				});
			}
		}

		GrassFootprint result;
		if (!vertices.empty()) {
			float minZ = std::numeric_limits<float>::infinity();
			float maxZ = -std::numeric_limits<float>::infinity();
			float maxRadiusSq = 0.0f;
			for (const auto& vertex : vertices) {
				minZ = std::min(minZ, vertex.z);
				maxZ = std::max(maxZ, vertex.z);
				maxRadiusSq = std::max(maxRadiusSq, vertex.x * vertex.x + vertex.y * vertex.y);
			}

			const float meshHeight = std::max(1.0f, maxZ - minZ);
			const float maxRadius = std::sqrt(maxRadiusSq);
			
			// Wide short groundcovers use their full canopy; tall blades use their lower stem band
			const bool wideShort = maxRadius > meshHeight * 1.5f;
			const float baseLimit = wideShort ? maxZ : minZ + std::max(16.0f, 0.25f * meshHeight);
			float baseRadiusSq = 0.0f;
			
			for (const auto& vertex : vertices) {
				if (vertex.z <= baseLimit)
					baseRadiusSq = std::max(baseRadiusSq, vertex.x * vertex.x + vertex.y * vertex.y);
			}

			result.reach = std::max(MinRadius, std::sqrt(baseRadiusSq));
			if (wideShort)
				result.maxDrop = std::max(4.0f, meshHeight * 0.6f);
		} else {
			const auto& bounds = grass.boundData;
			const float x = std::max(std::abs(static_cast<float>(bounds.boundMin.x)), std::abs(static_cast<float>(bounds.boundMax.x)));
			const float y = std::max(std::abs(static_cast<float>(bounds.boundMin.y)), std::abs(static_cast<float>(bounds.boundMax.y)));
			const float maxRadius = std::max(x, y);
			const float meshHeight = std::abs(static_cast<float>(bounds.boundMax.z - bounds.boundMin.z));
			
			result.reach = maxRadius > 0.0f ? std::max(16.0f, maxRadius) : MissingRadius;
			if (meshHeight > 0.0f && maxRadius > meshHeight * 1.5f)
				result.maxDrop = std::max(4.0f, meshHeight * 0.6f);
		}

		std::scoped_lock lock(cacheMutex);
		cache.try_emplace(formID, result);
		return result;
	}

	float GrassPatchCreation::LandShade(float x, float y, float roll, float colorRange) const
	{
		TerrainSample terrain{ .color = { 0.5f, 0.5f, 0.5f, 1.0f } };
		SampleLoadedLand(cell->GetRuntimeData().cellLand, { x, y, 0.0f }, terrain);

		return Shade(terrain.color, roll, colorRange);
	}

	void GrassPatchCreation::CollectCliffSurfaces(bool fromCache)
	{
		const bool writesCache = WritesCache();
		if (!enabled || !cell || !Config::GrassCliffs || *abort || cell->IsInteriorCell() ||
		    (fromCache && writesCache) || (Config::OnlyLoadFromCache && (fromCache || !writesCache)))
			return;

		// Retry cache generation when cliff data is unavailable
		if (!settings) {
			if (writesCache)
				*abort = true;
			return;
		}
		if (!settings->Valid)
			return;

		auto surfaces = CliffSurfaces::Get(cell, abort);
		if (!surfaces)
			return;

		if (writesCache && (!surfaces->Complete() ||
		                                (!surfaces->Areas().empty() && !PhysicsRaycast::GetSingleton().CanFilterCell(*cell)))) {
			*abort = true;
			return;
		}

		cliffSurfaces = std::move(surfaces);
	}

	void GrassPatchCreation::RescanCliffSurfaces(bool fromCache)
	{
		// Cliffs can still be loading during the first scan
		if (!cliffSurfaces || cliffSurfaces->Complete() || !cell->IsAttached() || *abort)
			return;

		cliffSurfaces.reset();
		CollectCliffSurfaces(fromCache);
	}

	void GrassPatchCreation::CollectShapeSnapshots(bool fromCache) const
	{
		if (!enabled || !cell || !settings || !settings->Valid || *abort || !(Config::RayCast || Config::GrassCliffs) ||
		    (fromCache && !HasCliffs()) || (Config::OnlyLoadFromCache && !WritesCache()))
			return;

		PhysicsRaycast::GetSingleton().CaptureShapeSnapshots(cell, *settings);
	}

	std::optional<std::vector<RE::NiPoint3>> GrassPatchCreation::LoadedGrassPositions() const
	{
		using Shape = RE::BSMultiStreamInstanceTriShape;
		std::vector<RE::NiPoint3> positions;
		const auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>();
		
		if (!data || data->grassHandles.empty())
			return positions;

		const auto append = [&](const Shape* shape, const Shape::InstanceGroup* group) {
			if (!shape || !group)
				return false;

			const auto words = static_cast<std::size_t>(group->instanceCount) * InstanceHalfwords;
			if (!words)
				return true;

			const auto* buffer = group->vertexBuffer;
			if (!buffer || !buffer->m_data || static_cast<std::uint32_t>(buffer->byteWidth) != words * HalfwordBytes)
				return false;

			using DirectX::PackedVector::XMConvertHalfToFloat;
			const auto* instance = static_cast<const std::uint16_t*>(buffer->m_data);
			const auto* end = instance + words;
			const auto& origin = shape->local.translate;
			
			for (; instance != end; instance += InstanceHalfwords)
				positions.emplace_back(origin.x + XMConvertHalfToFloat(instance[0]), origin.y + XMConvertHalfToFloat(instance[1]), XMConvertHalfToFloat(instance[2]));

			return true;
		};

		static REL::Relocation<RE::BSNonReentrantSpinLock*> groupLock{ REL::VariantID(524610, 411250, 0x317C990) };
		static REL::Relocation<RE::BSTArray<Shape::GroupAttachTask>*> queuedGroups{ REL::VariantID(524607, 411247, 0x317C978) };

		std::unordered_set<const RE::BSTArray<std::uint32_t>*> groupLists(data->grassHandles.size());
		for (const auto* handle : data->grassHandles)
			if (handle && handle->triShape)
				groupLists.insert(&handle->instanceGroupIndicies);

		// The main thread spins on groupLock, so count under it and allocate after
		std::size_t expected = 0;
		{
			groupLock->Lock();
			const stl::scope_exit unlock([] { groupLock->Unlock(); });

			for (const auto* handle : data->grassHandles) {
				if (!handle || !handle->triShape)
					continue;

				const auto& groups = handle->triShape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
				for (const auto index : handle->instanceGroupIndicies)
					if (index < groups.size() && groups[index])
						expected += groups[index]->instanceCount;
			}

			for (const auto& task : *queuedGroups)
				if (task.instanceGroup && groupLists.contains(task.groupIndicies))
					expected += task.instanceGroup->instanceCount;
		}

		positions.reserve(expected);

		// Cache groups can still be waiting for attachment on the main thread
		groupLock->Lock();
		const stl::scope_exit unlock([] { groupLock->Unlock(); });

		for (const auto* handle : data->grassHandles) {
			if (!handle || !handle->triShape)
				continue;

			const auto& groups = handle->triShape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
			for (const auto index : handle->instanceGroupIndicies)
				if (index >= groups.size() || !append(handle->triShape.get(), groups[index]))
					return std::nullopt;
		}

		for (const auto& task : *queuedGroups)
			if (groupLists.contains(task.groupIndicies) && !append(task.trishape, task.instanceGroup))
				return std::nullopt;

		return positions;
	}

	void GrassPatchCreation::AddCliffGrass(RE::BGSGrassManager* manager, bool fromCache) try
	{
		if (!HasCliffs() || *abort || !manager || !manager->enableGrass || (fromCache && (Config::OnlyLoadFromCache || WritesCache())))
			return;

		const auto grid = std::exchange(cliffSurfaces, nullptr);
		const auto& surfaces = *grid;
		const auto unavailable = PhysicsRaycast::UnavailableQueries();

		Flush();
		const auto land = CliffSurfaces::GetLandNeighborhood(cell);
		std::optional<std::unordered_set<RE::FormID>> bareCliffs;
		
		if (fromCache) {
			const auto positions = LoadedGrassPositions();
			if (!positions)
				return;

			bareCliffs = surfaces.BareCliffs(*positions, land);
			if (bareCliffs->empty())
				return;
		}

		const auto* bare = bareCliffs ? &*bareCliffs : nullptr;
		const auto* coordinates = cell->GetCoordinates();
		const auto committedBefore = committedBlades;
		bool complete = true;

		for (const auto& area : surfaces.Areas()) {
			auto* texture = area.texture;
			if (texture->textureGrassList.empty())
				texture = CliffSurfaces::GetTextureIndex().Find(texture->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse), true);

			for (auto* grass : GrassDensityField::TextureGrasses(texture)) {
				if (*abort)
					break;

				const auto seed = CellSeed(coordinates->cellX, coordinates->cellY) ^ grass->GetFormID() ^ std::rotl(texture->GetFormID(), 13);
				complete &= AddCliffGrassType(manager, *grass, seed, surfaces, area, land, bare);
			}
		}

		if (const auto blades = committedBlades - committedBefore)
			logger::debug("Cliff grass in cell ({}, {}): {} landscape textures, {} blades", coordinates->cellX, coordinates->cellY, surfaces.Areas().size(), blades);

		if (WritesCache() && (!complete || PhysicsRaycast::UnavailableQueries() != unavailable))
			*abort = true;
		
	} catch (const std::bad_alloc&) {
		PhysicsRaycast::GetSingleton().ReportAllocationFailure();
		if (WritesCache())
			*abort = true;
	}

	bool GrassPatchCreation::AddCliffGrassType(RE::BGSGrassManager* manager, RE::TESGrass& grass, std::uint32_t seed, const CliffSurfaces::Grid& surfaces, const CliffSurfaces::Grid::Area& area, const CliffSurfaces::Grid::LandNeighborhood& land, const std::unordered_set<RE::FormID>* bareCliffs)
	{
		auto param = MakeGrassParam(grass);
		const auto* minimumSize = globals::settings::minGrassSize;
		const float spacing = std::max(param.positionRange, minimumSize ? static_cast<float>(minimumSize->GetInteger()) : 0.0f);
		const float chance = param.denstityPctPerQuadVertex[0];

		if (!std::isfinite(spacing) || spacing < 1.0f || !std::isfinite(chance) || chance <= 0.0f)
			return true;

		const auto perSide = static_cast<std::uint32_t>(std::max(1, static_cast<int>(CliffSurfaces::Grid::PatchSize / spacing)));
		const auto perPatch = static_cast<std::size_t>(perSide) * perSide;
		if (area.patches.size() > std::numeric_limits<std::size_t>::max() / perPatch)
			return false;
		
		const auto total = area.patches.size() * perPatch;
		const float step = CliffSurfaces::Grid::PatchSize / static_cast<float>(perSide);
		const auto prepared = PrepareShape(manager, param, step, UseCentredShapes(manager));
		
		if (!prepared.shape)
			return true;

		const stl::scope_exit finish([&] { prepared.shape->DoneAddingInstances(prepared.handle->instanceGroupIndicies); });

		const auto* coordinates = cell->GetCoordinates();
		const auto [minSlope, maxSlope] = SlopeLimits(grass.GetMinSlopeDegrees(), grass.GetMaxSlopeDegrees());
		const auto footprint = GrassReach(grass);
		const CliffBatch batch{ &surfaces, &area, land, bareCliffs, prepared.shape, param, prepared.origin, coordinates->cellX, coordinates->cellY, seed, perSide, step, chance, footprint.reach, footprint.maxDrop, minSlope, maxSlope };

		// Join workers before releasing the batch
		const stl::scope_exit cancel([&] {
			if (patchCount)
				CancelWork();
		});
		
		for (std::size_t first = 0; first < total && !*abort;) {
			const auto end = first + std::min<std::size_t>(SmoothPatchCandidates, total - first);
			QueueCliff(batch, first, end);
			first = end;
		}

		// Commit instances before shape finalization
		Flush();
		return true;
	}

	void GrassPatchCreation::QueueCliff(const CliffBatch& batch, std::size_t first, std::size_t end)
	{
		const auto candidates = end - first;
		auto& patch = NextPatch(candidates);
		patch.cliff = &batch;
		patch.shape = batch.shape;
		patch.origin = batch.origin;
		patch.grass = batch.grass;
		patch.params = {};
		patch.params.CellX = batch.cellX;
		patch.params.CellY = batch.cellY;
		patch.params.land = cell->GetRuntimeData().cellLand;
		patch.firstCandidate = first;
		patch.endCandidate = end;
		patch.seed = batch.seed;
		patch.minSlope = batch.minSlope;
		patch.maxSlope = batch.maxSlope;
		Publish(patch, candidates);
	}

	void GrassPatchCreation::GenerateCliff(Patch& patch) const noexcept
	{
		static const CliffObject defaults;
		constexpr float inf = std::numeric_limits<float>::infinity();
		
		const auto& batch = *patch.cliff;
		const auto& area = *batch.area;
		const auto perPatch = batch.perSide * batch.perSide;
		const auto* bare = batch.bareCliffs;
		
		patch.created = 0;

		for (auto index = patch.firstCandidate; index < patch.endCandidate && !*abort; ++index) {
			const auto& origin = area.patches[index / perPatch];
			const auto local = index % perPatch;
			const auto key = (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(origin.x)) << 32) | std::bit_cast<std::uint32_t>(origin.y);
			
			StableRandom random(SplitMix64(key ^ batch.seed) ^ SplitMix64(local));
			if (static_cast<float>(random.Next() & 0x7FFFu) >= batch.chance * 32768.0f)
				continue;

			const RE::NiPoint2 center{ origin.x + (static_cast<float>(local / batch.perSide) + 0.5f) * batch.step, origin.y + (static_cast<float>(local % batch.perSide) + 0.5f) * batch.step };
			const float jx = random.SignedFloat() * 0.5f * batch.step;
			const float jy = random.SignedFloat() * 0.5f * batch.step;
			
			auto sample = batch.surfaces->SampleAt(center.x + jx, center.y + jy, area.texture);
			if (!sample)
				sample = batch.surfaces->SampleAt(center.x - jx, center.y - jy, area.texture);
			if (!sample)
				sample = batch.surfaces->SampleAt(center.x, center.y, area.texture);
			if (!sample || (bare && !bare->contains(sample->reference)))
				continue;

			const float shadeRoll = random.SignedFloat();
			const float orientation = random.SignedFloat();
			float variation = random.SignedFloat() * batch.grass.heightRange;

			const auto ruleIt = settings->cliffObjects.find(sample->base);
			const auto& rule = ruleIt != settings->cliffObjects.end() ? ruleIt->second : defaults;
			const float drop = std::min(rule.edgeDrop, batch.maxDrop);
			const auto makeFooting = [&](float currentVariation) {
				const float horizontalScale = batch.grass.hasUniformScaling ? std::max(0.0f, 1.0f + currentVariation) * static_cast<float>(scale) : 1.0f;
				return CliffSurfaces::Grid::Footing{ batch.land, batch.baseReach * horizontalScale * rule.edgeReach, drop, rule.slopeCheck ? patch.minSlope : -inf, rule.slopeCheck ? patch.maxSlope : inf, batch.grass.fitsToSlope };
			};

			auto settled = batch.surfaces->Settle(*sample, center, batch.step, area.texture, makeFooting(variation));
			const float minVariation = std::min(-batch.grass.heightRange, -0.25f);
			if (!settled && batch.grass.hasUniformScaling && variation > minVariation) {
				variation = minVariation;
				settled = batch.surfaces->Settle(*sample, center, batch.step, area.texture, makeFooting(variation));
			}
			if (!settled || (bare && !bare->contains(settled->reference)))
				continue;

			const auto& position = settled->position;
			const float shade = LandShade(position.x, position.y, shadeRoll, batch.grass.colorRange);
			patch.candidates[patch.created++] = Candidate{ position, { StoredCoordinate(position.x - batch.origin.x), StoredCoordinate(position.y - batch.origin.y) }, settled->normal, shade, orientation, variation };
		}
	}
}
