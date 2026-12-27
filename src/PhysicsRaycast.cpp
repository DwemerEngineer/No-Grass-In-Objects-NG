#include "GrassControl/PhysicsRaycast.h"

#include "GrassControl/AddCellGrassTask.h"
#include "GrassControl/CollisionGrid.h"
#include "GrassControl/Config.h"
#include "GrassControl/DistantGrass.h"
#include "GrassControl/Engine.h"
#include "GrassControl/RaycastHelper.h"
#include "GrassControl/SceneGeometry.h"
#include "GrassControl/Util.h"

namespace GrassControl
{
	bool PhysicsRaycast::ValidDimension(double value) { return std::isfinite(value) && value > 0.001 && value <= MaxDimension; }

	bool PhysicsRaycast::ValidSettingsValues(int mode, double height, double depth, double width, double multiplier, double textureWidth)
	{
		return mode >= 0 && mode <= 2 && std::isfinite(height) && height >= 0 && height <= MaxDimension &&
		       std::isfinite(depth) && depth >= 0 && depth <= MaxDimension && ValidDimension(height + depth) &&
		       std::isfinite(width) && width >= 0 && width <= MaxDimension &&
		       std::isfinite(multiplier) && multiplier > 0 && multiplier <= 100 &&
		       std::isfinite(textureWidth) && textureWidth >= 0 && textureWidth <= MaxDimension;
	}

	bool PhysicsRaycast::ValidPoint(float x, float y, float z)
	{
		return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
		       std::abs(x) <= 100000000.0f && std::abs(y) <= 100000000.0f && std::abs(z) <= 100000000.0f;
	}

	bool PhysicsRaycast::ValidHit(float fraction, float x, float y, float z)
	{
		const double lengthSquared = double(x) * x + double(y) * y + double(z) * z;

		return std::isfinite(fraction) && fraction >= 0 && fraction <= 1 &&
		       std::isfinite(lengthSquared) && lengthSquared > 0.000001 && lengthSquared < 4.0;
	}

	// Make new readers yield while a writer waits
	void PhysicsRaycast::WorldReadGate::EnterWriteLock(RE::BSReadWriteLock* lock, WriteLockFunc enterWriteLock)
	{
		const bool watched = lock == watchedLock.load(std::memory_order_relaxed);
		if (watched)
			watchedWriters.fetch_add(1);

		enterWriteLock(lock);

		if (watched) {
			watchedWriters.fetch_sub(1);
			watchedWriters.notify_all();
		}
	}

	void PhysicsRaycast::WorldReadGate::Enter(RE::bhkWorld* world)
	{
		// Avoid waiting on a writer blocked by our read lock
		if (depth++)
			return;

		watchedLock.store(&world->worldLock, std::memory_order_relaxed);
		for (;;) {
			if (const auto writers = watchedWriters.load()) {
				watchedWriters.wait(writers);
				continue;
			}

			world->worldLock.LockForRead();
			if (!watchedWriters.load()) {
				heldLock = &world->worldLock;
				return;
			}

			world->worldLock.UnlockForRead();
		}
	}

	void PhysicsRaycast::WorldReadGate::Exit()
	{
		if (--depth)
			return;

		std::exchange(heldLock, nullptr)->UnlockForRead();
	}

	PhysicsRaycast::WorldReadGuard::WorldReadGuard(WorldReadGate& gate, RE::bhkWorld* world) :
		gate(gate)
	{
		gate.Enter(world);
	}

	PhysicsRaycast::WorldReadGuard::~WorldReadGuard()
	{
		gate.Exit();
	}

	void PhysicsRaycast::QueryResources::SetShape(int mode, float halfWidthX, float halfWidthY, float radius, float height)
	{
		const float havokScale = RE::bhkWorld::GetWorldScale();
		auto* wrapper = shape.get();
		if (mode == 1) {
			auto* capsule = static_cast<RE::hkpCapsuleShape*>(wrapper->referencedObject.get());
			const float scaledRadius = radius * havokScale;
			capsule->radius = scaledRadius;

			// Havok stores the radius in both endpoint W components
			capsule->vertexA = RE::hkVector4(0.0f, 0.0f, 0.0f, scaledRadius);
			capsule->vertexB = RE::hkVector4(0.0f, 0.0f, height * havokScale, scaledRadius);
		} else {
			auto* box = static_cast<RE::hkpBoxShape*>(wrapper->referencedObject.get());
			const float halfExtentX = halfWidthX * havokScale;
			const float halfExtentY = halfWidthY * havokScale;
			const float halfExtentZ = std::abs(height) * havokScale / 2.0f;

			// Havok stores the smallest half extent in W
			box->halfExtents = RE::hkVector4(halfExtentX, halfExtentY, halfExtentZ, std::min({ halfExtentX, halfExtentY, halfExtentZ }));
		}
	}

