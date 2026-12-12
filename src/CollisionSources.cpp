#include "GrassControl/CollisionSources.h"

#include "GrassControl/CliffSurfaces.h"
#include "GrassControl/PhysicsRaycast.h"

namespace GrassControl::CollisionGrid
{
	constexpr std::size_t MaxObjects = 8192;
	constexpr std::size_t MaxShapeVertices = 65536;

	// Private inheritance prevents netimmerse_cast from finding bhkRigidBodyT
	static const RE::bhkRigidBodyT* AsRigidBodyT(RE::bhkWorldObject* body)
	{
		static REL::Relocation<const RE::NiRTTI*> rtti{ RE::bhkRigidBodyT::Ni_RTTI };
		return body->GetRTTI() == rtti.get() ? reinterpret_cast<const RE::bhkRigidBodyT*>(body) : nullptr;
	}

	static std::optional<Model::Body> ReadBody(RE::NiAVObject* object, const RE::NiTransform& nodeToModel)
	{
		auto* collision = object->collisionObject ? object->collisionObject->AsBhkNiCollisionObject() : nullptr;
		auto* collisionBody = collision ? collision->body.get() : nullptr;

		auto* rigidBody = collisionBody ? netimmerse_cast<RE::bhkRigidBody*>(collisionBody) : nullptr;
		auto* havokBody = rigidBody ? rigidBody->GetRigidBody() : nullptr;
		const auto* shape = havokBody ? havokBody->collidable.GetShape() : nullptr;

		if (!shape)
			return std::nullopt;

		Model::Body capturedBody;
		capturedBody.shape = shape;
		capturedBody.toModel = nodeToModel;
		capturedBody.layer = havokBody->collidable.broadPhaseHandle.collisionFilterInfo.filter & 0x7F;

		if (const auto* transformedBody = AsRigidBodyT(collisionBody)) {
			capturedBody.hasOffset = true;
			const auto& rotation = transformedBody->rotation.vec.quad.m128_f32;
			capturedBody.offsetRotation = RE::NiQuaternion(rotation[3], rotation[0], rotation[1], rotation[2]).ToRotation();
			capturedBody.offsetTranslation = Util::ToPoint3(transformedBody->translation);
		}

		RE::hkAabb shapeBounds{};
		shape->GetAabbImpl(Util::IdentityHkTransform(), 0.0f, shapeBounds);

		const auto boundsMin = Util::ToPoint3(shapeBounds.min);
		const auto boundsMax = Util::ToPoint3(shapeBounds.max);
		const float worldScaleInverse = RE::bhkWorld::GetWorldScaleInverse();
		for (int corner = 0; corner < 8; ++corner) {
			RE::NiPoint3 point{ corner & 1 ? boundsMax.x : boundsMin.x, corner & 2 ? boundsMax.y : boundsMin.y, corner & 4 ? boundsMax.z : boundsMin.z };
			if (capturedBody.hasOffset)
				point = capturedBody.offsetRotation * point + capturedBody.offsetTranslation;

			capturedBody.bounds.Add(nodeToModel * (point * worldScaleInverse));
		}

		if (!capturedBody.bounds.Valid() || !std::isfinite(capturedBody.bounds.min.x) || !std::isfinite(capturedBody.bounds.max.x))
			return std::nullopt;

		return capturedBody;
	}

	void Bounds::Add(const RE::NiPoint3& point)
	{
		min = { std::min(min.x, point.x), std::min(min.y, point.y), std::min(min.z, point.z) };
		max = { std::max(max.x, point.x), std::max(max.y, point.y), std::max(max.z, point.z) };
	}

	Bounds Bounds::Transformed(const RE::NiTransform& transform) const
	{
		if (!Valid())
			return {};

		Bounds result;
		for (int corner = 0; corner < 8; ++corner) {
			const RE::NiPoint3 point{ corner & 1 ? max.x : min.x, corner & 2 ? max.y : min.y, corner & 4 ? max.z : min.z };
			result.Add(transform * point);
		}

		return result;
	}

