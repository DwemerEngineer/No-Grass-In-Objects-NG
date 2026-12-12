#include "GrassControl/SceneGeometry.h"

namespace GrassControl::SceneGeometry
{
	static float SegmentDistanceSquared(const RE::NiPoint3& point, const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		const auto edge = b - a;
		const float lengthSquared = edge.Dot(edge);
		const float t = lengthSquared > 0.0f ? std::clamp((point - a).Dot(edge) / lengthSquared, 0.0f, 1.0f) : 0.0f;
		return point.GetSquaredDistance(a + edge * t);
	}

	static float SegmentsDistanceSquared(const RE::NiPoint3& start, const RE::NiPoint3& end, const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		const auto direction = end - start;
		const auto edge = b - a;
		const auto offset = start - a;
		
		const float lengthSquared = direction.Dot(direction);		
		const float edgeLengthSquared = edge.Dot(edge);
		
		if (!(edgeLengthSquared > 0.0f))
			return SegmentDistanceSquared(a, start, end);

		const float along = direction.Dot(edge);
		const float fromStart = edge.Dot(offset);
		
		const float determinant = lengthSquared * edgeLengthSquared - along * along;
		const float fraction = determinant > 0.0f ? std::clamp((along * fromStart - direction.Dot(offset) * edgeLengthSquared) / determinant, 0.0f, 1.0f) : 0.0f;
		const float edgeFraction = std::clamp((along * fraction + fromStart) / edgeLengthSquared, 0.0f, 1.0f);
		
		return SegmentDistanceSquared(a + edge * edgeFraction, start, end);
	}

	static float ClosestEdgeDistanceSquared(const RE::NiPoint3& point, const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c)
	{
		return std::min({
			SegmentDistanceSquared(point, a, b),
			SegmentDistanceSquared(point, b, c),
			SegmentDistanceSquared(point, c, a),
		});
	}

