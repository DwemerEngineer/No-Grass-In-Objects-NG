#include "GrassControl/CliffSurfaces.h"

#include "GrassControl/CollisionGrid.h"
#include "GrassControl/Main.h"
#include "GrassControl/RaycastHelper.h"
#include "GrassControl/Util.h"

namespace GrassControl::CliffSurfaces
{
	static std::string EditorIDFor(RE::TESLandTexture* texture)
	{
		if (auto id = clib_util::editorID::get_editorID(texture); !id.empty())
			return id;

		if (const auto* retained = texture->GetFormEditorID(); retained && *retained)
			return retained;

		// LTEX does not retain its editor ID without po3_Tweaks, so fall back to reading EDID from the plugin
		for (auto* source : { texture->GetFile(), texture->GetFile(0) }) {
			if (!source)
				continue;

			auto* file = source->Duplicate();
			if (!file || !file->SeekForm(texture) || !file->SeekNextSubrecordType(FourCC("EDID")))
				continue;

			std::string id(file->GetCurrentSubRecordSize(), '\0');
			if (file->ReadData(id.data(), static_cast<std::uint32_t>(id.size())) && !id.empty())
				return id;
		}

		return {};
	}

	bool IsNoGrassVariant(RE::TESLandTexture* texture)
	{
		return Util::StringHelpers::ToLower(EditorIDFor(texture)).find("nograss") != std::string::npos;
	}

	RE::TESLandTexture* TextureIndex::Find(std::string_view texturePath, bool resolveGrass) const
	{
		const auto path = NormalizeTexturePath(texturePath);
		const auto exact = byPath.find(path);

		if (exact != byPath.end()) {
			if (!resolveGrass)
				return exact->second;

			auto& grass = RE::GetGrassList(exact->second);
			// Do not replace an empty seasonal swap with grass from another texture
			if (!grass.empty() || std::addressof(grass) != std::addressof(exact->second->textureGrassList))
				return exact->second;
		}

		if (const auto it = byStem.find(std::string(FileStem(path))); it != byStem.end())
			return it->second;

		return exact != byPath.end() ? exact->second : nullptr;
	}

	static TextureIndex BuildTextureIndex()
	{
		TextureIndex result;
		auto* data = RE::TESDataHandler::GetSingleton();
		std::unordered_map<const RE::TESFile*, std::size_t> loadOrder;
		std::unordered_map<RE::TESLandTexture*, bool> noGrassVariants;

		for (const auto* file : data->files)
			loadOrder.emplace(file, loadOrder.size() + 1);

		const auto isNoGrass = [&](RE::TESLandTexture* texture) {
			const auto [variant, inserted] = noGrassVariants.try_emplace(texture);
			if (inserted)
				variant->second = IsNoGrassVariant(texture);

			return variant->second;
		};

		const auto orderOf = [&](RE::TESLandTexture* texture) {
			const auto it = loadOrder.find(texture->GetFile());
			return it != loadOrder.end() ? it->second : 0;
		};

		// Prefer textures with grass, then non-NoGrass variants, then later load order
		const auto isBetter = [&](RE::TESLandTexture* candidate, RE::TESLandTexture* current) {
			const bool candidateHasGrass = !candidate->textureGrassList.empty();
			const bool currentHasGrass = !current->textureGrassList.empty();

			if (candidateHasGrass != currentHasGrass)
				return candidateHasGrass;

			const bool candidateNoGrass = isNoGrass(candidate);
			const bool currentNoGrass = isNoGrass(current);

			if (candidateNoGrass != currentNoGrass)
				return !candidateNoGrass;

			return orderOf(candidate) > orderOf(current);
		};

		const auto add = [&](auto& entries, std::string key, RE::TESLandTexture* texture) {
			auto& match = entries[std::move(key)];
			if (!match || isBetter(texture, match))
				match = texture;
		};

		for (auto* landTexture : data->GetFormArray<RE::TESLandTexture>()) {
			if (!landTexture || landTexture->IsDeleted() || !landTexture->textureSet)
				continue;

			const char* diffuse = landTexture->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
			if (!diffuse || !*diffuse)
				continue;

			auto path = NormalizeTexturePath(diffuse);
			add(result.byStem, std::string(FileStem(path)), landTexture);
			add(result.byPath, std::move(path), landTexture);
		}

		logger::info("Indexed {} landscape textures for cliff tops", result.byPath.size());
		return result;
	}

	const TextureIndex& GetTextureIndex()
	{
		static const TextureIndex index = BuildTextureIndex();
		return index;
	}

	static RE::TESLandTexture* LandTextureFor(std::string_view texturePath)
	{
		if (auto* texture = GetTextureIndex().Find(texturePath))
			return texture;

		const auto path = NormalizeTexturePath(texturePath);
		std::scoped_lock lock(unmatchedMutex);
		if (unmatched.insert(path).second)
			logger::info("Cliff texture {} matches no landscape texture", path);

		return nullptr;
	}

