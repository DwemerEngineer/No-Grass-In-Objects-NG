#pragma once

#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/GrassDensityField.h"

namespace GrassControl
{
	class RaycastHelper;

	class GrassPatchCreation final
	{
	public:
		using AddCellGrassFunc = void (*)(RE::BGSGrassManager*, RE::TESObjectCELL*, bool*);
		using BeginCellFunc = RE::BSTArray<RE::CellGrassData*>* (*)(RE::ExtraDataList*, bool);
		using SelectGrassFunc = std::uint32_t (*)(RE::TESObjectLAND*, std::uint32_t, std::uint32_t, RE::GrassParam*, std::uint32_t);

		GrassPatchCreation(RE::TESObjectCELL* cell, bool* abort);
		~GrassPatchCreation();

		GrassPatchCreation(const GrassPatchCreation&) = delete;
		GrassPatchCreation& operator=(const GrassPatchCreation&) = delete;

		static void Enable();
		static void SetSuperDenseExceptions(std::unique_ptr<const Util::CachedFormList> exceptions);
		static RE::TESObjectCELL* GetCell();
		static int ShapeCoordinate(int cell);  // Block corners for extended grass, block indices otherwise
		static void LimitParallelism(bool limit);
		static void ReleaseNativePlacement();

		static void AddCell(RE::BGSGrassManager* manager, RE::TESObjectCELL* cell, bool* abort, AddCellGrassFunc add);
		static std::uint32_t CreatePatch(RE::BGSGrassManager* manager, RE::CreateGrassParams* params, RE::BSMultiStreamInstanceTriShape* shape);
		static void FinishInstances(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& instances);
		static RE::BSTArray<RE::CellGrassData*>* BeginCell(RE::ExtraDataList* extraList, bool create, BeginCellFunc begin);
		static std::uint32_t SelectGrass(RE::TESObjectLAND* land, std::uint32_t quadrant, std::uint32_t vertex, RE::GrassParam* params, std::uint32_t capacity, SelectGrassFunc select);

		static GrassTerrainCache::Snapshot CaptureTerrain(RE::TESObjectCELL* cell);
		static void ClearTerrainCache();

		static bool UsesCache(RE::TESObjectCELL& cell);
		// Cache generation or update mode, where new cell grass is written to files
		static bool WritesCache();
		// Cached grass loads first, then cliffs without grass are filled in
		static bool AddsCachedCliffs(const RE::BGSGrassManager* manager, bool fromCache);
		static bool NeedsCollision(const RE::BGSGrassManager* manager, bool fromCache);
		static bool CanPrepareCell(const RE::BGSGrassManager* manager, RE::TESObjectCELL& cell, bool fromCache);
		bool CollisionReady(const RE::BGSGrassManager* manager, bool fromCache) const;
		bool PrepareCell(const RE::BGSGrassManager* manager, bool fromCache);
		void PrepareSmooth(RE::BGSGrassManager* manager, bool fromCache);

		bool HasCliffs() const { return cliffSurfaces && !cliffSurfaces->Areas().empty(); }
		void CollectCliffSurfaces(bool fromCache);
		// After CollisionReady
		void RescanCliffSurfaces(bool fromCache);
		void CollectShapeSnapshots(bool fromCache) const;  // Before grassCreateLock

		template <class F>
		void PlaceGrass(RE::BGSGrassManager* manager, bool fromCache, F&& placeNative)
		{
			PrepareSmooth(manager, fromCache);
			placeNative();
			ReleaseNativePlacement();
			if (HasCliffs())
				AddCliffGrass(manager, true);
		}

	private:
		using DensityFields = GrassDensityField::Fields;

		inline static constexpr std::size_t InstanceHalfwords = 16;
		inline static constexpr std::uint32_t HalfwordBytes = sizeof(std::uint16_t);
		inline static constexpr std::size_t MaxBatchCandidates = 16384;
		inline static constexpr std::size_t DispatchCandidates = 1024;
		inline static constexpr std::uint32_t SmoothPatchCandidates = 256;
		inline static constexpr std::uint32_t InstanceBufferBytes = 0x40000;
		inline static constexpr int CellsPerOrigin = 12;
		inline static constexpr float CellSize = 4096.0f;

		class Random final  // Engine-compatible Mersenne Twister
		{
		public:
			explicit Random(std::uint32_t seed);
			std::uint32_t Next();
			float SignedFloat();
			std::uint64_t DrawCount() const { return draws; }

		private:
			std::array<std::uint32_t, 624> state;
			std::size_t index = 623;
			std::uint64_t draws = 0;
		};

