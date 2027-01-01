#include "GrassControl/GrassPatchCreation.h"

#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/CollisionGrid.h"
#include "GrassControl/Config.h"
#include "GrassControl/DistantGrass.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"
#include "GrassControl/GidFileCache.h"
#include "GrassControl/GrassCellCreation.h"
#include "GrassControl/Main.h"
#include "GrassControl/PhysicsRaycast.h"
#include "GrassControl/Profiler.h"
#include "GrassControl/RaycastHelper.h"
#include "GrassControl/Util.h"

namespace GrassControl
{
	std::uint64_t GrassPatchCreation::SplitMix64(std::uint64_t value) noexcept
	{
		value += 0x9E3779B97F4A7C15ull;
		value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
		value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
		return value ^ (value >> 31);
	}

	std::uint32_t GrassPatchCreation::CellSeed(int cellX, int cellY) noexcept
	{
		return static_cast<std::uint32_t>(cellX) * 0x9E3779B9u ^ static_cast<std::uint32_t>(cellY) * 0x85EBCA6Bu;
	}

	float GrassPatchCreation::StoredCoordinate(float value) noexcept
	{
		using namespace DirectX::PackedVector;
		return XMConvertHalfToFloat(XMConvertFloatToHalf(value));
	}

	float GrassPatchCreation::AdjacentStoredCoordinate(float stored, bool up) noexcept
	{
		using namespace DirectX::PackedVector;
		auto bits = XMConvertFloatToHalf(stored);
		const bool negative = (bits & 0x8000u) != 0;
		if ((bits & 0x7FFFu) == 0)
			bits = up ? 0x0001u : 0x8001u;
		else if (negative == up)
			--bits;
		else
			++bits;
		return XMConvertHalfToFloat(bits);
	}

	// Stays in [low, high) so candidates in different squares never share a stored position
	std::optional<float> GrassPatchCreation::StoredCoordinateWithin(float value, float low, float high) noexcept
	{
		auto stored = StoredCoordinate(value);
		if (stored < low)
			stored = AdjacentStoredCoordinate(stored, true);
		else if (stored >= high)
			stored = AdjacentStoredCoordinate(stored, false);

		return stored >= low && stored < high ? std::optional(stored) : std::nullopt;
	}

	bool GrassPatchCreation::SampleLoadedLand(RE::TESObjectLAND* land, const RE::NiPoint3& position, TerrainSample& sample) noexcept
	{
		if (!land || !land->loadedData)
			return false;

		alignas(16) std::array<std::byte, 248> coordinates;
		if (!RE::GetLandCoordData(land, coordinates.data(), &position, 5))
			return false;

		RE::NiPoint3 interpolatedNormal;
		RE::GetLandData(land, coordinates.data(), &sample.height, &interpolatedNormal, &sample.normal, &sample.color);
		return true;
	}

	bool GrassPatchCreation::SampleWorldLand(const RE::NiPoint3& position, TerrainSample& sample)
	{
		auto* tes = RE::TES::GetSingleton();
		if (!tes || !tes->GetLandHeight(position, sample.height))
			return false;

		RE::NiPoint3 interpolatedNormal;
		RE::GetLandNormal(tes, &position, &interpolatedNormal, &sample.normal);
		RE::GetLandColor(tes, &position, &sample.color);
		return true;
	}

	GrassPatchCreation::Random::Random(std::uint32_t seed)
	{
		state[0] = seed;

		for (std::uint32_t i = 1; i < state.size(); ++i)
			state[i] = 1812433253u * (state[i - 1] ^ (i + (state[i - 1] >> 30)));
	}

	std::uint32_t GrassPatchCreation::Random::Next()
	{
		if (index == 0) {
			for (std::size_t i = 0; i < state.size(); ++i) {
				// The engine uses zero after the last word, not state[0]
				const auto next = i + 1 < state.size() ? state[i + 1] : 0u;
				const auto value = (state[i] & 1u) + ((next % 624u) & 0x7FFFFFFFu);
				state[i] = state[(i + 397) % state.size()] ^ (value * 2u) ^ ((value & 1u) ? 0x9908B0DFu : 0u);
			}
		}

		++draws;
		const auto value = state[index];
		index = (index + 1) % state.size();
		const auto first = ((((value >> 11) ^ value) & 0xFF3A58ADu) << 7) ^ (value >> 11) ^ value;
		const auto second = ((first & 0xFFFFDF8Cu) << 15) ^ first;

		return (second >> 18) ^ second;
	}

	float GrassPatchCreation::Random::SignedFloat()
	{
		return static_cast<float>(Next()) * 4.6566129e-10f - 1.0f;
	}

	GrassPatchCreation::StableRandom::StableRandom(std::uint64_t seed) :
		state(SplitMix64(seed))
	{
	}

	std::uint32_t GrassPatchCreation::StableRandom::Next()
	{
		const auto oldState = state;
		state = oldState * 6364136223846793005ull + 1442695040888963407ull;
		const auto shifted = static_cast<std::uint32_t>(((oldState >> 18) ^ oldState) >> 27);

		return std::rotr(shifted, static_cast<int>(oldState >> 59));
	}

	float GrassPatchCreation::StableRandom::SignedFloat()
	{
		return static_cast<float>(Next()) * (2.0f / 4294967296.0f) - 1.0f;
	}

	void GrassPatchCreation::Enable()
	{
		enabled = true;
	}

