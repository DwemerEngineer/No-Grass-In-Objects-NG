#include "GrassControl/CliffSurfaces.h"

#include "GrassControl/CollisionGrid.h"
#include "GrassControl/Main.h"
#include "GrassControl/RaycastHelper.h"
#include "GrassControl/Util.h"

namespace GrassControl::CliffSurfaces
{
	bool IsNoGrassVariant(RE::TESLandTexture* texture)
	{
		std::string editorID = clib_util::editorID::get_editorID(texture);
		if (editorID.empty()) {
			if (const auto* retainedID = texture->GetFormEditorID(); retainedID && *retainedID)
				editorID = retainedID;
		}

		// LTEX does not retain its editor ID without po3_Tweaks, so fall back to reading EDID from the plugin
		if (editorID.empty()) {
			for (auto* source : { texture->GetFile(), texture->GetFile(0) }) {
				if (!source)
					continue;

				auto* file = source->Duplicate();
				if (!file || !file->SeekForm(texture) || !file->SeekNextSubrecordType(FourCC("EDID")))
					continue;

				editorID.resize(file->GetCurrentSubRecordSize());
				if (!file->ReadData(editorID.data(), static_cast<std::uint32_t>(editorID.size())))
					editorID.clear();

				if (!editorID.empty())
					break;
			}
		}

		return Util::StringHelpers::ToLower(editorID).find("nograss") != std::string::npos;
	}

	RE::TESLandTexture* TextureIndex::Find(std::string_view texturePath) const
	{
		const auto path = NormalizeTexturePath(texturePath);
		const auto exact = byPath.find(path);

		if (exact != byPath.end()) {
			auto& grass = RE::GetGrassList(exact->second);
			// Do not replace an empty seasonal swap with grass from another texture
			if (!grass.empty() || std::addressof(grass) != std::addressof(exact->second->textureGrassList))
				return exact->second;
		}

		if (const auto it = byStem.find(std::string(FileStem(path))); it != byStem.end())
			return it->second;

		return exact != byPath.end() ? exact->second : nullptr;
	}

	const TextureIndex& GetTextureIndex()
	{
		static const TextureIndex index = [] {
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

				// Grass overrides can populate NoGrass textures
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
		}();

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
		std::shared_ptr<const SceneGeometry::TriangleMesh> mesh, std::optional<RE::NiTransform> transform, RE::FormID base, RE::FormID reference)
	{
		if (!mesh || mesh->indices.empty())
			return;

		const bool allowed = !rule || SceneGeometry::IsShapeAllowed(shape, root, rule->allowedShapes, rule->blockedShapes);
		// Excluded shapes block grass even when alpha tested
		const bool opaque = !allowed || solid;
		auto* landTexture = allowed && !texture.empty() ? LandTextureFor(texture) : nullptr;
		if (landTexture || opaque)
			surfaces.push_back({ std::move(mesh), transform, landTexture, opaque, base, reference, rule ? rule->shapeOverlap : 0.0f, solid });
	}

	static void CollectShapes(RE::NiAVObject* root, RE::FormID base, RE::FormID reference, const CliffObject* rule, std::vector<Surface>& surfaces)
	{
		const std::string_view rootName = root->name.c_str();
		SceneGeometry::VisitScene(root, MaxNodesPerCliff, true, [&](RE::NiAVObject& object, const RE::NiTransform&) {
			auto* geometry = object.AsGeometry();
			auto* property = geometry && geometry->worldBound.radius > 0.0f ? GetSurfaceShader(*geometry) : nullptr;
			if (!property)
				return true;

			const char* texture = GetDiffusePath(property);
			const auto* alpha = geometry->GetGeometryRuntimeData().alphaProperty.get();
			const bool solid = !alpha || !alpha->GetAlphaTesting();
			auto mesh = SceneGeometry::CaptureMesh(*geometry->AsTriShape(), geometry->world);
			AddSurface(surfaces, rule, geometry->name.c_str(), rootName, texture ? texture : "", solid, std::move(mesh), std::nullopt, base, reference);
			return true;
		});
	}

