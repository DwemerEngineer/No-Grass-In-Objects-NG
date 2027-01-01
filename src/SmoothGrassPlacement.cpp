#include "GrassControl/GrassPatchCreation.h"

#include "GrassControl/Config.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"

namespace GrassControl
{
	static RE::CellGrassData* GrassHandle(RE::TESObjectCELL* cell, RE::BSMultiStreamInstanceTriShape* shape, std::uint64_t typeKey, const RE::BSFixedString& modelKey)
	{
		auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>();
		if (!data) {
			data = RE::BSExtraData::Create<RE::ExtraCellGrassData>();
			cell->extraList.Add(data);
		}

		for (auto* handle : data->grassHandles) {
			if (handle && handle->triShape.get() == shape)
				return handle;
		}

		auto* storage = RE::malloc(sizeof(RE::CellGrassData));
		if (!storage)
			throw std::bad_alloc();

		auto* handle = new (storage) RE::CellGrassData{};
		handle->grassTypeKey = typeKey;
		handle->grassModelKey = modelKey;
		handle->triShape.reset(shape);
		data->grassHandles.push_back(handle);

		return handle;
	}

	RE::GrassParam GrassPatchCreation::MakeGrassParam(RE::TESGrass& grass)
	{
		const auto* waveOffsetRange = globals::WaveOffsetRange();

		RE::GrassParam param{};
		param.modelName = grass.GetModel();
		param.grassFormID = grass.GetFormID();
		param.waveOffsetRange = waveOffsetRange ? std::bit_cast<std::uint32_t>(waveOffsetRange->GetFloat()) : 0;
		param.wavePeriod = grass.GetWavePeriod();
		param.colorRange = grass.GetColorRange();
		param.positionRange = grass.GetPositionRange();
		param.heightRange = grass.GetHeightRange();
		param.hasVertexLighting = grass.GetVertexLighting();
		param.fitsToSlope = grass.GetFitToSlope();
		param.hasUniformScaling = grass.GetUniformScaling();
		std::ranges::fill(param.denstityPctPerQuadVertex, static_cast<float>(grass.GetDensity()) * 0.01f);

		return param;
	}

	std::shared_ptr<const GrassDensityField> GrassPatchCreation::DensityField(RE::TESObjectLAND* land, RE::FormID grassID)
	{
		if (const auto entry = densityFields.find(grassID); entry != densityFields.end())
			return entry->second;

		auto fields = GrassDensityField::Read(land, PatchCandidates);
		densityFields.merge(fields);
		auto& field = densityFields[grassID];
		if (!field && land && land->loadedData && RE::TESForm::LookupByID<RE::TESGrass>(grassID))
			field = std::make_shared<GrassDensityField>();

		return field;
	}

	GrassTerrainCache::Snapshot GrassPatchCreation::CaptureTerrain(RE::TESObjectCELL* cell)
	{
		CliffSurfaces::CaptureTerrain(cell);

		if (!enabled || !Config::SmoothGrassPlacement || !cell)
			return {};

		auto* land = cell->GetRuntimeData().cellLand;
		const auto* coordinates = cell->GetCoordinates();
		auto* world = cell->GetRuntimeData().worldSpace;

		if (!land || !land->loadedData || !coordinates || !world)
			return {};

		try {
			auto fields = std::make_shared<const DensityFields>(GrassDensityField::Read(land, PatchCandidates));
			terrainCache.Publish({ world->GetFormID(), coordinates->cellX, coordinates->cellY }, fields);
			return fields;
		} catch (const std::bad_alloc&) {
			logger::warn("Unable to copy grass terrain; neighboring cells will use their available coverage.");
			return {};
		}
	}

	void GrassPatchCreation::ClearTerrainCache()
	{
		terrainCache.Clear();
	}

	void GrassPatchCreation::PrepareSmooth(RE::BGSGrassManager* manager, bool fromCache)
	{
		placementManager = manager;
		if (!manager || !manager->enableGrass || *abort)
			return;

		auto cellFields = CaptureTerrain(cell);
		if (!cellFields || ((fromCache || Config::OnlyLoadFromCache) && !manager->generateGrassDataFiles))
			return;

		const auto* coordinates = cell->GetCoordinates();
		const auto* world = cell->GetRuntimeData().worldSpace;
		try {
			auto neighbors = terrainCache.Neighborhood({ world->GetFormID(), coordinates->cellX, coordinates->cellY });
			neighbors[4] = std::move(cellFields);

			auto warp = std::make_shared<const GrassDensityField::Warp>(GrassDensityField::MakeWarp(coordinates->cellX, coordinates->cellY));
			densityFields = GrassDensityField::BlendNeighborhood(neighbors, std::move(warp));
			smoothReady = true;
		} catch (const std::bad_alloc&) {
			logger::warn("Unable to capture smooth grass terrain; keeping patch placement.");
		}
	}