	bool PhysicsRaycast::ValidRay(const glm::vec4& start, const glm::vec4& end)
	{
		const auto difference = end - start;

		return ValidPoint(start.x, start.y, start.z) && ValidPoint(end.x, end.y, end.z) &&
		       ValidDimension(glm::length(glm::vec3(difference)));
	}

	void PhysicsRaycast::EnterWriteLock(RE::BSReadWriteLock* lock, WriteLockFunc enterWriteLock)
	{
		GetSingleton().worldReadGate.EnterWriteLock(lock, enterWriteLock);
	}

	RE::hkpSimpleShapePhantom* PhysicsRaycast::AllocatePhantom()
	{
		auto* router = RE::hkMemoryRouter::GetInstancePtr();
		return router && router->Heap ? static_cast<RE::hkpSimpleShapePhantom*>(router->Heap->BlockAlloc(sizeof(RE::hkpSimpleShapePhantom))) : nullptr;
	}

	const RE::hkpCdBody* PhysicsRaycast::RootBody(const RE::hkpCdBody& body)
	{
		const auto* root = &body;
		std::size_t depth = 0;

		while (root->parent) {
			if (++depth > 64)
				return nullptr;

			root = root->parent;
		}

		return root;
	}

	bool PhysicsRaycast::CopyHit(const RE::hkpCdBody& body, const RaycastHelper& settings, bool ignoreCliff, HitResult& hit, bool& invalid)
	{
		const auto* root = RootBody(body);
		if (!root) {
			invalid = true;
			return false;
		}

		const auto* collidable = static_cast<const RE::hkpCollidable*>(root);

		// Only the low seven bits encode the collision layer
		const auto layer = collidable->broadPhaseHandle.collisionFilterInfo.filter & 0x7F;
		if (layer >= 64 || !(settings.RaycastMask & (1ULL << layer)))
			return false;

		RE::NiPointer<RE::TESObjectREFR> reference(RE::TESHavokUtilities::FindCollidableRef(*collidable));
		if (reference) {
			if (const auto* form = reference->GetBaseObject())
				hit.formID = form->formID;
		}

		bool needsShape = false;
		if (!AcceptHit(settings, ignoreCliff, hit, needsShape))
			return false;

		if (reference && needsShape)
			hit.reference = reference->GetHandle();

		return true;
	}

	bool PhysicsRaycast::AcceptHit(const RaycastHelper& settings, bool ignoreCliff, HitResult& hit, bool& needsShape)
	{
		if (settings.Ignore && settings.Ignore->Contains(hit.formID))
			return false;

		hit.hitCliff = settings.IsCliff(hit.formID);
		// Resolve shape filters after collecting hits
		const bool shapeRule = hit.hitCliff && settings.CliffShapeRule(hit.formID);
		if (ignoreCliff && hit.hitCliff && !shapeRule)
			return false;

		needsShape = shapeRule || settings.partIgnoredObjects.contains(hit.formID);
		return true;
	}

	PhysicsRaycast::VolumeSize PhysicsRaycast::GetVolumeSize(const RaycastHelper& settings, RE::GrassParam* param)
	{
		VolumeSize size;
		if (settings.Width > 0) {
			size.halfWidthX = size.halfWidthY = size.radius = static_cast<float>(settings.Width / 2);
		} else if (param) {
			if (auto* grass = RE::TESForm::LookupByID<RE::TESGrass>(param->grassFormID)) {
				const auto& bounds = grass->boundData;
				const float widthX = std::abs(float(bounds.boundMax.x - bounds.boundMin.x));
				const float widthY = std::abs(float(bounds.boundMax.y - bounds.boundMin.y));

				if (widthX > 0 || widthY > 0) {
					if (widthX > 0)
						size.halfWidthX = widthX / 2;
					if (widthY > 0)
						size.halfWidthY = widthY / 2;
					size.radius = std::max(size.halfWidthX, size.halfWidthY);
				}

				size.halfWidthX *= static_cast<float>(settings.WidthMultiplier);
				size.halfWidthY *= static_cast<float>(settings.WidthMultiplier);
				size.radius *= static_cast<float>(settings.WidthMultiplier);
			}
		}

		return size;
	}

