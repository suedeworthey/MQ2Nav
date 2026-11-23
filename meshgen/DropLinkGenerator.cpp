//
// DropLinkGenerator.cpp
//

#include "meshgen/DropLinkGenerator.h"
#include "meshgen/InputGeom.h"

#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace {

constexpr int MAX_LANDING_POLYS = 64;
constexpr int MAX_PATH_POLYS = 1024;
constexpr int MAX_STRAIGHT_POINTS = 256;
constexpr int MAX_SAMPLES_PER_EDGE = 64;

// The walking-route search only has to tell "short" from "long or none": a small node budget keeps
// a zone-wide run fast. Running out of nodes means a long route, which is a shortcut anyway.
constexpr int WALK_QUERY_MAX_NODES = 2048;

// InputGeom::raycastMesh only hits triangles facing the ray, so cast both ways: anything in
// between, whichever way it faces, blocks the segment.
bool SegmentBlocked(InputGeom& geom, const glm::vec3& a, const glm::vec3& b)
{
	glm::vec3 src = a, dst = b;
	float t = 1.f;
	if (geom.raycastMesh(glm::value_ptr(src), glm::value_ptr(dst), t))
		return true;
	src = b; dst = a;
	return geom.raycastMesh(glm::value_ptr(src), glm::value_ptr(dst), t);
}

// Can the character's body (radius x height) move straight from `from` to `to` (xz), standing at
// `baseY`? Rays at three heights (from `lowOffset` above the base to head height), each at the
// centre line and both shoulders.
bool BodyPassageClear(InputGeom& geom, const glm::vec3& from, const glm::vec3& to, const glm::vec3& side,
	float baseY, float lowOffset, float bodyHeight)
{
	const float heights[] = { baseY + lowOffset, baseY + bodyHeight * 0.5f, baseY + bodyHeight - 0.25f };
	const float offsets[] = { 0.f, -1.f, 1.f };

	for (float y : heights)
	{
		for (float o : offsets)
		{
			glm::vec3 a(from.x, y, from.z);
			glm::vec3 b(to.x, y, to.z);
			a += side * o;
			b += side * o;
			if (SegmentBlocked(geom, a, b))
				return false;
		}
	}
	return true;
}

// An edge is a ledge candidate when nothing is connected to it: no neighbour polygon in the tile
// and no link to the neighbouring tile.
bool IsBoundaryEdge(const dtMeshTile* tile, const dtPoly* poly, int edge)
{
	const unsigned short nei = poly->neis[edge];
	if (nei == 0)
		return true;
	if ((nei & DT_EXT_LINK) == 0)
		return false;

	for (unsigned int k = poly->firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
	{
		if (tile->links[k].edge == edge)
			return false;
	}
	return true;
}

// Highest navmesh floor straight below `pos` within [top - maxDrop, top - minDrop]. Off-mesh
// connection polys are ignored.
bool FindLanding(const dtNavMeshQuery& query, const dtQueryFilter& filter, const glm::vec3& pos,
	float top, const DropLinkSettings& settings, glm::vec3& landing, dtPolyRef& landingRef)
{
	const float lo = top - settings.maxDrop;
	const float hi = top - settings.minDrop;
	const float center[3] = { pos.x, (lo + hi) * 0.5f, pos.z };
	const float extents[3] = { 0.5f, (hi - lo) * 0.5f + 0.5f, 0.5f };

	dtPolyRef polys[MAX_LANDING_POLYS];
	int count = 0;
	query.queryPolygons(center, extents, &filter, polys, &count, MAX_LANDING_POLYS);

	bool found = false;
	float best = -FLT_MAX;
	for (int i = 0; i < count; ++i)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusFailed(query.getAttachedNavMesh()->getTileAndPolyByRef(polys[i], &tile, &poly))
			|| poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
		{
			continue;
		}

		float h = 0.f;
		if (dtStatusFailed(query.getPolyHeight(polys[i], glm::value_ptr(pos), &h)))
			continue;
		if (h < lo || h > hi || h <= best)
			continue;

		best = h;
		landingRef = polys[i];
		found = true;
	}

	if (found)
		landing = glm::vec3(pos.x, best, pos.z);
	return found;
}