	bool GrassPatchCreation::UseCentredShapes(const RE::BGSGrassManager* manager)
	{
		// Extended grass leaves unused shape keys between block corners
		// Cache generation requires corner-relative shapes
		return Config::ExtendGrassDistance && !Config::GeneratingCache && manager && !manager->generateGrassDataFiles;
	}

	float GrassPatchCreation::CentredOrigin(int cell, int& key, float spacing) noexcept
	{
		// Shift origins by whole 640π wind cycles to preserve phase
		constexpr double WindCycle = 640.0 * std::numbers::pi;
		constexpr double BlockSize = static_cast<double>(CellsPerOrigin) * CellSize;

		// Block 0 spans both signs, so each sign gets its own shape
		const int block = cell / CellsPerOrigin;
		const double corner = static_cast<double>(OriginCoordinate(cell));
		double low;
		double high;
		if (cell >= 0) {
			low = corner;
			high = corner + BlockSize;
			key = block * CellsPerOrigin + CellsPerOrigin / 2;
		} else {
			// Negative blocks end above their corner, with 11 cells in block 0
			high = block == 0 ? 0.0 : corner + CellSize;
			low = high - (block == 0 ? BlockSize - CellSize : BlockSize);
			key = block * CellsPerOrigin - CellsPerOrigin / 2;
		}

		const double centre = (low + high) * 0.5;
		const float origin = static_cast<float>(corner + std::round((centre - corner) / WindCycle) * WindCycle);
		const float start = static_cast<float>(cell) * CellSize;
		const float first = StoredCoordinate(start - origin);
		const float last = StoredCoordinate(start + CellSize - origin);
		const float precision = std::max(AdjacentStoredCoordinate(first, true) - first, last - AdjacentStoredCoordinate(last, false));
		if (precision <= spacing)
			return origin;

		// Keep per-cell keys distinct from corner and block-centred keys
		key = cell * CellsPerOrigin + 1;
		return start + CellSize * 0.5f;
	}

	GrassPatchCreation::PreparedShape GrassPatchCreation::PrepareShape(RE::BGSGrassManager* manager, RE::GrassParam& param, float spacing, bool centred)
	{
		const auto* coordinates = cell->GetCoordinates();
		std::uint64_t typeKey = 0;
		RE::BSFixedString modelKey;

		int keyX = ShapeCoordinate(coordinates->cellX);
		int keyY = ShapeCoordinate(coordinates->cellY);
		RE::NiPoint2 origin{ OriginCoordinate(coordinates->cellX), OriginCoordinate(coordinates->cellY) };
		if (centred) {
			origin.x = CentredOrigin(coordinates->cellX, keyX, spacing);
			origin.y = CentredOrigin(coordinates->cellY, keyY, spacing);
		}

		auto* shape = RE::LoadGrassType(manager, &param, static_cast<std::uint32_t>(keyX), static_cast<std::uint32_t>(keyY), &typeKey, &modelKey);
		if (!shape)
			return {};

		// Set the origin before Community Shaders captures the first instances
		auto& translate = shape->local.translate;
		if (centred && (translate.x != origin.x || translate.y != origin.y)) {
			translate.x = origin.x;
			translate.y = origin.y;

			RE::NiUpdateData update{};
			shape->UpdateWorldData(&update);
			shape->previousWorld = shape->world;
		}

		auto* handle = GrassHandle(cell, shape, typeKey, modelKey);

		if (!shape->GetIsAddingInstances())
			shape->BeginAddingInstances(InstanceHalfwords);

		return { shape, handle, origin };
	}

	// Super Dense Grass changes patch width while the distance between patch centers stays fixed
	std::uint32_t GrassPatchCreation::SmoothCandidatesPerSide(float spacing, float patchWidth, float patchStride)
	{
		if (!std::isfinite(spacing) || spacing <= 0.0f || patchWidth <= 0.0f || patchStride <= 0.0f)
			return 0;

		// Round over two patches so wide spacing loses less to truncation, never fewer than one patch gives
		const float pairCandidatesPerSide = std::floor(patchWidth * 2.0f / spacing);
		if (pairCandidatesPerSide < 1.0f)
			return 0;

		return static_cast<std::uint32_t>(std::clamp(std::lround((CellSize / (patchStride * 2.0f)) * pairCandidatesPerSide), 1L, 4096L));
	}