	static std::vector<RE::NiPointer<RE::TESObjectREFR>> CollectCliffReferences(RE::TESObjectCELL* cell, const RE::EXTERIOR_DATA& coordinates, const RaycastHelper& settings)
	{
		std::vector<RE::NiPointer<RE::TESObjectREFR>> references;
		const auto retain = [&](RE::TESObjectREFR* reference) {
			const auto* base = reference->GetBaseObject();
			if (base && settings.IsCliff(base->GetFormID()) && !reference->IsDisabled())
				references.emplace_back(reference);

			return RE::BSContainer::ForEachResult::kContinue;
		};

		cell->ForEachReference(retain);

		const auto* world = cell->GetRuntimeData().worldSpace;
		if (const auto* persistent = world ? world->persistentCell : nullptr) {
			persistent->ForEachReference([&](RE::TESObjectREFR* reference) {
				const auto position = reference->GetPosition();
				if (std::floor(position.x / 4096.0f) != static_cast<float>(coordinates.cellX) ||
					std::floor(position.y / 4096.0f) != static_cast<float>(coordinates.cellY)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}

				return retain(reference);
			});
		}

		return references;
	}

	static std::vector<Surface> CollectCell(RE::TESObjectCELL* cell, const RaycastHelper& settings, bool& complete)
	{
		complete = true;
		std::vector<Surface> surfaces;
		const auto* coordinates = cell->GetCoordinates();
		if (!coordinates || cell->IsInteriorCell())
			return surfaces;

		const auto references = CollectCliffReferences(cell, *coordinates, settings);
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			complete = false;
			return surfaces;
		}

		std::uint32_t without3D = 0;
		{
			renderer->Lock();
			const stl::scope_exit rendererLock([&] { renderer->Unlock(); });
			for (const auto& reference : references) {
				RE::NiPointer<RE::NiAVObject> root(reference->Get3D());
				if (!root) {
					++without3D;
					continue;
				}

				const auto* base = reference->GetBaseObject();
				if (!base)
					continue;

				const auto formID = base->GetFormID();
				CollectShapes(root.get(), formID, reference->GetFormID(), CliffRule(settings, formID), surfaces);
			}
		}

		complete = without3D == 0;
		if (!references.empty())
			logger::debug("Cliff surfaces in cell ({}, {}): {} cliffs ({} without 3D), {} shapes", coordinates->cellX, coordinates->cellY, references.size(), without3D, surfaces.size());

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

