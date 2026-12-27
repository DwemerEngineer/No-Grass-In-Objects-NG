#include "GrassControl/GrassCellCreation.h"

#include "GrassControl/AddCellGrassTask.h"
#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/Config.h"
#include "GrassControl/DistantGrass.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"
#include "GrassControl/GrassPatchCreation.h"
#include "GrassControl/PhysicsRaycast.h"
#include "GrassControl/Profiler.h"

namespace GrassControl::DistantGrass
{
	CreationState::CreationState()
	{
		PhysicsRaycast::GetSingleton();
	}

	// Caller holds grassCreateLock
	static std::vector<RE::CellGrassData*> TakeGrassHandles(RE::TESObjectCELL* cell)
	{
		std::vector<RE::CellGrassData*> handles;
		if (auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>()) {
			handles.assign(data->grassHandles.begin(), data->grassHandles.end());
			data->grassHandles.clear();
		}

		return handles;
	}

	// RemoveCellGrass frees all attached handles
	static void ReplaceGrassHandles(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, const std::vector<RE::CellGrassData*>& drop, const std::vector<RE::CellGrassData*>& keep)
	{
		const auto attach = [&](const std::vector<RE::CellGrassData*>& handles) {
			auto* data = cell->extraList.GetByType<RE::ExtraCellGrassData>();
			if (!data) {
				data = RE::BSExtraData::Create<RE::ExtraCellGrassData>();
				cell->extraList.Add(data);
			}

			for (auto* handle : handles)
				data->grassHandles.push_back(handle);
		};

		if (!drop.empty()) {
			attach(drop);
			manager->RemoveCellGrass(cell);
		}

		if (!keep.empty())
			attach(keep);
	}

	static bool HasFinishedFading(const RE::TESObjectCELL& cell)
	{
		const auto* data = cell.extraList.GetByType<RE::ExtraCellGrassData>();
		if (!data)
			return true;

		for (const auto* handle : data->grassHandles) {
			if (!handle)
				continue;

			const auto groups = handle->instanceGroupIndicies.size();
			if (handle->instanceGroupFadeAlphas.size() < groups ||
				!std::ranges::all_of(handle->instanceGroupFadeAlphas, [](float alpha) { return alpha >= 1.0f; })) {
				return false;
			}
		}

		return true;
	}

	// Caller holds grassCreateLock
	static void SwapCellGrass(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort)
	{
		auto& state = GetCreationState();
		ReattachRetiredGrass(cell);
		{
			std::scoped_lock retiredLock(state.retiredMutex);
			auto& retired = state.retiredGrass[cell];
			retired.entries = TakeGrassHandles(cell);
			retired.deadline = std::chrono::steady_clock::now() + RetiredGrassTimeout;
		}

		manager->AddCellGrass(cell, abort);
		if (*abort)
			ReattachRetiredGrass(cell);

		state.swaps.fetch_add(1, std::memory_order_relaxed);
	}

	void ReattachRetiredGrass(RE::TESObjectCELL* cell)
	{
		auto& state = GetCreationState();
		RetiredGrass retired;
		{
			std::scoped_lock retiredLock(state.retiredMutex);
			const auto it = state.retiredGrass.find(cell);
			if (it == state.retiredGrass.end())
				return;

			retired = std::move(it->second);
			state.retiredGrass.erase(it);
		}

		ReplaceGrassHandles(RE::BGSGrassManager::GetSingleton(), cell, {}, retired.entries);
	}

	static bool ShouldPauseRemoval(std::chrono::steady_clock::time_point started)
	{
		// Removal waits for this lock, which workers hold while creating a grass type
		const auto* typeLock = reinterpret_cast<const volatile std::uint32_t*>(&RE::BGSGrassManager::GetSingleton()->grassTypeLock);
		return typeLock[1] != 0 || std::chrono::steady_clock::now() - started >= GrassRemovalBudget;
	}

	static bool TryLockGrass(RE::TESObjectCELL* cell)
	{
		// BSSpinLock has no try-lock, so set its count and owner directly
		auto* lock = reinterpret_cast<volatile long*>(&cell->grassCreateLock);
		if (_InterlockedCompareExchange(&lock[1], 1, 0) != 0)
			return false;

		lock[0] = static_cast<long>(GetCurrentThreadId());
		return true;
	}