	void GrassPatchCreation::SetSuperDenseExceptions(std::unique_ptr<const Util::CachedFormList> exceptions)
	{
		superDenseExceptions = std::move(exceptions);
	}

	float GrassPatchCreation::NormalPatchHalfWidth(const RE::BGSGrassManager* manager)
	{
		return static_cast<float>(manager->grassEvalSize) * GrassDensityField::Step;
	}

	float GrassPatchCreation::PatchHalfWidth(const RE::BGSGrassManager* manager, RE::FormID grassID)
	{
		if (superDenseExceptions && superDenseExceptions->Contains(grassID))
			return NormalPatchHalfWidth(manager);
		return static_cast<float>(manager->grassPatchSize);
	}

	int GrassPatchCreation::ShapeCoordinate(int cell)
	{
		// Match engine truncation toward zero
		const int block = cell / CellsPerOrigin;
		return Config::ExtendGrassDistance ? block * CellsPerOrigin : block;
	}

	RE::TESObjectCELL* GrassPatchCreation::GetCell()
	{
		return current ? current->cell : nullptr;
	}

	void GrassPatchCreation::ReleaseNativePlacement()
	{
		if (holdsNative) {
			holdsNative = false;
			nativeMutex.unlock();
		}
	}

	static bool HasGrass(RE::TESObjectCELL* cell)
	{
		RE::BSSpinLockGuard grassLock(cell->grassCreateLock);
		const auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>();
		return data && !data->grassHandles.empty();
	}

	void GrassPatchCreation::AddCell(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort, AddCellGrassFunc add)
	{
		const Profiler::Scope profile;
		const stl::scope_exit releaseNative([] { ReleaseNativePlacement(); });
		if (!enabled || !cell || *abort) {
			add(manager, cell, abort);
			return;
		}

		const bool fromCache = UsesCache(*cell);

		auto& workers = DistantGrass::GetCreationState().workers;
		const auto block = workers.AcquireBlock(cell);
		const stl::scope_exit releaseBlock([&] {
			ReleaseNativePlacement();
			workers.ReleaseBlock(block);
		});

		const bool addsCliffs = AddsCachedCliffs(manager, fromCache);
		const bool cacheLoaded = addsCliffs && HasGrass(cell);
		const bool cliffsLater = addsCliffs && !cacheLoaded && !CanPrepareCell(manager, *cell, fromCache);

		GrassPatchCreation patchCreation(cell, abort);
		if (!cliffsLater) {
			patchCreation.CollectCliffSurfaces(fromCache);

			if (!*abort && !patchCreation.CollisionReady(manager, fromCache)) {
				PhysicsRaycast::GetSingleton().DeferCell(cell);
				DistantGrass::ClearCellAddGrassTask(cell, abort);
				return;
			}

			patchCreation.RescanCliffSurfaces(fromCache);
			patchCreation.CollectShapeSnapshots(fromCache);
		}
		if (*abort) {
			DistantGrass::ClearCellAddGrassTask(cell, abort);
			return;
		}

		RE::BSSpinLockGuard grassLock(cell->grassCreateLock);

		if (!cliffsLater && !patchCreation.PrepareCell(manager, fromCache)) {
			PhysicsRaycast::GetSingleton().DeferCell(cell);
			DistantGrass::ClearCellAddGrassTask(cell);
			return;
		}

		patchCreation.PlaceGrass(manager, fromCache, [&] {
			if (!cacheLoaded)
				add(manager, cell, abort);
		});

		if (cliffsLater && !*abort)
			PhysicsRaycast::GetSingleton().DeferCell(cell);
	}

	GrassPatchCreation::GrassPatchCreation(RE::TESObjectCELL* a_cell, bool* a_abort) :
		previous(current), cell(a_cell), abort(a_abort)
	{
		current = nullptr;
		if (!cell || !enabled)
			return;

		if ((Config::RayCast || Config::GrassCliffs) && (cell->IsAttached() || CollisionGrid::Find(*cell)))
			settings = Plugin::GetRaycastSettings();

		workerCount = Config::ThreadedGrassPlacement ? static_cast<unsigned int>(std::max(1, oneapi::tbb::info::default_concurrency())) : 1;
		scale = Config::GlobalGrassScale > 0.0001 ? Config::GlobalGrassScale : 1.0;
		current = this;
	}

	GrassPatchCreation::~GrassPatchCreation()
	{
		CancelWork();
		current = previous;
	}

	std::uint32_t GrassPatchCreation::CreatePatch(RE::BGSGrassManager* manager, RE::CreateGrassParams* params, RE::BSMultiStreamInstanceTriShape* shape)
	{
		// The engine has consumed the previous patch
		ReleaseNativePlacement();

		if (!current && enabled && params->land && params->land->parentCell) {
			bool abort = false;
			GrassPatchCreation patchCreation(params->land->parentCell, &abort);
			const auto count = CreatePatch(manager, params, shape);
			patchCreation.Flush();
			return count;
		}

		if (current) {
			try {
				if (current->Queue(manager, *params, shape))
					return 0;
			} catch (const std::bad_alloc&) {
				logger::warn("Unable to allocate private grass placement buffers; using engine placement.");
			}

			current->Flush();
		}

		nativeMutex.lock();
		holdsNative = true;

		return RE::CreateGrassPatch(manager, params);
	}

	void GrassPatchCreation::FinishInstances(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& instances)
	{
		if (current)
			current->Flush();

		ReleaseNativePlacement();
		shape->DoneAddingInstances(instances);
	}