	void Model::CaptureGeometry() const
	{
		std::call_once(geometryOnce, [&] {
			shapes.root = rootName;
			std::size_t capturedVertexCount = 0;
			std::uint32_t nextShapeIndex = 0;

			// Alternate textures index shapes in child order
			SceneGeometry::VisitScene(root.get(), MaxObjects, false, [&](RE::NiAVObject& object, const RE::NiTransform& toModel) {
				auto* geometry = object.AsGeometry();
				if (!geometry)
					return true;

				const auto shapeIndex = nextShapeIndex++;
				auto* shape = geometry->AsTriShape();
				if (!shape || shape->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return true;

				// Keep all cliff triangles for surface queries
				auto* shader = CliffSurfaces::GetSurfaceShader(*geometry);
				std::size_t step = 1;
				if (!shader) {
					if (capturedVertexCount >= MaxShapeVertices)
						return true;

					const std::size_t vertexCount = shape->GetTrishapeRuntimeData().vertexCount;
					const auto remaining = MaxShapeVertices - capturedVertexCount;
					step = std::max<std::size_t>(1, (vertexCount + remaining - 1) / remaining);
				}

				auto mesh = SceneGeometry::CaptureMesh(*shape, toModel, step);
				if (!mesh)
					return true;

				if (!shader)
					capturedVertexCount += mesh->vertices.size();
				shapes.shapes.push_back({ object.name.c_str(), mesh });

				if (shader) {
					const auto* alpha = geometry->GetGeometryRuntimeData().alphaProperty.get();
					const char* texture = CliffSurfaces::GetDiffusePath(shader);
					surfaces.push_back({ object.name.c_str(), texture ? texture : "", std::move(mesh), shapeIndex, !alpha || !alpha->GetAlphaTesting() });
				}
				return true;
			});
		});
	}

	const SceneGeometry::ShapeSnapshot& Model::Shapes() const
	{
		CaptureGeometry();
		return shapes;
	}

	const std::vector<Model::Surface>& Model::Surfaces() const
	{
		CaptureGeometry();
		return surfaces;
	}

	std::optional<std::shared_ptr<const Model>> ModelCache::LoadModel(const std::string& path) const
	{
		if (!PhysicsRaycast::EnsureThreadMemory())
			return std::nullopt;

		RE::NiPointer<RE::NiNode> root;
		RE::BSModelDB::DBTraits::ArgsType args{};
		const auto result = RE::BSModelDB::Demand(path.c_str(), root, args);
		if (result != RE::BSResource::ErrorCode::kNone || !root) {
			if (loadFailureCount.fetch_add(1) < 20)
				logger::warn("Could not load {} for collision preloading (error {})", path, static_cast<int>(result));
			return std::shared_ptr<const Model>{};
		}

		auto model = std::make_shared<Model>();
		model->rootName = root->name.c_str();

		// The reference transform replaces the model root's transform
		SceneGeometry::VisitScene(root.get(), MaxObjects, false, [&](RE::NiAVObject& object, const RE::NiTransform& toModel) {
			if (auto body = ReadBody(&object, toModel))
				model->bodies.push_back(std::move(*body));
			return true;
		});

		model->root = std::move(root);
		return model;
	}

	std::shared_ptr<const Model> ModelCache::Load(std::string_view requestedPath)
	{
		std::string path = Util::StringHelpers::NormalizePath(requestedPath);

		std::optional<std::promise<std::shared_ptr<const Model>>> loadPromise;
		std::shared_future<std::shared_ptr<const Model>> pendingLoad;
		{
			std::scoped_lock lock(mutex);
			if (auto* cached = entries.Find(path))
				return *cached;
			if (const auto it = pendingLoads.find(path); it != pendingLoads.end()) {
				pendingLoad = it->second;
			} else {
				auto& promise = loadPromise.emplace();
				pendingLoads.emplace(path, promise.get_future().share());
			}
		}

		if (pendingLoad.valid())
			return pendingLoad.get();

		std::optional<std::shared_ptr<const Model>> loaded;
		try {
			loaded = LoadModel(path);
		} catch (const std::exception& e) {
			logger::warn("Could not read collision of {}: {}", path, e.what());
		}

		const auto model = loaded.value_or(nullptr);
		{
			std::scoped_lock lock(mutex);
			pendingLoads.erase(path);
			if (loaded) {
				entries.InsertOrAssign(path, model, Capacity, [](const std::shared_ptr<const Model>& cached) {
					return !cached || cached.use_count() <= 1;
				});
			}
		}

		loadPromise->set_value(model);
		return model;
	}
}

namespace GrassControl::CollisionGrid::PlacementReader
{
	constexpr std::uint32_t RecordDeleted = 0x20;
	constexpr std::uint32_t RecordInitiallyDisabled = 0x800;
	constexpr std::uint32_t CellChildrenGroup = 6;
	constexpr std::uint32_t PersistentChildrenGroup = 8;
	constexpr std::uint32_t TemporaryChildrenGroup = 9;