// Length of the walking route between two points, or -1 if there is none.
float WalkDistance(const dtNavMeshQuery& query, const dtQueryFilter& filter,
	dtPolyRef startRef, const glm::vec3& start, dtPolyRef endRef, const glm::vec3& end)
{
	dtPolyRef path[MAX_PATH_POLYS];
	int pathCount = 0;
	dtStatus status = query.findPath(startRef, endRef, glm::value_ptr(start), glm::value_ptr(end),
		&filter, path, &pathCount, MAX_PATH_POLYS);
	if (dtStatusFailed(status) || pathCount == 0 || path[pathCount - 1] != endRef)
		return -1.f;

	float straight[MAX_STRAIGHT_POINTS * 3];
	int straightCount = 0;
	status = query.findStraightPath(glm::value_ptr(start), glm::value_ptr(end), path, pathCount,
		straight, nullptr, nullptr, &straightCount, MAX_STRAIGHT_POINTS);
	if (dtStatusFailed(status) || straightCount < 2)
		return -1.f;

	float length = 0.f;
	for (int i = 1; i < straightCount; ++i)
		length += dtVdist(&straight[(i - 1) * 3], &straight[i * 3]);

	// a route that didn't fit in the buffers is at least this long: fine as a lower bound
	return length;
}

bool NearExisting(const std::vector<glm::vec3>& starts, const std::vector<glm::vec3>& ends,
	const glm::vec3& start, const glm::vec3& end, float separation)
{
	const float sep2 = separation * separation;
	for (size_t i = 0; i < starts.size(); ++i)
	{
		glm::vec3 ds = starts[i] - start;
		glm::vec3 de = ends[i] - end;
		if (ds.x * ds.x + ds.z * ds.z < sep2 && std::fabs(ds.y) < separation
			&& de.x * de.x + de.z * de.z < sep2 && std::fabs(de.y) < separation)
		{
			return true;
		}
	}
	return false;
}

} // namespace

std::string GeneratedDropLinkName(float height)
{
	return std::string(DROP_LINK_GENERATED_PREFIX) + " " + std::to_string(static_cast<int>(std::lround(height)));
}