	bool GrassPatchCreation::UsesCache(RE::TESObjectCELL& cell)
	{
		if (!globals::AllowLoadGrass())
			return false;

		if (DistantGrass::gridState.cacheIndex.Contains(cell))
			return true;

		if (!Config::UseGrassCache || !Config::loadFromBSA)
			return false;

		const auto* world = cell.GetRuntimeData().worldSpace;
		const auto* coordinates = cell.GetCoordinates();

		return world && coordinates &&
		       RE::BSResourceNiBinaryStream(GidFileCache::CellFileName(world->editorID.c_str(), coordinates->cellX, coordinates->cellY)).good();
	}

	bool GrassPatchCreation::WritesCache()
	{
		const auto* manager = RE::BGSGrassManager::GetSingleton();
		return Config::GeneratingCache || (manager && manager->generateGrassDataFiles);
	}

	bool GrassPatchCreation::NeedsCollision(const RE::BGSGrassManager* manager, bool fromCache)
	{
		return enabled && !Config::OnlyLoadFromCache && !manager->generateGrassDataFiles && (Config::GrassCliffs || (!fromCache && Config::RayCast));
	}

	bool GrassPatchCreation::AddsCachedCliffs(const RE::BGSGrassManager* manager, bool fromCache)
	{
		return fromCache && Config::GrassCliffs && !WritesCache() && NeedsCollision(manager, fromCache);
	}

	bool GrassPatchCreation::CanPrepareCell(const RE::BGSGrassManager* manager, RE::TESObjectCELL& cell, bool fromCache)
	{
		if (cell.IsInteriorCell() || !NeedsCollision(manager, fromCache))
			return true;

		const auto settings = Plugin::GetRaycastSettings();
		return settings && (!settings->Valid || PhysicsRaycast::GetSingleton().CanFilterCell(cell));
	}

	bool GrassPatchCreation::CollisionReady(const RE::BGSGrassManager* manager, bool fromCache) const
	{
		if (fromCache && cliffSurfaces && cliffSurfaces->Complete() && cliffSurfaces->Areas().empty())
			return true;

		return CanPrepareCell(manager, *cell, fromCache);
	}

	bool GrassPatchCreation::PrepareCell(const RE::BGSGrassManager* manager, bool fromCache)
	{
		if (fromCache && cliffSurfaces && cliffSurfaces->Complete() && cliffSurfaces->Areas().empty())
			return true;

		if (!CanPrepareCell(manager, *cell, fromCache))
			return false;

		// Retry cliff collection if collision became available after construction
		if (!settings && NeedsCollision(manager, fromCache)) {
			settings = Plugin::GetRaycastSettings();
			if (Config::GrassCliffs && !Config::GeneratingCache && settings && settings->Valid)
				return false;
		}
		return true;
	}

	RE::BSTArray<RE::CellGrassData*>* GrassPatchCreation::BeginCell(RE::ExtraDataList* extraList, bool create, BeginCellFunc begin)
	{
		auto* handles = begin(extraList, create);
		if (current && current->smoothReady && handles && handles->empty()) {
			bool built = false;
			try {
				built = current->GenerateSmoothCell();
			} catch (const std::bad_alloc&) {
				built = false;
			}

			if (built) {
				current->smoothCompleted = true;
			} else {
				// Stop workers before removing partial groups
				current->CancelWork();
				current->placementManager->RemoveCellGrass(current->cell);
				handles = begin(extraList, create);
				logger::warn("Unable to build smooth grass; removed partial groups and restored patch placement.");
			}
		}

		// Place cliff grass before the engine writes the cache
		if (handles && current && current->cliffSurfaces && extraList == &current->cell->extraList)
			current->AddCliffGrass(current->placementManager, false);

		return handles;
	}

	std::uint32_t GrassPatchCreation::SelectGrass(RE::TESObjectLAND* land, std::uint32_t quadrant, std::uint32_t vertex, RE::GrassParam* params, std::uint32_t capacity, SelectGrassFunc select)
	{
		if (current && current->smoothCompleted)
			return 0;

		// Native selection dereferences the land data without a null check
		if (!land || !land->loadedData)
			return 0;
		
		return select(land, quadrant, vertex, params, capacity);
	}

	// AE 1.7.99+ inserts a density multiplier that shifts the water and slope members
	void GrassPatchCreation::ApplyRuntimeParams(Patch& patch, const RE::CreateGrassParams& params)
	{
		patch.densityMultiplier = 1.0f;

		auto runtimeParams = params;
		if (const auto* multiplier = runtimeParams.GetDensityMultiplier()) {
			patch.densityMultiplier = *multiplier;
			patch.params.distanceFromWaterLevel = runtimeParams.GetDistanceFromWaterLevel();
			patch.params.underwaterState = runtimeParams.GetUnderwaterState();
			patch.params.waterHeight = runtimeParams.GetWaterHeight();
			patch.params.minSlopeDegrees = runtimeParams.GetMinSlopeDegrees();
			patch.params.maxSlopeDegrees = runtimeParams.GetMaxSlopeDegrees();
		}

		if (!std::isfinite(patch.densityMultiplier) || patch.densityMultiplier < 0.0f)
			patch.densityMultiplier = 0.0f;
	}