	static const CliffObject* CliffRule(const RaycastHelper& settings, RE::FormID formID)
	{
		const auto it = settings.cliffObjects.find(formID);
		return it != settings.cliffObjects.end() ? &it->second : nullptr;
	}

	static std::string_view AlternateTexturePath(const RE::TESModelTextureSwap* swap, std::uint32_t shapeIndex, std::string_view fallback)
	{
		if (!swap)
			return fallback;

		for (std::uint32_t i = 0; i < swap->numAlternateTextures; ++i) {
			const auto& alternate = swap->alternateTextures[i];
			if (alternate.index3D == shapeIndex && alternate.textureSet) {
				const char* path = alternate.textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
				return path ? path : "";
			}
		}

		return fallback;
	}

	static void AddSurface(std::vector<Surface>& surfaces, const CliffObject* rule, std::string_view shape, std::string_view root, std::string_view texture, bool solid,
		std::shared_ptr<const SceneGeometry::TriangleMesh> mesh, std::optional<RE::NiTransform> transform, RE::FormID base, RE::FormID reference, bool emitPatches = true)
	{
		if (!mesh || mesh->indices.empty())
			return;

		const bool allowed = !rule || SceneGeometry::IsShapeAllowed(shape, root, rule->allowedShapes, rule->blockedShapes);
		const bool opaque = !allowed || solid; 	// Excluded shapes block grass even when alpha tested
		auto* landTexture = allowed && !texture.empty() ? LandTextureFor(texture) : nullptr;

		if (landTexture || opaque)
			surfaces.push_back({ std::move(mesh), transform, landTexture, opaque, base, reference, rule ? rule->shapeOverlap : 0.0f, solid, emitPatches });
	}

	static void CollectShapes(RE::NiAVObject* root, RE::FormID base, RE::FormID reference, const CliffObject* rule, std::vector<Surface>& surfaces, bool emitPatches = true)
	{
		const std::string_view rootName = root->name.c_str();
		SceneGeometry::VisitScene(root, MaxNodesPerCliff, true, [&](RE::NiAVObject& object, const RE::NiTransform&) {

			auto* geometry = object.AsGeometry();
			auto* property = geometry && geometry->worldBound.radius > 0.0f ? GetSurfaceShader(*geometry) : nullptr;
			if (!property)
				return true;

			auto mesh = SceneGeometry::CaptureMesh(*geometry->AsTriShape(), geometry->world);

			const char* texture = GetDiffusePath(property);
			const auto* alpha = geometry->GetGeometryRuntimeData().alphaProperty.get();
			const bool solid = !alpha || !alpha->GetAlphaTesting();
			AddSurface(surfaces, rule, geometry->name.c_str(), rootName, texture ? texture : "", solid, std::move(mesh), std::nullopt, base, reference, emitPatches);

			return true;
		});
	}

	template <class F>
	static void ForEachNeighborCell(const RE::TESWorldSpace* world, int cellX, int cellY, F&& visit)
	{
		if (!world)
			return;

		for (int dy = -1; dy <= 1; ++dy) {
			for (int dx = -1; dx <= 1; ++dx) {
				if (dx == 0 && dy == 0)
					continue;

				const RE::CellID key{ static_cast<std::int16_t>(cellY + dy), static_cast<std::int16_t>(cellX + dx) };
				const auto it = world->cellMap.find(key);
				if (auto* neighbor = it != world->cellMap.end() ? it->second : nullptr; neighbor && neighbor->IsAttached())
					visit(*neighbor, dx, dy);
			}
		}
	}

	static std::vector<std::pair<RE::NiPointer<RE::TESObjectREFR>, bool>> CollectCliffReferences(RE::TESObjectCELL* cell, const RE::EXTERIOR_DATA& coordinates, const RaycastHelper& settings)
	{
		std::vector<std::pair<RE::NiPointer<RE::TESObjectREFR>, bool>> references;

		const auto retain = [&](bool own) {
			return [&, own](RE::TESObjectREFR* reference) {
				const auto* base = reference->GetBaseObject();
				// Deleted references never load 3D
				if (base && settings.IsCliff(base->GetFormID()) && !reference->IsDisabled() && !reference->IsDeleted())
					references.emplace_back(reference, own);

				return RE::BSContainer::ForEachResult::kContinue;
			};
		};

		cell->ForEachReference(retain(true));

		const auto* world = cell->GetRuntimeData().worldSpace;
		ForEachNeighborCell(world, coordinates.cellX, coordinates.cellY, [&](RE::TESObjectCELL& neighbor, int, int) {
			neighbor.ForEachReference(retain(false));
		});

		const auto* persistent = world ? world->persistentCell : nullptr;
		if (!persistent)
			return references;

		persistent->ForEachReference([&](RE::TESObjectREFR* reference) {
			const auto position = reference->GetPosition();
			const int refX = static_cast<int>(std::floor(position.x / CollisionGrid::CellGeometry::CellSize));
			const int refY = static_cast<int>(std::floor(position.y / CollisionGrid::CellGeometry::CellSize));

			if (std::abs(refX - coordinates.cellX) > 1 || std::abs(refY - coordinates.cellY) > 1)
				return RE::BSContainer::ForEachResult::kContinue;

			return retain(refX == coordinates.cellX && refY == coordinates.cellY)(reference);
		});

		return references;
	}