	Grid::Grid(std::span<const Surface> source)
	{
		if (std::ranges::none_of(source, [](const Surface& surface) { return surface.texture != nullptr; }))
			return;

		constexpr std::uint32_t MaxTiles = 65536;
		constexpr std::uint32_t MaxTileEntries = 1 << 20;
		constexpr std::uint32_t MaxTilesPerTriangle = 256;
		constexpr float WorldLimit = 32768.0f * CollisionGrid::CellGeometry::CellSize;
		const float inf = std::numeric_limits<float>::infinity();
		RE::NiPoint2 min{ inf, inf }, max{ -inf, -inf };
		std::unordered_map<RE::TESLandTexture*, std::size_t> areaByTexture;
		std::vector<std::unordered_set<std::uint64_t>> patchKeys;
		std::vector<RE::NiPoint3> transformed;
		surfaces.reserve(source.size());

		for (std::uint32_t surfaceIndex = 0; surfaceIndex < source.size(); ++surfaceIndex) {
			const auto& surface = source[surfaceIndex];
			surfaces.push_back({ surface.texture, surface.base, surface.reference, surface.overlap, surface.opaque, surface.solid });

			const std::vector<RE::NiPoint3>* vertices = &surface.mesh->vertices;
			if (surface.transform) {
				transformed.clear();
				transformed.reserve(surface.mesh->vertices.size());
				for (const auto& point : surface.mesh->vertices)
					transformed.push_back(*surface.transform * point);
				vertices = &transformed;
			}

			auto areaIndex = areas.size();
			if (surface.texture) {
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

				if (surface.texture && normal.z > 0.0f) {
					const int firstX = static_cast<int>(std::floor(lower.x / PatchSize));
					const int firstY = static_cast<int>(std::floor(lower.y / PatchSize));
					const int lastX = static_cast<int>(std::floor(upper.x / PatchSize));
					const int lastY = static_cast<int>(std::floor(upper.y / PatchSize));
					// Keep oversized faces as blockers without enumerating their grass patches
					if (static_cast<std::uint64_t>(lastX - firstX + 1) * (lastY - firstY + 1) > MaxTiles)
						continue;

					for (int x = firstX; x <= lastX; ++x) {
						for (int y = firstY; y <= lastY; ++y) {
							if (patchKeys[areaIndex].insert(Util::PackCellKey64(x, y)).second)
								areas[areaIndex].patches.push_back({ x * PatchSize, y * PatchSize });
						}
					}
				}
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

	bool Grid::SupportedAt(float x, float y, RE::TESLandTexture* texture, float height, float drop, float distance) const
	{
		constexpr float MinWallHeight = 16.0f;
		const SurfaceInfo* matching = nullptr;
		const SurfaceInfo* cover = nullptr;
		float matchingHeight = -std::numeric_limits<float>::infinity();
		float coverHeight = matchingHeight;

		for (const auto index : TrianglesAt(x, y) | std::views::join) {
			const auto& triangle = triangles[index];
			const auto& surface = surfaces[triangle.surface];
			if (triangle.normal.z <= 0.0f || (!surface.opaque && surface.texture != texture))
				continue;

			const auto z = triangle.HeightAt(x, y);
			if (!z || *z < height - drop || *z > height + drop)
				continue;

			if (surface.texture == texture) {
				if (*z > matchingHeight) {
					matching = &surface;
					matchingHeight = *z;
				}
			} else if (*z > coverHeight) {
				cover = &surface;
				coverHeight = *z;
			}
		}

		if (matching && (!cover || coverHeight - matchingHeight <= matching->overlap))
			return true;

		// Other shapes only support a blade as a steep wall beside it
		return cover && cover->solid && coverHeight - height >= std::max(MinWallHeight, distance);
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

	std::optional<int> Grid::SupportMisses(const Sample& sample, const Footing& footing, RE::TESLandTexture* texture, int maxMisses) const
	{
		if (footing.drop <= 0.0f || footing.reach <= 0.0f)
			return 0;

		constexpr std::array<RE::NiPoint2, 4> directions{
			RE::NiPoint2{ 1.0f, 0.0f },
			RE::NiPoint2{ -1.0f, 0.0f },
			RE::NiPoint2{ 0.0f, 1.0f },
			RE::NiPoint2{ 0.0f, -1.0f }
		};

		const float slopeX = sample.normal.x / sample.normal.z;
		const float slopeY = sample.normal.y / sample.normal.z;
		const auto supported = [&](const RE::NiPoint2& direction, float distance) {
			const float dx = direction.x * distance;
			const float dy = direction.y * distance;
			// Measure drops from the supporting plane to allow continuous slopes
			const float height = sample.position.z - (slopeX * dx + slopeY * dy);
			return SupportedAt(sample.position.x + dx, sample.position.y + dy, texture, height, footing.drop, distance);
		};

		int misses = 0;
		for (const auto& direction : directions) {
			if (!supported(direction, footing.reach * 0.5f))
				return std::nullopt;
			if (!supported(direction, footing.reach) && ++misses > maxMisses)
				return std::nullopt;
		}
		return misses;
	}

	std::optional<Grid::Sample> Grid::Settle(const Sample& sample, const RE::NiPoint2& center, float step, RE::TESLandTexture* texture, const Footing& footing) const
	{
		if (!footing.Allows(sample.normal))
			return std::nullopt;

		auto misses = SupportMisses(sample, footing, texture);
		if (misses && *misses == 0)
			return sample;

		constexpr std::array<RE::NiPoint2, 5> offsets{
			RE::NiPoint2{ 0.0f, 0.0f },
			RE::NiPoint2{ -0.375f, -0.375f },
			RE::NiPoint2{ -0.375f, 0.375f },
			RE::NiPoint2{ 0.375f, -0.375f },
			RE::NiPoint2{ 0.375f, 0.375f }
		};

		std::optional<Sample> best;
		if (misses)
			best = sample;

		for (const auto& offset : offsets) {
			auto next = SampleAt(center.x + offset.x * step, center.y + offset.y * step, texture);
			if (!next || next->reference != sample.reference || std::abs(next->position.z - sample.position.z) > footing.drop || !footing.Allows(next->normal))
				continue;

			const auto nextMisses = SupportMisses(*next, footing, texture, misses ? *misses - 1 : 1);
			if (nextMisses && (!misses || *nextMisses < *misses)) {
				best = std::move(next);
				misses = nextMisses;
				if (*misses == 0)
					break;
			}
		}

		return best;
	}

	std::shared_ptr<const Grid> Get(RE::TESObjectCELL* cell)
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

		if (pendingBuild.valid())
			return pendingBuild.get();

		bool complete = false;
		std::shared_ptr<const Grid> grid;
		try {
			const auto surfaces = cell->IsAttached() ? CollectCell(cell, *settings, complete) : CollectPreloaded(cell, *settings, complete);
			grid = std::make_shared<const Grid>(surfaces);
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
			if (complete && stillPending)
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
		cells.clear();
		pendingCells.clear();
	}
}
