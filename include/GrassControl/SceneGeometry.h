#pragma once

namespace GrassControl::SceneGeometry
{
	inline constexpr std::size_t MaxSceneObjects = 4096;
	inline constexpr std::size_t MaxSceneVertices = 262144;
	inline constexpr std::size_t MaxSceneDepth = 128;

	inline bool MatchesShape(std::string_view name, std::string_view rootName, const std::unordered_set<std::string>& patterns)
	{
		for (const auto& pattern : patterns) {
			if (name == pattern)
				return true;

			if (name.size() == rootName.size() + 1 + pattern.size() &&
				name.starts_with(rootName) && name[rootName.size()] == ':' && name.ends_with(pattern)) {
				return true;
			}
		}

		return false;
	}

	inline bool IsShapeAllowed(std::string_view name, std::string_view rootName,
		const std::unordered_set<std::string>& allowed, const std::unordered_set<std::string>& blocked)
	{
		return (allowed.empty() || MatchesShape(name, rootName, allowed)) && !MatchesShape(name, rootName, blocked);
	}

	// Transforms are relative to the root
	template <class F>
	bool VisitScene(RE::NiAVObject* root, std::size_t maxObjects, bool skipHidden, F&& visit)
	{
		std::size_t budget = maxObjects;
		const auto walk = [&](const auto& self, RE::NiAVObject* object, const RE::NiTransform& toRoot, std::size_t depth) -> bool {
			if (!object || (skipHidden && object->GetFlags().any(RE::NiAVObject::Flag::kHidden)))
				return true;
			if (budget == 0)
				return false;

			--budget;
			if (!visit(*object, toRoot))
				return false;

			auto* node = object->AsNode();
			if (!node || depth + 1 >= MaxSceneDepth)
				return true;

			for (const auto& child : node->GetChildren()) {
				if (child && !self(self, child.get(), toRoot * child->local, depth + 1))
					return false;
			}

			return true;
		};

		return walk(walk, root, {}, 0);
	}

	class TriangleMesh
	{
	public:
		std::vector<RE::NiPoint3> vertices;
		std::vector<std::uint16_t> indices;

		// Returns limit if no closer point is found
		float DistanceSquared(const RE::NiPoint3& position, float limit) const;
		bool IntersectsSegment(const RE::NiPoint3& start, const RE::NiPoint3& end, float radius) const;

	private:
		inline static constexpr std::uint32_t LeafTriangleLimit = 8;

		struct Node
		{
			RE::NiPoint3 min;
			RE::NiPoint3 max;
			std::uint32_t first;
			std::uint32_t count;
			std::uint32_t right = 0;

			bool IsLeaf() const noexcept { return count != 0; }
		};

		void Build() const;
		std::array<RE::NiPoint3, 3> Corners(std::uint32_t triangle) const;
		std::uint32_t BuildNode(std::uint32_t first, std::uint32_t count) const;

		mutable std::once_flag boundsOnce;
		mutable std::vector<std::uint32_t> triangles;
		mutable std::vector<Node> nodes;
	};

	// Triangle indices are omitted when vertexStep > 1
	std::shared_ptr<const TriangleMesh> CaptureMesh(RE::BSTriShape& shape, const RE::NiTransform& transform, std::size_t vertexStep = 1);

	struct ShapeSnapshot
	{
		struct Shape
		{
			std::string name;
			std::shared_ptr<const TriangleMesh> mesh;
		};

		std::string root;
		std::vector<Shape> shapes;
	};

	// Caller holds the renderer lock and keeps the attached root alive
	std::optional<ShapeSnapshot> CaptureShapes(RE::NiAVObject* root);

	bool IsIgnoredShapeHit(const ShapeSnapshot& snapshot, const RE::NiPoint3& position, const RE::NiPoint3& start, const RE::NiPoint3& end, const std::unordered_set<std::string>& ignored, float radius);

	// Allow another matching shape up to tolerance farther than the closest
	bool IsShapeAllowedAt(const ShapeSnapshot& snapshot, const RE::NiPoint3& position, const std::unordered_set<std::string>& allowed, const std::unordered_set<std::string>& blocked, float tolerance);
}