	void CaptureTerrain(RE::TESObjectCELL* cell)
	{
		if (!Config::GrassCliffs || !cell || cell->IsInteriorCell())
			return;

		const auto* coordinates = cell->GetCoordinates();
		const auto* world = cell->GetRuntimeData().worldSpace;
		const auto* land = cell->GetRuntimeData().cellLand;
		const auto* data = land ? land->loadedData : nullptr;
		if (!coordinates || !world || !data)
			return;

		const Util::WorldCellKey key{ world->GetFormID(), coordinates->cellX, coordinates->cellY };
		if (terrainHeights.Contains(key))
			return;

		try {
			auto heights = std::make_shared<LandHeightmap>();
			// LAND heights are relative to the base height at 0x49C0
			const float baseHeight = std::bit_cast<float>(static_cast<std::uint32_t>(data->unk49C0));
			for (std::size_t i = 0; i < heights->heights.size(); ++i)
				std::ranges::transform(data->heights[i], heights->heights[i].begin(), [baseHeight](float height) { return height + baseHeight; });

			terrainHeights.Publish(key, std::move(heights));
		} catch (const std::bad_alloc&) {
			logger::warn("Unable to copy terrain heights for cliff grass.");
		}
	}

	Grid::LandNeighborhood GetLandNeighborhood(RE::TESObjectCELL* cell)
	{
		const auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
		const auto* world = cell ? cell->GetRuntimeData().worldSpace : nullptr;
		if (!coordinates || !world)
			return {};

		const Util::WorldCellKey key{ world->GetFormID(), coordinates->cellX, coordinates->cellY };
		return { terrainHeights.Neighborhood(key), key.x, key.y };
	}

	static bool OverlapsBounds(const RE::NiBound& bound, float minX, float minY, float maxX, float maxY)
	{
		return bound.radius > 0.0f &&
		       bound.center.x + bound.radius >= minX && bound.center.x - bound.radius <= maxX &&
		       bound.center.y + bound.radius >= minY && bound.center.y - bound.radius <= maxY;
	}

	static std::vector<Surface> CollectCell(RE::TESObjectCELL* cell, const RaycastHelper& settings, bool& complete)
	{
		complete = true;
		std::vector<Surface> surfaces;
		const auto* coordinates = cell->GetCoordinates();
		if (!coordinates || cell->IsInteriorCell())
			return surfaces;

		const auto references = CollectCliffReferences(cell, *coordinates, settings);
		const auto ownCount = std::ranges::count_if(references, [](const auto& entry) { return entry.second; });
		if (ownCount == 0)
			return surfaces;

		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			complete = false;
			return surfaces;
		}

		constexpr float NeighborMargin = 256.0f;
		const float cellMinX = static_cast<float>(coordinates->cellX) * CollisionGrid::CellGeometry::CellSize - NeighborMargin;
		const float cellMinY = static_cast<float>(coordinates->cellY) * CollisionGrid::CellGeometry::CellSize - NeighborMargin;
		const float cellMaxX = cellMinX + CollisionGrid::CellGeometry::CellSize + 2.0f * NeighborMargin;
		const float cellMaxY = cellMinY + CollisionGrid::CellGeometry::CellSize + 2.0f * NeighborMargin;

		std::uint32_t without3D = 0;

		for (const auto& [reference, own] : references) {
			// Lock the renderer per cliff so rendering can continue between them
			renderer->Lock();
			const stl::scope_exit rendererLock([&] { renderer->Unlock(); });

			RE::NiPointer<RE::NiAVObject> root(reference->Get3D());
			if (!root) {
				without3D += own ? 1 : 0;
				continue;
			}

			if (!own && !OverlapsBounds(root->worldBound, cellMinX, cellMinY, cellMaxX, cellMaxY))
				continue;

			const auto* base = reference->GetBaseObject();
			if (!base)
				continue;

			const auto formID = base->GetFormID();
			CollectShapes(root.get(), formID, reference->GetFormID(), CliffRule(settings, formID), surfaces, own);
		}

		complete = without3D == 0;
		logger::debug("Cliff surfaces in cell ({}, {}): {} cliffs ({} without 3D), {} shapes", coordinates->cellX, coordinates->cellY, ownCount, without3D, surfaces.size());

