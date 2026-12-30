#include "GrassControl/DistantGrass.h"

#include "GrassControl/AddCellGrassTask.h"
#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/CollisionGrid.h"
#include "GrassControl/Config.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"
#include "GrassControl/GrassCellCreation.h"
#include "GrassControl/GrassPatchCreation.h"
#include "GrassControl/PhysicsRaycast.h"
#include "GrassControl/Util.h"

namespace GrassControl::DistantGrass
{
	bool GrassCacheIndex::Contains(std::string_view world, int x, int y)
	{
		if (world.empty())
			return false;

		std::call_once(scanned, [this] { Scan(); });

		std::shared_lock lock(mutex);
		const auto it = worlds.find(Util::StringHelpers::ToLower(world));

		return it != worlds.end() && it->second.contains(Util::PackCellCoords(x, y));
	}

	bool GrassCacheIndex::Contains(RE::TESObjectCELL& cell)
	{
		const auto* world = cell.GetRuntimeData().worldSpace;
		const auto* coordinates = cell.GetCoordinates();
		return world && coordinates && Contains(world->editorID.c_str(), coordinates->cellX, coordinates->cellY);
	}

	bool GrassCacheIndex::Empty()
	{
		std::call_once(scanned, [this] { Scan(); });

		std::shared_lock lock(mutex);
		return worlds.empty();
	}

	void GrassCacheIndex::Insert(std::string_view world, int x, int y)
	{
		std::unique_lock lock(mutex);
		worlds[Util::StringHelpers::ToLower(world)].insert(Util::PackCellCoords(x, y));
	}

	void GrassCacheIndex::AddFile(std::string name)
	{
		constexpr std::string_view extension = ".cgid";
		if (name.size() <= extension.size() || !name.ends_with(extension))
			return;

		name.resize(name.size() - extension.size());
		const auto ySplit = name.rfind('y');
		if (ySplit == std::string::npos || ySplit == 0)
			return;

		const auto xSplit = name.rfind('x', ySplit - 1);
		if (xSplit == std::string::npos || xSplit == 0)
			return;

		int x = 0;
		int y = 0;

		const char* xEnd = name.data() + ySplit;
		const char* yEnd = name.data() + name.size();
		const auto parsedX = std::from_chars(name.data() + xSplit + 1, xEnd, x);
		const auto parsedY = std::from_chars(name.data() + ySplit + 1, yEnd, y);

		if (parsedX.ec != std::errc{} || parsedX.ptr != xEnd || parsedY.ec != std::errc{} || parsedY.ptr != yEnd ||
			x < INT16_MIN || x > INT16_MAX || y < INT16_MIN || y > INT16_MAX)
			return;

		worlds[name.substr(0, xSplit)].insert(Util::PackCellCoords(x, y));
	}