	PhysicsRaycast::RayResult PhysicsRaycast::CastPreloaded(std::shared_ptr<const CollisionGrid::CellGeometry> geometry, const glm::vec4& start, const glm::vec4& end, const RaycastHelper& settings, bool ignoreCliff, RE::GrassParam* param, bool volumeQuery)
	{
		const RE::NiPoint3 from{ start.x, start.y, start.z }, to{ end.x, end.y, end.z };
		std::vector<CollisionGrid::Hit> found;
		RayResult result{ QueryStatus::Success, {} };
		bool cast = false;

		if (volumeQuery) {
			const auto size = GetVolumeSize(settings, param);
			if (!ValidDimension(end.z - start.z) || (settings.Mode == 1 ? !ValidDimension(size.radius) : (!ValidDimension(size.halfWidthX) || !ValidDimension(size.halfWidthY)))) {
				return { QueryStatus::InvalidInput, {} };
			}

			result.capsuleRadius = settings.Mode == 1 ? size.radius : 0.0f;
			cast = settings.Mode == 1 ? geometry->CastVolume(from, to, size.radius, 0.0f, settings.RaycastMask, found) : geometry->CastVolume(from, to, size.halfWidthX, size.halfWidthY, settings.RaycastMask, found);
		} else {
			cast = geometry->CastRay(from, to, settings.RaycastMask, found);
		}

		if (!cast)
			return { QueryStatus::Unavailable, {}, "no Havok memory router or heap on worker" };

		for (const auto& entry : found) {
			HitResult hit{};
			hit.hitFraction = entry.fraction;
			hit.normal = { entry.normal.x, entry.normal.y, entry.normal.z };
			hit.formID = entry.instance->base;

			if (!ValidHit(hit.hitFraction, hit.normal.x, hit.normal.y, hit.normal.z) || result.hits.size() >= MaxHits)
				return { QueryStatus::Failed, {} };

			bool needsShape = false;
			if (!AcceptHit(settings, ignoreCliff, hit, needsShape))
				continue;

			if (needsShape)
				hit.instance = entry.instance;

			result.hits.push_back(hit);
		}

		result.geometry = std::move(geometry);
		return result;
	}

	bool PhysicsRaycast::CellHasCollision(const RE::TESObjectCELL& cell)
	{
		const auto* loaded = cell.GetRuntimeData().loadedData;
		return cell.IsAttached() && loaded && loaded->refsFullyLoaded && !loaded->criticalQueuedRefCount && !loaded->queuedRefCount;
	}