	bool GrassPatchCreation::Queue(RE::BGSGrassManager* manager, const RE::CreateGrassParams& params, RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t cellSide, std::uint32_t first, std::uint32_t end, const RE::NiPoint2* origin, std::uint32_t densityPass)
	{
		if (!shape || !params.land || params.land->parentCell != cell)
			return false;

		const auto* minimumSize = globals::settings::minGrassSize;
		if (!minimumSize)
			return false;

		const auto minimumSpacing = minimumSize->GetInteger();
		if (shape->GetMultiStreamTrishapeRuntimeData().instanceSize != InstanceHalfwords || minimumSpacing <= 0)
			return false;

		// Smooth cells pass a grid slice, while engine patches derive grid size from spacing
		const bool cellSlice = cellSide != 0;
		const auto& grass = *params.grassParam;
		const bool validRange = std::isfinite(grass.positionRange) && (cellSlice ? grass.positionRange >= 0.0f : grass.positionRange > 0.0f);
		if (!validRange)
			return false;

		const float engineHalfWidth = static_cast<float>(manager->grassPatchSize);
		const float halfWidth = cellSlice ? engineHalfWidth : PatchHalfWidth(manager, grass.grassFormID);
		const float patchWidth = halfWidth * 2.0f;
		const float sideCount = cellSlice ? static_cast<float>(cellSide) : std::min(patchWidth / grass.positionRange, patchWidth / static_cast<float>(minimumSpacing));

		if (halfWidth != engineHalfWidth && sideCount < 1.0f)
			return true;

		if (!std::isfinite(sideCount) || sideCount < 1.0f || sideCount > 65535.0f)
			return false;

		const auto candidatesPerSide = cellSlice ? cellSide : static_cast<std::uint32_t>(sideCount);
		const auto candidates = cellSlice ? std::size_t(end - first) : static_cast<std::size_t>(candidatesPerSide) * candidatesPerSide;

		auto& patch = NextPatch(candidates);
		patch.cliff = nullptr;
		patch.shape = shape;
		patch.params = params;
		patch.grass = grass;
		patch.start = *params.grassPatchStart;
		if (halfWidth != engineHalfWidth) {
			// The engine starts the patch half its width away from the terrain sample
			const float inset = engineHalfWidth - halfWidth;
			patch.start.x += inset;
			patch.start.y += inset;
		}
		patch.origin = origin ? *origin : RE::NiPoint2{ OriginCoordinate(params.CellX), OriginCoordinate(params.CellY) };
		ApplyRuntimeParams(patch, params);
		patch.densityPass = densityPass;

		patch.sideCount = candidatesPerSide;
		patch.firstCandidate = cellSlice ? first : 0;
		patch.endCandidate = cellSlice ? end : candidatesPerSide * candidatesPerSide;
		patch.width = cellSlice ? CellSize : patchWidth;
		patch.halfSpacing = (1.0f / static_cast<float>(patch.sideCount)) * patch.width * 0.5f;

		std::transform(params.grassDensityPcts, params.grassDensityPcts + patch.density.size(), patch.density.begin(), [](float density) {
			return std::isfinite(density) && density > 0.0f ? density : 0.0f;
		});
		patch.densityField = Config::SmoothGrassPlacement ? DensityField(params.land, patch.grass.grassFormID) : nullptr;
		std::tie(patch.minSlope, patch.maxSlope) = SlopeLimits(patch.params.minSlopeDegrees, patch.params.maxSlopeDegrees);

		// Seeds must not depend on scheduling
		patch.seed = CellSeed(params.CellX, params.CellY) ^ patch.grass.grassFormID ^ (densityPass * 0x9E3779B9u);
		patch.seed ^= std::rotl(std::bit_cast<std::uint32_t>(patch.start.x), 11) ^ std::rotl(std::bit_cast<std::uint32_t>(patch.start.y), 23);

		Publish(patch, candidates);
		return true;
	}

	GrassPatchCreation::Patch& GrassPatchCreation::NextPatch(std::size_t candidates)
	{
		if (patchCount && (patchCount == patches.size() || candidateCount + candidates > MaxBatchCandidates))
			Flush();

		return patches[patchCount];
	}

	void GrassPatchCreation::Publish(Patch& patch, std::size_t candidates)
	{
		patch.instances.resize(candidates * InstanceHalfwords);
		if (settings)
			patch.candidates.resize(candidates);
		patch.created = 0;
		patch.needsWorldLookup = false;

		candidateCount += candidates;
		++patchCount;
		publishedPatches.store(patchCount, std::memory_order_release);

		if (!*abort && candidateCount >= DispatchCandidates && workerCount > 1)
			Dispatch();
	}

	void GrassPatchCreation::Dispatch()
	{
		if (activeCallbacks.load(std::memory_order_relaxed) >= workerCount - 1)
			return;

		try {
			if (!work)
				work = std::make_unique<Work>(workerCount);

			activeCallbacks.fetch_add(1, std::memory_order_relaxed);
			try {
				work->shared.arena.enqueue(work->tasks.defer([this] {
					Run();
					activeCallbacks.fetch_sub(1, std::memory_order_release);
				}));
			} catch (const std::bad_alloc&) {
				activeCallbacks.fetch_sub(1, std::memory_order_relaxed);
				throw;
			}

		} catch (const std::bad_alloc&) {
			workerCount = 1;
			logger::warn("Unable to schedule grass placement work; continuing on the engine worker.");
		}
	}