	struct ReferenceRecord
	{
		Placement placement;
		std::uint32_t flags;
	};

	using PlacementsByCell = std::unordered_map<std::uint64_t, Placements>;

	static std::mutex persistentMutex;
	static std::unordered_map<RE::FormID, std::shared_ptr<const PlacementsByCell>> persistentPlacementsByWorld;
	static std::unordered_map<RE::FormID, std::shared_future<std::shared_ptr<const PlacementsByCell>>> pendingPersistentByWorld;

	static bool HasModel(RE::FormID baseID)
	{
		const auto* base = RE::TESForm::LookupByID<RE::TESBoundObject>(baseID);
		const auto* model = base ? base->As<RE::TESModel>() : nullptr;
		const char* path = model ? model->GetModel() : nullptr;
		return path && *path;
	}

	static bool IsCellChild(const RE::FORM& form)
	{
		if (form.form == FourCC("GRUP"))
			return form.formID == PersistentChildrenGroup || form.formID == TemporaryChildrenGroup;

		switch (form.form) {
		case FourCC("REFR"):
		case FourCC("ACHR"):
		case FourCC("PGRE"):
		case FourCC("PMIS"):
		case FourCC("PARW"):
		case FourCC("PBAR"):
		case FourCC("PBEA"):
		case FourCC("PCON"):
		case FourCC("PFLA"):
		case FourCC("PHZD"):
		case FourCC("NAVM"):
		case FourCC("LAND"):
			return true;
		default:
			return false;
		}
	}

	static std::optional<ReferenceRecord> ReadReference(RE::TESFile& file, const RE::TESFile& owner)
	{
		ReferenceRecord record{ {}, file.currentform.flags };
		RE::FormID rawBaseID = 0;

		do {
			switch (file.GetCurrentSubRecordType()) {
			case FourCC("NAME"):
				file.ReadData(&rawBaseID, sizeof(rawBaseID));
				break;
			case FourCC("DATA"):
				{
					float positionAndRotation[6];
					if (file.GetCurrentSubRecordSize() >= sizeof(positionAndRotation) && file.ReadData(positionAndRotation, sizeof(positionAndRotation))) {
						record.placement.position = { positionAndRotation[0], positionAndRotation[1], positionAndRotation[2] };
						record.placement.angle = { positionAndRotation[3], positionAndRotation[4], positionAndRotation[5] };
					}
					break;
				}
			case FourCC("XSCL"):
				file.ReadData(&record.placement.scale, sizeof(float));
				break;
			default:
				break;
			}
		} while (file.SeekNextSubrecord());

		if (!rawBaseID)
			return std::nullopt;
		record.placement.base = owner.GetRuntimeFormID(rawBaseID);

		return record;
	}