	void GrassCacheIndex::Scan()
	{
		const auto started = std::chrono::steady_clock::now();
		std::unique_lock lock(mutex);
		std::size_t files = 0;
		std::error_code error;
		for (std::filesystem::directory_iterator it(Util::Files::GamePath("Data/Grass"), error), end; !error && it != end; it.increment(error)) {
			if (it->is_regular_file(error)) {
				AddFile(Util::StringHelpers::ToLower(it->path().filename().string()));
				++files;
			}
		}

		logger::info("Indexed {} grass cache files for {} worldspaces in {:.1f} ms", files, worlds.size(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
	}

	bool IsDistantCell(int centerX, int centerY, int x, int y, int activeRadius, int grassRadius)
	{
		const int distance = std::max(std::abs(x - centerX), std::abs(y - centerY));
		return distance > activeRadius && distance <= grassRadius;
	}

	CellInfo::CellInfo(const int cellX, const int cellY) :
		x(cellX), y(cellY)
	{
	}

	bool CellInfo::AdvanceTerrain(TerrainLoad from, TerrainLoad to)
	{
		return terrainLoad.compare_exchange_strong(from, to);
	}

	CellInfoContainer::CellInfoContainer() :
		grid(GridSide * GridSide)
	{}

	std::shared_ptr<CellInfo> CellInfoContainer::GetFromGrid(int x, int y)
	{
		if (x < -GridHalf || y < -GridHalf || x > GridHalf || y > GridHalf)
			return {};

		std::scoped_lock lock(gridState.cellMapMutex);

		auto& cell = grid[(x + GridHalf) * GridSide + y + GridHalf];
		if (!cell)
			cell = std::make_shared<CellInfo>(x, y);

		return cell;
	}

	std::shared_ptr<CellInfo> CellInfoContainer::FindByCell(RE::TESObjectCELL* cell)
	{
		std::scoped_lock lock(gridState.cellMapMutex);

		const auto it = map.find(cell);
		return it != map.end() ? it->second : nullptr;
	}

	unsigned char CellInfoContainer::ClaimTerrainLoad(const int x, const int y)
	{
		// An engine request for the same coordinates must keep the full cell load
		return terrainRequest && terrainRequest->x == x && terrainRequest->y == y &&
		       terrainRequest->AdvanceTerrain(TerrainLoad::Queued, TerrainLoad::Claimed);
	}

	static float GetGrassFadeRange()
	{
		if (Config::OverwriteGrassFadeRange >= 0.0)
			return static_cast<float>(Config::OverwriteGrassFadeRange);

		return globals::settings::grassFadeRange ? globals::settings::grassFadeRange->GetFloat() : 0.0f;
	}

	int GetGrassGridRadius()
	{
		if (gridState.grassGridRadius >= 0)
			return gridState.grassGridRadius;

		float distance = static_cast<float>(Config::OverwriteGrassDistance);
		if (distance < 0.0f)
			distance = globals::settings::grassStartFadeDistance ? globals::settings::grassStartFadeDistance->GetFloat() : 0.0f;

		const float range = GetGrassFadeRange();
		const float cells = (std::max(0.0f, distance) + std::max(0.0f, range)) / 4096.0f;

		int radius = !std::isfinite(cells) || cells > MaxGrassGridRadius ? MaxGrassGridRadius + 1 : static_cast<int>(std::ceil(cells));
		switch (Config::DynDOLODGrassMode) {
		case 1:
			radius = globals::GridsToLoad() / 2;
			break;
		case 2:
			radius = (globals::settings::largeRefLODGridSize ? globals::settings::largeRefLODGridSize->GetInteger() : 9) / 2;
			break;
		default:
			break;
		}

		if (radius > MaxGrassGridRadius)
			logger::info("Calculated grass grid radius is {}; using {}. fGrassStartFadeDistance or fGrassFadeRange is probably very large.", radius, MaxGrassGridRadius);

		gridState.grassGridRadius = std::clamp(radius, 2, MaxGrassGridRadius);
		logger::info("ChosenGrassSettings: grid: {}, dist: {}, range: {}", gridState.grassGridRadius, distance, range);
		return gridState.grassGridRadius;
	}

	static constexpr std::uint32_t LandDataLoaded = 1 << 3;

	// Coordinate-created cells have no LAND form and load terrain through the worldspace
	static void LoadTerrain(RE::TESObjectCELL* cell)
	{
		auto* land = cell->GetLand();
		if (!land)
			return;

		if ((land->data.flags.underlying() & LandDataLoaded) != 0) {
			CliffSurfaces::CaptureTerrain(cell);
			return;
		}

		if (!land->GetFile(-1)) {
			land->data.flags.set(RE::OBJ_LAND::Flag::kVertexNormals_HeightMap, RE::OBJ_LAND::Flag::kVertexColors,
				RE::OBJ_LAND::Flag::kLayers, RE::OBJ_LAND::Flag::kMPCD);
		}

		land->LoadVertices(false, true);
		GrassPatchCreation::CaptureTerrain(cell);
	}

	// Leaves loading cell references to the engine to avoid crashing while intializing NPCs
	static RE::TESObjectCELL* LoadCellLand(RE::TESWorldSpace* world, int x, int y)
	{
		const auto started = std::chrono::steady_clock::now();
		RE::TESObjectCELL* cell = nullptr;
		{
			loadingLandOnly = true;
			const stl::scope_exit reset([] { loadingLandOnly = false; });
			cell = world->LoadCell(static_cast<std::int16_t>(x), static_cast<std::int16_t>(y));
		}
		
		if (!cell)
			cell = RE::CreateCellAt(RE::TESDataHandler::GetSingleton(), x, y, world);

		logger::debug("Distant cell ({}, {}) land loaded in {:.3f} ms", x, y, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		return cell;
	}

	bool LoadDistantCellNow(std::uintptr_t ws, int x, int y)
	{
		const auto info = gridState.cellGrid->GetFromGrid(x, y);
		if (!info || !info->AdvanceTerrain(TerrainLoad::Claimed, TerrainLoad::Loading))
			return true;

		const stl::scope_exit finish([&] {
			info->AdvanceTerrain(TerrainLoad::Loading, TerrainLoad::None);
			info->loadingTerrain = false;
		});

		auto* tes = RE::TES::GetSingleton();
		if (!ws || !tes || !gridState.streamingAllowed || !gridState.gridUpdatesEnabled || tes->interiorCell ||
			reinterpret_cast<std::uintptr_t>(tes->GetRuntimeData2().worldSpace) != ws)
			return true;

		const int radius = globals::GridsToLoad() / 2;
		const auto needsFullCell = [&](int centerX, int centerY) {
			return std::abs(static_cast<std::int64_t>(x) - centerX) <= radius &&
			       std::abs(static_cast<std::int64_t>(y) - centerY) <= radius;
		};

		// Coordinate-matched requests merge, so approaching cells must retain the full load
		if (needsFullCell(tes->currentGridX, tes->currentGridY) || needsFullCell(tes->currentQueuedX, tes->currentQueuedY))
			return false;

		auto* cell = LoadCellLand(reinterpret_cast<RE::TESWorldSpace*>(ws), x, y);
		if (!cell)
			return false;

		// A cached cell counts as loaded without terrain, which its cliffs still need
		const bool forCliffs = info->cliffTerrain == CliffTerrain::Requested;
		if (!forCliffs && IsValidLoadedCell(cell, false))
			CliffSurfaces::CaptureTerrain(cell);
		else if (cell)
			LoadTerrain(cell);
		if (forCliffs)
			info->cliffTerrain = CliffTerrain::Tried;

		bool queue = false;
		{
			std::scoped_lock lock(gridState.cellMapMutex);

			tes = RE::TES::GetSingleton();
			if (!tes)
				return true;

			auto* world = tes->GetRuntimeData2().worldSpace;
			if (!gridState.streamingAllowed || !gridState.gridUpdatesEnabled || tes->interiorCell || reinterpret_cast<std::uintptr_t>(world) != ws)
				return true;

			if (needsFullCell(tes->currentGridX, tes->currentGridY) || needsFullCell(tes->currentQueuedX, tes->currentQueuedY))
				return false;

			const auto wanted = GetWantState(*info, tes->currentGridX, tes->currentGridY, globals::GridsToLoad(), GetGrassGridRadius(), globals::AllowLoadGrass(), world->editorID.c_str());
			if (wanted != GrassState::None && info->have == GrassState::None && IsValidLoadedCell(cell, wanted == GrassState::Active))
				queue = PrepareGrassTask(info, cell, wanted);
		}

		if (queue)
			QueueGrassCreation(cell);

		return true;
	}

	bool ClearCellAddGrassTask(RE::TESObjectCELL* cell, const bool* taskAbort)
	{
		if (!cell)
			return false;

		RE::BSSpinLockGuard taskLock(cell->grassTaskLock);
		const auto task = GrassTasks::Get(cell);
		if (!task || (taskAbort && &task->GetRuntimeData().cancel != taskAbort))
			return false;

		task->GetRuntimeData().cancel = true;
		GrassTasks::Set(cell, nullptr);
		return true;
	}

	bool IsValidLoadedCell(RE::TESObjectCELL* cell, bool quickLoad)
	{
		if (!cell)
			return false;

		if (quickLoad)
			return true;

		if (globals::AllowLoadGrass() && gridState.cacheIndex.Contains(*cell))
			return true;

		const auto* land = cell->GetRuntimeData().cellLand;
		return land && land->loadedData;
	}

	RE::TESObjectCELL* GetCurrentWorldspaceCell(const RE::TES* tes, RE::TESWorldSpace* ws, int x, int y, bool quickLoad, bool allowLoadNow)
	{
		if (!RE::TESDataHandler::GetSingleton() || !ws)
			return nullptr;

		auto* cell = RE::GetLoadedCell(tes, x, y);
		if (IsValidLoadedCell(cell, quickLoad))
			return cell;
		if (!allowLoadNow)
			return nullptr;

		if (const auto info = gridState.cellGrid->GetFromGrid(x, y); info && info->AdvanceTerrain(TerrainLoad::Claimed, TerrainLoad::None))
			info->loadingTerrain = false;

		{
			RE::BSSpinLockGuard lock(const_cast<RE::TES*>(tes)->lock);
			cell = ws->LoadCell(static_cast<std::int16_t>(x), static_cast<std::int16_t>(y));
		}

		if (IsValidLoadedCell(cell, quickLoad))
			return cell;

		if (!cell)
			return nullptr;

		LoadTerrain(cell);
		return IsValidLoadedCell(cell, false) ? cell : nullptr;
	}

	GrassState GetWantState(const CellInfo& c, const int curX, const int curY, const int uGrid, const int grassRadius, const bool canLoadFromFile, std::string_view world)
	{
		const int diffX = std::abs(curX - c.x);
		const int diffY = std::abs(curY - c.y);
		if (diffX > grassRadius || diffY > grassRadius)
			return GrassState::None;

		const int uHalf = uGrid / 2;
		if (diffX <= uHalf && diffY <= uHalf)
			return GrassState::Active;

		// Distant cached cells may still need cliff grass once collision is available
		const bool needsCliffs = Config::GrassCliffs && !Config::OnlyLoadFromCache && !Config::Updating;
		return canLoadFromFile && !needsCliffs && gridState.cacheIndex.Contains(world, c.x, c.y) ? GrassState::Active : GrassState::Lod;
	}

	GrassState BuildState(GrassState wanted, RE::TESObjectCELL& cell)
	{
		return wanted == GrassState::Lod && CollisionGrid::Find(cell) ? GrassState::Active : wanted;
	}

	void RemoveCellGrass(RE::TESObjectCELL* cell)
	{
		if (!cell)
			return;

		std::shared_ptr<CellHoldCount> holds;
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			gridState.pendingRemovals.erase(cell);
			if (const auto it = gridState.cellHolds.find(cell); it != gridState.cellHolds.end()) {
				holds = it->second;
				holds->BeginDestruction();
			}

			if (const auto info = gridState.cellGrid ? gridState.cellGrid->FindByCell(cell) : nullptr) {
				info->Reset();
				info->cell = nullptr;
				gridState.cellGrid->map.erase(cell);
				gridState.cellGrid->RetryDistantCell(info->x, info->y);
			}
		}
		// Native callers take the grass-task lock before the map lock
		ClearCellAddGrassTask(cell);

		if (holds)
			holds->WaitUntilReleased();

		// Cancel again in case an existing holder published a task after BeginDestruction
		ClearCellAddGrassTask(cell);
		{
			RE::BSSpinLockGuard grassLock(cell->grassCreateLock);
			ReattachRetiredGrass(cell);
			RE::BGSGrassManager::GetSingleton()->RemoveCellGrass(cell);
			CliffSurfaces::Forget(cell->GetFormID());
		}
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			gridState.cellHolds.erase(cell);
		}
	}

	CellHolder TryHoldTrackedCell(RE::TESObjectCELL* cell)
	{
		if (!gridState.cellGrid)
			return {};

		std::scoped_lock lock(gridState.cellMapMutex);
		const auto info = gridState.cellGrid->FindByCell(cell);
		if (!info || info->cell != cell)
			return {};

		const auto it = gridState.cellHolds.find(cell);
		return it != gridState.cellHolds.end() ? CellHolder(it->second) : CellHolder{};
	}

	bool PrepareGrassTask(const std::shared_ptr<CellInfo>& info, RE::TESObjectCELL* cell, GrassState wanted)
	{
		auto holds = gridState.cellHolds.find(cell);
		if (holds == gridState.cellHolds.end())
			holds = gridState.cellHolds.emplace(cell, std::make_shared<CellHoldCount>()).first;
		if (holds->second->IsBeingDestroyed() || gridState.pendingRemovals.contains(cell)) {
			gridState.gridUpdatePending = true;
			return false;
		}

		if (info->cell != cell) {
			if (info->cell)
				gridState.cellGrid->map.erase(info->cell);

			info->cell = cell;
			gridState.cellGrid->map.try_emplace(cell, info);
		}

		const bool wasQueued = info->queued;
		if (!wasQueued)
			++info->taskGeneration;
		info->queued = true;
		info->wanted = wanted;
		return !wasQueued;
	}

	bool CellInfoContainer::QueueDistantCells(RE::TESWorldSpace* world, int x, int y, int activeRadius, int grassRadius)
	{
		std::unique_lock lock(gridState.cellMapMutex, std::defer_lock);
		if (world) {
			if (!lock.try_lock())
				return false;
		} else {
			lock.lock();
		}

		if (pendingWorld == world && pendingX == x && pendingY == y)
			return true;

		pendingWorld = world;
		pendingX = x;
		pendingY = y;
		pendingCells.clear();
		nextPendingCell = 0;
		nextRetry = {};
		if (!world) {
			inFlight.clear();
			cliffTerrainRequests.clear();
		}

		if (world) {
			ForEachDistantCell(x, y, activeRadius, grassRadius, [&](int cellX, int cellY) {
				pendingCells.emplace_back(cellX, cellY);
			});
		}

		return true;
	}

	void CellInfoContainer::RetryDistantCell(int x, int y)
	{
		// The cell buffer can unload terrain still within grass distance
		if (pendingWorld && IsDistantCell(pendingX, pendingY, x, y, globals::GridsToLoad() / 2, GetGrassGridRadius()))
			pendingCells.emplace_back(x, y);
	}

	void CellInfoContainer::RequestCliffTerrain(const std::shared_ptr<CellInfo>& info)
	{
		info->cliffTerrain = CliffTerrain::Requested;
		cliffTerrainRequests.push_back(info);
	}

	bool CellInfoContainer::QueueTerrainLoad(std::unique_lock<std::recursive_mutex>& lock, const std::shared_ptr<CellInfo>& info, RE::TESWorldSpace* world)
	{
		if (!info->AdvanceTerrain(TerrainLoad::None, TerrainLoad::Queued))
			return false;

		info->loadingTerrain = true;
		inFlight.emplace_back(info, std::chrono::steady_clock::now());

		// Loader callbacks take cellMapMutex while holding the engine's loader lock
		lock.unlock();
		{
			terrainRequest = info.get();
			const stl::scope_exit clearRequest([] { terrainRequest = nullptr; });
			RE::ExteriorCellLoader::GetSingleton()->QueueCellLoad(world, static_cast<std::int16_t>(info->x), static_cast<std::int16_t>(info->y), false);
		}
		if (info->AdvanceTerrain(TerrainLoad::Queued, TerrainLoad::None))
			info->loadingTerrain = false;

		return true;
	}

	void CellInfoContainer::UpdateDistantCells(const RE::TES* tes)
	{
		if (!tes)
			return;

		std::unique_lock lock(gridState.cellMapMutex, std::try_to_lock);
		if (!lock.owns_lock())
			return;

		const auto started = std::chrono::steady_clock::now();
		std::erase_if(inFlight, [&](const auto& entry) {
			const auto& info = entry.first;
			if (started - entry.second > DistantCellTimeout) {
				// Claimed tasks may be dropped before the worker starts
				if (info->AdvanceTerrain(TerrainLoad::Queued, TerrainLoad::None) || info->AdvanceTerrain(TerrainLoad::Claimed, TerrainLoad::None))
					info->loadingTerrain = false;
				return true;
			}
			return !info->loadingTerrain && info->terrainLoad == TerrainLoad::None && !info->queued;
		});

		while (!cliffTerrainRequests.empty()) {
			const auto info = std::move(cliffTerrainRequests.back());
			cliffTerrainRequests.pop_back();

			// A grid reset clears the request
			auto* cell = info->cell;
			if (info->cliffTerrain != CliffTerrain::Requested || !cell || !pendingWorld || cell->GetRuntimeData().worldSpace != pendingWorld)
				continue;

			if (QueueTerrainLoad(lock, info, pendingWorld) && !lock.try_lock())
				return;
		}

		if (nextPendingCell == pendingCells.size() && started >= nextRetry && pendingWorld) {
			// Retry failed loads even while the player stays in the same cell
			pendingCells.clear();
			nextPendingCell = 0;
			nextRetry = started + DistantRetryDelay;
			ForEachDistantCell(pendingX, pendingY, globals::GridsToLoad() / 2, GetGrassGridRadius(), [&](int x, int y) {
				pendingCells.emplace_back(x, y);
			});
		}

		const bool canLoadGrass = globals::AllowLoadGrass();

		while (inFlight.size() < MaxDistantCellsInFlight && nextPendingCell < pendingCells.size()) {
			if (!gridState.gridUpdatesEnabled || !pendingWorld || tes->interiorCell ||
				tes->GetRuntimeData2().worldSpace != pendingWorld || tes->currentGridX != pendingX || tes->currentGridY != pendingY)
				return;

			const auto [x, y] = pendingCells[nextPendingCell++];
			auto info = GetFromGrid(x, y);
			if (!info || info->have != GrassState::None || info->queued || info->loadingTerrain)
				continue;

			auto* world = pendingWorld;
			const auto wanted = GetWantState(*info, pendingX, pendingY, globals::GridsToLoad(), GetGrassGridRadius(), canLoadGrass, world->editorID.c_str());
			if (auto* cell = GetCurrentWorldspaceCell(tes, world, x, y, wanted == GrassState::Active, false)) {
				if (!PrepareGrassTask(info, cell, wanted))
					continue;
				inFlight.emplace_back(info, started);
				lock.unlock();
				QueueGrassCreation(cell);
			} else if (!QueueTerrainLoad(lock, info, world)) {
				continue;
			}

			if (std::chrono::steady_clock::now() - started >= DistantStreamBudget || !lock.try_lock())
				return;
		}
	}

	void UpdateGrassGridNow(const RE::TES* tes, int movedX, int movedY, int addType)
	{
		if (!tes || (!gridState.cellGrid && !gridState.cacheOnlyCells))
			return;

		if (addType == 1) {
			gridState.gridUpdatesEnabled = true;
			gridState.streamingAllowed = false;
		} else if (addType == -1) {
			gridState.gridUpdatesEnabled = false;
			gridState.gridUpdatePending = false;
			gridState.streamingAllowed = false;

			if (gridState.cellGrid)
				gridState.cellGrid->QueueDistantCells(nullptr, 0, 0, 0, 0);

		} else if (!gridState.gridUpdatesEnabled) {
			return;
		}

		const auto started = std::chrono::steady_clock::now();
		const int grassRadius = GetGrassGridRadius();
		const int uGrids = globals::GridsToLoad();

		auto* world = tes->GetRuntimeData2().worldSpace;
		const int centerX = tes->currentGridX;
		const int centerY = tes->currentGridY;

		if (auto* cacheOnly = gridState.cacheOnlyCells.get()) {
			cacheOnly->FreeDiscardedCells();
			if (addType <= 0)
				cacheOnly->Retain(world, addType, centerX, centerY, grassRadius);
			if (addType >= 0 && world) {
				ForEachGrassCell(centerX, centerY, grassRadius, [&](int x, int y) {
					cacheOnly->QueueLoad(world, x, y);
				});
			}
			return;
		}

		const bool canLoadGrass = globals::AllowLoadGrass();
		const std::string worldName = world ? world->editorID.c_str() : "";
		int queued = 0;

		// Retry next frame rather than block the main thread on grass workers
		const auto lockMap = [&](std::unique_lock<std::recursive_mutex>& lock) {
			if (addType != 0) {
				lock.lock();
				return true;
			}

			if (lock.try_lock())
				return true;

			gridState.gridUpdatePending = true;

			return false;
		};

		if (addType <= 0) {
			{
				std::unique_lock lock(gridState.cellMapMutex, std::defer_lock);
				if (!lockMap(lock))
					return;

				std::erase_if(gridState.cellGrid->map, [&](const auto& entry) {
					const auto& info = entry.second;
					if (addType >= 0 && GetWantState(*info, centerX, centerY, uGrids, grassRadius + 1, false, "") != GrassState::None)
						return false;

					auto* cell = info->cell;
					auto holder = TryHoldTrackedCell(cell);
					info->cell = nullptr;
					info->Reset();

					if (holder)
						gridState.pendingRemovals.insert(cell);

					return true;
				});
			}

			RemovePendingGrass(addType < 0);
		}

		if (addType >= 0 && world) {
			// Capture neighboring terrain before queueing grass
			ForEachGrassCell(centerX, centerY, uGrids / 2, [&](int x, int y) {
				CliffSurfaces::CaptureTerrain(RE::GetLoadedCell(tes, x, y));
			});

			ForEachGrassCell(centerX, centerY, std::min(grassRadius, uGrids / 2), [&](int x, int y) {
				RE::TESObjectCELL* queue = nullptr;
				{
					std::unique_lock lock(gridState.cellMapMutex, std::defer_lock);
					if (!lockMap(lock))
						return;

					auto info = gridState.cellGrid->GetFromGrid(x, y);
					if (!info)
						return;

					const auto wanted = GetWantState(*info, centerX, centerY, uGrids, grassRadius, canLoadGrass, worldName);
					if (wanted == GrassState::None || info->have == wanted || info->have == GrassState::Active)
						return;

					auto* cell = GetCurrentWorldspaceCell(tes, world, x, y, wanted == GrassState::Active, addType > 0);
					if (cell && PrepareGrassTask(info, cell, wanted))
						queue = cell;
				}

				// Engine workers may start this cell before the rest of the grid is ready
				if (queue) {
					QueueGrassCreation(queue);
					++queued;
				}
			});
		}

		if (addType >= 0 && !gridState.cellGrid->QueueDistantCells(world, centerX, centerY, uGrids / 2, grassRadius))
			gridState.gridUpdatePending = true;

		const auto milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		logger::debug("Grass grid ({}, {}) moved ({}, {}), type {}, radius {}, queued {}, preparation {:.3f} ms", centerX, centerY, movedX, movedY, addType, grassRadius, queued, milliseconds);
	}

	std::uint64_t CacheOnlyCells::Key(RE::FormID world, int x, int y)
	{
		return Util::PackWorldCell(world, x, y);
	}

	RE::TESObjectCELL* CacheOnlyCells::CreateStandIn(RE::TESWorldSpace* world, int x, int y)
	{
		const std::size_t size = REL::Module::IsAE() && REL::Module::get().version() >= SKSE::RUNTIME_SSE_1_6_629 ? 0x148 : 0x140;
		auto* cell = reinterpret_cast<RE::TESObjectCELL*>(new std::byte[size]{});

		auto* exterior = new RE::EXTERIOR_DATA();
		exterior->cellX = x;
		exterior->cellY = y;

		cell->GetRuntimeData().cellData.exterior = exterior;
		cell->GetRuntimeData().worldSpace = world;

		return cell;
	}

	void CacheOnlyCells::Retain(const RE::TESWorldSpace* world, int addType, int centerX, int centerY, int radius)
	{
		const RE::FormID worldId = world ? world->formID : 0;
		std::scoped_lock lock(gridState.cellMapMutex);
		std::erase_if(cells, [&](auto& item) {
			const auto& [key, entry] = item;
			const int x = static_cast<std::int16_t>(key >> 16);
			const int y = static_cast<std::int16_t>(key);
			const bool keep = addType >= 0 && static_cast<RE::FormID>(key >> 32) == worldId && std::abs(x - centerX) <= radius && std::abs(y - centerY) <= radius;
			return !keep && (entry.state == State::None || Unload(item.second));
		});
	}

	bool CacheOnlyCells::QueueLoad(RE::TESWorldSpace* world, int x, int y)
	{
		if (!world)
			return false;

		RE::TESObjectCELL* standIn = nullptr;
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			auto& entry = cells[Key(world->formID, x, y)];

			// An aborted load may still satisfy a new request
			if (entry.state == State::Abort && entry.standIn) {
				entry.state = State::Loading;
				return false;
			}

			if (entry.state != State::None)
				return false;

			entry.state = State::Loading;
			if (!entry.standIn)
				entry.standIn = CreateStandIn(world, x, y);
			standIn = entry.standIn;
		}

		RE::AddCellGrassTask::CreateGrassLoadTaskForCell(standIn);

		return true;
	}

