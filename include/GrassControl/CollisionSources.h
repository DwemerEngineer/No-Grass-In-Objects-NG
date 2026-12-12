#pragma once

#include "GrassControl/SceneGeometry.h"
#include "GrassControl/Util.h"

namespace GrassControl::CollisionGrid
{
	struct Bounds
	{
		RE::NiPoint3 min{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
		RE::NiPoint3 max{ -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };

		void Add(const RE::NiPoint3& point);
		[[nodiscard]] bool Valid() const { return min.x <= max.x; }
		[[nodiscard]] Bounds Transformed(const RE::NiTransform& transform) const;
	};

	struct Model
	{
		struct Body
		{
			const RE::hkpShape* shape = nullptr;
			RE::NiTransform toModel;
			bool hasOffset = false;
			RE::NiMatrix3 offsetRotation;
			RE::NiPoint3 offsetTranslation;
			std::uint32_t layer = 0;
			Bounds bounds;
		};

		struct Surface
		{
			std::string shape;
			std::string texture;
			std::shared_ptr<const SceneGeometry::TriangleMesh> mesh;
			std::uint32_t index = 0;
			// Not alpha tested
			bool solid = true;
		};

		std::string rootName;
		std::vector<Body> bodies;
		RE::NiPointer<RE::NiNode> root;

		const SceneGeometry::ShapeSnapshot& Shapes() const;
		const std::vector<Surface>& Surfaces() const;

	private:
		void CaptureGeometry() const;

		mutable std::once_flag geometryOnce;
		mutable SceneGeometry::ShapeSnapshot shapes;
		mutable std::vector<Surface> surfaces;
	};

	class ModelCache
	{
	public:
		static ModelCache& Get()
		{
			static ModelCache instance;
			return instance;
		}

		std::shared_ptr<const Model> Load(std::string_view requestedPath);

	private:
		inline static constexpr std::size_t Capacity = 2048;

		// Return nullopt to retry later instead of caching the failure
		std::optional<std::shared_ptr<const Model>> LoadModel(const std::string& path) const;

		std::mutex mutex;
		Util::EvictingCache<std::string, std::shared_ptr<const Model>, Util::EvictionOrder::Lru> entries;
		std::unordered_map<std::string, std::shared_future<std::shared_ptr<const Model>>> pendingLoads;
		mutable std::atomic<std::uint32_t> loadFailureCount{ 0 };
	};

	struct Placement
	{
		RE::FormID reference = 0;
		RE::FormID base = 0;
		RE::NiPoint3 position;
		RE::NiPoint3 angle;
		float scale = 1.0f;
	};

	using Placements = std::vector<Placement>;

	namespace PlacementReader
	{
		// Returns std::nullopt until persistent references are available
		std::optional<Placements> Read(RE::TESWorldSpace* world, int x, int y);

		void Clear();
	}
}