	void GrassPatchCreation::LimitParallelism(bool limit)
	{
		if (limit == parallelismControl.has_value())
			return;
		if (limit) {
			const auto processors = static_cast<std::size_t>(std::max(1, oneapi::tbb::info::default_concurrency()));
			const std::size_t reservedForGame = processors <= 8 ? 1 : 2;
			parallelismControl.emplace(oneapi::tbb::global_control::max_allowed_parallelism, processors > reservedForGame ? processors - reservedForGame : 1);
		} else {
			parallelismControl.reset();
		}
	}

	GrassPatchCreation::BackgroundPriority::BackgroundPriority(oneapi::tbb::task_arena& arena) :
		task_scheduler_observer(arena)
	{
		observe(true);
	}

	GrassPatchCreation::BackgroundPriority::~BackgroundPriority()
	{
		observe(false);
	}

	void GrassPatchCreation::BackgroundPriority::on_scheduler_entry(bool worker)
	{
		if (worker && depth++ == 0) {
			previousPriority = GetThreadPriority(GetCurrentThread());
			if (previousPriority != THREAD_PRIORITY_ERROR_RETURN)
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		}
	}

	void GrassPatchCreation::BackgroundPriority::on_scheduler_exit(bool worker)
	{
		if (worker && --depth == 0 && previousPriority != THREAD_PRIORITY_ERROR_RETURN)
			SetThreadPriority(GetCurrentThread(), previousPriority);
	}

	GrassPatchCreation::SharedArena::SharedArena(unsigned int concurrency) :
		arena(static_cast<int>(concurrency))
	{
		arena.initialize();
	}

	GrassPatchCreation::SharedArena& GrassPatchCreation::GetSharedArena(unsigned int concurrency)
	{
		static SharedArena shared(concurrency);
		return shared;
	}

	GrassPatchCreation::Work::Work(unsigned int concurrency) :
		shared(GetSharedArena(concurrency))
	{
	}

	void GrassPatchCreation::Run() noexcept
	{
		auto index = nextPatch.load(std::memory_order_relaxed);
		while (index < publishedPatches.load(std::memory_order_acquire)) {
			if (nextPatch.compare_exchange_weak(index, index + 1, std::memory_order_relaxed)) {
				Generate(patches[index]);
				index = nextPatch.load(std::memory_order_relaxed);
			}
		}
	}

	void GrassPatchCreation::Flush()
	{
		if (patchCount == 0)
			return;

		if (!*abort)
			Run();

		// Finish workers before releasing patch storage and locks
		if (work) {
			if (*abort)
				work->tasks.cancel();

			work->shared.arena.execute([&] { work->tasks.wait(); });
		}

		if (!*abort) {
			// World lookups stay on the calling thread
			for (std::size_t i = 0; i < patchCount; ++i) {
				if (patches[i].needsWorldLookup)
					Generate(patches[i], true);
			}

			CommitPatches();
		}

		ResetBatch();
	}

	void GrassPatchCreation::CommitPatches()
	{
		if (settings)
			FilterPatches();

		for (std::size_t i = 0; i < patchCount && !*abort; ++i) {
			if (patches[i].created) {
				Commit(patches[i]);
				committedBlades += patches[i].created;
			}
		}
	}

	void GrassPatchCreation::CancelWork()
	{
		if (work) {
			work->tasks.cancel();
			work->shared.arena.execute([&] { work->tasks.wait(); });
			work.reset();
		}
		ResetBatch();
	}

	void GrassPatchCreation::ResetBatch()
	{
		patchCount = 0;
		candidateCount = 0;
		publishedPatches.store(0, std::memory_order_relaxed);
		nextPatch.store(0, std::memory_order_relaxed);
		activeCallbacks.store(0, std::memory_order_relaxed);
	}

	void GrassPatchCreation::Commit(Patch& patch)
	{
		auto& runtime = patch.shape->GetMultiStreamTrishapeRuntimeData();
		const auto capacity = (InstanceBufferBytes - 1) / (HalfwordBytes * runtime.instanceSize);
		std::uint32_t written = 0;

		while (written < patch.created) {
			if (runtime.instanceCount >= capacity) {
				auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>();
				if (!data)
					return;

				const auto handle = std::ranges::find_if(data->grassHandles, [&](const auto* entry) { return entry && entry->triShape.get() == patch.shape; });
				if (handle == data->grassHandles.end())
					return;

				patch.shape->DoneAddingInstances((*handle)->instanceGroupIndicies);
				patch.shape->BeginAddingInstances(runtime.instanceSize);
			}

			const auto count = std::min(patch.created - written, capacity - runtime.instanceCount);
			patch.shape->AddInstances(count, patch.instances[static_cast<std::size_t>(written) * InstanceHalfwords]);
			written += count;
		}
	}

	std::uint32_t GrassPatchCreation::SlopeIndex(std::uint32_t degrees)
	{
		const float angle = static_cast<float>(std::min(degrees, 90u));
		return static_cast<std::uint32_t>(REL::Module::IsAE() ? angle * 1.4222221374511719f : (angle * 0.017453292f) * 81.487328f) & 511u;
	}

	std::pair<float, float> GrassPatchCreation::SlopeLimits(std::uint32_t minDegrees, std::uint32_t maxDegrees)
	{
		const auto* table = RE::GrassSlopeTable();
		return { table[SlopeIndex(maxDegrees)], table[SlopeIndex(minDegrees)] };
	}

	float GrassPatchCreation::OriginCoordinate(int cell) noexcept
	{
		// Match engine truncation toward zero
		return static_cast<float>(CellsPerOrigin * (cell / CellsPerOrigin)) * CellSize;
	}