	GrassDensityField::CandidateCounts GrassPatchCreation::PatchCandidates(const RE::TESGrass& grass)
	{
		const auto* manager = RE::BGSGrassManager::GetSingleton();
		const auto* minimumSize = globals::settings::minGrassSize;
		if (!manager || !minimumSize)
			return { 1.0f, 1.0f };

		const float spacing = std::max(static_cast<float>(minimumSize->GetInteger()), grass.GetPositionRange());
		const float patchWidth = PatchHalfWidth(manager, grass.GetFormID()) * 2.0f;
		const float patchStride = NormalPatchHalfWidth(manager) * 2.0f;
		const auto cellSide = SmoothCandidatesPerSide(spacing, patchWidth, patchStride);
		if (!cellSide)
			return { 0.0f, 0.0f };

		const float smoothSide = static_cast<float>(cellSide) * patchStride / CellSize;
		const float engineSide = std::floor(patchWidth / spacing);

		// Types too wide for the engine's patch keep their smooth count
		return { engineSide >= 1.0f ? engineSide * engineSide : smoothSide * smoothSide, smoothSide * smoothSide };
	}

	// param and start must outlive the result
	RE::CreateGrassParams GrassPatchCreation::MakeSmoothParams(const RE::TESGrass& grass, RE::GrassParam& param, RE::NiPoint3& start) const
	{
		const auto* coordinates = cell->GetCoordinates();

		RE::CreateGrassParams params{};
		params.CellX = coordinates->cellX;
		params.CellY = coordinates->cellY;
		params.land = cell->GetLand();
		params.grassPatchStart = &start;
		params.grassParam = &param;
		params.grassDensityPcts = param.denstityPctPerQuadVertex;
		if (auto* multiplier = params.GetDensityMultiplier())
			*multiplier = 1.0f;
		params.GetDistanceFromWaterLevel() = static_cast<float>(grass.GetDistanceFromWaterLevel());
		params.GetUnderwaterState() = static_cast<std::uint32_t>(grass.GetUnderwaterState());
		params.GetWaterHeight() = cell->GetExteriorWaterHeight();
		params.GetMinSlopeDegrees() = grass.GetMinSlopeDegrees();
		params.GetMaxSlopeDegrees() = grass.GetMaxSlopeDegrees();

		return params;
	}

	bool GrassPatchCreation::GenerateSmoothCell()
	{
		auto* land = cell->GetLand();
		const auto* coordinates = cell->GetCoordinates();
		const auto* minimumSize = globals::settings::minGrassSize;

		if (!land || !land->loadedData || !coordinates || !minimumSize || minimumSize->GetInteger() <= 0)
			return false;

		const bool centred = UseCentredShapes(placementManager);
		const float patchStride = NormalPatchHalfWidth(placementManager) * 2.0f;
		std::vector<RE::FormID> grassTypes;
		grassTypes.reserve(densityFields.size());

		for (const auto& [id, field] : densityFields)
			grassTypes.push_back(id);
		std::ranges::sort(grassTypes);

		for (const auto id : grassTypes) {
			if (*abort)
				break;

			auto* grass = RE::TESForm::LookupByID<RE::TESGrass>(id);
			if (!grass)
				continue;

			auto param = MakeGrassParam(*grass);
			const float spacing = std::max(static_cast<float>(minimumSize->GetInteger()), param.positionRange);
			const auto candidatesPerSide = SmoothCandidatesPerSide(spacing, PatchHalfWidth(placementManager, id) * 2.0f, patchStride);
			if (!candidatesPerSide)
				continue;

			const auto prepared = PrepareShape(placementManager, param, CellSize / static_cast<float>(candidatesPerSide), centred);
			if (!prepared.shape)
				continue;

			const stl::scope_exit finish([&] { prepared.shape->DoneAddingInstances(prepared.handle->instanceGroupIndicies); });
			RE::NiPoint3 start{ static_cast<float>(coordinates->cellX) * CellSize, static_cast<float>(coordinates->cellY) * CellSize, 0.0f };
			const auto params = MakeSmoothParams(*grass, param, start);

			const auto totalCandidates = candidatesPerSide * candidatesPerSide;
			// Additional passes place coverage above one instance per candidate square
			const auto passCount = static_cast<std::uint32_t>(std::ceil(std::ranges::max(densityFields.at(id)->values)));
			for (std::uint32_t pass = 0; pass < passCount && !*abort; ++pass) {
				for (std::uint32_t first = 0; first < totalCandidates && !*abort; first += SmoothPatchCandidates) {
					const auto end = std::min(first + SmoothPatchCandidates, totalCandidates);
					if (!Queue(placementManager, params, prepared.shape, candidatesPerSide, first, end, &prepared.origin, pass))
						return false;
				}
			}

			Flush();
		}

		return true;
	}
}
