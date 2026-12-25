#pragma once

namespace GrassControl::DistantGrass
{
	class CellHolder;

	class GrassWorkers
	{
	public:
		inline static constexpr std::size_t ThreadCount = 4;

		~GrassWorkers();

		// Only one thread may build a shared grass shape
		std::int64_t AcquireBlock(const RE::TESObjectCELL* cell);

		// Use the block key because cancellation may unload the cell
		void ReleaseBlock(std::int64_t block);

		// Release the holder only on success
		bool Submit(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort, CellHolder& holder);

	private:
		struct Job
		{
			RE::BGSGrassManager* manager;
			RE::TESObjectCELL* cell;
			bool* abort;
			std::int64_t block;
			int x;
			int y;
			bool reserved = true;  // Retry jobs without a reserved block
		};

		std::int64_t GrassBlockOf(const RE::TESObjectCELL* cell) const;

		// Caller holds queueMutex
		std::optional<Job> TakeReadyJob();
		bool EnsureWorkersRunning();

		std::optional<Job> DequeueNextJob();
		void RunJob(const Job& job);
		void DeferUnbuilt(const Job& job);
		void WorkerLoop();

		// Lock order: queueMutex -> blockMutex
		std::mutex queueMutex;
		std::mutex blockMutex;
		std::condition_variable blockReleased;
		std::unordered_set<std::int64_t> busyBlocks;
		std::deque<Job> jobs;
		std::atomic<int> running{ 0 };
		unsigned scheduledWorkers = 0;
		bool stopping = false;
		oneapi::tbb::task_arena arena{ static_cast<int>(ThreadCount), 0 };
		oneapi::tbb::task_group_context context{ oneapi::tbb::task_group_context::isolated };
		oneapi::tbb::task_group tasks{ context };
	};

	class GrassModelPrefetch
	{
	public:
		// Keep the cell terrain loaded during this call
		void Request(RE::TESObjectCELL* cell);

		// Grass types keep models that are still in use
		void Reset();

	private:
		void Work(std::stop_token stop);

		std::mutex mutex;
		std::condition_variable_any ready;
		std::deque<std::string> jobs;
		std::unordered_set<std::string> requested;
		std::vector<RE::ModelDBHandle::U_Entry*> retainedModels;
		std::uint64_t generation = 0;
		std::jthread thread;  // Destroy the worker before its queue
	};

	// Split grass nodes to avoid the 16-bit child limit and large copies under grassShapeLock
	class GrassNodeShards
	{
	public:
		static void Install();

	private:
		inline static constexpr std::uint16_t ShardCapacity = 8192;

		static RE::NiNode* GrassNode();

		// Caller holds mutex
		static RE::NiNode* FreeShard(RE::NiNode* root);

		static void AttachChild(RE::NiNode* node, RE::NiAVObject* child, bool firstAvail);

		static RE::NiNode* Owner(RE::NiNode* node, RE::NiAVObject* child);

		static void DetachChildOut(RE::NiNode* node, RE::NiAVObject* child, RE::NiPointer<RE::NiAVObject>& out);
		static void DetachChild(RE::NiNode* node, RE::NiAVObject* child);

		inline static std::mutex mutex;
		inline static std::vector<RE::NiPointer<RE::NiNode>> shards;
		inline static REL::Relocation<decltype(&AttachChild)> attachChild;
		inline static REL::Relocation<decltype(&DetachChildOut)> detachChildOut;
		inline static REL::Relocation<decltype(&DetachChild)> detachChild;
	};

	struct RetiredGrass
	{
		std::vector<RE::CellGrassData*> entries;
		std::chrono::steady_clock::time_point deadline;
	};

	inline constexpr auto RetiredGrassTimeout = std::chrono::seconds(3);
	inline constexpr auto GrassRemovalBudget = std::chrono::microseconds(500);

	struct CreationState
	{
		// Raycast state must outlive the workers
		CreationState();

		std::mutex retiredMutex;
		std::unordered_map<RE::TESObjectCELL*, RetiredGrass> retiredGrass;
		std::atomic<std::uint64_t> swaps{ 0 };
		// Destroy prefetch and workers before retired grass
		GrassWorkers workers;
		GrassModelPrefetch modelPrefetch;
	};

	inline CreationState& GetCreationState()
	{
		static CreationState state;
		return state;
	}

	void OnGrassCreated(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort);

	void QueueGrassCreation(RE::TESObjectCELL* cell);

	// Caller holds grassCreateLock, call before native removal
	void ReattachRetiredGrass(RE::TESObjectCELL* cell);

	// Main thread only, force removes everything without a frame budget
	void RemovePendingGrass(bool force);

	// Main thread only, after the engine updates grass fading
	void RetireReplacedGrass();

	void ReportStatistics();
}