	PhysicsRaycast::RayResult PhysicsRaycast::CastInWorld(const glm::vec4& start, const glm::vec4& end, RE::TESObjectCELL& cell, const RaycastHelper& settings, bool ignoreCliff, RE::GrassParam* param, bool volumeQuery)
	{
		if (queriesDisabled)
			return { QueryStatus::Unavailable, {}, "loading disabled queries" };

		if (!CellHasCollision(cell) || cell.IsInteriorCell()) {
			if (auto geometry = CollisionGrid::Find(cell))
				return CastPreloaded(std::move(geometry), start, end, settings, ignoreCliff, param, volumeQuery);
			return { QueryStatus::Unavailable, {}, "cell references are not loaded" };
		}

		RE::NiPointer<RE::bhkWorld> owner(cell.GetbhkWorld());
		if (!owner)
			return { QueryStatus::Unavailable, {}, "no Havok world wrapper" };

		const auto* router = RE::hkMemoryRouter::GetInstancePtr();
		if (!router || !router->Heap)
			return { QueryStatus::Unavailable, {}, "no Havok memory router or heap on worker" };

		WorldReadGuard worldLock(worldReadGate, owner.get());

		RE::hkRefPtr<RE::hkpWorld> world(owner->GetWorld1());
		if (!world || !CellHasCollision(cell) || cell.GetbhkWorld() != owner.get())
			return { QueryStatus::Unavailable, {}, "Havok world changed or cell is unloading" };

		const float havokScale = RE::bhkWorld::GetWorldScale();
		const auto havokStart = start * havokScale;
		const auto havokEnd = end * havokScale;

		if (volumeQuery) {
			if (!world->collisionInput)
				return { QueryStatus::Unavailable, {}, "no Havok collision input" };

			const auto [halfWidthX, halfWidthY, radius] = GetVolumeSize(settings, param);
			const float height = end.z - start.z;

			if (!ValidDimension(height) ||
				(settings.Mode == 1 ? !ValidDimension(radius) : (!ValidDimension(halfWidthX) || !ValidDimension(halfWidthY))))
				return { QueryStatus::InvalidInput, {} };

			if (!resources.PrepareShape(settings, halfWidthX, halfWidthY, radius, height))
				return { QueryStatus::Failed, {} };

			const RE::hkVector4 position(havokStart.x, havokStart.y, settings.Mode == 1 ? havokStart.z : (havokStart.z + havokEnd.z) / 2, 1.0f);
			resources.shapePhantom->SetPosition(position);

			BodyCollector collector(settings, ignoreCliff, resources.shapePhantom->GetCollidable());

			RE::GetPenetrations(world.get(), resources.shapePhantom->GetCollidable(), *world->collisionInput, &collector);
			if (collector.invalid)
				return { QueryStatus::Failed, {} };

			RayResult result{ QueryStatus::Success, std::move(collector.hits) };
			result.capsuleRadius = settings.Mode == 1 ? radius : 0.0f;
			return result;
		}

		RayCollector collector(settings, ignoreCliff);

		RE::hkpWorldRayCastInput input{};
		input.from = RE::hkVector4(havokStart.x, havokStart.y, havokStart.z, 1);
		input.to = RE::hkVector4(havokEnd.x, havokEnd.y, havokEnd.z, 1);

		RE::CastRay(world.get(), input, collector);
		if (collector.invalid)
			return { QueryStatus::Failed, {} };

		return { QueryStatus::Success, std::move(collector.hits) };
	}

	PhysicsRaycast::RayResult PhysicsRaycast::Query(const glm::vec4& start, const glm::vec4& end, RE::TESObjectCELL* cell, const RaycastHelper& settings, bool ignoreCliff, RE::GrassParam* param, bool volumeQuery)
	{
		if (!settings.Valid || !ValidRay(start, end) || (volumeQuery && settings.Mode == 0))
			return { QueryStatus::InvalidInput, {} };

		if (!cell)
			return {};

		std::shared_lock lock(queryMutex);

		if (resources.errorCell != cell->formID) {
			resources.errorCell = cell->formID;
			resources.errors = 0;
		}

		RayResult result;
		try {
			result = CastInWorld(start, end, *cell, settings, ignoreCliff, param, volumeQuery);
		} catch (const std::bad_alloc&) {
			result = { QueryStatus::Failed, {} };
			resources.Reset();
		}

		queryCounts[static_cast<std::size_t>(result.status)].fetch_add(1, std::memory_order_relaxed);

		if (result.status == QueryStatus::Success && !result.hits.empty())
			queriesWithHits.fetch_add(1, std::memory_order_relaxed);

		if (result.status == QueryStatus::Unavailable) {
			lastUnavailableReason = result.unavailableReason;
			++unavailableQueries;
		}

		if (result.status == QueryStatus::Failed || result.status == QueryStatus::InvalidInput) {
			if (resources.errors < 20) {
				++resources.errors;
				logger::warn("Raycast query failed in cell 0x{:x}, status {}", cell->formID, static_cast<int>(result.status));
				if (resources.errors == 20)
					warningPending = true;
			}
		}

		return result;
	}

	void PhysicsRaycast::HavokDelete::operator()(RE::hkReferencedObject* object) const
	{
		if (object)
			object->RemoveReference();
	}

	PhysicsRaycast::RayCollector::RayCollector(const RaycastHelper& settings, bool ignoreCliff) : settings(settings), ignoreCliff(ignoreCliff) { earlyOutHitFraction = 1.0f; }

