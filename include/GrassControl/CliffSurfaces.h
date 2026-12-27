#pragma once

#include "GrassControl/DistantGrass.h"
#include "GrassControl/Engine.h"
#include "GrassControl/SceneGeometry.h"
#include "GrassControl/Util.h"

namespace GrassControl::CliffSurfaces
{
	struct Surface
	{
		std::shared_ptr<const SceneGeometry::TriangleMesh> mesh;
		// Empty when mesh vertices are already in world space
		std::optional<RE::NiTransform> transform;
		RE::TESLandTexture* texture = nullptr;
		bool opaque = true;
		RE::FormID base = 0;
		RE::FormID reference = 0;
		// Maximum overlay thickness that allows grass
		float overlap = 0.0f;
		// Opaque geometry that can support grass
		bool solid = true;
		// Whether this surface generates grass patches for the cell
		bool emitPatches = true;
	};

	struct LandHeightmap
	{
		std::array<std::array<float, 289>, 4> heights;

		float Sample(float x, float y) const noexcept;
	};

	// Index cliff triangles by ground-plane tile
	class Grid
	{
	public:
		inline static constexpr float PatchSize = 128.0f;

		struct Area
		{
			RE::TESLandTexture* texture;
			std::vector<RE::NiPoint2> patches;
		};

		struct Sample
		{
			RE::NiPoint3 position;
			RE::NiPoint3 normal;
			RE::FormID base = 0;
			RE::FormID reference = 0;
		};

		struct LandNeighborhood
		{
			std::array<std::shared_ptr<const LandHeightmap>, 9> cells{};
			std::int32_t cellX = 0;
			std::int32_t cellY = 0;

			std::optional<float> Sample(float x, float y) const noexcept;
		};

		struct Footing
		{
			const LandNeighborhood& land;
			float reach;
			float drop;
			float minSlope;
			float maxSlope;
			bool fitsToSlope = true;

			bool Allows(const RE::NiPoint3& normal) const { return normal.z >= minSlope && normal.z <= maxSlope; }
		};

		explicit Grid(std::span<const Surface> source = {}, bool complete = false);

		bool Complete() const { return complete; }

		const std::vector<Area>& Areas() const { return areas; }
		std::unordered_set<RE::FormID> BareCliffs(std::span<const RE::NiPoint3> positions, const LandNeighborhood& land) const;
		// Topmost upward face at a point, if it carries the texture
		std::optional<Sample> SampleAt(float x, float y, RE::TESLandTexture* texture) const;
		// Move poorly supported samples toward the grid square center
		std::optional<Sample> Settle(const Sample& sample, const RE::NiPoint2& center, float step, RE::TESLandTexture* texture, const Footing& footing) const;

	private:
		struct SurfaceInfo
		{
			RE::TESLandTexture* texture = nullptr;
			RE::FormID base = 0;
			RE::FormID reference = 0;
			float overlap = 0.0f;
			bool opaque = true;
			bool solid = true;
			bool emitPatches = true;
		};

		struct Triangle
		{
			std::optional<float> HeightAt(float x, float y) const;

			RE::NiPoint3 point;
			RE::NiPoint3 u;
			RE::NiPoint3 v;
			RE::NiPoint3 normal;
			float inverseDet;
			std::uint32_t surface;
		};

		std::array<std::span<const std::uint32_t>, 2> TrianglesAt(float x, float y) const;
		// Whether a grass surface, wall, or terrain lies within drop of the expected height
		bool SupportedAt(float x, float y, RE::TESLandTexture* texture, float height, float distance, const Footing& footing) const;
		// Return inward nudge direction on failure, or nullopt when fully supported
		std::optional<RE::NiPoint2> SupportFailVector(const Sample& sample, const Footing& footing, RE::TESLandTexture* texture) const;

		bool complete;
		std::vector<SurfaceInfo> surfaces;
		std::vector<Triangle> triangles;
		std::vector<Area> areas;
		std::vector<std::uint32_t> offsets;
		std::vector<std::uint32_t> indices;
		std::vector<std::uint32_t> wideTriangles;
		RE::NiPoint2 origin{};
		float tileSize = 16.0f;
		std::uint32_t columns = 0;
		std::uint32_t rows = 0;
	};

	struct TextureIndex
	{
		std::unordered_map<std::string, RE::TESLandTexture*> byPath;
		std::unordered_map<std::string, RE::TESLandTexture*> byStem;

		RE::TESLandTexture* Find(std::string_view texturePath, bool resolveGrass = false) const;
	};

	inline constexpr std::uint32_t MaxNodesPerCliff = 4096;

	inline std::mutex mutex;
	// Keep heights for the previous grid while loading the next
	inline constexpr std::size_t MaxTerrainHeights = 2 * (2 * DistantGrass::MaxGrassGridRadius + 3) * (2 * DistantGrass::MaxGrassGridRadius + 3);
	inline Util::TerrainCache<LandHeightmap, MaxTerrainHeights, Util::EvictionOrder::Lru> terrainHeights;
	inline std::unordered_map<RE::FormID, std::shared_ptr<const Grid>> cells;
	inline std::unordered_map<RE::FormID, std::shared_future<std::shared_ptr<const Grid>>> pendingCells;
	inline std::mutex unmatchedMutex;
	inline std::unordered_set<std::string> unmatched;

	inline const char* GetDiffusePath(RE::BSLightingShaderProperty* property)
	{
		if (auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(property->material); material && material->textureSet) {
			if (const char* path = material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse); path && *path)
				return path;
		}

		const auto* texture = property->GetBaseTexture();
		return texture && !texture->name.empty() ? texture->name.c_str() : nullptr;
	}

	inline RE::BSLightingShaderProperty* GetSurfaceShader(RE::BSGeometry& geometry)
	{
		if (!geometry.AsTriShape() || geometry.GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return nullptr;

		const auto& runtime = geometry.GetGeometryRuntimeData();
		auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get());
		using enum RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property || property->flags.none(kZBufferWrite) || property->flags.any(kSkinned, kDecal, kDynamicDecal, kTreeAnim, kRefraction, kTempRefraction))
			return nullptr;

		// Alpha-tested cliff edges can also use alpha blending
		const auto* alpha = runtime.alphaProperty.get();
		return alpha && alpha->GetAlphaBlending() && !alpha->GetAlphaTesting() ? nullptr : property;
	}

	inline std::string NormalizeTexturePath(std::string_view path)
	{
		std::string result = Util::StringHelpers::NormalizePath(path);

		for (const std::string_view prefix : { "data\\", "textures\\" }) {
			if (result.starts_with(prefix))
				result.erase(0, prefix.size());
		}

		if (const auto dot = result.rfind('.'); dot != std::string::npos && result.find('\\', dot) == std::string::npos)
			result.resize(dot);

		return result;
	}

	inline std::string_view FileStem(std::string_view normalized)
	{
		const auto slash = normalized.rfind('\\');
		return slash == std::string_view::npos ? normalized : normalized.substr(slash + 1);
	}

	bool IsNoGrassVariant(RE::TESLandTexture* texture);

	const TextureIndex& GetTextureIndex();

	// Caller keeps the terrain loaded
	void CaptureTerrain(RE::TESObjectCELL* cell);
	Grid::LandNeighborhood GetLandNeighborhood(RE::TESObjectCELL* cell);

	// Null if aborted while another thread builds the cell
	std::shared_ptr<const Grid> Get(RE::TESObjectCELL* cell, const bool* abort = nullptr);

	void Forget(RE::FormID cell);

	void Clear();
}