	float GrassPatchCreation::Shade(const RE::NiColorA& color, float roll, float colorRange) noexcept
	{
		const float luminance = (color.red * 0.31f + color.green * 0.37f) + color.blue * 0.31999999f;
		const float shade = luminance * (((roll * 0.5f) * (colorRange * 0.5f)) + (1.0f - colorRange));
		return shade >= 1.0f ? 0.99000001f : std::max(0.0f, shade);
	}

	bool GrassPatchCreation::AcceptWater(const RE::CreateGrassParams& params, float height) const
	{
		const float lower = params.waterHeight - params.distanceFromWaterLevel;
		const float upper = params.waterHeight + params.distanceFromWaterLevel;
		switch (params.underwaterState) {
		case 0:
			return height >= lower;
		case 1:
			return height >= params.waterHeight && height <= upper;
		case 2:
			return height <= lower;
		case 3:
			return height <= params.waterHeight && height >= lower;
		case 4:
			return height >= upper || height <= lower;
		case 5:
			return height >= lower && height <= upper;
		default:
			return true;
		}
	}

	float GrassPatchCreation::SampleDensity(const Patch& patch, const RE::NiPoint3& position) noexcept
	{
		if (patch.densityField) {
			const float cellX = static_cast<float>(patch.params.CellX) * CellSize;
			const float cellY = static_cast<float>(patch.params.CellY) * CellSize;
			return patch.densityField->Sample(position.x - cellX, position.y - cellY);
		}

		const float halfPatchWidth = patch.halfSpacing * static_cast<float>(patch.sideCount);
		const float densityX = std::clamp((position.x - patch.start.x) / halfPatchWidth, 0.0f, 2.0f);
		const float densityY = std::clamp((position.y - patch.start.y) / halfPatchWidth, 0.0f, 2.0f);
		const int column = std::min(static_cast<int>(densityX), 1);
		const int row = std::min(static_cast<int>(densityY), 1);
		const int index = row * 3 + column;
		const float blendX = densityX - static_cast<float>(column);
		const float blendY = densityY - static_cast<float>(row);
		const auto& density = patch.density;

		return std::lerp(std::lerp(density[index], density[index + 1], blendX),
			std::lerp(density[index + 3], density[index + 4], blendX), blendY);
	}

	std::uint32_t GrassPatchCreation::NativeDensityThreshold(const Patch& patch, float column, float row, float reciprocalSide) noexcept
	{
		// The engine samples density on a 3-by-3 grid spanning the patch
		const float densityX = (column * 2.0f) * reciprocalSide;
		const float densityY = (row * 2.0f) * reciprocalSide;
		const auto index = static_cast<std::size_t>(densityX) + 3 * static_cast<std::size_t>(densityY);
		const float blendX = densityX - static_cast<float>(static_cast<int>(densityX));
		const float blendY = densityY - static_cast<float>(static_cast<int>(densityY));
		const auto& density = patch.density;

		// Keep the engine's arithmetic order for its integer density roll
		const float lower = blendX * density[index + 1] + (1.0f - blendX) * density[index];
		const float upper = (1.0f - blendX) * density[index + 3] + blendX * density[index + 4];
		const float densityAtCenter = (lower * (1.0f - blendY) + upper * blendY) * 32768.0f;
		const float threshold = patch.densityMultiplier * densityAtCenter;
		return threshold > 0.0f ? static_cast<std::uint32_t>(std::min(threshold, 32768.0f)) : 0u;
	}