	void PhysicsRaycast::RayCollector::AddRayHit(const RE::hkpCdBody& body, const RE::hkpShapeRayCastCollectorOutput& output)
	{
		if (invalid)
			return;

		HitResult hit{};
		hit.hitFraction = output.hitFraction;
		hit.normal = { output.normal.quad.m128_f32[0], output.normal.quad.m128_f32[1], output.normal.quad.m128_f32[2] };

		if (!ValidHit(hit.hitFraction, hit.normal.x, hit.normal.y, hit.normal.z)) {
			invalid = true;
			return;
		}

		hit.normal = glm::normalize(hit.normal);

		if (CopyHit(body, settings, ignoreCliff, hit, invalid)) {
			if (hits.size() >= MaxHits) {
				invalid = true;
				return;
			}

			try {
				hits.push_back(std::move(hit));
			} catch (const std::bad_alloc&) {
				// Do not unwind allocation failures through Havok callbacks
				invalid = true;
				earlyOutHitFraction = 0.0f;
			}
		}
	}

	PhysicsRaycast::BodyCollector::BodyCollector(const RaycastHelper& settings, bool ignoreCliff, const RE::hkpCdBody* queryBody) :
		settings(settings), ignoreCliff(ignoreCliff), queryBody(queryBody)
	{}

	PhysicsRaycast::BodyCollector::~BodyCollector() = default;

	void PhysicsRaycast::BodyCollector::addCdBodyPair(const RE::hkpCdBody& a, const RE::hkpCdBody& b)
	{
		if (invalid)
			return;

		HitResult hit{};
		const auto* rootA = RootBody(a);
		const auto* rootB = RootBody(b);
		if (!rootA || !rootB) {
			invalid = true;
			return;
		}

		// Compound agents may pass child bodies instead of root collidables
		if (rootA != queryBody && rootB != queryBody) {
			invalid = true;
			return;
		}

		const auto* other = rootA == queryBody ? rootB : rootA;
		if (CopyHit(*other, settings, ignoreCliff, hit, invalid)) {
			if (hits.size() >= MaxHits) {
				invalid = true;
				return;
			}

			try {
				hits.push_back(std::move(hit));
			} catch (const std::bad_alloc&) {
				invalid = true;
				earlyOut = true;
			}
		}
	}

	void PhysicsRaycast::BodyCollector::Reset()
	{
		earlyOut = false;
		hits.clear();
		invalid = false;
	}

	void PhysicsRaycast::QueryResources::Reset()
	{
		shapePhantom.reset();
		shape.reset();
		shapeMode = -1;
	}

	bool PhysicsRaycast::QueryResources::PrepareShape(const RaycastHelper& settings, float halfWidthX, float halfWidthY, float radius, float height)
	{
		if (shapeMode != settings.Mode)
			Reset();

		if (!shape) {
			auto* storage = RE::malloc<RE::bhkShape>(sizeof(RE::bhkShape));
			if (!storage)
				return false;

			RE::bhkShape* constructed = nullptr;
			if (settings.Mode == 1) {
				RE::NiPoint3 bottom(0, 0, 0);
				RE::NiPoint3 top(0, 0, height);

				constructed = RE::ConstructCapsuleShape(storage, bottom, top, radius);
			} else {
				RE::NiPoint3 extents(halfWidthX, halfWidthY, height / 2);

				constructed = RE::ConstructBoxShape(storage, &extents);

				if (constructed && REL::Module::IsAE()) {
					const float havokScale = RE::bhkWorld::GetWorldScale();
					BoxInfo info{};
					info.halfExtents = RE::hkVector4(halfWidthX * havokScale, halfWidthY * havokScale, height * havokScale / 2, 0);
					RE::InitializeBoxShape(constructed, &info);
				}
			}

			if (!constructed) {
				RE::free(storage);
				return false;
			}

			shape.reset(constructed);
			shapeMode = settings.Mode;
		}

		if (!shape->referencedObject)
			return false;

		SetShape(settings.Mode, halfWidthX, halfWidthY, radius, height);

		if (!shapePhantom) {
			auto* storage = AllocatePhantom();
			if (!storage)
				return false;

			const auto identityTransform = Util::IdentityHkTransform();
			auto* constructed = RE::ConstructSimpleShapePhantom(storage, static_cast<RE::hkpShape*>(shape->referencedObject.get()), identityTransform, 0);
			if (!constructed) {
				RE::hkMemoryRouter::GetInstance().Heap->BlockFree(storage, sizeof(RE::hkpSimpleShapePhantom));
				return false;
			}

			shapePhantom.reset(constructed);
		}

		return true;
	}