	static float TriangleDistanceSquared(const RE::NiPoint3& point, const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c)
	{
		const auto ab = b - a;
		const auto ac = c - a;
		const auto normal = ab.Cross(ac);
		if (!(normal.Dot(normal) > 0.0f))
			return ClosestEdgeDistanceSquared(point, a, b, c);

		const auto ap = point - a;
		const float d1 = ab.Dot(ap);
		const float d2 = ac.Dot(ap);
		if (d1 <= 0.0f && d2 <= 0.0f)
			return point.GetSquaredDistance(a);

		const auto bp = point - b;
		const float d3 = ab.Dot(bp);
		const float d4 = ac.Dot(bp);
		if (d3 >= 0.0f && d4 <= d3)
			return point.GetSquaredDistance(b);

		const float vc = d1 * d4 - d3 * d2;
		if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
			return point.GetSquaredDistance(a + ab * (d1 / (d1 - d3)));

		const auto cp = point - c;
		const float d5 = ab.Dot(cp);
		const float d6 = ac.Dot(cp);
		if (d6 >= 0.0f && d5 <= d6)
			return point.GetSquaredDistance(c);

		const float vb = d5 * d2 - d1 * d6;
		if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
			return point.GetSquaredDistance(a + ac * (d2 / (d2 - d6)));

		const float va = d3 * d6 - d5 * d4;
		if (va <= 0.0f && d4 >= d3 && d5 >= d6)
			return point.GetSquaredDistance(b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))));

		const float denominator = va + vb + vc;
		if (!(denominator > 0.0f))
			return ClosestEdgeDistanceSquared(point, a, b, c);

		return point.GetSquaredDistance(a + ab * (vb / denominator) + ac * (vc / denominator));
	}

	static bool SegmentCrossesTriangle(const RE::NiPoint3& start, const RE::NiPoint3& end, const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c)
	{
		const auto direction = end - start;
		const auto ab = b - a;
		const auto ac = c - a;
		const auto p = direction.Cross(ac);
		const float determinant = ab.Dot(p);
		if (determinant == 0.0f)
			return false;

		const auto offset = start - a;
		const auto q = offset.Cross(ab);
		const float u = offset.Dot(p) / determinant;
		const float v = direction.Dot(q) / determinant;
		const float t = ac.Dot(q) / determinant;
		constexpr float EdgeTolerance = 1.0e-6f;
		return u >= -EdgeTolerance && v >= -EdgeTolerance && u + v <= 1.0f + EdgeTolerance && t >= 0.0f && t <= 1.0f;
	}

	static float SegmentTriangleDistanceSquared(const RE::NiPoint3& start, const RE::NiPoint3& end, const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c)
	{
		if (SegmentCrossesTriangle(start, end, a, b, c))
			return 0.0f;

		return std::min({
			TriangleDistanceSquared(start, a, b, c),
			TriangleDistanceSquared(end, a, b, c),
			SegmentsDistanceSquared(start, end, a, b),
			SegmentsDistanceSquared(start, end, b, c),
			SegmentsDistanceSquared(start, end, c, a),
		});
	}

	static std::size_t LongestAxis(const RE::NiPoint3& extent) noexcept
	{
		std::size_t axis = 0;
		if (extent.y > extent[axis])
			axis = 1;
		if (extent.z > extent[axis])
			axis = 2;
		return axis;
	}

	static float BoxDistanceSquared(const RE::NiPoint3& min, const RE::NiPoint3& max, const RE::NiPoint3& position) noexcept
	{
		float distance = 0.0f;
		for (std::size_t axis = 0; axis < 3; ++axis) {
			const float delta = position[axis] - std::clamp(position[axis], min[axis], max[axis]);
			distance += delta * delta;
		}

		return distance;
	}

	void TriangleMesh::Build() const
	{
		nodes.clear();
		triangles.resize(indices.size() / 3);
		std::iota(triangles.begin(), triangles.end(), 0u);

		if (!triangles.empty()) {
			nodes.reserve(triangles.size() / 2 + 1);
			BuildNode(0, static_cast<std::uint32_t>(triangles.size()));
		}
	}

	std::array<RE::NiPoint3, 3> TriangleMesh::Corners(std::uint32_t triangle) const
	{
		const auto* corner = indices.data() + static_cast<std::size_t>(triangle) * 3;
		return { vertices[corner[0]], vertices[corner[1]], vertices[corner[2]] };
	}

	std::uint32_t TriangleMesh::BuildNode(std::uint32_t first, std::uint32_t count) const
	{
		const float inf = std::numeric_limits<float>::infinity();
		Node node{ { inf, inf, inf }, { -inf, -inf, -inf }, first, count };

		for (std::uint32_t i = first; i < first + count; ++i) {
			for (const auto& point : Corners(triangles[i])) {
				for (std::size_t axis = 0; axis < 3; ++axis) {
					node.min[axis] = std::min(node.min[axis], point[axis]);
					node.max[axis] = std::max(node.max[axis], point[axis]);
				}
			}
		}

		const auto index = static_cast<std::uint32_t>(nodes.size());
		nodes.push_back(node);
		if (count <= LeafTriangleLimit)
			return index;

		const auto axis = LongestAxis(node.max - node.min);
		const auto middle = first + count / 2;
		const auto centroidSum = [&](std::uint32_t triangle) {
			const auto [a, b, c] = Corners(triangle);
			return a[axis] + b[axis] + c[axis];
		};

		std::nth_element(triangles.begin() + first, triangles.begin() + middle, triangles.begin() + first + count,
			[&](std::uint32_t a, std::uint32_t b) { return centroidSum(a) < centroidSum(b); });

		const auto left = BuildNode(first, middle - first);
		const auto right = BuildNode(middle, first + count - middle);
		nodes[index].first = left;
		nodes[index].right = right;
		nodes[index].count = 0;

		return index;
	}

	float TriangleMesh::DistanceSquared(const RE::NiPoint3& position, float limit) const
	{
		std::call_once(boundsOnce, [this] { Build(); });

		if (nodes.empty()) {
			for (const auto& vertex : vertices)
				limit = std::min(limit, vertex.GetSquaredDistance(position));

			return limit;
		}

		const auto visit = [&](const auto& recurse, std::uint32_t index) -> void {
			const auto& node = nodes[index];
			if (BoxDistanceSquared(node.min, node.max, position) >= limit)
				return;

			if (node.IsLeaf()) {
				for (std::uint32_t i = node.first; i < node.first + node.count; ++i) {
					const auto [a, b, c] = Corners(triangles[i]);
					limit = std::min(limit, TriangleDistanceSquared(position, a, b, c));
				}

				return;
			}

			const auto& leftNode = nodes[node.first];
			const auto& rightNode = nodes[node.right];
			const bool leftCloser = BoxDistanceSquared(leftNode.min, leftNode.max, position) <= BoxDistanceSquared(rightNode.min, rightNode.max, position);

			recurse(recurse, leftCloser ? node.first : node.right);
			recurse(recurse, leftCloser ? node.right : node.first);
		};

		visit(visit, 0);
		return limit;
	}

	bool TriangleMesh::IntersectsSegment(const RE::NiPoint3& start, const RE::NiPoint3& end, float radius) const
	{
		std::call_once(boundsOnce, [this] { Build(); });

		const auto overlaps = [&](const Node& node) {
			for (std::size_t axis = 0; axis < 3; ++axis) {
				const auto [low, high] = std::minmax(start[axis], end[axis]);
				if (low - radius > node.max[axis] || high + radius < node.min[axis])
					return false;
			}

			return true;
		};

		const auto visit = [&](const auto& recurse, std::uint32_t index) -> bool {
			const auto& node = nodes[index];
			if (!overlaps(node))
				return false;
			if (!node.IsLeaf())
				return recurse(recurse, node.first) || recurse(recurse, node.right);

			return std::ranges::any_of(std::span(triangles).subspan(node.first, node.count), [&](std::uint32_t triangle) {
				const auto [a, b, c] = Corners(triangle);
				return SegmentTriangleDistanceSquared(start, end, a, b, c) <= radius * radius;
			});
		};

		return !nodes.empty() && visit(visit, 0);
	}

	static bool IsSupportedTriShape(RE::BSGeometry::Type type) noexcept
	{
		return type == RE::BSGeometry::Type::kTriShape ||
		       type == RE::BSGeometry::Type::kMeshLODTriShape ||
		       type == RE::BSGeometry::Type::kSubIndexTriShape;
	}

	static std::shared_ptr<const TriangleMesh> CaptureMesh(RE::BSTriShape& shape, const RE::NiTransform& transform, std::size_t vertexStep, std::size_t vertexLimit, bool& budgetExceeded)
	{
		vertexStep = std::max<std::size_t>(vertexStep, 1);

		const auto& runtime = shape.GetGeometryRuntimeData();
		const auto* data = runtime.rendererData;
		if (!IsSupportedTriShape(shape.GetType().get()) || runtime.skinInstance || !data || !data->rawVertexData)
			return nullptr;

		auto layout = data->vertexDesc;
		const auto stride = layout.GetSize();
		const auto offset = layout.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
		const auto& counts = shape.GetTrishapeRuntimeData();
		if (stride < sizeof(RE::NiPoint3) || stride > 1024 || offset > stride - sizeof(RE::NiPoint3) || !counts.vertexCount)
			return nullptr;
		if (counts.vertexCount > vertexLimit) {
			budgetExceeded = true;
			return nullptr;
		}

		auto mesh = std::make_shared<TriangleMesh>();
		mesh->vertices.reserve((counts.vertexCount + vertexStep - 1) / vertexStep);

		for (std::size_t i = 0; i < counts.vertexCount; i += vertexStep) {

			RE::NiPoint3 vertex;
			std::memcpy(&vertex, data->rawVertexData + stride * i + offset, sizeof(vertex));
			vertex = transform * vertex;

			if (!std::isfinite(vertex.x) || !std::isfinite(vertex.y) || !std::isfinite(vertex.z))
				return nullptr;

			mesh->vertices.push_back(vertex);
		}

		if (vertexStep == 1 && data->rawIndexData) {

			const auto count = static_cast<std::size_t>(counts.triangleCount) * 3;
			mesh->indices.assign(data->rawIndexData, data->rawIndexData + count);

			if (std::ranges::any_of(mesh->indices, [&](auto index) { return index >= counts.vertexCount; }))
				mesh->indices.clear();
		}

		return mesh;
	}

	std::shared_ptr<const TriangleMesh> CaptureMesh(RE::BSTriShape& shape, const RE::NiTransform& transform, std::size_t vertexStep)
	{
		bool budgetExceeded = false;
		return CaptureMesh(shape, transform, vertexStep, std::numeric_limits<std::size_t>::max(), budgetExceeded);
	}

	std::optional<ShapeSnapshot> CaptureShapes(RE::NiAVObject* root)
	{
		if (!root)
			return std::nullopt;

		ShapeSnapshot snapshot{ root->name.c_str(), {} };
		std::size_t totalVertices = 0;

		const bool complete = VisitScene(root, MaxSceneObjects, true, [&](RE::NiAVObject& object, const RE::NiTransform&) {
			const auto& transform = object.world;
			if (!std::isfinite(transform.scale) || transform.scale == 0.0f)
				return true;

			auto* bsShape = object.AsTriShape();
			if (!bsShape)
				return true;

			bool budgetExceeded = false;
			auto mesh = CaptureMesh(*bsShape, transform, 1, MaxSceneVertices - totalVertices, budgetExceeded);
			if (budgetExceeded)
				return false;
			if (mesh) {
				totalVertices += mesh->vertices.size();
				snapshot.shapes.push_back({ object.name.c_str(), std::move(mesh) });
			}

			return true;
		});

		return complete ? std::optional(std::move(snapshot)) : std::nullopt;
	}

	static const ShapeSnapshot::Shape* ClosestShape(const ShapeSnapshot& snapshot, const RE::NiPoint3& position, float* distanceSquared = nullptr)
	{
		float closestDistanceSquared = std::numeric_limits<float>::max();
		const ShapeSnapshot::Shape* closest = nullptr;

		for (const auto& shape : snapshot.shapes) {
			const float shapeDistanceSquared = shape.mesh->DistanceSquared(position, closestDistanceSquared);
			if (std::isfinite(shapeDistanceSquared) && shapeDistanceSquared < closestDistanceSquared) {
				closestDistanceSquared = shapeDistanceSquared;
				closest = &shape;
			}
		}

		if (distanceSquared)
			*distanceSquared = closestDistanceSquared;

		return closest;
	}

	bool IsIgnoredShapeHit(const ShapeSnapshot& snapshot, const RE::NiPoint3& position, const RE::NiPoint3& start, const RE::NiPoint3& end, const std::unordered_set<std::string>& ignored, float radius)
	{
		// An ignored shape can be closest to the root while another shape overlaps the grass
		for (const auto& shape : snapshot.shapes) {
			if (!MatchesShape(shape.name, snapshot.root, ignored) && shape.mesh->IntersectsSegment(start, end, radius))
				return false;
		}

		const auto* closest = ClosestShape(snapshot, position);
		return closest && MatchesShape(closest->name, snapshot.root, ignored);
	}

	bool IsShapeAllowedAt(const ShapeSnapshot& snapshot, const RE::NiPoint3& position, const std::unordered_set<std::string>& allowed, const std::unordered_set<std::string>& blocked, float tolerance)
	{
		float closestDistanceSquared = 0.0f;
		const auto* closest = ClosestShape(snapshot, position, &closestDistanceSquared);

		if (!closest)
			return false;
		if (IsShapeAllowed(closest->name, snapshot.root, allowed, blocked))
			return true;
		if (!std::isfinite(tolerance) || tolerance <= 0.0f)
			return false;

		const float limit = std::sqrt(closestDistanceSquared) + tolerance;
		const float limitSquared = limit * limit;
		const float searchLimit = std::nextafter(limitSquared, std::numeric_limits<float>::infinity());

		for (const auto& shape : snapshot.shapes) {
			if (&shape == closest || !IsShapeAllowed(shape.name, snapshot.root, allowed, blocked))
				continue;

			if (shape.mesh->DistanceSquared(position, searchLimit) <= limitSquared)
				return true;
		}

		return false;
	}
}