		class StableRandom final  // Per-candidate PCG32 (XSH-RR)
		{
		public:
			explicit StableRandom(std::uint64_t seed);
			std::uint32_t Next();
			float SignedFloat();

		private:
			std::uint64_t state;
		};

		struct Candidate
		{
			RE::NiPoint3 position;
			RE::NiPoint2 localPosition;
			RE::NiPoint3 normal;
			float shade;
			float orientation;
			float variation;
			bool onBlockedTexture = false;
		};

		struct PreparedShape
		{
			RE::BSMultiStreamInstanceTriShape* shape = nullptr;
			RE::CellGrassData* handle = nullptr;
			RE::NiPoint2 origin;
		};

		struct CliffBatch
		{
			const CliffSurfaces::Grid* surfaces;
			const CliffSurfaces::Grid::Area* area;
			const CliffSurfaces::Grid::LandNeighborhood& land;
			const std::unordered_set<RE::FormID>* bareCliffs;
			RE::BSMultiStreamInstanceTriShape* shape;
			RE::GrassParam grass;
			RE::NiPoint2 origin;
			std::int32_t cellX;
			std::int32_t cellY;
			std::uint32_t seed;
			std::uint32_t perSide;
			float step;
			float chance;
			float baseReach;
			float maxDrop;
			float minSlope;
			float maxSlope;
		};

		struct Patch
		{
			const CliffBatch* cliff = nullptr;  // Non-null for cliff patches
			RE::CreateGrassParams params;
			RE::GrassParam grass;
			RE::NiPoint3 start;
			std::array<float, 9> density;
			std::shared_ptr<const GrassDensityField> densityField;
			RE::BSMultiStreamInstanceTriShape* shape;
			std::vector<std::uint16_t> instances;
			std::vector<Candidate> candidates;
			std::uint32_t sideCount;
			std::size_t firstCandidate = 0;
			std::size_t endCandidate = 0;
			std::uint32_t seed;
			std::uint32_t created = 0;
			bool needsWorldLookup = false;
			std::uint32_t resumeIndex = 0;
			std::uint64_t resumeRandomDraws = 0;
			float minSlope;
			float maxSlope;
			RE::NiPoint2 origin;
			float width;
			float halfSpacing;  // Maximum jitter per axis
			float densityMultiplier = 1.0f;
			std::uint32_t densityPass = 0;
		};

		class BackgroundPriority : public oneapi::tbb::task_scheduler_observer
		{
		public:
			explicit BackgroundPriority(oneapi::tbb::task_arena& arena);
			~BackgroundPriority() override;

			void on_scheduler_entry(bool worker) override;
			void on_scheduler_exit(bool worker) override;

		private:
			inline static thread_local unsigned depth = 0;
			inline static thread_local int previousPriority = THREAD_PRIORITY_ERROR_RETURN;
		};

		struct SharedArena
		{
			explicit SharedArena(unsigned int concurrency);

			oneapi::tbb::task_arena arena;
			BackgroundPriority priority{ arena };
		};

		struct Work
		{
			explicit Work(unsigned int concurrency);

			SharedArena& shared;
			oneapi::tbb::task_group_context context{ oneapi::tbb::task_group_context::isolated };
			oneapi::tbb::task_group tasks{ context };
		};

		struct TerrainSample
		{
			float height = 0.0f;
			RE::NiPoint3 normal;
			RE::NiColorA color{};
		};

		static std::uint64_t SplitMix64(std::uint64_t value) noexcept;
		static std::uint32_t CellSeed(int cellX, int cellY) noexcept;
		static float StoredCoordinate(float value) noexcept;
		static float AdjacentStoredCoordinate(float stored, bool up) noexcept;
		static std::optional<float> StoredCoordinateWithin(float value, float low, float high) noexcept;
		static bool SampleLoadedLand(RE::TESObjectLAND* land, const RE::NiPoint3& position, TerrainSample& sample) noexcept;
		static bool SampleWorldLand(const RE::NiPoint3& position, TerrainSample& sample);
		static RE::GrassParam MakeGrassParam(RE::TESGrass& grass);

		static SharedArena& GetSharedArena(unsigned int concurrency);

		static float NormalPatchHalfWidth(const RE::BGSGrassManager* manager);
		static float PatchHalfWidth(const RE::BGSGrassManager* manager, RE::FormID grassID);
		static bool UseCentredShapes(const RE::BGSGrassManager* manager);  // Centred shapes store positions with finer precision than block corners
		static float CentredOrigin(int cell, int& key, float spacing) noexcept;
		static std::uint32_t SmoothCandidatesPerSide(float spacing, float patchWidth, float patchStride);
		static GrassDensityField::CandidateCounts PatchCandidates(const RE::TESGrass& grass);