	PhysicsRaycast::RayResult PhysicsRaycast::CastRay(const glm::vec4& start, const glm::vec4& end, RE::TESObjectCELL* cell, const RaycastHelper& settings, bool ignoreCliff)
	{
		return Query(start, end, cell, settings, ignoreCliff, nullptr, false);
	}

	PhysicsRaycast::RayResult PhysicsRaycast::CastVolume(const glm::vec4& start, const glm::vec4& end, RE::TESObjectCELL* cell, RE::GrassParam* param, const RaycastHelper& settings, bool ignoreCliff)
	{
		return Query(start, end, cell, settings, ignoreCliff, param, true);
	}

	bool PhysicsRaycast::ValidateSettings(const RaycastHelper& settings)
	{
		return ValidSettingsValues(settings.Mode, settings.RayHeight, settings.RayDepth, settings.Width, settings.WidthMultiplier, settings.TextureWidth);
	}

	void PhysicsRaycast::SetQueriesDisabled(bool disabled)
	{
		std::scoped_lock lock(queryMutex, pendingMutex);

		if (disabled && !queriesDisabled)
			pendingCells.clear();

		queriesDisabled = disabled;
		if (disabled) {
			std::scoped_lock cacheLock(shapeCache.mutex);
			shapeCache.snapshots.clear();
		}

		resources.Reset();
		resources.errors = 0;
		warningPending = false;
	}

	bool PhysicsRaycast::CanFilterCell(const RE::TESObjectCELL& cell)
	{
		std::shared_lock lock(queryMutex);

		if (queriesDisabled)
			return false;

		if (!CellHasCollision(cell))
			return CollisionGrid::Find(const_cast<RE::TESObjectCELL&>(cell)) != nullptr;

		// Neighboring cells can have collision extending into this cell
		const auto* tes = RE::TES::GetSingleton();
		const auto* grid = tes ? tes->gridCells : nullptr;
		const auto* coordinates = const_cast<RE::TESObjectCELL&>(cell).GetCoordinates();
		if (!grid || !coordinates)
			return false;

		for (std::uint32_t x = 0; x < grid->length; ++x) {
			for (std::uint32_t y = 0; y < grid->length; ++y) {
				auto* neighbor = grid->GetCell(x, y);

				// Empty worldspace slots have no collision to load
				const auto* at = neighbor ? neighbor->GetCoordinates() : nullptr;
				if (!at)
					continue;

				if (std::abs(at->cellX - coordinates->cellX) <= 1 && std::abs(at->cellY - coordinates->cellY) <= 1 && !CellHasCollision(*neighbor))
					return false;
			}
		}

		// Loaded references may still have Havok bodies queued for addition
		RE::NiPointer<RE::bhkWorld> owner(cell.GetbhkWorld());
		if (!owner)
			return false;

		RE::BSReadLockGuard worldLock(owner->worldLock);
		const auto* world = owner->GetWorld1();
		return world && !world->pendingOperationsCount && !world->pendingBodyOperationsCount && !world->criticalOperationsLockCount;
	}

	void PhysicsRaycast::DeferCell(RE::TESObjectCELL* cell)
	{
		if (!cell || cell->IsInteriorCell())
			return;

		std::scoped_lock lock(pendingMutex);

		try {
			pendingCells.insert(cell->formID);
		} catch (const std::bad_alloc&) {
			warningPending = true;
		}
	}

	void PhysicsRaycast::RetryPendingCells()
	{
		auto* tes = RE::TES::GetSingleton();
		auto* manager = RE::BGSGrassManager::GetSingleton();
		if (!tes || !manager || manager->generateGrassDataFiles)
			return;

		// Space out retries while collision loads
		const auto now = std::chrono::steady_clock::now();
		if (now - lastRetry < std::chrono::milliseconds(100))
			return;

		lastRetry = now;

		if (queriesDisabled)
			return;

		std::unordered_set<RE::FormID> waiting;
		{
			std::scoped_lock lock(pendingMutex);
			waiting.swap(pendingCells);
		}

		for (const auto id : waiting) {
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(id);
			if (!cell || cell->IsInteriorCell() || cell->GetRuntimeData().worldSpace != tes->GetRuntimeData2().worldSpace)
				continue;

			const bool queued = static_cast<bool>(GrassTasks::Get(cell));
			if (queued || !DistantGrass::QueueGrassPlacement(cell))
				DeferCell(cell);
		}
	}

