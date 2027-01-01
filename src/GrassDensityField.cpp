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

	// Scale each patch to the engine's instance count for all of its grass types
	GrassDensityField::Fields GrassDensityField::Read(RE::TESObjectLAND* land, const CountCandidates& countCandidates)
	{
		constexpr int PaintedLayers = 6;
		constexpr int QuadrantSide = 17;
		constexpr int QuadrantVertices = QuadrantSide * QuadrantSide;
		constexpr int PatchStep = 2;
		constexpr int PatchesPerSide = (QuadrantSide - 1) / PatchStep;
		constexpr std::array PatchVertexOffsets{
			0, 1, 2,
			QuadrantSide, QuadrantSide + 1, QuadrantSide + 2,
			2 * QuadrantSide, 2 * QuadrantSide + 1, 2 * QuadrantSide + 2
		};
		constexpr std::size_t PatchVertices = PatchVertexOffsets.size();
		constexpr float FullWeight = 255.0f;
		constexpr float PaintFadeStart = 12.5f;  // Centers the fade on the engine's paint cutoff of 25
		constexpr float PaintFadeWidth = 26.0f;
		constexpr int BaseSubtractedLayers = 5;  // The engine leaves the last painted layer out of base coverage

		const auto* data = land ? land->loadedData : nullptr;
		if (!data)
			return {};

		const auto* setting = globals::settings::grassTextureThreshold;
		const float threshold = setting ? std::max(0.0f, setting->GetFloat()) : 0.0f;
		const float clampedThreshold = threshold > 1.0f ? 0.9f : threshold;
		const auto textureCutoff = static_cast<int>(clampedThreshold * FullWeight);

		struct TextureGrass
		{
			RE::FormID id;
			float density;
			float chance;  // The engine places at most one instance per candidate
			CandidateCounts candidates;
		};

		std::unordered_map<RE::FormID, std::shared_ptr<GrassDensityField>> coverage;
		std::array<unsigned char, Side * Side> contributors{};

		for (int quadrant = 0; quadrant < 4; ++quadrant) {
			const auto& weights = data->percents[quadrant];
			const auto weightAt = [&](int vertex, int layer) {
				return static_cast<std::uint8_t>(weights[vertex][layer]);
			};

			// Base texture first, then the painted layers
			std::array<std::vector<TextureGrass>, PaintedLayers + 1> textures;
			for (int texture = 0; texture <= PaintedLayers; ++texture) {
				for (const auto* grass : TextureGrasses(texture ? data->quadTextures[quadrant][texture - 1] : data->defQuadTextures[quadrant])) {
					const float density = static_cast<float>(grass->GetDensity()) * 0.01f;
					textures[texture].push_back({ grass->GetFormID(), density, std::min(density, 1.0f), countCandidates(*grass) });
				}
			}

			std::unordered_map<RE::FormID, std::array<float, QuadrantVertices>> sums;
			std::array<std::uint8_t, QuadrantVertices> patchCount{};

			for (int patchIndex = 0; patchIndex < PatchesPerSide * PatchesPerSide; ++patchIndex) {
				const int firstVertex = (patchIndex / PatchesPerSide) * PatchStep * QuadrantSide + (patchIndex % PatchesPerSide) * PatchStep;

				std::array<std::array<float, PatchVertices>, PaintedLayers + 1> textureCoverage{};
				std::array<float, PaintedLayers + 1> meanCoverage{};

				const auto growsHere = [&](const TextureGrass& grass, int texture) {
					// The engine drops a grass whose mean patch density is below the threshold
					const float density = grass.density * meanCoverage[texture];
					return density > 0.0f && density >= clampedThreshold;
				};

				float engineTotal = 0.0f;
				float smoothTotal = 0.0f;

				for (int texture = 0; texture <= PaintedLayers; ++texture) {
					float painted = 1.0f;
					if (texture) {
						int strongest = 0;
						for (const int offset : PatchVertexOffsets)
							strongest = std::max<int>(strongest, weightAt(firstVertex + offset, texture - 1));
						painted = std::clamp((static_cast<float>(strongest) - PaintFadeStart) / PaintFadeWidth, 0.0f, 1.0f);
					}

					for (std::size_t i = 0; i < PatchVertices; ++i) {
						const int vertex = firstVertex + PatchVertexOffsets[i];
						auto& value = textureCoverage[texture][i];
						if (texture) {
							// Keep light paint sparse
							const int weight = weightAt(vertex, texture - 1);
							value = weight > textureCutoff ? std::lerp(static_cast<float>(weight) / FullWeight, 1.0f, painted) : 0.0f;
						} else {
							int subtracted = 0;
							for (int layer = 0; layer < BaseSubtractedLayers; ++layer)
								subtracted += weightAt(vertex, layer);
							value = 1.0f - static_cast<float>(subtracted) / FullWeight > clampedThreshold ? 1.0f : 0.0f;
						}
						meanCoverage[texture] += value / static_cast<float>(PatchVertices);
					}

					for (const auto& grass : textures[texture]) {
						if (!growsHere(grass, texture))
							continue;

						const float expected = grass.chance * meanCoverage[texture];
						engineTotal += expected * grass.candidates.engine;
						smoothTotal += expected * grass.candidates.smooth;
					}
				}

				const float share = smoothTotal > 0.0f ? engineTotal / smoothTotal : 0.0f;

				for (int texture = 0; texture <= PaintedLayers; ++texture) {
					for (const auto& grass : textures[texture]) {
						if (!growsHere(grass, texture))
							continue;

						auto& sum = sums.try_emplace(grass.id).first->second;
						for (std::size_t i = 0; i < PatchVertices; ++i)
							sum[firstVertex + PatchVertexOffsets[i]] += grass.chance * textureCoverage[texture][i] * share;
					}
				}

				for (const int offset : PatchVertexOffsets)
					++patchCount[firstVertex + offset];
			}

			// Quadrants overlap by one vertex along shared edges
			const int quadrantX = (quadrant % 2) * (QuadrantSide - 1);
			const int quadrantY = (quadrant / 2) * (QuadrantSide - 1);
			const auto fieldIndex = [&](int vertex) {
				return (vertex / QuadrantSide + quadrantY + Border) * Side + vertex % QuadrantSide + quadrantX + Border;
			};

			for (int vertex = 0; vertex < QuadrantVertices; ++vertex)
				++contributors[fieldIndex(vertex)];

			for (const auto& [id, sum] : sums) {
				auto& field = coverage[id];
				if (!field)
					field = std::make_shared<GrassDensityField>();

				for (int vertex = 0; vertex < QuadrantVertices; ++vertex)
					field->values[fieldIndex(vertex)] += sum[vertex] / static_cast<float>(patchCount[vertex]);
			}
		}

		Fields fields;
		for (auto& [id, field] : coverage) {
			for (std::size_t i = 0; i < field->values.size(); ++i) {
				if (contributors[i])
					field->values[i] /= static_cast<float>(contributors[i]);
			}
			fields.emplace(id, std::move(field));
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
