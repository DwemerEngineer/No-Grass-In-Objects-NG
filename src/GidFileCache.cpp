#include "GrassControl/GidFileCache.h"

#include "GrassControl/Config.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"
#include "GrassControl/PhysicsRaycast.h"
#include "GrassControl/Util.h"

namespace GrassControl::GidFileCache
{
	void EnableFileGeneration()
	{
		auto* setting = RE::INISettingCollection::GetSingleton()->GetSetting("bGenerateGrassDataFiles:Grass");
		if (!setting) {
			stl::report_and_fail("Unable to find bGenerateGrassDataFiles:Grass.");
		}

		setting->data.b = true;

		if (auto* manager = RE::BGSGrassManager::GetSingleton()) {
			manager->generateGrassDataFiles = true;
		}
	}
}

namespace GrassControl::Generation
{
	static std::filesystem::path GrassFilePath(std::string_view world, int x, int y, std::string_view extension)
	{
		return Util::Files::GamePath(std::filesystem::path("Data") / GidFileCache::CellFileName(world, x, y, extension));
	}

	static std::string WorldKey(std::string_view world)
	{
		return world.empty() ? std::string("ws") : fmt::format("ws_{}", world);
	}

	static std::string CellKey(std::string_view world, int x, int y)
	{
		return world.empty() ? fmt::format("cell_{}_{}", x, y) : fmt::format("cell_{}_{}_{}", world, x, y);
	}

	CacheGenerator::CacheGenerator()
	{
		progressFile.open(Util::GetProgressFilePath(), std::ios::app);
		if (!progressFile)
			stl::report_and_fail("Unable to open the grass generation progress file for writing.");
	}

	bool CacheGenerator::Step()
	{
		if (!prepared) {
			prepared = true;
			Prepare();
		}

		FinishStep();

		if (worlds.empty()) {
			Finish();
			return false;
		}

		if (!worldStarted) {
			worldStarted = true;
			BeginWorld();
		}

		while (pendingCount) {
			const auto [x, y] = NextCell();
			const auto result = VisitCell(x, y);

			if (result == VisitResult::Skipped) {
				Clear(x, y, true);
				continue;
			}

			if (result == VisitResult::Retry) {
				OnGrassDispatch();
				return true;
			}

			const auto* tes = RE::TES::GetSingleton();
			stepCell = { tes->currentGridX, tes->currentGridY };
			stepStarted = std::chrono::steady_clock::now();
			stepBuildMicroseconds = 0;
			stepBuiltCells = 0;

			return true;
		}

		MarkDone(WorldKey(worlds.back().name));

		worlds.pop_back();
		worldStarted = false;
		++doneWorlds;

		OnGrassDispatch();

		return true;
	}

	void CacheGenerator::FinishStep()
	{
		if (!stepCell)
			return;

		// Grid dispatch can omit cells without creating or aborting their grass tasks
		int unfinished = 0;
		for (int x = stepCell->first - uHalf; x <= stepCell->first + uHalf; ++x) {
			for (int y = stepCell->second - uHalf; y <= stepCell->second + uHalf; ++y) {
				if (!IsPending(x, y))
					continue;

				if (HasDone(CellKey(worlds.back().name, x, y)))
					Clear(x, y);
				else
					++unfinished;
			}
		}

		if (unfinished)
			logger::warn("Grid at ({}, {}) left {} cells incomplete; they remain pending", stepCell->first, stepCell->second, unfinished);

		const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stepStarted).count();
		logger::info("Grid at ({}, {}) took {} ms; {} cells spent {} ms building grass", stepCell->first, stepCell->second, total, stepBuiltCells.load(), stepBuildMicroseconds.load() / 1000);