	void GrassPatchCreation::Generate(Patch& patch, bool allowWorldLookup) const noexcept
	{
		using namespace DirectX::PackedVector;

		if (patch.cliff) {
			GenerateCliff(patch);
			return;
		}

		if (!allowWorldLookup) {
			patch.created = 0;
			patch.resumeIndex = static_cast<std::uint32_t>(patch.firstCandidate);
			patch.resumeRandomDraws = 0;
		}

		patch.needsWorldLookup = false;

		// Engine placement shares one random stream
		const bool stablePlacement = Config::SmoothGrassPlacement;
		std::optional<Random> engineRandom;

		if (!stablePlacement) {
			engineRandom.emplace(patch.seed);
			for (std::uint64_t i = 0; i < patch.resumeRandomDraws; ++i)
				engineRandom->Next();
		}

		const auto& params = patch.params;
		const auto& grass = patch.grass;
		const float reciprocal = 1.0f / static_cast<float>(patch.sideCount);
		const float originX = patch.origin.x;
		const float originY = patch.origin.y;

		// No roll at or above this passes the density check anywhere in the patch
		float rollLimit = std::numeric_limits<float>::quiet_NaN();
		if (stablePlacement && patch.densityMultiplier >= 0.0f) {
			float maxCoverage;
			
			if (patch.densityField) {
				const float jitterSlack = std::abs(patch.halfSpacing) + 1.0f;
				const float span = 2.0f * std::abs(patch.halfSpacing) * static_cast<float>(patch.sideCount);
				
				const float cellX = static_cast<float>(params.CellX) * CellSize;
				const float cellY = static_cast<float>(params.CellY) * CellSize;
				
				maxCoverage = patch.densityField->MaxIn(patch.start.x - jitterSlack - cellX, patch.start.y - jitterSlack - cellY,
					patch.start.x + span + jitterSlack - cellX, patch.start.y + span + jitterSlack - cellY);
			} else {
				const auto isNan = [](float value) { return std::isnan(value); };
				maxCoverage = std::ranges::any_of(patch.density, isNan) ? std::numeric_limits<float>::quiet_NaN() : std::ranges::max(patch.density);
			}

			rollLimit = std::clamp(maxCoverage * patch.densityMultiplier - static_cast<float>(patch.densityPass), 0.0f, 1.0f) * 32768.0f;
		}

		// Grid line k relative to the origin, shared exactly by neighboring squares
		const auto gridLine = [&](float start, float origin, std::uint32_t k) {
			return (start - origin) + patch.width * static_cast<float>(k) / static_cast<float>(patch.sideCount);
		};

		// Keep half-float positions inside their candidate square to prevent stacked blades
		const auto storedPosition = [&](float x, float y, std::uint32_t gridX, std::uint32_t gridY) -> std::optional<RE::NiPoint2> {
			if (!stablePlacement)
				return RE::NiPoint2{ StoredCoordinate(x - originX), StoredCoordinate(y - originY) };

			const auto storedX = StoredCoordinateWithin(x - originX, gridLine(patch.start.x, originX, gridX), gridLine(patch.start.x, originX, gridX + 1));
			const auto storedY = StoredCoordinateWithin(y - originY, gridLine(patch.start.y, originY, gridY), gridLine(patch.start.y, originY, gridY + 1));
			if (!storedX || !storedY)
				return std::nullopt;

			return RE::NiPoint2{ *storedX, *storedY };
		};

		const auto store = [&](const Candidate& candidate) {
			if (settings)
				patch.candidates[patch.created] = candidate;
			else
				Encode(candidate, grass.fitsToSlope, patch.instances.data() + static_cast<std::size_t>(patch.created) * InstanceHalfwords);

			++patch.created;
		};

		for (auto candidateIndex = patch.resumeIndex; candidateIndex < patch.endCandidate; ++candidateIndex) {
			const auto gridX = candidateIndex / patch.sideCount;
			const auto gridY = candidateIndex % patch.sideCount;
			const float column = static_cast<float>(gridX) + 0.5f;
			const float row = static_cast<float>(gridY) + 0.5f;
			const auto chance = stablePlacement ? 0u : NativeDensityThreshold(patch, column, row, reciprocal);

			// Keep the engine's draw order: roll, jitter x, jitter y, shade, orientation, variation
			// False defers terrain lookup to the caller
			const auto processCandidate = [&](auto& random) {
				if (!stablePlacement && !chance)
					return true;

				const auto roll = random.Next() & 0x7FFFu;
				if (!stablePlacement && roll >= chance)
					return true;
				if (stablePlacement && static_cast<float>(roll) >= rollLimit)
					return true;

				// Jitter by up to half a grid square on each axis
				const float candidateX = patch.start.x + ((column * patch.halfSpacing) * 2.0f) + random.SignedFloat() * patch.halfSpacing;
				const float candidateY = patch.start.y + ((row * patch.halfSpacing) * 2.0f) + random.SignedFloat() * patch.halfSpacing;

				// Smooth density follows the jittered position before it is rounded for storage
				if (stablePlacement) {
					const float coverage = SampleDensity(patch, { candidateX, candidateY, 0.0f });
					const float probability = std::clamp(coverage * patch.densityMultiplier - static_cast<float>(patch.densityPass), 0.0f, 1.0f);
					if (static_cast<float>(roll) >= probability * 32768.0f)
						return true;
				}

				// Query terrain at the stored position
				const auto stored = storedPosition(candidateX, candidateY, gridX, gridY);
				if (!stored)
					return true;

				const RE::NiPoint3 position{ originX + stored->x, originY + stored->y, 0.0f };
				TerrainSample terrain;
				if (!SampleLoadedLand(params.land, position, terrain)) {
					if (!allowWorldLookup)
						return false;
					if (!SampleWorldLand(position, terrain))
						return true;
				}

				if (!AcceptWater(params, terrain.height) || terrain.normal.z < patch.minSlope || terrain.normal.z > patch.maxSlope)
					return true;

				const float shade = Shade(terrain.color, random.SignedFloat(), grass.colorRange);
				const float orientation = random.SignedFloat();
				const float variation = random.SignedFloat() * grass.heightRange;
				store({ { position.x, position.y, terrain.height }, *stored, terrain.normal, shade, orientation, variation });
				return true;
			};

			const auto drawsBeforeCandidate = engineRandom ? engineRandom->DrawCount() : 0u;
			bool completed;
			if (stablePlacement) {
				StableRandom random((static_cast<std::uint64_t>(patch.seed) << 32) | candidateIndex);
				completed = processCandidate(random);
			} else {
				completed = processCandidate(*engineRandom);
			}

			if (!completed) {
				patch.needsWorldLookup = true;
				patch.resumeIndex = candidateIndex;
				patch.resumeRandomDraws = drawsBeforeCandidate;
				return;
			}
		}
	}

	// Loaded-cell grid access must stay on the caller
	void GrassPatchCreation::MarkBlockedTextures(Patch& patch) const
	{
		for (std::uint32_t i = 0; i < patch.created; ++i) {
			auto& candidate = patch.candidates[i];
			const auto& position = candidate.position;
			candidate.onBlockedTexture = !settings->IsExempt(patch.params.land, position.x, position.y, position.z, &patch.grass) && settings->OnBlockedTexture(patch.params.land, position.x, position.y, position.z);
		}
	}

