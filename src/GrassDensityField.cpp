#include "GrassControl/GrassDensityField.h"

#include "GrassControl/Config.h"
#include "GrassControl/Engine.h"
#include "GrassControl/Globals.h"

namespace GrassControl
{
	namespace
	{
		constexpr std::uint64_t SplitMix64(std::uint64_t value) noexcept
		{
			value += 0x9E3779B97F4A7C15ull;
			value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
			value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
			return value ^ (value >> 31);
		}

		// Corners a (0, 0), b (1, 0), c (0, 1), d (1, 1)
		float Bilerp(float a, float b, float c, float d, float tx, float ty) noexcept
		{
			return std::lerp(std::lerp(a, b, tx), std::lerp(c, d, tx), ty);
		}

		constexpr std::size_t NeighborIndex(int dx, int dy) noexcept
		{
			return static_cast<std::size_t>((dy + 1) * 3 + dx + 1);
		}

		float DensityNoise(float x, float y, std::uint64_t salt) noexcept
		{
			const auto corner = [salt](int cornerX, int cornerY) {
				const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cornerX)) << 32) | static_cast<std::uint32_t>(cornerY);
				return static_cast<float>(SplitMix64(key ^ salt) >> 40) * (2.0f / 16777216.0f) - 1.0f;
			};

			const int lowerX = static_cast<int>(std::floor(x));
			const int lowerY = static_cast<int>(std::floor(y));
			const float fractionX = x - static_cast<float>(lowerX);
			const float fractionY = y - static_cast<float>(lowerY);
			const float smoothX = fractionX * fractionX * (3.0f - 2.0f * fractionX);
			const float smoothY = fractionY * fractionY * (3.0f - 2.0f * fractionY);

			return Bilerp(corner(lowerX, lowerY), corner(lowerX + 1, lowerY), corner(lowerX, lowerY + 1), corner(lowerX + 1, lowerY + 1), smoothX, smoothY);
		}
	}

	constexpr float MaxWarpOffset = 64.0f;

	GrassDensityField::Warp GrassDensityField::MakeWarp(int cellX, int cellY) noexcept
	{
		constexpr float MaxOffset = MaxWarpOffset;
		constexpr float LatticePerCell = 8.0f;
		constexpr float LatticePerStep = LatticePerCell / static_cast<float>(CellSide - 1);

		const auto offset = [](float x, float y, std::uint64_t salt) {
			return MaxOffset * (0.75f * DensityNoise(x, y, salt) + 0.25f * DensityNoise(x * 2.0f + 19.25f, y * 2.0f - 7.5f, salt ^ 0xD1B54A32D192ED03ull));
		};

		Warp result;
		for (int y = 0; y < CellSide; ++y) {
			for (int x = 0; x < CellSide; ++x) {
				// Shared edges use the same noise coordinates
				const float latticeX = static_cast<float>(cellX) * LatticePerCell + static_cast<float>(x) * LatticePerStep;
				const float latticeY = static_cast<float>(cellY) * LatticePerCell + static_cast<float>(y) * LatticePerStep;
				result[y * CellSide + x] = { offset(latticeX, latticeY, 0xA24BAED4963EE407ull), offset(latticeX, latticeY, 0x9FB21C651E98DF25ull) };
			}
		}

		return result;
	}

	GrassDensityField GrassDensityField::Blend(const std::array<const GrassDensityField*, 9>& fields, const std::array<bool, 9>& present, std::shared_ptr<const Warp> warp)
	{
		// Neighboring cells share their edge row and column
		constexpr int Stride = CellSide - 1;

		const auto blendPoint = [&](int x, int y, float& value) {
			float sum = 0.0f;
			int count = 0;

			for (int dy = -1; dy <= 1; ++dy) {
				const int sourceY = y - Border - dy * Stride;
				if (sourceY < 0 || sourceY >= CellSide)
					continue;

				for (int dx = -1; dx <= 1; ++dx) {
					const int sourceX = x - Border - dx * Stride;
					const auto neighbor = NeighborIndex(dx, dy);
					if (sourceX < 0 || sourceX >= CellSide || !present[neighbor])
						continue;

					// A present cell without this grass contributes zero
					if (fields[neighbor])
						sum += fields[neighbor]->values[(sourceY + Border) * Side + sourceX + Border];

					++count;
				}
			}

			if (count)
				value = sum / float(count);
			return count != 0;
		};

		GrassDensityField result;
		result.warp = std::move(warp);
		result.hasBorder = true;

		constexpr std::array<std::pair<int, int>, 8> fallbackOffsets{ { { 0, -1 }, { -1, 0 }, { 1, 0 }, { 0, 1 }, { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } } };
		for (int y = 0; y < Side; ++y) {
			for (int x = 0; x < Side; ++x) {
				auto& value = result.values[y * Side + x];
				if (blendPoint(x, y, value))
					continue;

				// Prefer cardinal neighbors when filling the border
				for (const auto& [dx, dy] : fallbackOffsets) {
					if (blendPoint(x + dx, y + dy, value))
						break;
				}
			}
		}

		return result;
	}

	std::vector<RE::TESGrass*> GrassDensityField::TextureGrasses(RE::TESLandTexture* texture)
	{
		std::vector<RE::TESGrass*> result;
		if (!texture)
			return result;

		const auto* setting = globals::settings::maxGrassTypesPerTexture;
		const int maximum = std::max({ 0, setting ? setting->GetInteger() : 2, Config::EnsureMaxGrassTypesPerTextureSetting });
		int used = 0;
		for (auto* grass : RE::GetGrassList(texture)) {
			if (!grass)
				continue;

			// The engine accepts used == maximum
			if (used++ > maximum)
				break;

			const auto* model = grass->GetModel();
			if (model && *model)
				result.push_back(grass);
		}

		return result;
	}

	GrassDensityField::Fields GrassDensityField::Read(RE::TESObjectLAND* land)
	{
		constexpr int PaintedLayers = 6;
		constexpr int BaseLayer = PaintedLayers;
		constexpr int QuadrantSide = 17;
		constexpr int QuadrantVertices = QuadrantSide * QuadrantSide;
		constexpr int PatchStep = 2;
		constexpr int PatchesPerSide = (QuadrantSide - 1) / PatchStep;
		constexpr std::array PatchVertexOffsets{
			0, 1, 2,
			QuadrantSide, QuadrantSide + 1, QuadrantSide + 2,
			2 * QuadrantSide, 2 * QuadrantSide + 1, 2 * QuadrantSide + 2
		};
		constexpr int FullWeight = 255;
		constexpr int MinPaintedWeight = 25;
		constexpr int BaseSubtractedLayers = 5;  // The engine leaves the last painted layer out of base coverage

		const auto* data = land ? land->loadedData : nullptr;
		if (!data)
			return {};

		const auto* setting = globals::settings::grassTextureThreshold;
		const float threshold = setting ? std::max(0.0f, setting->GetFloat()) : 0.0f;
		const float clampedThreshold = threshold > 1.0f ? 0.9f : threshold;
		const auto textureCutoff = static_cast<int>(clampedThreshold * FullWeight);

		struct Coverage
		{
			std::shared_ptr<GrassDensityField> field;
			float density;
			std::array<std::uint8_t, BaseLayer + 1> layerCount{};
		};

		std::unordered_map<RE::FormID, Coverage> coverage;
		std::array<unsigned char, Side * Side> contributors{};

		const auto layerTexture = [&](int quadrant, int layer) {
			if (layer < PaintedLayers)
				return data->quadTextures[quadrant][layer];

			return data->defQuadTextures[quadrant];
		};

		for (int quadrant = 0; quadrant < 4; ++quadrant) {
			for (auto& [id, entry] : coverage)
				entry.layerCount.fill(0);

			for (int layer = 0; layer <= BaseLayer; ++layer) {
				for (const auto* grass : TextureGrasses(layerTexture(quadrant, layer))) {
					auto [it, inserted] = coverage.try_emplace(grass->GetFormID());
					auto& entry = it->second;
					if (inserted) {
						entry.field = std::make_shared<GrassDensityField>();
						entry.density = static_cast<float>(grass->GetDensity()) * 0.01f;
					}
					++entry.layerCount[layer];
				}
			}

			const auto& quadrantWeights = data->percents[quadrant];
			const auto weightAt = [&](int vertex, int layer) {
				return static_cast<std::uint8_t>(quadrantWeights[vertex][layer]);
			};

			std::array<std::uint8_t, QuadrantVertices> paintedLayers{};
			for (int vertex = 0; vertex < QuadrantVertices; ++vertex) {
				for (int layer = 0; layer < PaintedLayers; ++layer) {
					if (weightAt(vertex, layer) > MinPaintedWeight)
						paintedLayers[vertex] |= static_cast<std::uint8_t>(1 << layer);
				}
			}

			struct PatchCoverage
			{
				std::array<std::uint8_t, PaintedLayers> layers{};
				std::uint8_t count = 0;
			};

			// Count patches at each vertex so shared edges can average their coverage
			std::array<PatchCoverage, QuadrantVertices> patches{};
			for (int patchIndex = 0; patchIndex < PatchesPerSide * PatchesPerSide; ++patchIndex) {
				const int x = (patchIndex % PatchesPerSide) * PatchStep;
				const int y = (patchIndex / PatchesPerSide) * PatchStep;
				const int firstVertex = y * QuadrantSide + x;

				std::uint8_t layers = 0;
				for (const int offset : PatchVertexOffsets)
					layers |= paintedLayers[firstVertex + offset];

				for (const int offset : PatchVertexOffsets) {
					auto& patch = patches[firstVertex + offset];
					++patch.count;
					for (int layer = 0; layer < PaintedLayers; ++layer)
						patch.layers[layer] += (layers & (1 << layer)) != 0;
				}
			}

			// Quadrants overlap by one vertex along shared edges
			const int quadrantX = (quadrant % 2) * (QuadrantSide - 1);
			const int quadrantY = (quadrant / 2) * (QuadrantSide - 1);

			for (int y = 0; y < QuadrantSide; ++y) {
				for (int x = 0; x < QuadrantSide; ++x) {
					int subtractedWeight = 0;
					std::array<float, BaseLayer + 1> layerCoverage{};

					const int vertex = y * QuadrantSide + x;
					const auto& patch = patches[vertex];
					const float invPatchCount = 1.0f / patch.count;

					for (int layer = 0; layer < PaintedLayers; ++layer) {
						const auto weight = weightAt(vertex, layer);
						if (layer < BaseSubtractedLayers)
							subtractedWeight += weight;

						// Keep light paint sparse outside qualifying patches
						if (weight > textureCutoff)
							layerCoverage[layer] = std::lerp(static_cast<float>(weight) / FullWeight, 1.0f, patch.layers[layer] * invPatchCount);
					}

					layerCoverage[BaseLayer] = 1.0f - static_cast<float>(subtractedWeight) / FullWeight > clampedThreshold ? 1.0f : 0.0f;

					const int index = (y + quadrantY + Border) * Side + x + quadrantX + Border;
					++contributors[index];

					// Each texture can contribute the same grass type
					for (auto& [id, entry] : coverage) {
						float weight = 0.0f;
						for (int layer = 0; layer <= BaseLayer; ++layer)
							weight += layerCoverage[layer] * entry.layerCount[layer];
						entry.field->values[index] += entry.density * weight;
					}
				}
			}
		}

		Fields fields;
		for (auto& [id, entry] : coverage) {
			for (std::size_t i = 0; i < entry.field->values.size(); ++i) {
				if (contributors[i])
					entry.field->values[i] /= static_cast<float>(contributors[i]);
			}
			fields.emplace(id, std::move(entry.field));
		}

		return fields;
	}

	GrassDensityField::Fields GrassDensityField::BlendNeighborhood(const std::array<std::shared_ptr<const Fields>, 9>& neighbors, std::shared_ptr<const Warp> warp)
	{
		std::array<bool, 9> present{};
		std::unordered_set<RE::FormID> grassTypes;
		for (std::size_t i = 0; i < neighbors.size(); ++i) {
			present[i] = neighbors[i] != nullptr;
			if (!present[i])
				continue;

			for (const auto& [id, field] : *neighbors[i])
				grassTypes.insert(id);
		}

		Fields blended;
		for (const auto id : grassTypes) {
			std::array<const GrassDensityField*, 9> fields{};
			for (std::size_t i = 0; i < neighbors.size(); ++i) {
				if (!neighbors[i])
					continue;

				if (const auto entry = neighbors[i]->find(id); entry != neighbors[i]->end())
					fields[i] = entry->second.get();
			}

			auto field = std::make_shared<GrassDensityField>(Blend(fields, present, warp));
			if (std::ranges::any_of(field->values, [](float value) { return value > 0.0f; }))
				blended.emplace(id, std::move(field));
		}

		return blended;
	}

	RE::NiPoint2 GrassDensityField::WarpOffset(float x, float y) const noexcept
	{
		const float gridX = std::clamp(x / Step, 0.0f, float(CellSide - 1));
		const float gridY = std::clamp(y / Step, 0.0f, float(CellSide - 1));
		const int lowerX = std::min(int(gridX), CellSide - 2);
		const int lowerY = std::min(int(gridY), CellSide - 2);
		const float tx = gridX - float(lowerX);
		const float ty = gridY - float(lowerY);

		const int index = lowerY * CellSide + lowerX;
		const auto& a = (*warp)[index];
		const auto& b = (*warp)[index + 1];
		const auto& c = (*warp)[index + CellSide];
		const auto& d = (*warp)[index + CellSide + 1];

		return { Bilerp(a.x, b.x, c.x, d.x, tx, ty), Bilerp(a.y, b.y, c.y, d.y, tx, ty) };
	}

	float GrassDensityField::MaxIn(float minX, float minY, float maxX, float maxY) const noexcept
	{
		constexpr float nan = std::numeric_limits<float>::quiet_NaN();
		if (!std::isfinite(minX) || !std::isfinite(minY) || !std::isfinite(maxX) || !std::isfinite(maxY))
			return nan;

		const float warpMargin = warp ? MaxWarpOffset + 1.0f : 0.0f;
		const float minimum = hasBorder ? 0.0f : float(Border);
		const float maximum = hasBorder ? float(Side - 1) : float(Side - Border - 1);

		const auto lowerIndex = [&](float coordinate) {
			return std::min(int(std::clamp(coordinate / Step + float(Border), minimum, maximum)), Side - 2);
		};

		const int firstX = lowerIndex(minX - warpMargin);
		const int firstY = lowerIndex(minY - warpMargin);
		const int lastX = lowerIndex(maxX + warpMargin) + 1;
		const int lastY = lowerIndex(maxY + warpMargin) + 1;

		float best = -std::numeric_limits<float>::infinity();
		for (int y = firstY; y <= lastY; ++y) {
			for (int x = firstX; x <= lastX; ++x) {
				const float value = values[y * Side + x];
				
				if (std::isnan(value))
					return nan;
				
				best = std::max(best, value);
			}
		}

		return best;
	}

	float GrassDensityField::Sample(float x, float y) const noexcept
	{
		if (!std::isfinite(x) || !std::isfinite(y))
			return 0.0f;

		if (warp) {
			const auto offset = WarpOffset(x, y);
			x += offset.x;
			y += offset.y;
		}

		// Unblended fields have no border samples
		const float minimum = hasBorder ? 0.0f : float(Border);
		const float maximum = hasBorder ? float(Side - 1) : float(Side - Border - 1);
		const float gridX = std::clamp(x / Step + float(Border), minimum, maximum);
		const float gridY = std::clamp(y / Step + float(Border), minimum, maximum);

		const int lowerX = std::min(int(gridX), Side - 2);
		const int lowerY = std::min(int(gridY), Side - 2);
		const float tx = gridX - float(lowerX);
		const float ty = gridY - float(lowerY);

		const int index = lowerY * Side + lowerX;
		return Bilerp(values[index], values[index + 1], values[index + Side], values[index + Side + 1], tx, ty);
	}
}
