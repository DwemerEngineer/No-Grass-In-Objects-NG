#pragma once

#include "GrassControl/Util.h"

namespace GrassControl
{
	struct GrassDensityField
	{
		inline static constexpr int CellSide = 33;
		inline static constexpr int Border = 1;
		inline static constexpr int Side = CellSide + 2 * Border;
		inline static constexpr float Step = 128.0f;

		using Warp = std::array<RE::NiPoint2, CellSide * CellSide>;
		using Fields = std::unordered_map<std::uint32_t, std::shared_ptr<const GrassDensityField>>;

		std::array<float, Side * Side> values{};
		std::shared_ptr<const Warp> warp;
		bool hasBorder = false;

		static Warp MakeWarp(int cellX, int cellY) noexcept;
		static GrassDensityField Blend(const std::array<const GrassDensityField*, 9>& fields, const std::array<bool, 9>& present, std::shared_ptr<const Warp> warp = {});
		static std::vector<RE::TESGrass*> TextureGrasses(RE::TESLandTexture* texture);
		// Caller keeps the terrain loaded while reading its texture weights
		static Fields Read(RE::TESObjectLAND* land);
		static Fields BlendNeighborhood(const std::array<std::shared_ptr<const Fields>, 9>& neighbors, std::shared_ptr<const Warp> warp);

		float Sample(float x, float y) const noexcept;  // Cell-relative coordinates

	private:
		RE::NiPoint2 WarpOffset(float x, float y) const noexcept;  // Requires warp
	};

	class GrassTerrainCache
	{
	public:
		using Fields = GrassDensityField::Fields;
		using Snapshot = std::shared_ptr<const Fields>;
		using Key = Util::WorldCellKey;
		inline static constexpr std::size_t Capacity = 256;

		void Publish(std::uint32_t world, int x, int y, Snapshot fields);
		std::array<Snapshot, 9> Neighborhood(std::uint32_t world, int x, int y);
		void Clear();

	private:
		std::mutex mutex;
		Util::EvictingCache<Key, Snapshot, Util::EvictionOrder::Fifo, Key::Hash> tiles;
	};
}