		stepCell.reset();
	}

	void CacheGenerator::MarkCell(std::string_view world, int x, int y)
	{
		MarkDone(CellKey(world, x, y));
	}

	void CacheGenerator::Prepare()
	{
		const auto progressPath = Util::GetProgressFilePath();
		if (std::ifstream progress{ progressPath }) {
			std::scoped_lock lock(mutex);

			for (std::string line; std::getline(progress, line);) {
				line = Util::StringHelpers::Trim(line);
				if (!line.empty())
					done.insert(line);
			}

			if (progress.bad())
				stl::report_and_fail("Unable to read the complete grass generation progress file.");
		}

		const bool resuming = !done.empty();
		if (!resuming) {
			const auto directory = Util::Files::GamePath(L"Data/Grass");
			std::error_code dirError;
			std::filesystem::create_directories(directory, dirError);

			if (!Config::Updating && !dirError) {
				std::error_code itError;
				for (std::filesystem::directory_iterator entry(directory, itError), end; !itError && entry != end; entry.increment(itError)) {

					const auto extension = Util::StringHelpers::ToLower(entry->path().extension().string());
					if (extension == ".dgid" || extension == ".cgid" || extension == ".fail") {
						std::error_code removeError;
						std::filesystem::remove(entry->path(), removeError);

						if (removeError && extension == ".fail")
							Util::ReportAndFailTimed(fmt::format("Cannot remove old grass failure record {}: {}", Util::Files::PathForLog(entry->path()), removeError.message()));
						if (removeError)
							logger::warn("Failed to remove old cache file {}: {}", Util::Files::PathForLog(entry->path()), removeError.message());
					}
				}
			}
		}

		const auto message = resuming ?
		                         fmt::format("Resuming grass cache generation now with {} entries completed.\n\nThis will take a while !\n\nIf the game crashes you can run it again to resume.\n\nWhen all is finished the game will say.\n\nOpen console to see progress.", done.size()) :
		                         std::string("Generating new grass cache now.\n\nThis will take a while!\n\nIf the game crashes you can run it again to resume.\n\nWhen all is finished the game will say.\n\nOpen console to see progress.");
		logger::info("{}", message);
		RE::DebugMessageBox(message.c_str());

		const auto parseList = [](const std::string& text, const char* label) {
			ProgressSet names;
			for (auto& name : Util::StringHelpers::Split(text, ';', true)) {
				name = Util::StringHelpers::Trim(name);
				logger::info("{}: {}", label, name);
				names.insert(name);
			}

			return names;
		};

		const auto skip = parseList(Config::SkipPregenerateWorldSpaces, "Skipping");
		const auto only = parseList(Config::OnlyPregenerateWorldSpaces, "Only Generating");

		for (auto* world : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESWorldSpace>()) {
			if (!world || world->IsDeleted())
				continue;

			if (world->flags.any(RE::TESWorldSpace::Flag::kNoGrass)) {
				logger::info("Skipping {}: worldspace is flagged No Grass", world->editorID.c_str());
				continue;
			}

			std::string name = world->editorID.c_str();
			if (!only.empty() ? name.empty() || !only.contains(name) : !name.empty() && skip.contains(name))
				continue;

			++totalWorlds;
			if (HasDone(WorldKey(name)))
				++doneWorlds;
			else
				worlds.push_back({ world, std::move(name) });
		}
	}

	void CacheGenerator::BeginWorld()
	{
		uGrids = globals::GridsToLoad();
		uHalf = uGrids / 2;
		pending.assign(GridSide * GridSide, false);
		pendingCount = 0;
		totalCells = 0;
		doneCells = 0;

		const auto& [world, name] = worlds.back();

		const bool fixedDimensions = world->flags.any(RE::TESWorldSpace::Flag::kFixedDimensions);
		if (fixedDimensions)
			logger::info("{}: generating within the fixed grid centered at ({}, {})", name, world->fixedCenter.x, world->fixedCenter.y);

		// Exterior CELL records load on demand, leaving the runtime cell map incomplete
		if (const auto* files = world->sourceFiles.array) {
			RE::BSSpinLockGuard lock(RE::TES::GetSingleton()->lock);
			for (auto* file : *files) {
				auto* reader = file ? file->Duplicate() : nullptr;
				if (!reader)
					stl::report_and_fail(fmt::format("Unable to read exterior cells for {}.", name));

				for (int x = -GridHalf; x <= GridHalf; ++x) {
					lastActivity = GetTickCount64();
					for (int y = -GridHalf; y <= GridHalf; ++y) {
						// Moving a fixed world's grid can detach portal nodes still used by lights
						if (fixedDimensions && (std::abs(x - world->fixedCenter.x) > uHalf || std::abs(y - world->fixedCenter.y) > uHalf))
							continue;

						if (reader->SeekCell(world, x, y) && !(reader->currentform.flags & RE::TESObjectCELL::RecordFlags::kIgnored))
							pending[Index(x, y)] = !(reader->currentform.flags & RE::TESObjectCELL::RecordFlags::kDeleted);
					}
				}
			}
		}

		for (int x = -GridHalf; x <= GridHalf; ++x) {
			for (int y = -GridHalf; y <= GridHalf; ++y) {
				if (!pending[Index(x, y)])
					continue;

				++totalCells;
				if (HasDone(CellKey(name, x, y))) {
					pending[Index(x, y)] = false;
					++doneCells;
				} else {
					++pendingCount;
				}
			}
		}

		logger::info("{}: {} exterior cells in the generation range, {} already completed", name, totalCells, doneCells);
	}

	std::size_t CacheGenerator::Index(int x, int y)
	{
		return static_cast<std::size_t>((x + GridHalf) * GridSide + y + GridHalf);
	}

	bool CacheGenerator::IsPending(int x, int y) const
	{
		return x >= -GridHalf && x <= GridHalf && y >= -GridHalf && y <= GridHalf && pending[Index(x, y)];
	}

	void CacheGenerator::Clear(int x, int y, bool completed)
	{
		if (!IsPending(x, y))
			return;

		pending[Index(x, y)] = false;
		--pendingCount;
		++doneCells;
		if (completed)
			MarkCell(worlds.back().name, x, y);
	}

	std::pair<int, int> CacheGenerator::NextCell() const
	{
		std::pair<int, int> best{ 0, 0 };
		int bestCount = -1;
		for (int x = -GridHalf; x <= GridHalf; ++x) {
			for (int y = -GridHalf; y <= GridHalf; ++y) {
				if (!pending[Index(x, y)])
					continue;

				int count = 0;
				for (int cellX = x - uHalf; cellX <= x + uHalf; ++cellX) {
					for (int cellY = y - uHalf; cellY <= y + uHalf; ++cellY)
						count += IsPending(cellX, cellY);
				}

				if (count > bestCount) {
					best = { x, y };
					bestCount = count;
					if (bestCount >= uGrids * uGrids)
						return best;
				}
			}
		}

		return best;
	}

	CacheGenerator::VisitResult CacheGenerator::VisitCell(int x, int y)
	{
		auto& [world, name] = worlds.back();
		RE::TESObjectCELL* cell = nullptr;
		{
			RE::BSSpinLockGuard lock(RE::TES::GetSingleton()->lock);
			cell = world->LoadCell(static_cast<std::int16_t>(x), static_cast<std::int16_t>(y));
		}
		const auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
		if (cell && cell->IsDeleted())
			return VisitResult::Skipped;

		const auto failFile = GrassFilePath(name, x, y, "fail");
		int fails = 1;
		bool skip = false;

		const auto countFailure = [&](std::string& contents) {
			const auto text = Util::TrimView(contents);
			const auto [end, result] = std::from_chars(text.data(), text.data() + text.size(), fails);
			if (text.empty() || result != std::errc{} || end != text.data() + text.size() || fails <= 0)
				return false;

			if (fails >= Config::MaxFailures) {
				skip = true;
				return true;
			}

			logger::info("{}({},{}) failed {} times; trying again", name, x, y, fails);
			contents = std::to_string(++fails) + "\n";
			return true;
		};

		// Record the attempt before moving so crashes count toward MaxFailures
		std::error_code error;
		bool saved = Util::Files::UpdateText(failFile, countFailure, error);

		if (!saved && Util::Files::IsMissing(error)) {
			saved = Util::Files::CreateText(failFile, "1\n", error);
			if (!saved && error == std::errc::file_exists)
				saved = Util::Files::UpdateText(failFile, countFailure, error);
		}

		if (!saved)
			stl::report_and_fail(fmt::format("Cannot record grass generation failures for {}: {}", Util::Files::PathForLog(failFile), error.message()));

		if (skip) {
			logger::info("{}({},{}) failed {} times; skipping", name, x, y, fails);
			return VisitResult::Skipped;
		}

		if (!coordinates) {
			logger::warn("Unable to load {}({}, {}), leaving the cell pending", name, x, y);
			return VisitResult::Retry;
		}

		const double percent = totalCells ? static_cast<double>(doneCells) / totalCells * 100.0 : 100.0;
		const auto message = fmt::format("Generating grass for {}({}, {}) {:.2f} pct ({}/{} cells), world {} out of {}", name, x, y, percent, doneCells, totalCells, doneWorlds + 1, totalWorlds);
		RE::ConsoleLog::GetSingleton()->Print("%s", message.c_str());
		logger::info("{}", message);

		std::array<float, 8> positionAndRotation{};
		positionAndRotation[0] = static_cast<float>(coordinates->cellX) * 4096.0f + 2048.0f;
		positionAndRotation[1] = static_cast<float>(coordinates->cellY) * 4096.0f + 2048.0f;
		RE::PositionPlayer(RE::PlayerCharacter::GetSingleton(), positionAndRotation.data(), positionAndRotation.data() + 4, cell);

		return VisitResult::Moved;
	}

	void CacheGenerator::Finish()
	{
		progressFile.close();
		std::error_code error;
		std::filesystem::remove(Util::GetProgressFilePath(), error);
	}

	bool CacheGenerator::HasDone(const std::string& key) const
	{
		std::scoped_lock lock(mutex);
		return done.contains(key);
	}

	void CacheGenerator::MarkDone(const std::string& key)
	{
		std::scoped_lock lock(mutex);
		if (!done.insert(key).second)
			return;

		progressFile << key << std::endl;
		if (!progressFile)
			stl::report_and_fail("Unable to save grass generation progress.");

		lastActivity = GetTickCount64();
	}

	static void RunFreezeCheck()
	{
		if (Config::FreezeTime <= 0)
			return;

		const auto timeout = static_cast<std::uint64_t>(Config::FreezeTime);
		while (runState == RunState::Running) {
			const auto last = lastActivity.load();
			const auto now = GetTickCount64();
			if (now - last < timeout) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
				continue;
			}

			Util::ReportAndFailTimed("Grass generation appears to have frozen! Restart the game.");
		}
	}

	void Enable()
	{
		patchesApplied = true;
	}

	void Start()
	{
		if (!patchesApplied || generator)
			return;

		GidFileCache::EnableFileGeneration();
		generator = std::make_unique<CacheGenerator>();
		lastActivity = GetTickCount64();
		runState = RunState::Running;
		if (Config::GrassCliffs)
			PhysicsRaycast::GetSingleton().SetQueriesDisabled(false);

		if (Config::FreezeCheck)
			std::thread(RunFreezeCheck).detach();
	}

	void Update()
	{
		if (!patchesApplied || runState != RunState::Running || queuedGrass.load() != 0 || awaitingDispatch.exchange(true))
			return;

		lastActivity = GetTickCount64();
		if (!generator->Step()) {
			runState = RunState::Complete;
			RE::ConsoleLog::GetSingleton()->Print("Grass generation finished successfully!");
			stl::report_and_fail("Grass generation finished successfully!");
		}
	}

	void OnGrassQueued()
	{
		++queuedGrass;
	}

	void OnGrassDispatch()
	{
		awaitingDispatch = false;
	}

	static bool CacheComplete(RE::TESObjectCELL& cell, bool aborted)
	{
		const auto& write = GidFileCache::cacheWrite;
		if (!write.attempted) {
			// No cache file is expected for empty cells with loaded land
			const auto* data = cell.extraList.GetByType<RE::ExtraCellGrassData>();
			const auto* land = cell.GetLand();

			return !aborted && ((data && !data->grassHandles.empty()) || !land || land->loadedData);
		}

		const auto* world = cell.GetRuntimeData().worldSpace;
		const auto* coordinates = cell.GetCoordinates();
		const auto path = GrassFilePath(world->editorID.c_str(), coordinates->cellX, coordinates->cellY, "cgid");

		bool complete = !aborted && !write.failed && write.size != 0;
		if (complete) {
			// Check the file size after buffered writes are closed
			std::ifstream cache(path, std::ios::binary | std::ios::ate);
			complete = cache && cache.tellg() == static_cast<std::streamoff>(write.size);
		}

		if (complete)
			return true;

		logger::warn("Grass cache for {}({}, {}) was not written completely, leaving the cell pending", world->editorID.c_str(), coordinates->cellX, coordinates->cellY);
		std::error_code error;
		std::filesystem::remove(path, error);
		if (error)
			stl::report_and_fail(fmt::format("Cannot remove incomplete grass cache {}: {}", Util::Files::PathForLog(path), error.message()));

		RE::BGSGrassManager::GetSingleton()->RemoveCellGrass(&cell);
		return false;
	}

	void OnGrassCreated(RE::TESObjectCELL* cell, bool* abort, std::chrono::steady_clock::duration buildTime)
	{
		if (!patchesApplied)
			return;

		stepBuildMicroseconds += std::chrono::duration_cast<std::chrono::microseconds>(buildTime).count();
		++stepBuiltCells;

		if (runState == RunState::Running) {
			if (cell) {
				const auto* world = cell->GetRuntimeData().worldSpace;
				const auto* coordinates = cell->GetCoordinates();
				if (world && coordinates && CacheComplete(*cell, *abort)) {
					generator->MarkCell(world->editorID.c_str(), coordinates->cellX, coordinates->cellY);
					std::error_code error;
					std::filesystem::remove(GrassFilePath(world->editorID.c_str(), coordinates->cellX, coordinates->cellY, "fail"), error);
				}
			}
		}

		auto queued = queuedGrass.load();
		while (queued > 0 && !queuedGrass.compare_exchange_weak(queued, queued - 1)) {}
	}

	int GetGrassGridRadius()
	{
		return (globals::GridsToLoad() - 1) / 2;
	}
}