	void GrassPatchCreation::FilterPatches()
	{
		if (Config::RayCast && settings->Textures) {
			for (std::size_t i = 0; i < patchCount; ++i)
				MarkBlockedTextures(patches[i]);
		}

		std::array<bool, std::tuple_size_v<decltype(patches)>> filtered{};

		if (work && patchCount > 1) {
			const auto caller = std::this_thread::get_id();
			std::atomic<std::uint32_t> unavailable{ 0 };

			oneapi::tbb::task_group_context context{ oneapi::tbb::task_group_context::isolated };
			work->shared.arena.execute([&] {
				oneapi::tbb::parallel_for(
					std::size_t{ 0 }, patchCount, [&](std::size_t i) {
						if (*abort || ((Config::RayCast || patches[i].cliff) && !PhysicsRaycast::EnsureThreadMemory()))
							return;

						const auto before = PhysicsRaycast::UnavailableQueries();
						Filter(patches[i]);
						if (std::this_thread::get_id() != caller)
							unavailable.fetch_add(PhysicsRaycast::UnavailableQueries() - before, std::memory_order_relaxed);
						filtered[i] = true;
					},
					context);
			});

			PhysicsRaycast::AddUnavailableQueries(unavailable.load(std::memory_order_relaxed));
		}

		for (std::size_t i = 0; i < patchCount && !*abort; ++i) {
			if (!filtered[i])
				Filter(patches[i]);
		}
	}

	void GrassPatchCreation::Filter(Patch& patch)
	{
		const bool onCliff = patch.cliff != nullptr;
		auto* land = patch.params.land;
		auto* collisionCell = onCliff ? cell : land ? land->GetSaveParentCell() : nullptr;
		std::uint32_t accepted = 0;
		for (std::uint32_t i = 0; i < patch.created && !*abort; ++i) {
			const auto& candidate = patch.candidates[i];
			if (candidate.onBlockedTexture)
				continue;

			bool canPlace = true;
			if (Config::RayCast || onCliff) {
				try {
					canPlace = settings->CanPlaceGrass(collisionCell, candidate.position.x, candidate.position.y, candidate.position.z, &patch.grass, onCliff, candidate.normal.z);
				} catch (const std::bad_alloc&) {
					PhysicsRaycast::GetSingleton().ReportAllocationFailure();
				}
			}

			if (!canPlace)
				continue;

			auto* output = patch.instances.data() + static_cast<std::size_t>(accepted++) * InstanceHalfwords;
			Encode(candidate, patch.grass.fitsToSlope, output);
		}

		patch.created = accepted;
	}

	RE::NiPoint3 GrassPatchCreation::SlopeTangent(const RE::NiPoint3& normal) const
	{
		RE::NiPoint3 tangent;
		if (std::abs(normal.x) <= std::abs(normal.y) && std::abs(normal.x) <= std::abs(normal.z))
			tangent = { 0.0f, -normal.z, normal.y };
		else if (std::abs(normal.y) <= std::abs(normal.x) && std::abs(normal.y) <= std::abs(normal.z))
			tangent = { -normal.z, 0.0f, normal.x };
		else
			tangent = { -normal.y, normal.x, 0.0f };

		const float length = std::sqrt((tangent.y * tangent.y + tangent.x * tangent.x) + tangent.z * tangent.z);
		if (length > 0.000001f)
			tangent *= 1.0f / length;
		else
			tangent = { 0.0f, 0.0f, 0.0f };

		return tangent;
	}

	void GrassPatchCreation::Encode(const Candidate& candidate, bool fitsToSlope, std::uint16_t* instance) const noexcept
	{
		using namespace DirectX::PackedVector;

		const float cosine = candidate.orientation;
		const auto& normal = candidate.normal;
		const float sine = std::sqrt(std::max(0.0f, 1.0f - cosine * cosine));
		std::array<float, 9> rotation{ cosine, -sine, 0.0f, sine, cosine, 0.0f, 0.0f, 0.0f, 1.0f };

		if (fitsToSlope) {
			const auto tangent = SlopeTangent(normal);

			const std::array<float, 9> basis{
				tangent.y * normal.z - normal.y * tangent.z, tangent.x, normal.x,
				normal.x * tangent.z - tangent.x * normal.z, tangent.y, normal.y,
				normal.y * tangent.x - normal.x * tangent.y, tangent.z, normal.z
			};
			const auto upright = rotation;
			for (std::size_t i = 0; i < 3; ++i) {
				for (std::size_t j = 0; j < 3; ++j)
					rotation[i * 3 + j] = (basis[i * 3] * upright[j] + basis[i * 3 + 1] * upright[j + 3]) + basis[i * 3 + 2] * upright[j + 6];
			}
		}

		instance[0] = XMConvertFloatToHalf(candidate.localPosition.x);
		instance[1] = XMConvertFloatToHalf(candidate.localPosition.y);
		instance[2] = XMConvertFloatToHalf(candidate.position.z);
		instance[3] = XMConvertFloatToHalf(candidate.shade);

		constexpr std::array<std::size_t, 9> order{ 0, 1, 2, 7, 3, 4, 5, 8, 6 };
		for (std::size_t i = 0; i < order.size(); ++i)
			instance[4 + i] = XMConvertFloatToHalf(rotation[order[i]]);

		const float variation = candidate.variation;
		const float scaled = scale == 1.0 ? variation : static_cast<float>(static_cast<double>(variation + 1.0f) * scale) - 1.0f;
		instance[13] = XMConvertFloatToHalf(scaled);
		instance[14] = 0;
		instance[15] = 0;
	}
}