	void PhysicsRaycast::ThreadMemory::Send(std::uint32_t type) const
	{
		// Havok start and exit events require the same thread key
		ThreadEvent event{ this, type };
		RE::SendHavokThreadEvent(&event);
	}

	PhysicsRaycast::ThreadMemory::~ThreadMemory()
	{
		if (!started)
			return;

		resources.Reset();
		Send(1);
	}

	bool PhysicsRaycast::EnsureThreadMemory()
	{
		if (const auto* router = RE::hkMemoryRouter::GetInstancePtr())
			return router->Heap != nullptr;

		// Query storage must outlive ThreadMemory cleanup
		resources.Reset();
		auto& memory = GetThreadMemory();
		if (!memory.started) {
			memory.Send(0);
			memory.started = true;
		}

		const auto* router = RE::hkMemoryRouter::GetInstancePtr();
		return router && router->Heap;
	}

	void PhysicsRaycast::ReportAllocationFailure()
	{
		warningPending = true;
	}

	void PhysicsRaycast::ReportStatistics()
	{
		std::scoped_lock lock(pendingMutex);

		logger::info("Physics queries: completed {}, with blockers {}, unavailable {}, invalid {}, failed {}; pending first placements {}, queries disabled {}; last unavailable: {}", queryCounts[0].load(), queriesWithHits.load(), queryCounts[1].load(), queryCounts[2].load(), queryCounts[3].load(), pendingCells.size(), queriesDisabled.load(), lastUnavailableReason.load());
	}

	void PhysicsRaycast::Update()
	{
		RetryPendingCells();

		if (warningPending.exchange(false) && Config::RayCastError)
			RE::DebugMessageBox("NGIO could not complete repeated physics queries. Grass placement used its fallback behavior. See the NGIO log for the affected cell and query status.");
	}

	bool PhysicsRaycast::IsIgnoredShapeHit(const HitResult& hit, RE::NiPoint3 position, RE::NiPoint3 start, RE::NiPoint3 end, const PartIgnoredObject& rule, float radius)
	{
		float scale = 1.0f;
		const auto snapshot = GetShapeSnapshot(hit, position, scale);
		if (!snapshot)
			return false;

		if (hit.instance) {
			start = hit.instance->toModel * start;
			end = hit.instance->toModel * end;
		}
		return SceneGeometry::IsIgnoredShapeHit(*snapshot, position, start, end, rule.ignoredShapes, radius * scale);
	}

	bool PhysicsRaycast::IsCliffShapeAllowed(const HitResult& hit, RE::NiPoint3 position, const CliffObject& rule)
	{
		float scale = 1.0f;
		const auto snapshot = GetShapeSnapshot(hit, position, scale);
		// The overlap is measured in world units
		return snapshot && SceneGeometry::IsShapeAllowedAt(*snapshot, position, rule.allowedShapes, rule.blockedShapes, rule.shapeOverlap * scale);
	}

	std::shared_ptr<const SceneGeometry::ShapeSnapshot> PhysicsRaycast::GetShapeSnapshot(const HitResult& hit, RE::NiPoint3& position, float& scale)
	{
		// Preloaded meshes share the model space and lifetime
		if (hit.instance) {
			const auto& instance = *hit.instance;
			position = instance.toModel * position;
			scale = std::abs(instance.toModel.scale);
			return { instance.model, &instance.model->Shapes() };
		}

		std::shared_lock lock(queryMutex);

		if (queriesDisabled)
			return nullptr;

		const auto& handle = hit.reference;
		const auto reference = handle.get();
		if (!reference)
			return nullptr;

		const auto* cell = reference->GetParentCell();
		if (!cell || !cell->IsAttached())
			return nullptr;

		// Taking the renderer lock under grassCreateLock can deadlock
		std::shared_lock cacheLock(shapeCache.mutex);
		const auto it = shapeCache.snapshots.find(handle.native_handle());
		return it != shapeCache.snapshots.end() ? it->second.shapes : nullptr;
	}