		return surfaces;
	}

	static std::vector<Surface> CollectPreloaded(RE::TESObjectCELL* cell, const RaycastHelper& settings, bool& complete)
	{
		std::vector<Surface> surfaces;
		const auto geometry = CollisionGrid::Find(*cell);
		complete = geometry != nullptr;
		if (!geometry)
			return surfaces;

		std::uint32_t cliffs = 0;
		for (const auto& object : geometry->Objects()) {
			if (!settings.IsCliff(object.base))
				continue;

			++cliffs;
			const auto* rule = CliffRule(settings, object.base);
			const auto& root = object.model->rootName;
			const auto* base = RE::TESForm::LookupByID<RE::TESBoundObject>(object.base);
			const auto* swap = base ? base->As<RE::TESModelTextureSwap>() : nullptr;

			for (const auto& surface : object.model->Surfaces()) {
				const auto texture = AlternateTexturePath(swap, surface.index, surface.texture);
				AddSurface(surfaces, rule, surface.shape, root, texture, surface.solid, surface.mesh, object.transform, object.base, object.reference);
			}
		}

		if (const auto* coordinates = cliffs ? cell->GetCoordinates() : nullptr)
			logger::debug("Preloaded cliff surfaces in cell ({}, {}): {} cliffs, {} shapes", coordinates->cellX, coordinates->cellY, cliffs, surfaces.size());

		return surfaces;
	}

	static std::pair<RE::NiPoint2, RE::NiPoint2> Footprint(const RE::NiPoint3& point, const RE::NiPoint3& u, const RE::NiPoint3& v)
	{
		return {
			{ std::min({ point.x, point.x + u.x, point.x + v.x }), std::min({ point.y, point.y + u.y, point.y + v.y }) },
			{ std::max({ point.x, point.x + u.x, point.x + v.x }), std::max({ point.y, point.y + u.y, point.y + v.y }) }
		};
	}

	static void AddPatches(Grid::Area& area, std::unordered_set<std::uint64_t>& keys, const RE::NiPoint2& lower, const RE::NiPoint2& upper, std::uint32_t maxTiles)
	{
		const int firstX = static_cast<int>(std::floor(lower.x / Grid::PatchSize));
		const int firstY = static_cast<int>(std::floor(lower.y / Grid::PatchSize));
		const int lastX = static_cast<int>(std::floor(upper.x / Grid::PatchSize));
		const int lastY = static_cast<int>(std::floor(upper.y / Grid::PatchSize));

		// Keep oversized faces as blockers without enumerating their grass patches
		if (static_cast<std::uint64_t>(lastX - firstX + 1) * (lastY - firstY + 1) > maxTiles)
			return;

		for (int x = firstX; x <= lastX; ++x) {
			for (int y = firstY; y <= lastY; ++y) {
				if (keys.insert(Util::PackCellKey64(x, y)).second)
					area.patches.push_back({ x * Grid::PatchSize, y * Grid::PatchSize });
			}
		}
	}

	Grid::Grid(std::span<const Surface> source, bool isComplete) :
		complete(isComplete)
	{
		if (std::ranges::none_of(source, [](const Surface& surface) { return surface.emitPatches && surface.texture != nullptr; }))
			return;

		constexpr std::uint32_t MaxTiles = 65536;
		constexpr float WorldLimit = 32768.0f * CollisionGrid::CellGeometry::CellSize;

		const float inf = std::numeric_limits<float>::infinity();
		RE::NiPoint2 min{ inf, inf };
		RE::NiPoint2 max{ -inf, -inf };

		std::unordered_map<RE::TESLandTexture*, std::size_t> areaByTexture;
		std::vector<std::unordered_set<std::uint64_t>> patchKeys;
		std::vector<RE::NiPoint3> transformed;
		surfaces.reserve(source.size());

		for (std::uint32_t surfaceIndex = 0; surfaceIndex < source.size(); ++surfaceIndex) {
			const auto& surface = source[surfaceIndex];
			surfaces.push_back({ surface.texture, surface.base, surface.reference, surface.overlap, surface.opaque, surface.solid, surface.emitPatches });

			const std::vector<RE::NiPoint3>* vertices = &surface.mesh->vertices;
			if (surface.transform) {
				transformed.clear();
				transformed.reserve(surface.mesh->vertices.size());

				for (const auto& point : surface.mesh->vertices)
					transformed.push_back(*surface.transform * point);
				vertices = &transformed;
			}

			auto areaIndex = areas.size();
			if (surface.emitPatches && surface.texture) {
				const auto [entry, inserted] = areaByTexture.try_emplace(surface.texture, areaIndex);
				areaIndex = entry->second;

				if (inserted) {
					areas.push_back({ surface.texture, {} });
					patchKeys.emplace_back();
				}
			}

			const auto& meshIndices = surface.mesh->indices;
			for (std::size_t i = 0; i < meshIndices.size(); i += 3) {
				const auto point = (*vertices)[meshIndices[i]];

				const auto u = (*vertices)[meshIndices[i + 1]] - point;
				const auto v = (*vertices)[meshIndices[i + 2]] - point;
				auto normal = u.Cross(v);
				const float length = normal.Length();

				if (normal.z == 0.0f || !std::isfinite(length) || !(length > 0.0f) || (normal.z < 0.0f && !surface.opaque))
					continue;

				const float inverseDet = 1.0f / normal.z;
				normal /= length;
				const auto [lower, upper] = Footprint(point, u, v);
				if (!(lower.x >= -WorldLimit && lower.y >= -WorldLimit && upper.x <= WorldLimit && upper.y <= WorldLimit) || !std::isfinite(inverseDet))
					continue;

				triangles.push_back({ point, u, v, normal, inverseDet, surfaceIndex });
				min.x = std::min(min.x, lower.x);
				min.y = std::min(min.y, lower.y);
				max.x = std::max(max.x, upper.x);
				max.y = std::max(max.y, upper.y);

				if (surface.emitPatches && surface.texture && normal.z > 0.0f)
					AddPatches(areas[areaIndex], patchKeys[areaIndex], lower, upper, MaxTiles);
			}
		}

		std::erase_if(areas, [](const Area& area) { return area.patches.empty(); });
		if (areas.empty()) {
			surfaces.clear();
			triangles.clear();
			return;
		}

		origin = { std::floor(min.x / PatchSize) * PatchSize, std::floor(min.y / PatchSize) * PatchSize };
		for (;;) {
			columns = static_cast<std::uint32_t>((max.x - origin.x) / tileSize) + 1;
			rows = static_cast<std::uint32_t>((max.y - origin.y) / tileSize) + 1;
			if (static_cast<std::uint64_t>(columns) * rows <= MaxTiles)
				break;

			tileSize *= 2.0f;
		}

		offsets.resize(static_cast<std::size_t>(columns) * rows + 1);
		const auto tileBounds = [&](const Triangle& triangle) {
			const auto [lower, upper] = Footprint(triangle.point, triangle.u, triangle.v);
			return std::array{
				static_cast<std::uint32_t>((lower.x - origin.x) / tileSize),
				static_cast<std::uint32_t>((lower.y - origin.y) / tileSize),
				static_cast<std::uint32_t>((upper.x - origin.x) / tileSize),
				static_cast<std::uint32_t>((upper.y - origin.y) / tileSize)
			};
		};

		const auto visitTiles = [&](const auto& bounds, const auto& visit) {
			const auto [firstX, firstY, lastX, lastY] = bounds;
			for (auto y = firstY; y <= lastY; ++y) {
				for (auto x = firstX; x <= lastX; ++x)
					visit(y * columns + x);
			}
		};

		constexpr std::uint32_t MaxTileEntries = 1 << 20;
		constexpr std::uint32_t MaxTilesPerTriangle = 256;

		std::uint32_t entries = 0;
		for (std::uint32_t i = 0; i < triangles.size(); ++i) {
			const auto bounds = tileBounds(triangles[i]);
			const auto [firstX, firstY, lastX, lastY] = bounds;
			const auto count = (lastX - firstX + 1) * (lastY - firstY + 1);

			// Store wide triangles once to bound tile storage
			if (count > MaxTilesPerTriangle || count > MaxTileEntries - entries) {
				wideTriangles.push_back(i);
				continue;
			}

			entries += count;
			visitTiles(bounds, [&](auto tile) { ++offsets[tile + 1]; });
		}
		std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());

		indices.resize(entries);
		auto cursor = offsets;
		auto wide = wideTriangles.begin();
		for (std::uint32_t i = 0; i < triangles.size(); ++i) {
			if (wide != wideTriangles.end() && *wide == i) {
				++wide;
				continue;
			}
			visitTiles(tileBounds(triangles[i]), [&](auto tile) { indices[cursor[tile]++] = i; });
		}

		for (auto& area : areas) {
			const auto position = [](const RE::NiPoint2& point) { return std::tie(point.x, point.y); };
			std::ranges::sort(area.patches, {}, position);
		}
	}

	std::optional<float> Grid::Triangle::HeightAt(float x, float y) const
	{
		const float dx = x - point.x;
		const float dy = y - point.y;

		const float alongU = (dx * v.y - dy * v.x) * inverseDet;
		const float alongV = (u.x * dy - u.y * dx) * inverseDet;

		if (alongU < 0.0f || alongV < 0.0f || alongU + alongV > 1.0f)
			return std::nullopt;

		return point.z + alongU * u.z + alongV * v.z;
	}

	std::array<std::span<const std::uint32_t>, 2> Grid::TrianglesAt(float x, float y) const
	{
		const float column = (x - origin.x) / tileSize;
		const float row = (y - origin.y) / tileSize;
		if (!(column >= 0.0f && row >= 0.0f && column < columns && row < rows))
			return {};

		const auto tile = static_cast<std::uint32_t>(row) * columns + static_cast<std::uint32_t>(column);
		return { std::span(indices).subspan(offsets[tile], offsets[tile + 1] - offsets[tile]), wideTriangles };
	}

	float LandHeightmap::Sample(float x, float y) const noexcept
	{
		// The engine selects the preceding square at shared edges
		const int ix = (static_cast<int>(x) - 1) / 128;
		const int iy = (static_cast<int>(y) - 1) / 128;
		const float u = x / 128.0f - ix;
		const float v = y / 128.0f - iy;

		const auto& quad = heights[(iy / 16) * 2 + ix / 16];
		const int index = (iy % 16) * 17 + ix % 16;
		const float h00 = quad[index];
		const float h10 = quad[index + 1];
		const float h01 = quad[index + 17];
		const float h11 = quad[index + 18];

		// Terrain quads alternate their diagonals
		if ((ix + iy) & 1) {
			if (u + v > 1.0f)
				return h11 - ((1.0f - u) * (h11 - h01) + (1.0f - v) * (h11 - h10));

			return h00 + u * (h10 - h00) + v * (h01 - h00);
		}

		if (v >= u)
			return h00 + v * (h01 - h00) + u * (h11 - h01);

		return h00 + u * (h10 - h00) + v * (h11 - h10);
	}

	std::optional<float> Grid::LandNeighborhood::Sample(float x, float y) const noexcept
	{
		constexpr float CellSize = CollisionGrid::CellGeometry::CellSize;
		const float dx = std::floor(x / CellSize) - cellX;
		const float dy = std::floor(y / CellSize) - cellY;
		if (!(std::abs(dx) <= 1.0f && std::abs(dy) <= 1.0f))
			return std::nullopt;

		const auto& land = cells[(static_cast<int>(dy) + 1) * 3 + static_cast<int>(dx) + 1];
		if (!land)
			return std::nullopt;

		return land->Sample(x - (cellX + dx) * CellSize, y - (cellY + dy) * CellSize);
	}

	std::unordered_set<RE::FormID> Grid::BareCliffs(std::span<const RE::NiPoint3> positions, const LandNeighborhood& land) const
	{
		std::unordered_set<RE::FormID> bare;
		for (const auto& surface : surfaces)
			if (surface.emitPatches && surface.texture)
				bare.insert(surface.reference);

		for (const auto& position : positions) {
			if (bare.empty())
				break;

			const auto nearby = TrianglesAt(position.x, position.y);
			if (nearby[0].empty() && nearby[1].empty())
				continue;

			const float terrain = land.Sample(position.x, position.y).value_or(-std::numeric_limits<float>::infinity());
			const float heightTolerance = std::max(2.0f, std::abs(position.z) / 2048.0f);
			if (!(position.z > terrain + heightTolerance))
				continue;

			float closest = position.z - terrain;
			RE::FormID reference = 0;

			for (const auto index : nearby | std::views::join) {
				const auto& triangle = triangles[index];
				const auto& surface = surfaces[triangle.surface];
				if (!surface.texture || triangle.normal.z <= 0.0f)
					continue;

				const auto height = triangle.HeightAt(position.x, position.y);
				if (!height)
					continue;

				const float distance = std::abs(position.z - *height);
				const float tolerance = 16.0f * (std::abs(triangle.normal.x) + std::abs(triangle.normal.y)) + heightTolerance * triangle.normal.z;

				if (distance <= closest && distance * triangle.normal.z <= tolerance) {
					reference = surface.reference;
					closest = distance;
				}
			}

			if (reference)
				bare.erase(reference);
		}

		return bare;
	}

	bool Grid::SupportedAt(float x, float y, RE::TESLandTexture* texture, float height, float distance, const Footing& footing) const
	{
		constexpr float MinWallHeight = 16.0f;
		const float drop = footing.drop;
		const float maxWallHeight = std::max(128.0f, drop * 4.0f);

		const SurfaceInfo* matching = nullptr;
		const SurfaceInfo* cover = nullptr;
		float matchingHeight = -std::numeric_limits<float>::infinity();
		float coverHeight = matchingHeight;
		bool wall = false;

		for (const auto index : TrianglesAt(x, y) | std::views::join) {
			const auto& triangle = triangles[index];
			const auto& surface = surfaces[triangle.surface];
			if (triangle.normal.z <= 0.0f || (!surface.opaque && surface.texture != texture))
				continue;

			const auto z = triangle.HeightAt(x, y);
			if (!z || *z < height - drop)
				continue;

			// Solid ground rising past the drop is a wall the blade leans against
			if (*z > height + drop) {
				if (*z <= height + maxWallHeight)
					wall = wall || surface.solid;
				continue;
			}

			// Any grass-bearing cliff surface provides level support across texture seams
			if (surface.texture && *z > matchingHeight) {
				matching = &surface;
				matchingHeight = *z;
			} else if (!surface.texture && *z > coverHeight) {
				cover = &surface;
				coverHeight = *z;
			}
		}

		if (matching && (!cover || coverHeight - matchingHeight <= matching->overlap))
			return true;

		// Other shapes only support a blade as a steep wall beside it
		if (wall || (cover && cover->solid && coverHeight - height >= std::max(MinWallHeight, distance)))
			return true;

		if (cover)
			return false;

		// Landscape terrain supports cliff edges where the mesh meets the ground
		const auto landHeight = footing.land.Sample(x, y);
		return landHeight && *landHeight >= height - drop && *landHeight <= height + maxWallHeight;
	}

	std::optional<Grid::Sample> Grid::SampleAt(float x, float y, RE::TESLandTexture* texture) const
	{
		const Triangle* topmost = nullptr;
		const Triangle* matching = nullptr;
		float topmostHeight = -std::numeric_limits<float>::infinity();
		float matchingHeight = topmostHeight;

		for (const auto index : TrianglesAt(x, y) | std::views::join) {
			const auto& triangle = triangles[index];
			const auto& surface = surfaces[triangle.surface];
			// Transparent shapes only cover matching textures
			if (!surface.opaque && surface.texture != texture)
				continue;

			const auto z = triangle.HeightAt(x, y);
			if (!z)
				continue;

			if (surface.texture == texture && (!matching || *z > matchingHeight)) {
				matching = &triangle;
				matchingHeight = *z;
			}
			if (*z > topmostHeight || (*z == topmostHeight && (!topmost || surfaces[topmost->surface].texture != texture))) {
				topmost = &triangle;
				topmostHeight = *z;
			}
		}

		// Allow overlays within the configured overlap
		if (topmost && matching && surfaces[topmost->surface].texture != texture && topmostHeight - matchingHeight <= surfaces[matching->surface].overlap) {
			topmost = matching;
			topmostHeight = matchingHeight;
		}

		if (!topmost || topmost->normal.z <= 0.0f)
			return std::nullopt;

		const auto& surface = surfaces[topmost->surface];
		if (surface.texture != texture)
			return std::nullopt;

		return Sample{ { x, y, topmostHeight }, topmost->normal, surface.base, surface.reference };
	}

	std::optional<RE::NiPoint2> Grid::SupportFailVector(const Sample& sample, const Footing& footing, RE::TESLandTexture* texture) const
	{
		if (footing.drop <= 0.0f || footing.reach <= 0.0f)
			return std::nullopt;

		constexpr float MidpointThreshold = 48.0f;
		// cos(22.5 deg), sin(22.5 deg), and cos(45 deg) for the 16-direction unit ring
		constexpr float C22 = 0.92387953f;
		constexpr float S22 = 0.38268343f;
		constexpr float D45 = 0.70710678f;

		// Even indices form the 8-direction ring; all 16 are used for wide meshes
		constexpr std::array<RE::NiPoint2, 16> directions{
			RE::NiPoint2{ 1.0f, 0.0f }, RE::NiPoint2{ C22, S22 },
			RE::NiPoint2{ D45, D45 }, RE::NiPoint2{ S22, C22 },
			RE::NiPoint2{ 0.0f, 1.0f }, RE::NiPoint2{ -S22, C22 },
			RE::NiPoint2{ -D45, D45 }, RE::NiPoint2{ -C22, S22 },
			RE::NiPoint2{ -1.0f, 0.0f }, RE::NiPoint2{ -C22, -S22 },
			RE::NiPoint2{ -D45, -D45 }, RE::NiPoint2{ -S22, -C22 },
			RE::NiPoint2{ 0.0f, -1.0f }, RE::NiPoint2{ S22, -C22 },
			RE::NiPoint2{ D45, -D45 }, RE::NiPoint2{ C22, -S22 }
		};

		const float slopeX = footing.fitsToSlope ? sample.normal.x / sample.normal.z : 0.0f;
		const float slopeY = footing.fitsToSlope ? sample.normal.y / sample.normal.z : 0.0f;
		const auto supported = [&](const RE::NiPoint2& dir, float distance) {
			const float dx = dir.x * distance;
			const float dy = dir.y * distance;
			// Measure drops from the blade plane (tilted when fitting to slope, horizontal otherwise)
			const float height = sample.position.z - (slopeX * dx + slopeY * dy);
			return SupportedAt(sample.position.x + dx, sample.position.y + dy, texture, height, distance, footing);
		};

		const bool wide = footing.reach > MidpointThreshold;
		const std::size_t step = wide ? 1 : 2;

		RE::NiPoint2 inward{};
		bool failed = false;

		for (std::size_t i = 0; i < directions.size(); i += step) {
			const auto& dir = directions[i];
			const bool ok = supported(dir, footing.reach) && (!wide || (i & 1) != 0 || supported(dir, footing.reach * 0.5f));
			if (!ok) {
				failed = true;
				inward.x -= dir.x;
				inward.y -= dir.y;
			}
		}

		return failed ? std::optional(inward) : std::nullopt;
	}

	std::optional<Grid::Sample> Grid::Settle(const Sample& sample, const RE::NiPoint2& center, float step, RE::TESLandTexture* texture, const Footing& footing) const
	{
		if (!footing.Allows(sample.normal))
			return std::nullopt;

		const auto inward = SupportFailVector(sample, footing, texture);
		if (!inward)
			return sample;

		const float half = 0.5f * step;
		const auto tryPoint = [&](float x, float y) -> std::optional<Sample> {
			auto next = SampleAt(x, y, texture);
			if (!next || std::abs(next->position.z - sample.position.z) > footing.drop || !footing.Allows(next->normal))
				return std::nullopt;
			return SupportFailVector(*next, footing, texture) ? std::nullopt : next;
		};

		const float length = std::hypot(inward->x, inward->y);
		if (length <= 1.0e-4f)
			return tryPoint(center.x, center.y);

		const float ix = inward->x / length;
		const float iy = inward->y / length;
		for (const float fraction : { 0.35f, 0.70f, 1.0f }) {
			const float nx = std::clamp(sample.position.x + ix * step * fraction, center.x - half, center.x + half);
			const float ny = std::clamp(sample.position.y + iy * step * fraction, center.y - half, center.y + half);
			
			if (auto next = tryPoint(nx, ny))
				return next;
		}

		return tryPoint(center.x, center.y);
	}

	static std::shared_ptr<const Grid> Build(RE::TESObjectCELL* cell, const RaycastHelper& settings)
	{
		bool complete = false;
		const auto surfaces = cell->IsAttached() ? CollectCell(cell, settings, complete) : CollectPreloaded(cell, settings, complete);
		return std::make_shared<const Grid>(surfaces, complete);
	}

	std::shared_ptr<const Grid> Get(RE::TESObjectCELL* cell, const bool* abort)
	{
		const auto settings = Plugin::GetRaycastSettings();
		if (!settings)
			return std::make_shared<const Grid>();

		const auto formID = cell->GetFormID();
		std::optional<std::promise<std::shared_ptr<const Grid>>> buildPromise;
		std::shared_future<std::shared_ptr<const Grid>> pendingBuild;
		{
			std::scoped_lock lock(mutex);
			if (const auto it = cells.find(formID); it != cells.end())
				return it->second;
			if (const auto it = pendingCells.find(formID); it != pendingCells.end()) {
				pendingBuild = it->second;
			} else {
				auto& promise = buildPromise.emplace();
				pendingCells.emplace(formID, promise.get_future().share());
			}
		}

		if (pendingBuild.valid()) {
			constexpr auto AbortCheckInterval = std::chrono::milliseconds(5);
			constexpr auto MaxWaitForOtherBuild = std::chrono::milliseconds(500);
			const auto buildUncachedAt = std::chrono::steady_clock::now() + MaxWaitForOtherBuild;

			while (pendingBuild.wait_for(AbortCheckInterval) != std::future_status::ready) {
				if (abort && *abort)
					return nullptr;
				if (std::chrono::steady_clock::now() >= buildUncachedAt)
					return Build(cell, *settings);
			}

			// An earlier build can miss cliffs loaded since
			auto grid = pendingBuild.get();
			return grid && grid->Complete() ? grid : Build(cell, *settings);
		}

		std::shared_ptr<const Grid> grid;
		try {
			grid = Build(cell, *settings);
		} catch (...) {
			{
				std::scoped_lock lock(mutex);
				pendingCells.erase(formID);
			}
			buildPromise->set_exception(std::current_exception());
			throw;
		}

		{
			std::scoped_lock lock(mutex);
			const bool stillPending = pendingCells.erase(formID) > 0;
			if (grid->Complete() && stillPending && !Config::GeneratingCache)
				cells.insert_or_assign(formID, grid);
		}

		buildPromise->set_value(grid);
		return grid;
	}

	void Forget(RE::FormID cell)
	{
		std::scoped_lock lock(mutex);
		cells.erase(cell);
		pendingCells.erase(cell);
	}

	void Clear()
	{
		std::scoped_lock lock(mutex);
		// Retain heights for cells whose land stays loaded
		cells.clear();
		pendingCells.clear();
	}
}