	static void ReadCellReferences(RE::TESWorldSpace* world, RE::TESFile* source, int x, int y, std::unordered_map<RE::FormID, ReferenceRecord>& records)
	{
		auto* reader = source->Duplicate();
		if (!reader || (!reader->file && !reader->OpenTES(RE::NiFile::OpenMode::kReadOnly, false)))
			return;

		// Only preload threads use these copies, so the engine never sees them closed
		const stl::scope_exit close([&] {
			if (reader->threadSafeParent)
				reader->CloseTES(true);
		});
		if (!reader->SeekCell(world, x, y))
			return;

		if (!reader->SeekNextForm(true) || reader->currentform.form != FourCC("GRUP") || reader->currentform.formID != CellChildrenGroup)
			return;

		while (reader->SeekNextForm(true) && IsCellChild(reader->currentform)) {
			if (reader->currentform.form != FourCC("REFR"))
				continue;

			// Later plugins replace earlier reference records
			const auto formID = reader->currentform.formID;
			if (auto record = ReadReference(*reader, *source)) {
				record->placement.reference = formID;
				records.insert_or_assign(formID, *record);
			}
		}
	}

	// Persistent references must be copied on the main thread
	static std::shared_ptr<const PlacementsByCell> GetPersistentPlacements(RE::TESWorldSpace* world)
	{
		const auto worldID = world->GetFormID();
		std::shared_future<std::shared_ptr<const PlacementsByCell>> pending;
		{
			std::scoped_lock lock(persistentMutex);
			if (const auto it = persistentPlacementsByWorld.find(worldID); it != persistentPlacementsByWorld.end())
				return it->second;
			if (const auto it = pendingPersistentByWorld.find(worldID); it != pendingPersistentByWorld.end()) {
				pending = it->second;
			} else {
				auto* tasks = SKSE::GetTaskInterface();
				if (!tasks)
					return nullptr;

				auto placementPromise = std::make_shared<std::promise<std::shared_ptr<const PlacementsByCell>>>();
				pending = placementPromise->get_future().share();
				pendingPersistentByWorld.emplace(worldID, pending);

				tasks->AddTask([placementPromise, world, worldID] {
					PlacementsByCell placementsByCell;
					if (auto* persistentCell = world->persistentCell) {
						persistentCell->ForEachReference([&](RE::TESObjectREFR* reference) {
							const auto* base = reference->GetBaseObject();
							if (!base || reference->IsDisabled() || reference->IsDeleted() || reference->Is(RE::FormType::ActorCharacter) || !HasModel(base->GetFormID()))
								return RE::BSContainer::ForEachResult::kContinue;

							const auto position = reference->GetPosition();
							const int cellX = static_cast<int>(std::floor(position.x / 4096.0f));
							const int cellY = static_cast<int>(std::floor(position.y / 4096.0f));
							placementsByCell[Util::PackCellKey64(cellX, cellY)].push_back({ reference->GetFormID(), base->GetFormID(), position, reference->GetAngle(), reference->GetScale() });

							return RE::BSContainer::ForEachResult::kContinue;
						});
					}

					auto result = std::make_shared<const PlacementsByCell>(std::move(placementsByCell));
					{
						std::scoped_lock lock(persistentMutex);
						if (pendingPersistentByWorld.erase(worldID) > 0)
							persistentPlacementsByWorld.try_emplace(worldID, result);
					}
					placementPromise->set_value(std::move(result));
				});
			}
		}

		if (pending.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
			return nullptr;

		return pending.get();
	}

	std::optional<Placements> Read(RE::TESWorldSpace* world, int x, int y)
	{
		const auto persistent = world ? GetPersistentPlacements(world) : nullptr;
		if (!persistent)
			return std::nullopt;

		std::unordered_map<RE::FormID, ReferenceRecord> records;
		if (const auto* sourceFiles = world->sourceFiles.array) {
			for (auto* source : *sourceFiles) {
				if (source)
					ReadCellReferences(world, source, x, y, records);
			}
		}

		Placements placements;
		for (const auto& [formID, record] : records) {
			if (!(record.flags & (RecordDeleted | RecordInitiallyDisabled)) && HasModel(record.placement.base))
				placements.push_back(record.placement);
		}

		if (const auto it = persistent->find(Util::PackCellKey64(x, y)); it != persistent->end()) {
			for (const auto& placement : it->second) {
				if (!records.contains(placement.reference))
					placements.push_back(placement);
			}
		}

		return placements;
	}

	void Clear()
	{
		std::scoped_lock lock(persistentMutex);
		persistentPlacementsByWorld.clear();
		pendingPersistentByWorld.clear();
	}
}