		PreparedShape PrepareShape(RE::BGSGrassManager* manager, RE::GrassParam& param, float spacing, bool centred);
		RE::CreateGrassParams MakeSmoothParams(const RE::TESGrass& grass, RE::GrassParam& param, RE::NiPoint3& start) const;
		std::shared_ptr<const GrassDensityField> DensityField(RE::TESObjectLAND* land, RE::FormID grassID);
		bool GenerateSmoothCell();

		void AddCliffGrass(RE::BGSGrassManager* manager, bool fromCache);
		std::optional<std::vector<RE::NiPoint3>> LoadedGrassPositions() const;
		bool AddCliffGrassType(RE::BGSGrassManager* manager, RE::TESGrass& grass, std::uint32_t seed, const CliffSurfaces::Grid& surfaces, const CliffSurfaces::Grid::Area& area, const CliffSurfaces::Grid::LandNeighborhood& land, const std::unordered_set<RE::FormID>* bareCliffs);
		void QueueCliff(const CliffBatch& batch, std::size_t first, std::size_t end);
		void GenerateCliff(Patch& patch) const noexcept;
		float LandShade(float x, float y, float roll, float colorRange) const;

		static void ApplyRuntimeParams(Patch& patch, const RE::CreateGrassParams& params);
		bool Queue(RE::BGSGrassManager* manager, const RE::CreateGrassParams& params, RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t cellSide = 0, std::uint32_t first = 0, std::uint32_t end = 0, const RE::NiPoint2* origin = nullptr, std::uint32_t densityPass = 0);
		Patch& NextPatch(std::size_t candidates);
		void Publish(Patch& patch, std::size_t candidates);
		void Dispatch();
		void Run() noexcept;
		void Flush();
		void CancelWork();
		void ResetBatch();

		void Generate(Patch& patch, bool allowWorldLookup = false) const noexcept;
		void MarkBlockedTextures(Patch& patch) const;
		void Filter(Patch& patch);
		void FilterPatches();
		void CommitPatches();
		void Commit(Patch& patch);
		void Encode(const Candidate& candidate, bool fitsToSlope, std::uint16_t* instance) const noexcept;
		RE::NiPoint3 SlopeTangent(const RE::NiPoint3& normal) const;
		bool AcceptWater(const RE::CreateGrassParams& params, float height) const;

		static std::uint32_t NativeDensityThreshold(const Patch& patch, float column, float row, float reciprocalSide) noexcept;
		static float SampleDensity(const Patch& patch, const RE::NiPoint3& position) noexcept;
		static std::uint32_t SlopeIndex(std::uint32_t degrees);
		static std::pair<float, float> SlopeLimits(std::uint32_t minDegrees, std::uint32_t maxDegrees);  // Reversed bounds: steeper slopes have smaller normal.z
		static float OriginCoordinate(int cell) noexcept;                                                 // Block corner relative to which instances are stored
		static float Shade(const RE::NiColorA& color, float roll, float colorRange) noexcept;             // roll in [-1, 1]

		inline static std::unique_ptr<const Util::CachedFormList> superDenseExceptions;
		inline static GrassTerrainCache terrainCache;
		inline static std::optional<oneapi::tbb::global_control> parallelismControl;
		inline static bool enabled = false;
		inline static std::mutex nativeMutex;  // Keep instanceData locked until AddCellGrass consumes it
		inline static thread_local GrassPatchCreation* current = nullptr;
		inline static thread_local bool holdsNative = false;

		GrassPatchCreation* previous;
		RE::TESObjectCELL* cell;
		bool* abort;
		std::shared_ptr<const RaycastHelper> settings;
		std::shared_ptr<const CliffSurfaces::Grid> cliffSurfaces;
		RE::BGSGrassManager* placementManager = nullptr;
		double scale = 1.0;

		DensityFields densityFields;
		bool smoothReady = false;
		bool smoothCompleted = false;

		std::array<Patch, 64> patches;  // Fixed addresses for worker threads
		std::size_t patchCount = 0;
		std::size_t candidateCount = 0;
		std::uint32_t committedBlades = 0;
		std::atomic<std::size_t> publishedPatches{ 0 };
		std::atomic<std::size_t> nextPatch{ 0 };
		std::atomic<unsigned int> activeCallbacks{ 0 };
		std::unique_ptr<Work> work;
		unsigned int workerCount = 1;
	};
}