	void CacheOnlyCells::Load(RE::TESObjectCELL* cell)
	{
		const auto* world = cell->GetRuntimeData().worldSpace;
		const auto* coordinates = cell->GetCoordinates();
		if (!world || !coordinates)
			return;

		const auto key = Key(world->formID, coordinates->cellX, coordinates->cellY);
		RE::TESObjectCELL* standIn = nullptr;
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			const auto it = cells.find(key);
			if (it == cells.end())
				return;

			auto& entry = it->second;
			if (entry.state == State::Loading && entry.standIn) {
				standIn = entry.standIn;
			} else if (entry.state != State::Loaded) {
				Discard(entry);
				entry.state = State::None;
				return;
			} else {
				return;
			}
		}

		// Release cellMapMutex during disk I/O to avoid blocking grid updates
		RE::BGSGrassManager::GetSingleton()->AddCellGrassFromFile(standIn);

		std::scoped_lock lock(gridState.cellMapMutex);
		const auto it = cells.find(key);
		if (it == cells.end() || it->second.standIn != standIn)
			return;

		auto& entry = it->second;
		if (entry.state == State::Loading) {
			entry.state = State::Loaded;
		} else if (entry.state == State::Abort) {
			RE::BGSGrassManager::GetSingleton()->RemoveCellGrass(standIn);
			Discard(entry);
			entry.state = State::None;
		}
	}

	bool CacheOnlyCells::Unload(Entry& entry)
	{
		switch (entry.state) {
		case State::Loading:
			entry.state = State::Abort;
			return false;
		case State::Loaded:
			if (entry.standIn)
				RE::BGSGrassManager::GetSingleton()->RemoveCellGrass(entry.standIn);
			Discard(entry);
			entry.state = State::None;
			return true;
		default:
			return false;
		}
	}

	void CacheOnlyCells::Discard(Entry& entry)
	{
		auto* cell = std::exchange(entry.standIn, nullptr);
		if (!cell)
			return;

		RE::ClearGrassHandles(&cell->extraList);
		GrassTasks::Set(cell, nullptr);
		discarded.push_back(cell);
	}

	void CacheOnlyCells::FreeDiscardedCells()
	{
		std::scoped_lock lock(gridState.cellMapMutex);
		for (auto* cell : discarded) {
			std::destroy_at(&cell->extraList);
			delete cell->GetRuntimeData().cellData.exterior;
			delete[] reinterpret_cast<std::byte*>(cell);
		}

		discarded.clear();
	}

	bool QueueGrassPlacement(RE::TESObjectCELL* cell)
	{
		auto* manager = RE::BGSGrassManager::GetSingleton();
		if (!cell || !manager)
			return false;

		if (Config::ExtendGrassDistance) {
			std::unique_lock lock(gridState.cellMapMutex, std::try_to_lock);
			if (!lock)
				return false;

			const auto info = gridState.cellGrid ? gridState.cellGrid->FindByCell(cell) : nullptr;
			if (!info)
				return true;

			if (info->queued || info->loadingTerrain)
				return false;

			auto* tes = RE::TES::GetSingleton();
			auto* world = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
			if (!world || world != cell->GetRuntimeData().worldSpace)
				return true;

			const bool canLoadGrass = globals::AllowLoadGrass();
			const auto wanted = GetWantState(*info, tes->currentGridX, tes->currentGridY, globals::GridsToLoad(), GetGrassGridRadius(), canLoadGrass, world->editorID.c_str());
			const auto build = BuildState(wanted, *cell);
			if (wanted == GrassState::None || info->have == build || info->have == GrassState::Active)
				return true;

			// Cached grass loads at once, and only its cliff grass waits for collision
			const bool fromCache = canLoadGrass && gridState.cacheIndex.Contains(*cell);
			const bool loadsCache = fromCache && info->have == GrassState::None;
			if (build == GrassState::Active && !loadsCache && !GrassPatchCreation::CanPrepareCell(manager, *cell, fromCache))
				return false;

			if (!PrepareGrassTask(info, cell, wanted))
				return false;
		} else {
			const bool fromCache = globals::AllowLoadGrass() && gridState.cacheIndex.Contains(*cell);
			if (!GrassPatchCreation::CanPrepareCell(manager, *cell, fromCache))
				return false;
		}

		QueueGrassCreation(cell);
		return true;
	}

	void ResetGridUpdates()
	{
		gridState.SuspendForLoad();

		if (gridState.cellGrid)
			gridState.cellGrid->QueueDistantCells(nullptr, 0, 0, 0, 0);

		GetCreationState().modelPrefetch.Reset();
	}

	static void RetryPreloadedCells()
	{
		std::unique_lock lock(gridState.cellMapMutex, std::try_to_lock);
		if (!lock)
			return;

		// Keep notifications queued until the cell map is available
		for (const auto& [x, y] : CollisionGrid::Update()) {
			const auto info = gridState.cellGrid->GetFromGrid(x, y);
			if (info && info->cell && info->have != GrassState::Active)
				PhysicsRaycast::GetSingleton().DeferCell(info->cell);
		}
	}

	void Update()
	{
		const bool loading = globals::IsLoading();
		GrassPatchCreation::LimitParallelism(!loading);

		auto* tes = RE::TES::GetSingleton();
		if ((!gridState.cellGrid && !gridState.cacheOnlyCells) || !tes || loading)
			return;

		auto* world = tes->GetRuntimeData2().worldSpace;
		if (tes->interiorCell || !world) {
			if (gridState.gridUpdatesEnabled)
				UpdateGrassGridNow(tes, 0, 0, -1);

			gridState.gridUpdatePending = true;
			return;
		}

		auto* manager = RE::BGSGrassManager::GetSingleton();
		if (!manager || !manager->enableGrass || (!gridState.gridUpdatesEnabled && !gridState.gridUpdatePending))
			return;

		if (gridState.cellGrid) {
			RemovePendingGrass(false);
			RetireReplacedGrass();
			RetryPreloadedCells();
		}

		if (gridState.gridUpdatePending.exchange(false))
			UpdateGrassGridNow(tes, 0, 0, gridState.gridUpdatesEnabled ? 0 : 1);

		if (!gridState.cellGrid || gridState.gridUpdatePending)
			return;

		gridState.streamingAllowed = true;
		gridState.cellGrid->UpdateDistantCells(tes);
	}
}