	void RemovePendingGrass(bool force)
	{
		std::vector<RE::TESObjectCELL*> cells;
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			cells.assign(gridState.pendingRemovals.begin(), gridState.pendingRemovals.end());
		}

		const auto now = std::chrono::steady_clock::now();
		for (auto* cell : cells) {
			if (!force && ShouldPauseRemoval(now))
				return;

			CellHolder holder;
			{
				std::scoped_lock lock(gridState.cellMapMutex);
				// Cell destruction erases the entry first
				if (!gridState.pendingRemovals.contains(cell))
					continue;

				holder = CellHolder(gridState.cellHolds.at(cell));
			}

			ClearCellAddGrassTask(cell);
			if (force)
				cell->grassCreateLock.Lock();
			else if (!TryLockGrass(cell))
				continue;

			ReattachRetiredGrass(cell);
			RE::BGSGrassManager::GetSingleton()->RemoveCellGrass(cell);
			CliffSurfaces::Forget(cell->GetFormID());
			cell->grassCreateLock.Unlock();

			std::scoped_lock lock(gridState.cellMapMutex);
			gridState.pendingRemovals.erase(cell);
		}
	}

	void RetireReplacedGrass()
	{
		auto& state = GetCreationState();
		std::vector<RE::TESObjectCELL*> cells;
		{
			std::scoped_lock retiredLock(state.retiredMutex);
			for (const auto& entry : state.retiredGrass)
				cells.push_back(entry.first);
		}

		const auto now = std::chrono::steady_clock::now();
		for (auto* cell : cells) {
			if (ShouldPauseRemoval(now))
				return;

			CellHolder holder;
			{
				// A queued task may still use the handles
				std::unique_lock lock(gridState.cellMapMutex, std::try_to_lock);
				if (!lock)
					return;

				const auto info = gridState.cellGrid ? gridState.cellGrid->FindByCell(cell) : nullptr;
				if (!info || info->cell != cell || info->queued)
					continue;

				holder = TryHoldTrackedCell(cell);
				if (!holder)
					continue;
			}

			if (!TryLockGrass(cell))
				continue;

			const stl::scope_exit unlockGrass([&] { cell->grassCreateLock.Unlock(); });
			RetiredGrass retired;
			{
				std::scoped_lock retiredLock(state.retiredMutex);
				const auto it = state.retiredGrass.find(cell);
				if (it == state.retiredGrass.end())
					continue;

				if (!HasFinishedFading(*cell) && now < it->second.deadline)
					continue;

				retired = std::move(it->second);
				state.retiredGrass.erase(it);
			}

			// Remove one grass type at a time and leave the rest for later frames
			while (!retired.entries.empty() && !ShouldPauseRemoval(now)) {
				ReplaceGrassHandles(RE::BGSGrassManager::GetSingleton(), cell, { retired.entries.back() }, TakeGrassHandles(cell));
				retired.entries.pop_back();
			}

			if (!retired.entries.empty()) {
				std::scoped_lock retiredLock(state.retiredMutex);
				state.retiredGrass.insert_or_assign(cell, std::move(retired));
			}
		}
	}

	static bool UseGrassWorkers(const RE::BGSGrassManager* manager, RE::TESObjectCELL* cell)
	{
		// Cell workers require extended-grid tracking
		return gridState.cellGrid && Config::ThreadedGrassPlacement && !Config::OnlyLoadFromCache &&
		       manager && !manager->generateGrassDataFiles && !Config::GeneratingCache &&
		       cell && cell->GetCoordinates();
	}

	static void ReleaseTask(bool* abort)
	{
		GrassTasks::FromCancel(abort)->DecRefCount();
	}

	// Cliff shading and coverage need the cell's own terrain
	static bool WaitForCliffTerrain(const std::shared_ptr<CellInfo>& info, RE::TESObjectCELL* cell, GrassState wanted, std::uint64_t generation)
	{
		const auto* land = cell->GetRuntimeData().cellLand;
		if ((land && land->loadedData) || cell->IsAttached() || info->cliffTerrain == CliffTerrain::Tried)
			return false;

		std::unique_lock lock(gridState.cellMapMutex);
		if (info->cell != cell || info->taskGeneration != generation)
			return true;

		info->ClearTask();
		// The engine loads terrain for cells in the active grid
		if (wanted == GrassState::Lod && gridState.cellGrid) {
			info->cliffTerrain = CliffTerrain::Requested;
			gridState.cellGrid->QueueTerrainLoad(lock, info, cell->GetRuntimeData().worldSpace);
		}

		return true;
	}

	static bool HasLandData(const RE::TESObjectCELL& cell)
	{
		const auto* land = cell.GetRuntimeData().cellLand;
		return land && land->loadedData;
	}

	// Retry instead of building an empty cell
	static void DeferMissingLand(const std::shared_ptr<CellInfo>& info, RE::TESObjectCELL* cell, bool* abort, std::uint64_t generation)
	{
		{
			std::scoped_lock lock(gridState.cellMapMutex);
			if (info->cell == cell && info->taskGeneration == generation)
				info->ClearTask();
		}

		ClearCellAddGrassTask(cell, abort);
		PhysicsRaycast::GetSingleton().DeferCell(cell);
	}

	static void UpdateCellGrass(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort)
	{
		const auto holder = TryHoldTrackedCell(cell);
		if (!holder)
			return;

		std::unique_lock lock(gridState.cellMapMutex);
		if (*abort)
			return;

		const auto abandonTask = [&](CellInfo* info) {
			if (info)
				info->ClearTask();
			lock.unlock();
			ClearCellAddGrassTask(cell, abort);
		};

		const auto info = gridState.cellGrid ? gridState.cellGrid->FindByCell(cell) : nullptr;
		if (!info) {
			abandonTask(nullptr);
			return;
		}

		const auto have = info->have;
		const auto wanted = info->wanted;
		const auto build = BuildState(wanted, *cell);
		const auto generation = info->taskGeneration;
		const bool reloadCache = info->reloadCache;
		if (wanted == GrassState::None || have == build || have == GrassState::Active || *abort || !IsValidLoadedCell(cell, wanted == GrassState::Active)) {
			abandonTask(info.get());
			return;
		}

		// Collect without cellMapMutex and before taking grassCreateLock
		lock.unlock();
		const bool fromCache = GrassPatchCreation::UsesCache(*cell);
		
		// Active cells can queue before their terrain loads
		if (!fromCache && !HasLandData(*cell)) {
			DeferMissingLand(info, cell, abort, generation);
			return;
		}
		
		const bool addsCliffs = build == GrassState::Active && GrassPatchCreation::AddsCachedCliffs(manager, fromCache);
		// Show cached grass first, then add cliff grass to it in a second build
		const bool cliffsLater = addsCliffs && have == GrassState::None;
		const bool keepGrass = addsCliffs && !cliffsLater && !reloadCache;

		GrassPatchCreation patchCreation(cell, abort);
		if (!cliffsLater) {
			patchCreation.CollectCliffSurfaces(fromCache);
			
			if (addsCliffs && patchCreation.HasCliffs() && WaitForCliffTerrain(info, cell, wanted, generation)) {
				ClearCellAddGrassTask(cell, abort);
				PhysicsRaycast::GetSingleton().DeferCell(cell);
				
				return;
			}

			if (build == GrassState::Active && !*abort && !patchCreation.CollisionReady(manager, fromCache)) {
				lock.lock();
				const bool sameTask = info->cell == cell && info->taskGeneration == generation;
				abandonTask(sameTask ? info.get() : nullptr);
				if (sameTask)
					PhysicsRaycast::GetSingleton().DeferCell(cell);

				return;
			}

			patchCreation.CollectShapeSnapshots(fromCache);
		}

		// The task may have changed while collecting surfaces
		RE::BSSpinLockGuard grassLock(cell->grassCreateLock);
		lock.lock();
		
		const bool sameTask = info->cell == cell && info->taskGeneration == generation;
		if (!gridState.cellGrid || gridState.cellGrid->FindByCell(cell) != info || !sameTask || *abort) {
			abandonTask(sameTask ? info.get() : nullptr);
			
			return;
		}

		// Detachment waits for this lock to unload terrain
		if (!fromCache && !HasLandData(*cell)) {
			abandonTask(info.get());
			PhysicsRaycast::GetSingleton().DeferCell(cell);
			
			return;
		}

		if (build == GrassState::Active && !cliffsLater && !patchCreation.PrepareCell(manager, fromCache)) {
			abandonTask(info.get());
			PhysicsRaycast::GetSingleton().DeferCell(cell);
			
			return;
		}
		lock.unlock();

		const bool requireCollision = build == GrassState::Active && GrassPatchCreation::NeedsCollision(manager, fromCache) &&
		                              (!addsCliffs || patchCreation.HasCliffs());
		const auto unavailableBefore = PhysicsRaycast::UnavailableQueries();
		patchCreation.PlaceGrass(manager, fromCache, [&] {
			if (have == GrassState::None)
				manager->AddCellGrass(cell, abort);
			else if (!keepGrass)
				SwapCellGrass(manager, cell, abort);
		});

		// Retry if collision became unavailable during placement
		const bool unfiltered = requireCollision && PhysicsRaycast::UnavailableQueries() != unavailableBefore;
		lock.lock();
		if (info->cell == cell && info->taskGeneration == generation) {
			info->ClearTask();
			info->have = *abort                    ? have :
			             unfiltered || cliffsLater ? GrassState::Lod :
			                                         build;
			info->reloadCache = addsCliffs && requireCollision && (*abort || unfiltered);
		}
		lock.unlock();

		if ((unfiltered || cliffsLater) && !*abort)
			PhysicsRaycast::GetSingleton().DeferCell(cell);
	}

	static void BuildCellGrass(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort)
	{
		if (*abort)
			return;

		{
			const Profiler::Scope profile;
			const stl::scope_exit releaseNative([] { GrassPatchCreation::ReleaseNativePlacement(); });
			UpdateCellGrass(manager, cell, abort);
		}

		if (gridState.cellGrid && gridState.streamingAllowed && !gridState.gridUpdatePending)
			gridState.cellGrid->UpdateDistantCells(RE::TES::GetSingleton());
	}

	void QueueGrassCreation(RE::TESObjectCELL* cell)
	{
		CellHolder holder;
		if (gridState.cellGrid) {
			holder = TryHoldTrackedCell(cell);
			if (!holder)
				return;
		}

		auto* manager = RE::BGSGrassManager::GetSingleton();

		if (!UseGrassWorkers(manager, cell)) {
			RE::BSSpinLockGuard taskLock(cell->grassTaskLock);
			RE::AddCellGrassTask::CreateGrassLoadTaskForCell(cell);

			return;
		}

		// Keep a native task for cancellation while bypassing the IOManager queue
		RE::NiPointer<RE::AddCellGrassTask> task;
		{
			RE::BSSpinLockGuard taskLock(cell->grassTaskLock);
			if (GrassTasks::Get(cell))
				return;

			task = GrassTasks::Create(cell);
			if (!task)
				return;

			GrassTasks::Set(cell, task.get());
		}

		GetCreationState().modelPrefetch.Request(cell);

		if (!GetCreationState().workers.Submit(manager, cell, &task->GetRuntimeData().cancel, holder)) {
			RE::BSSpinLockGuard taskLock(cell->grassTaskLock);

			if (!task->GetRuntimeData().cancel && GrassTasks::Get(cell) == task) {
				GrassTasks::Set(cell, nullptr);
				RE::AddCellGrassTask::CreateGrassLoadTaskForCell(cell);
			}
		}
	}

	void OnGrassCreated(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort)
	{
		if (!cell)
			return;

		// Cache-only mode handles its own cells
		if (gridState.cacheOnlyCells) {
			gridState.cacheOnlyCells->Load(cell);
			return;
		}

		auto holder = TryHoldTrackedCell(cell);
		if (!holder)
			return;

		if (abort && *abort)
			return;

		if (abort && UseGrassWorkers(manager, cell)) {
			if (GetCreationState().workers.Submit(manager, cell, abort, holder))
				return;

			if (*abort)
				return;
		}

		auto& workers = GetCreationState().workers;
		const auto block = workers.AcquireBlock(cell);
		const stl::scope_exit releaseBlock([&] { workers.ReleaseBlock(block); });
		holder = {};

		bool none = false;
		BuildCellGrass(manager, cell, abort ? abort : &none);
	}

	void ReportStatistics()
	{
		logger::info("Grass swaps: {}", GetCreationState().swaps.load());
	}

	GrassWorkers::~GrassWorkers()
	{
		{
			std::scoped_lock lock(queueMutex);
			stopping = true;
		}

		arena.execute([&] { tasks.wait(); });
		for (const auto& job : jobs)
			ReleaseTask(job.abort);
	}

	// One thread builds a shape block at a time
	std::int64_t GrassWorkers::GrassBlockOf(const RE::TESObjectCELL* cell) const
	{
		const auto* coordinates = cell ? const_cast<RE::TESObjectCELL*>(cell)->GetCoordinates() : nullptr;
		if (!coordinates)
			return INT64_MIN;

		return static_cast<std::int64_t>(Util::PackCellKey64(
			GrassPatchCreation::ShapeCoordinate(coordinates->cellX),
			GrassPatchCreation::ShapeCoordinate(coordinates->cellY)));
	}

	std::int64_t GrassWorkers::AcquireBlock(const RE::TESObjectCELL* cell)
	{
		const auto block = GrassBlockOf(cell);
		std::unique_lock lock(blockMutex);
		blockReleased.wait(lock, [&] { return !busyBlocks.contains(block); });
		busyBlocks.insert(block);
		return block;
	}

	void GrassWorkers::ReleaseBlock(std::int64_t block)
	{
		bool runInline;
		{
			std::scoped_lock lock(queueMutex, blockMutex);
			busyBlocks.erase(block);
			runInline = EnsureWorkersRunning();
		}

		blockReleased.notify_all();
		if (runInline)
			WorkerLoop();
	}

	bool GrassWorkers::Submit(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort, CellHolder& holder)
	{
		const auto* coordinates = cell->GetCoordinates();
		if (!coordinates)
			return false;

		bool runInline;
		bool submitted = false;
		GrassTasks::FromCancel(abort)->IncRefCount();

		const stl::scope_exit releaseUnsubmitted([&] {
			if (!submitted)
				ReleaseTask(abort);
		});

		try {
			std::scoped_lock lock(queueMutex);
			if (stopping)
				return false;

			jobs.push_back({ manager, cell, abort, GrassBlockOf(cell), coordinates->cellX, coordinates->cellY });
			submitted = true;
			runInline = EnsureWorkersRunning();
		} catch (const std::bad_alloc&) {
			return false;
		}

		// Release the cell before inline work loads other cells
		holder = {};
		if (runInline)
			WorkerLoop();

		return true;
	}

	bool GrassWorkers::EnsureWorkersRunning()
	{
		const auto totalWork = jobs.size() + static_cast<std::size_t>(running.load(std::memory_order_relaxed));
		while (!stopping && scheduledWorkers < ThreadCount && scheduledWorkers < totalWork) {
			++scheduledWorkers;
			try {
				arena.enqueue(tasks.defer([this] { WorkerLoop(); }));
			} catch (const std::bad_alloc&) {
				--scheduledWorkers;
				break;
			}
		}

		if (!stopping && scheduledWorkers == 0 && !jobs.empty()) {
			++scheduledWorkers;
			return true;
		}

		return false;
	}

	std::optional<GrassWorkers::Job> GrassWorkers::TakeReadyJob()
	{
		const auto* tes = RE::TES::GetSingleton();
		const int centerX = tes ? tes->currentGridX : 0;
		const int centerY = tes ? tes->currentGridY : 0;

		std::scoped_lock blocks(blockMutex);
		auto best = jobs.end();
		int bestDistance = INT_MAX;

		for (auto it = jobs.begin(); it != jobs.end(); ++it) {
			const int distance = std::max(std::abs(it->x - centerX), std::abs(it->y - centerY));
			if (distance < bestDistance && !busyBlocks.contains(it->block)) {
				best = it;
				bestDistance = distance;
			}
		}

		if (best == jobs.end())
			return std::nullopt;

		Job job = *best;
		busyBlocks.insert(job.block);
		jobs.erase(best);
		running.fetch_add(1, std::memory_order_relaxed);

		return job;
	}

	std::optional<GrassWorkers::Job> GrassWorkers::DequeueNextJob()
	{
		std::scoped_lock lock(queueMutex);
		std::optional<Job> job;
		if (!stopping && !jobs.empty()) {
			try {
				job = TakeReadyJob();
			} catch (const std::bad_alloc&) {
				// Retry this job after releasing queueMutex
				job = jobs.front();
				job->reserved = false;
				jobs.pop_front();
			}
		}

		// Update under queueMutex so new submissions can start workers
		if (!job)
			--scheduledWorkers;

		return job;
	}

	void GrassWorkers::RunJob(const Job& job)
	{
		const stl::scope_exit finish([&] {
			ReleaseTask(job.abort);
			if (job.reserved) {
				running.fetch_sub(1, std::memory_order_relaxed);
				ReleaseBlock(job.block);
			}
		});

		try {
			if (job.reserved) {
				BuildCellGrass(job.manager, job.cell, job.abort);
				return;
			}
		} catch (const std::bad_alloc&) {
		}

		if (!*job.abort)
			DeferUnbuilt(job);
	}

	// Keep existing grass if the rebuild fails
	void GrassWorkers::DeferUnbuilt(const Job& job)
	{
		const auto holder = TryHoldTrackedCell(job.cell);
		if (!holder)
			return;

		std::unique_lock lock(gridState.cellMapMutex);
		if (*job.abort)
			return;

		const auto info = gridState.cellGrid ? gridState.cellGrid->FindByCell(job.cell) : nullptr;
		if (!info || info->cell != job.cell)
			return;

		info->ClearTask();
		gridState.cellGrid->RetryDistantCell(info->x, info->y);
		lock.unlock();

		ClearCellAddGrassTask(job.cell, job.abort);
		auto& physics = PhysicsRaycast::GetSingleton();
		physics.DeferCell(job.cell);
		physics.ReportAllocationFailure();
	}

	void GrassWorkers::WorkerLoop()
	{
		// Engine threads can run this inline, so restore their priority
		const auto self = GetCurrentThread();
		const int previousPriority = GetThreadPriority(self);
		if (previousPriority != THREAD_PRIORITY_ERROR_RETURN && previousPriority > THREAD_PRIORITY_BELOW_NORMAL)
			SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);

		const stl::scope_exit restorePriority([&] {
			if (previousPriority != THREAD_PRIORITY_ERROR_RETURN && previousPriority > THREAD_PRIORITY_BELOW_NORMAL)
				SetThreadPriority(self, previousPriority);
		});

		try {
			PhysicsRaycast::EnsureThreadMemory();
			while (const auto job = DequeueNextJob())
				RunJob(*job);
		} catch (...) {
			std::scoped_lock lock(queueMutex);
			--scheduledWorkers;
			throw;
		}
	}

	void GrassModelPrefetch::Request(RE::TESObjectCELL* cell)
	{
		auto* land = cell ? cell->GetRuntimeData().cellLand : nullptr;
		const auto* data = land ? land->loadedData : nullptr;
		if (!data)
			return;

		std::vector<const char*> models;
		const auto collectFromTexture = [&](RE::TESLandTexture* texture) {
			if (!texture)
				return;

			for (auto* grass : RE::GetGrassList(texture)) {
				const char* model = grass ? grass->GetModel() : nullptr;
				if (model && *model)
					models.push_back(model);
			}
		};

		for (auto* texture : data->defQuadTextures)
			collectFromTexture(texture);

		for (const auto& quadrant : data->quadTextures) {
			for (auto* texture : quadrant)
				collectFromTexture(texture);
		}

		bool queued = false;
		{
			std::scoped_lock lock(mutex);
			for (const auto* model : models) {
				if (requested.emplace(model).second) {
					jobs.emplace_back(model);
					queued = true;
				}
			}

			if (queued && !thread.joinable())
				thread = std::jthread([this](std::stop_token stop) { Work(stop); });
		}

		if (queued)
			ready.notify_all();
	}

	void GrassModelPrefetch::Reset()
	{
		std::vector<RE::ModelDBHandle::U_Entry*> modelsToRelease;
		{
			std::scoped_lock lock(mutex);
			++generation;
			jobs.clear();
			requested.clear();
			modelsToRelease.swap(retainedModels);
		}

		for (auto* modelEntry : modelsToRelease)
			RE::ReleaseGrassModel(modelEntry);
	}

	void GrassModelPrefetch::Work(std::stop_token stop)
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

		for (;;) {
			std::string modelPath;
			std::uint64_t requestGeneration;
			{
				std::unique_lock lock(mutex);
				if (!ready.wait(lock, stop, [&] { return !jobs.empty(); }) || stop.stop_requested())
					return;

				modelPath = std::move(jobs.front());
				jobs.pop_front();
				requestGeneration = generation;
			}

			// The model cache does not require the grass lock
			const auto modelKey = RE::MakeGrassModelKey(modelPath.c_str());
			auto* modelEntry = RE::DemandGrassModel(modelKey);
			if (!modelEntry)
				continue;

			{
				std::scoped_lock lock(mutex);
				if (requestGeneration == generation) {
					retainedModels.push_back(modelEntry);
					continue;
				}
			}

			RE::ReleaseGrassModel(modelEntry);
		}
	}

	void GrassNodeShards::Install()
	{
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_NiNode[0] };
		attachChild = vtable.write_vfunc(REL::Relocate(0x35, 0x35, 0x36), AttachChild);
		detachChildOut = vtable.write_vfunc(REL::Relocate(0x37, 0x37, 0x38), DetachChildOut);
		detachChild = vtable.write_vfunc(REL::Relocate(0x38, 0x38, 0x39), DetachChild);
	}

	RE::NiNode* GrassNodeShards::GrassNode()
	{
		auto* manager = RE::BGSGrassManager::GetSingleton();
		return manager ? manager->grassNode.get() : nullptr;
	}

	RE::NiNode* GrassNodeShards::FreeShard(RE::NiNode* root)
	{
		std::erase_if(shards, [root](const RE::NiPointer<RE::NiNode>& shard) { return shard->parent != root; });
		for (auto& shard : shards) {
			if (shard->GetChildren().size() < ShardCapacity)
				return shard.get();
		}

		RE::NiPointer<RE::NiNode> shard(RE::NiNode::Create(ShardCapacity));
		if (!shard)
			return nullptr;

		// Shard bounds are not updated, so disable node culling
		shard->GetFlags().set(RE::NiAVObject::Flag::kAlwaysDraw);
		shard->world = root->world;
		attachChild(root, shard.get(), true);

		return shards.emplace_back(std::move(shard)).get();
	}

	void GrassNodeShards::AttachChild(RE::NiNode* node, RE::NiAVObject* child, bool firstAvail)
	{
		auto* root = GrassNode();
		if (!child || node != root || child->AsNode())
			return attachChild(node, child, firstAvail);

		std::scoped_lock lock(mutex);
		if (auto* shard = FreeShard(root))
			attachChild(shard, child, true);  // Reuse empty slots to stay within ShardCapacity
		else
			attachChild(node, child, firstAvail);
	}

	RE::NiNode* GrassNodeShards::Owner(RE::NiNode* node, RE::NiAVObject* child)
	{
		auto* parent = child ? child->parent : nullptr;
		return parent && parent != node && node == GrassNode() && parent->parent == node ? parent : node;
	}

	void GrassNodeShards::DetachChildOut(RE::NiNode* node, RE::NiAVObject* child, RE::NiPointer<RE::NiAVObject>& out)
	{
		detachChildOut(Owner(node, child), child, out);
	}

	void GrassNodeShards::DetachChild(RE::NiNode* node, RE::NiAVObject* child)
	{
		detachChild(Owner(node, child), child);
	}
}
