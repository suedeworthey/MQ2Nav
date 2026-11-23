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
	if (!query || dtStatusFailed(query->init(&navMesh, NAVMESH_QUERY_MAX_NODES)))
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

						// clearance: the body must fit through going out, and nothing may be between
						// that point and the landing
						const float sill = settings.sills ? settings.sillHeight : 0.f;
						const float bodyY = start.y + sill + bodyHeight * 0.5f;
						const glm::vec3 from(start.x, bodyY, start.z);
						const glm::vec3 over(probe.x, bodyY, probe.z);

						bool blocked = SegmentBlocked(geom, from, over)
							|| SegmentBlocked(geom, over, landing + glm::vec3(0.f, 0.5f, 0.f));

						// without the sill option, the ledge itself must be open (no railing or sill)
						bool overSill = false;
						if (!blocked)
						{
							const float lowY = start.y + std::max(1.f, config.agentMaxClimb * 0.5f);
							const bool lowBlocked = SegmentBlocked(geom,
								glm::vec3(start.x, lowY, start.z), glm::vec3(probe.x, lowY, probe.z));
							if (lowBlocked)
							{
								if (settings.sills)
									overSill = true;
								else
									blocked = true;
							}
						}

						if (blocked)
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

						// connections may only span neighbouring tiles
						int sx, sy, ex, ey;
						navMesh.calcTileLoc(glm::value_ptr(start), &sx, &sy);
						navMesh.calcTileLoc(glm::value_ptr(landing), &ex, &ey);
						if (std::abs(sx - ex) > 1 || std::abs(sy - ey) > 1)
							continue;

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