	void PhysicsRaycast::ShapeCache::Prune()
	{
		std::scoped_lock lock(mutex);
		std::erase_if(snapshots, [](const auto& item) {
			const auto reference = item.second.handle.get();
			const auto* cell = reference ? reference->GetParentCell() : nullptr;
			return !cell || !cell->IsAttached() || !reference->Get3D();
		});
	}

	void PhysicsRaycast::CaptureShapeSnapshots(RE::TESObjectCELL* cell, const RaycastHelper& settings)
	{
		const auto* coordinates = cell && !cell->IsInteriorCell() ? cell->GetCoordinates() : nullptr;
		const auto* world = cell ? cell->GetRuntimeData().worldSpace : nullptr;
		if (!coordinates || !world || (settings.partIgnoredObjects.empty() && settings.cliffObjects.empty()))
			return;

		std::shared_lock lock(queryMutex);
		if (queriesDisabled)
			return;

		shapeCache.Prune();

		std::vector<RE::NiPointer<RE::TESObjectREFR>> references;
		const auto retain = [&](RE::TESObjectREFR* reference) {
			const auto* base = reference->GetBaseObject();
			const auto ignored = base ? settings.partIgnoredObjects.find(base->GetFormID()) : settings.partIgnoredObjects.end();
			const bool hasShapeRule = base && ((ignored != settings.partIgnoredObjects.end() && !ignored->second.ignoredShapes.empty()) || settings.CliffShapeRule(base->GetFormID()));

			if (hasShapeRule && !reference->IsDisabled())
				references.emplace_back(reference);

			return RE::BSContainer::ForEachResult::kContinue;
		};

		// Rays from this cell can hit objects in its neighbors
		for (int dy = -1; dy <= 1; ++dy) {
			for (int dx = -1; dx <= 1; ++dx) {
				const auto it = world->cellMap.find(RE::CellID{ static_cast<std::int16_t>(coordinates->cellY + dy), static_cast<std::int16_t>(coordinates->cellX + dx) });
				if (auto* target = it != world->cellMap.end() ? it->second : nullptr; target && target->IsAttached())
					target->ForEachReference(retain);
			}
		}

		if (auto* persistent = world->persistentCell) {
			persistent->ForEachReference([&](RE::TESObjectREFR* reference) {
				const auto position = reference->GetPosition();
				const int refX = static_cast<int>(std::floor(position.x / CollisionGrid::CellGeometry::CellSize));
				const int refY = static_cast<int>(std::floor(position.y / CollisionGrid::CellGeometry::CellSize));
				
				if (std::abs(refX - coordinates->cellX) > 1 || std::abs(refY - coordinates->cellY) > 1)
					return RE::BSContainer::ForEachResult::kContinue;
				
				return retain(reference);
			});
		}

		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (references.empty() || !renderer)
			return;

		for (const auto& reference : references) {
			const auto handle = reference->GetHandle();

			// Let the renderer run between mesh captures
			renderer->Lock();
			const SKSE::stl::scope_exit rendererLock([renderer] { renderer->Unlock(); });

			const RE::NiPointer<RE::NiAVObject> root(reference->Get3D());
			if (!root)
				continue;

			{
				std::shared_lock cacheLock(shapeCache.mutex);
				const auto it = shapeCache.snapshots.find(handle.native_handle());
				if (it != shapeCache.snapshots.end() && it->second.root == root.get() && it->second.transform == root->world)
					continue;
			}

			auto shapes = SceneGeometry::CaptureShapes(root.get());
			const bool captured = shapes && !shapes->shapes.empty();
			const bool overBudget = !shapes;
			auto snapshot = std::make_shared<const SceneGeometry::ShapeSnapshot>(shapes ? std::move(*shapes) : SceneGeometry::ShapeSnapshot{});

			// Retry empty captures when the next cell builds
			std::scoped_lock cacheLock(shapeCache.mutex);
			shapeCache.snapshots.insert_or_assign(handle.native_handle(), ShapeCache::Entry{ handle, std::move(snapshot), captured || overBudget ? root.get() : nullptr, root->world });
		}
	}
}