// exactly "auto drop <digits>": a hand-made "auto drop tower" isn't ours
bool IsGeneratedDropLinkName(std::string_view name)
{
	const std::string_view prefix = DROP_LINK_GENERATED_PREFIX;
	if (name.size() < prefix.size() + 2 || name.substr(0, prefix.size()) != prefix || name[prefix.size()] != ' ')
		return false;

	std::string_view number = name.substr(prefix.size() + 1);
	return std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::vector<DropLinkCandidate> GenerateDropLinks(
	const dtNavMesh& navMesh,
	InputGeom& geom,
	const NavMeshConfig& config,
	const DropLinkSettings& settings,
	const std::vector<std::unique_ptr<OffMeshConnection>>& existing,
	DropLinkStats& stats)
{
	auto startTime = std::chrono::steady_clock::now();
	stats = DropLinkStats{};

	std::vector<DropLinkCandidate> result;
	if (settings.maxDrop <= settings.minDrop || settings.sampleSpacing <= 0.f)
		return result;

	std::unique_ptr<dtNavMeshQuery, void(*)(dtNavMeshQuery*)> query(dtAllocNavMeshQuery(), dtFreeNavMeshQuery);
	if (!query || dtStatusFailed(query->init(&navMesh, WALK_QUERY_MAX_NODES)))
		return result;

	// walkable floor only: existing links (all drops carry Disabled) don't count as a walking route
	dtQueryFilter filter;
	filter.setIncludeFlags(+PolyFlags::All);
	filter.setExcludeFlags(+PolyFlags::Disabled);

	// accepted links (and existing ones) for the spacing check
	std::vector<glm::vec3> starts, ends;
	for (const auto& conn : existing)
	{
		starts.push_back(conn->start);
		ends.push_back(conn->end);
	}

	const float radius = config.agentRadius;
	const float bodyHeight = config.agentHeight;

	for (int ti = 0; ti < navMesh.getMaxTiles(); ++ti)
	{
		const dtMeshTile* tile = navMesh.getTile(ti);
		if (!tile || !tile->header || !tile->dataSize)
			continue;

		const dtPolyRef base = navMesh.getPolyRefBase(tile);

		for (int pi = 0; pi < tile->header->polyCount; ++pi)
		{
			const dtPoly* poly = &tile->polys[pi];
			if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION || !filter.passFilter(base | pi, tile, poly))
				continue;

			const dtPolyRef ref = base | static_cast<dtPolyRef>(pi);

			// polygon centre, to tell which side of an edge is outside
			glm::vec3 centre(0.f);
			for (int v = 0; v < poly->vertCount; ++v)
				centre += glm::make_vec3(&tile->verts[poly->verts[v] * 3]);
			centre /= static_cast<float>(poly->vertCount);

			for (int e = 0; e < poly->vertCount; ++e)
			{
				if (!IsBoundaryEdge(tile, poly, e))
					continue;
				++stats.boundaryEdges;

				const glm::vec3 va = glm::make_vec3(&tile->verts[poly->verts[e] * 3]);
				const glm::vec3 vb = glm::make_vec3(&tile->verts[poly->verts[(e + 1) % poly->vertCount] * 3]);

				glm::vec2 edge2(vb.x - va.x, vb.z - va.z);
				const float edgeLen = glm::length(edge2);
				if (edgeLen < 0.1f)
					continue;
				edge2 /= edgeLen;

				glm::vec2 outward(edge2.y, -edge2.x);
				const glm::vec2 mid((va.x + vb.x) * 0.5f, (va.z + vb.z) * 0.5f);
				if (glm::dot(outward, mid - glm::vec2(centre.x, centre.z)) < 0.f)
					outward = -outward;
				const glm::vec3 out3(outward.x, 0.f, outward.y);

				// along the ledge, scaled to the shoulders (a bit inside the radius: brushing a wall is fine)
				const glm::vec3 side = glm::vec3(edge2.x, 0.f, edge2.y) * (radius * 0.8f);

				const int samples = std::clamp(static_cast<int>(edgeLen / settings.sampleSpacing), 1, MAX_SAMPLES_PER_EDGE);
				for (int s = 0; s < samples; ++s)
				{
					++stats.probes;

					const float t = (s + 0.5f) / samples;
					glm::vec3 ledge = va + (vb - va) * t;

					// a little inside the polygon, so the connection attaches to it
					glm::vec3 start = ledge - out3 * std::min(radius * 0.5f, 1.f);
					float h = 0.f;
					if (dtStatusSucceed(query->getPolyHeight(ref, glm::value_ptr(start), &h)))
						start.y = h;

					// try landing just past the ledge first, further out over a sill
					const float nearest = radius + settings.probeDistance;
					const float furthest = nearest + (settings.sills ? settings.sillDepth : 0.f);

					bool landed = false;
					for (float d = nearest; d <= furthest + 0.01f && !landed; d += 2.f)
					{
						const glm::vec3 probe = ledge + out3 * d;

						glm::vec3 landing;
						dtPolyRef landingRef = 0;
						if (!FindLanding(*query, filter, probe, start.y, settings, landing, landingRef))
							continue;
						++stats.landings;

						// connections may only span neighbouring tiles
						int sx, sy, ex, ey;
						navMesh.calcTileLoc(glm::value_ptr(start), &sx, &sy);
						navMesh.calcTileLoc(glm::value_ptr(landing), &ex, &ey);
						if (std::abs(sx - ex) > 1 || std::abs(sy - ey) > 1)
							continue;

						// The body (radius x height) must get out over the ledge: either straight out
						// (nothing above a climbable step: no railing or sill), or with the sill option,
						// over something no taller than "Highest sill".
						bool overSill = false;
						float passY = start.y;
						bool clear = BodyPassageClear(geom, start, probe, side, start.y,
							std::max(1.f, config.agentMaxClimb * 0.5f), bodyHeight);
						if (!clear && settings.sills)
						{
							passY = start.y + settings.sillHeight;
							clear = BodyPassageClear(geom, start, probe, side, passY, 0.25f, bodyHeight);
							overSill = clear;
						}

						// and fall from there to the landing with nothing in between
						if (clear)
						{
							const float fallTop = passY + bodyHeight * 0.5f;
							const float offsets[] = { 0.f, -1.f, 1.f };
							for (float o : offsets)
							{
								glm::vec3 top(probe.x, fallTop, probe.z);
								glm::vec3 bottom(probe.x, landing.y + 0.5f, probe.z);
								if (SegmentBlocked(geom, top + side * o, bottom + side * o))
								{
									clear = false;
									break;
								}
							}
						}

						if (!clear)
						{
							++stats.blocked;
							continue;
						}

						if (NearExisting(starts, ends, start, landing, settings.minSeparation))
						{
							++stats.tooClose;
							landed = true; // a link is already here; don't try further out
							continue;
						}

						// is it a shortcut? The walking route has to be clearly longer than the drop.
						const float direct = glm::distance(start, landing);
						const float walk = WalkDistance(*query, filter, ref, start, landingRef, landing);
						if (walk >= 0.f && walk < direct + settings.minShortcut)
						{
							++stats.noShortcut;
							landed = true;
							continue;
						}

						DropLinkCandidate candidate;
						candidate.start = start;
						candidate.end = landing;
						candidate.height = start.y - landing.y;
						candidate.walkDistance = walk;
						candidate.levitate = candidate.height > settings.safeDrop;
						candidate.overSill = overSill;
						result.push_back(candidate);

						starts.push_back(start);
						ends.push_back(landing);
						landed = true;
					}
				}
			}
		}
	}

	stats.timeMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - startTime).count();
	return result;
}
