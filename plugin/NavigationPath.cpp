//
// NavigationPath.cpp
//

#include "pch.h"
#include "NavigationPath.h"

#include "common/Logging.h"
#include "common/NavMesh.h"
#include "common/NavMeshData.h"
#include "common/Utilities.h"
#include "plugin/DebugDrawDX.h"
#include "plugin/HazardManager.h"
#include "plugin/MQ2Navigation.h"
#include "plugin/PluginSettings.h"
#include "plugin/NavMeshLoader.h"
#include "plugin/RenderHandler.h"

#include <DetourNavMesh.h>
#include <DetourCommon.h>
#include <DetourNode.h>
#include <glm/gtc/type_ptr.hpp>
#include <spdlog/spdlog.h>


//----------------------------------------------------------------------------
// constants

const int MAX_STRAIGHT_PATH_LENGTH = 16384;

const float NODE_POOL_GROWTH_FACTOR = 1.5f;
const int NODE_POOL_MAX_SIZE = 1024 * 1024; // the zone is insanely large if this gets hit

// extra waypoints the hazard post-check may insert to bend a path around hazards
const int MAX_HAZARD_DETOURS = 4;

NavigationLine::LineStyle gNavigationLineStyle;

static bool IsPlayerLevitating()
{
	// the same spawn the path starts from (UpdatePath, StuckCheck)
	PlayerClient* me = GetCharInfo() ? GetCharInfo()->pSpawn : nullptr;
	return me && !!me->mPlayerPhysicsClient.Levitate;
}

// Everything that decides which drop links are usable. A path is recomputed when this changes.
// Levitation only matters when drop links are on and the mesh has any.
static uint64_t GetDropRulesKey()
{
	const auto& settings = nav::GetSettings();
	if (!settings.use_drop_links)
		return 0;

	NavMesh* mesh = g_mq2Nav ? g_mq2Nav->Get<NavMesh>() : nullptr;
	bool levitating = mesh && mesh->HasDropLinks() && IsPlayerLevitating();

	uint32_t height = static_cast<uint32_t>(std::max(0.f, settings.max_safe_drop_height) * 10.f);
	return 1ull
		| (levitating ? 2ull : 0ull)
		| (settings.drop_links_require_levitate ? 4ull : 0ull)
		| (static_cast<uint64_t>(height) << 8);
}

//----------------------------------------------------------------------------

void StraightPath::Reset(int size_)
{
	cursor = 0;
	length = 0;

	if (alloc == size_)
		return;

	alloc = size_;

	if (alloc == 0)
	{
		verts.reset();
		flags.reset();
		polys.reset();
	}
	else
	{
		verts = std::make_unique<glm::vec3[]>(alloc);
		flags = std::make_unique<uint8_t[]>(alloc);
		polys = std::make_unique<dtPolyRef[]>(alloc);
	}
}

//----------------------------------------------------------------------------

NavigationPath::NavigationPath(const std::shared_ptr<DestinationInfo>& dest)
	: m_currentPath(std::make_unique<StraightPath>())
{
	auto* mesh = g_mq2Nav->Get<NavMesh>();
	m_navMeshConn = mesh->OnNavMeshChanged.Connect(
		[this, mesh]() { SetNavMesh(mesh->GetNavMesh()); });

	m_renderPaths = nav::GetSettings().show_nav_path;

	SetNavMesh(mesh->GetNavMesh(), false);
	SetDestination(dest);
}

NavigationPath::~NavigationPath()
{
	SetShowNavigationPaths(false);
}

//----------------------------------------------------------------------------

void NavigationPath::SetShowNavigationPaths(bool renderPaths)
{
	if (m_line)
	{
		m_line->SetVisible(renderPaths);
	}

	if (m_renderPaths == renderPaths && (m_renderPaths == (m_line != nullptr)))
		return;

	m_renderPaths = renderPaths;

	if (m_renderPaths)
	{
		m_line = g_mq2Nav->GetGameLine();
		m_line->SetVisible(m_renderPaths);
		m_line->SetCurrentPos(m_lastPos);
	}
	else
	{
		if (m_debugDrawGrp)
			g_renderHandler->RemoveRenderable(m_debugDrawGrp.get());

		if (m_line)
		{
			m_line->SetVisible(false);
			m_line.reset();
		}
		m_debugDrawGrp.reset();
	}
}

void NavigationPath::SetDestination(const std::shared_ptr<DestinationInfo>& info)
{
	m_destinationInfo = info;
}

bool NavigationPath::FindPath()
{
	if (!m_navMesh)
		return false;

	if (!m_destinationInfo || !m_destinationInfo->valid)
		return false;

	// Reset the path in case of failure
	m_currentPath->Reset(0);

	UpdatePath(true);

	return m_currentPath->length > 0;
}

void NavigationPath::Increment()
{
	++m_currentPath->cursor;

	UpdatePathProperties();
}

bool NavigationPath::CanSeeDestination() const
{
	if (!m_query)
	{
		return false;
	}

	// if less than two nodes, we're basically already on the destination.
	if (m_currentPath->length < 2)
	{
		return true;
	}

	// Get current and last poly/verts
	auto curr = m_currentPath->GetNode(0);
	auto last = m_currentPath->GetNode(m_currentPath->length - 1);

	dtRaycastHit hit;
	std::memset(&hit, 0, sizeof(hit));

	dtStatus result = m_query->raycast(
		std::get<dtPolyRef>(curr),
		glm::value_ptr(std::get<glm::vec3>(curr)),
		glm::value_ptr(std::get<glm::vec3>(last)),
		&m_losFilter,
		0,
		&hit);

	// line of sight if no hit
	return dtStatusSucceed(result) && hit.t == FLT_MAX;
}

void NavigationPath::SetNavMesh(const std::shared_ptr<dtNavMesh>& navMesh,
	bool updatePath)
{
	m_navMesh = navMesh;

	m_query.reset();

	m_filter = NavPathFilter{};
	m_filter.setIncludeFlags(+PolyFlags::All);
	m_filter.setExcludeFlags(+PolyFlags::Disabled);
	m_losFilter = dtQueryFilter{};
	m_losFilter.setIncludeFlags(+PolyFlags::All);
	m_losFilter.setExcludeFlags(+PolyFlags::Disabled);
	if (auto* mesh = g_mq2Nav->Get<NavMesh>())
	{
		mesh->FillFilterAreaCosts(m_filter);
		mesh->FillFilterAreaCosts(m_losFilter);
	}

	if (updatePath && m_navMesh)
	{
		UpdatePath();
	}
}

void NavigationPath::UpdatePath(bool force, bool incremental)
{
	if (m_navMesh == nullptr || m_destinationInfo == nullptr)
		return;

	// don't perform incremental update if updates are disabled
	if (incremental && !nav::GetSettings().poll_navigation_path)
		return;

	// don't perform incremental update if we're following an off-mesh link
	if (incremental && m_followingLink)
		return;

	if (m_query == nullptr)
	{
		m_query = deleting_unique_ptr<dtNavMeshQuery>(dtAllocNavMeshQuery(),
			[](dtNavMeshQuery* ptr) { dtFreeNavMeshQuery(ptr); });

		m_query->init(m_navMesh.get(), NAVMESH_QUERY_MAX_NODES);
	}

	PSPAWNINFO me = GetCharInfo()->pSpawn;
	if (me == nullptr)
		return;

	// current position in mesh coordinates
	glm::vec3 thisPos{ me->X, me->FloorHeight, me->Y };

	// a change in hazards (added, moved, removed) or in which drop links are usable (levitation, drop
	// settings) also requires a new path
	const uint64_t dropRulesKey = GetDropRulesKey();
	const bool dropRulesChanged = dropRulesKey != m_dropRulesKey;
	if (thisPos == m_lastPos && m_destination == m_destinationInfo->eqDestinationPos && !force
		&& (!m_destinationInfo->avoidHazards || m_hazardVersion == GetHazardVersion())
		&& !dropRulesChanged)
	{
		return;
	}

	m_destination = m_destinationInfo->eqDestinationPos;
	m_lastPos = thisPos;

	// convert destination to mesh coordinates
	glm::vec3 dest = m_destination;
	std::swap(dest.y, dest.z);

	std::unique_ptr<StraightPath> newPath = RecomputePath(thisPos, dest, force, incremental);
	bool changed = false;

	// The rules for drop links changed (e.g. levitation faded) and no new path was found: the old path
	// must not be kept if it still contains a drop that is no longer allowed.
	if (!newPath && incremental && dropRulesChanged && PathHasForbiddenDrop())
	{
		m_hazardBlocked = true;
		m_hazardBlockReason = "The planned ledge drop is no longer safe (levitation ended?) and there is no other way";
		m_failed = true;
	}

	if (newPath)
	{
		m_currentPath = std::move(newPath);
		changed = true;
	}
	else if (!incremental || m_hazardBlocked)
	{
		// not an incremental update (or a hazard now blocks the way), and no new path, so make sure
		// there is no current path. Keeping the old path would walk straight into the hazard.
		m_currentPath->Reset(0);
		changed = true;
	}

	UpdatePathProperties();

	if (changed)
	{
		PathUpdated();
	}

	// Update render path
	int renderSize = 1 + m_currentPath->length - m_currentPath->cursor;
	std::vector<int> renderPath;
	renderPath.resize(renderSize);

	renderPath[0] = -1;
	if (renderSize > 1)
	{
		for (int i = 0, node = m_currentPath->cursor; node != m_currentPath->length; ++node, ++i)
			renderPath[i + 1] = node;
	}
	m_renderPath = renderPath;

	if (m_renderPaths && !m_debugDrawGrp && gpD3D9Device)
	{
		m_debugDrawGrp = std::make_unique<RenderGroup>();
		g_renderHandler->AddRenderable(m_debugDrawGrp.get());
	}

	// Give the path debug an update
	if (m_debugDrawGrp)
	{
		m_debugDrawGrp->Reset();

		auto& settings = nav::GetSettings();

		if (m_debugDrawGrp && settings.debug_render_pathing)
		{
			DebugDrawDX dd(m_debugDrawGrp.get());

			// draw current position
			duDebugDrawCross(&dd, me->X, me->FloorHeight, me->Y, 0.5, DXColor(51, 255, 255), 1);

			// Draw the waypoints. Green is next point
			for (int i = 0; i < m_currentPath->length; ++i)
			{
				int color = DXColor(255, 255, 255);
				if (i < m_currentPath->cursor)
					color = DXColor(0, 102, 204);
				if (i == m_currentPath->cursor)
					color = DXColor(0, 255, 0);
				if (i == m_currentPath->length - 1)
					color = DXColor(255, 0, 0);

				const glm::vec3& pos = m_currentPath->verts[i];

				duDebugDrawCross(&dd, pos.x, pos.y, pos.z, 0.5, color, 1);
			}
		}
	}

	// update the pathing line
	if (m_line)
	{
		// Update render line initial position
		m_line->SetCurrentPos(m_lastPos);
		m_line->Update();
	}
}

std::unique_ptr<StraightPath> NavigationPath::RecomputePath(
	const glm::vec3& startPos, const glm::vec3& endPos, bool force, bool incremental)
{
	auto& settings = nav::GetSettings();

	glm::vec3 extents = m_extents;
	if (settings.use_find_polygon_extents)
	{
		extents = settings.find_polygon_extents;
	}

	dtPolyRef startRef;
	glm::vec3 spos;

	m_failed = false;
	m_hazardBlocked = false;
	m_hazardBlockReason.clear();

	// ledge drop links: usable while levitating, or when the fall is within the safe height
	m_dropRulesKey = GetDropRulesKey();
	m_filter.SetDropRules(settings.use_drop_links, IsPlayerLevitating(),
		settings.max_safe_drop_height, settings.drop_links_require_levitate);

	// TODO: Cache the last known valid starting position to detect when moving off the mesh
	// Apply (or clear, when searchRadius is 0) the radius restriction for this destination
	if (m_destinationInfo)
	{
		m_filter.SetSearchOrigin(m_destinationInfo->searchOrigin);
		m_filter.SetSearchRadius(m_destinationInfo->searchRadius);
		m_filter.SetBoundary(m_destinationInfo->boundary);
	}

	// Hazards. The start lookup ignores them so the player can always be located, even while standing
	// in a hazard; hazards the player is inside are "demoted" (passable but expensive) so the path can
	// leave them, while every other hazard stays a hard constraint.
	std::shared_ptr<const HazardSnapshot> hazards;
	if (!m_destinationInfo || m_destinationInfo->avoidHazards)
		hazards = GetPathingHazardSnapshot();
	m_hazardVersion = GetHazardVersion();

	const float heightExtent = settings.hazard_height_extent;
	uint64_t demotedMask = hazards ? hazards->DemotableMask(startPos, heightExtent) : 0;
	// an autonomous move fixing something important may cross less important hazards (see HazardRule::priority)
	if (hazards && m_destinationInfo && m_destinationInfo->hazardCrossBelow > 0.f)
		demotedMask |= hazards->CrossableMask(m_destinationInfo->hazardCrossBelow, startPos, heightExtent);

	m_filter.ClearPathLocalState();
	m_filter.SetHazards(nullptr);

	m_query->findNearestPoly(
		glm::value_ptr(startPos),
		glm::value_ptr(extents),
		&m_filter, &startRef, glm::value_ptr(spos));

	if (!startRef)
	{
		if (!incremental)
		{
			SPDLOG_ERROR("Could not locate starting point on navmesh: {:.2f}", startPos.zxy());
		}

		m_failed = true;
		return {};
	}

	// from here on, hazards apply
	m_filter.SetHazards(hazards, demotedMask, settings.hazard_inside_cost_mult);

	auto failHazard = [&](std::string reason) -> std::unique_ptr<StraightPath>
	{
		if (!incremental)
			SPDLOG_ERROR("{}", reason);
		else
			SPDLOG_DEBUG("{}", reason);

		m_hazardBlockReason = std::move(reason);
		m_hazardBlocked = true;
		m_failed = true;
		return {};
	};

	// A destination inside a hazard (other than one we're already standing in) can't be reached. If the
	// command only needs to get within distance=N of it (e.g. /nav to the hazard spawn itself), aim for the
	// nearest point just outside the hard radius instead, as long as that is still within N.
	glm::vec3 goal = endPos;
	if (hazards)
	{
		int inside = hazards->FindContaining(goal, heightExtent, demotedMask);
		if (inside >= 0)
		{
			const HazardEntry& h = hazards->hazards[inside];
			float allowed = m_destinationInfo ? m_destinationInfo->options.distance : 0.f;
			bool substituted = false;

			if (allowed > 0.f)
			{
				glm::vec2 center = h.shape.center;
				glm::vec2 from{ startPos.x, startPos.z };
				glm::vec2 dir = from - center;
				if (glm::dot(dir, dir) < 1e-4f)
					dir = { 1.f, 0.f };
				dir = glm::normalize(dir);

				const float margin = std::max(1.f, h.hardRadius * 0.05f);
				glm::vec2 candidate = center + dir * (h.hardRadius + margin);
				glm::vec3 candidate3{ candidate.x, goal.y, candidate.y };

				if (glm::distance(candidate, glm::vec2{ goal.x, goal.z }) <= allowed
					&& hazards->FindContaining(candidate3, heightExtent, demotedMask) < 0)
				{
					goal = candidate3;
					substituted = true;
				}
			}

			if (!substituted)
				return failHazard(fmt::format("Destination is inside hazard '{}'", h.name));
		}
	}

	glm::vec3 epos;
	dtPolyRef endRef;

	m_query->findNearestPoly(
		glm::value_ptr(goal),
		glm::value_ptr(extents),
		&m_filter, &endRef, glm::value_ptr(epos));

	if (!endRef)
	{
		if (!incremental)
		{
			SPDLOG_ERROR("Could not locate destination on navmesh: {:.2f}", goal.zxy());
		}

		m_failed = true;
		return {};
	}

	m_filter.SetExemptPolys(startRef, endRef);

	int polysSize = MAX_STRAIGHT_PATH_LENGTH;
	std::unique_ptr<dtPolyRef[]> polys = std::make_unique<dtPolyRef[]>(polysSize);
	const int maxHazardRetries = hazards ? settings.hazard_postcheck_iterations : 0;

	// Only blame hazards for a failure if the destination is reachable without them; otherwise it's an
	// ordinary pathing failure (which keeps the previous path on incremental updates).
	auto reachableIgnoringHazards = [&]() -> bool
	{
		m_filter.SetHazards(nullptr);
		int count = 0;
		dtStatus st = m_query->findPath(startRef, endRef, glm::value_ptr(spos), glm::value_ptr(epos),
			&m_filter, polys.get(), &count, polysSize);
		m_filter.SetHazards(hazards, demotedMask, settings.hazard_inside_cost_mult);

		return dtStatusSucceed(st) && !dtStatusDetail(st, DT_PARTIAL_RESULT)
			&& count > 0 && polys[count - 1] == endRef;
	};

	// The path from before the last round of corridor blocking. If blocking walls off the destination
	// (e.g. the clipped polygon is the only bridge), fall back to bending that path with detour waypoints.
	std::unique_ptr<StraightPath> preBlockPath;

	auto detourOnly = [&](std::unique_ptr<StraightPath> path) -> std::unique_ptr<StraightPath>
	{
		m_filter.ClearExtraBlocked();
		for (int detours = 0; ; ++detours)
		{
			int crossed = -1;
			int crossedSeg = -1;
			for (int i = 0; i + 1 < path->length && crossed < 0; ++i)
			{
				if (path->flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION)
					crossed = hazards->FindContaining(path->verts[i + 1], heightExtent, demotedMask);
				else
					crossed = hazards->FindCrossing(path->verts[i], path->verts[i + 1], heightExtent, demotedMask);
				crossedSeg = i;
			}
			if (crossed < 0)
				return path;

			const bool linkSegment = (path->flags[crossedSeg] & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0;
			if (linkSegment || detours >= MAX_HAZARD_DETOURS
				|| !TryHazardDetour(*path, crossedSeg, *hazards, crossed, demotedMask, extents))
			{
				return failHazard(fmt::format("No path around hazard '{}'", hazards->hazards[crossed].name));
			}
		}
	};

	for (int hazardAttempt = 0; ; ++hazardAttempt)
	{
		int numPolys = 0;
		int iters = 0;
		dtStatus status = 0;

		while (iters < 100)
		{
			status = m_query->findPath(
				startRef, endRef,
				glm::value_ptr(spos),
				glm::value_ptr(epos), &m_filter, polys.get(), &numPolys, polysSize);

			bool retry = false;

			if (dtStatusDetail(status, DT_OUT_OF_NODES))
			{
				// need to expand the node pool size
				uint32_t maxNodes = (uint32_t)m_query->getNodePool()->getMaxNodes();
				uint32_t newMaxNodes = std::min<uint32_t>(maxNodes * NODE_POOL_GROWTH_FACTOR, std::min<uint32_t>(DT_NULL_IDX, 1 << DT_NODE_PARENT_BITS) - 1);
				if (maxNodes != newMaxNodes && newMaxNodes < NODE_POOL_MAX_SIZE)
				{
					SPDLOG_DEBUG("Growing node pool: {}", newMaxNodes);

					m_query->init(m_query->getAttachedNavMesh(), newMaxNodes);
					retry = true;
				}
				else
				{
					SPDLOG_WARN("Couldn't increase size of node pool. existing: {}, attempted: {}", maxNodes, newMaxNodes);
				}
			}

			if (dtStatusDetail(status, DT_BUFFER_TOO_SMALL))
			{
				// need to expand polys buffer
				int newPolysSize = polysSize *= NODE_POOL_GROWTH_FACTOR;
				if (newPolysSize < NODE_POOL_MAX_SIZE)
				{
					SPDLOG_DEBUG("Growing polys buffer: {}", newPolysSize);

					polysSize = newPolysSize;
					polys = std::make_unique<dtPolyRef[]>(polysSize);
					retry = true;
				}
				else
				{
					SPDLOG_WARN("Couldn't increase size of polys buffer. size: {}", newPolysSize);
				}
			}

			if (!retry)
			{
				break;
			}

			iters++;
		}

		if (dtStatusFailed(status))
		{
			SPDLOG_DEBUG("findPath from {} to {} failed.", startPos, goal);

			if (hazards && preBlockPath)
				return detourOnly(std::move(preBlockPath));

			if (hazards && reachableIgnoringHazards())
				return failHazard("No path to the destination that stays outside hazards");

			m_failed = true;
			return {};
		}

		if (dtStatusDetail(status, DT_OUT_OF_NODES)
			|| dtStatusDetail(status, DT_BUFFER_TOO_SMALL))
		{
			SPDLOG_DEBUG("findPath from {} to {} failed: incomplete result ({:#x})",
				startPos, endPos, (status & DT_STATUS_DETAIL_MASK));

			if (!incremental)
			{
				SPDLOG_ERROR("Could not reach destination (too far away): {:.2f}", endPos.zxy());
			}

			m_failed = true;
			return {};
		}

		if ((numPolys > 0 && (polys[numPolys - 1] != endRef))
			|| dtStatusDetail(status, DT_PARTIAL_RESULT))
		{
			// Partial path, did not find path to target
			SPDLOG_DEBUG("findPath from {:.2f} to {:.2f} returned a partial result.", startPos, endPos);

			// our own corridor blocking walled it off: bend the earlier path instead
			if (hazards && preBlockPath)
				return detourOnly(std::move(preBlockPath));

			// hazards may be what walls off the destination
			if (hazards && reachableIgnoringHazards())
				return failHazard("No path to the destination that stays outside hazards");

			if (!incremental)
			{
				SPDLOG_ERROR("Could not find path to destination: {:.2f}", endPos.zxy());
			}

			m_failed = true;
			return {};
		}

		auto path = std::make_unique<StraightPath>(MAX_STRAIGHT_PATH_LENGTH);

		if (numPolys > 0)
		{
			m_query->findStraightPath(
				glm::value_ptr(spos),
				glm::value_ptr(epos), polys.get(), numPolys,
				glm::value_ptr(path->verts[0]),
				path->flags.get(),
				path->polys.get(),
				&path->length,
				MAX_STRAIGHT_PATH_LENGTH,
				DT_STRAIGHTPATH_AREA_CROSSINGS);

			// The 0th index is the starting point. Begin by trying to reach the
			// 2nd point...
			if (path->length > 1)
				path->cursor = 1;

			KeepPathInBoundary(*path, polys.get(), numPolys, extents);
		}

		if (!hazards)
			return std::move(path);

		// Post-check: the corridor only avoids polygons *fully* inside hazards, and string-pulling hugs
		// corners, so a straightened segment can still cut through a hard radius. For the first such
		// segment, block the corridor polygons that overlap that hazard and search again. When nothing
		// can be blocked (the crossing is inside the polygon we start or end in) or we're out of
		// reroutes, try bending the segment around the hazard with an extra waypoint instead.
		bool repath = false;
		for (int detours = 0; ; ++detours)
		{
			int crossed = -1;
			int crossedSeg = -1;
			for (int i = 0; i + 1 < path->length && crossed < 0; ++i)
			{
				const glm::vec3& a = path->verts[i];
				const glm::vec3& b = path->verts[i + 1];

				// can't reroute inside an off-mesh link, only check where it lands
				if (path->flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION)
					crossed = hazards->FindContaining(b, heightExtent, demotedMask);
				else
					crossed = hazards->FindCrossing(a, b, heightExtent, demotedMask);
				crossedSeg = i;
			}

			if (crossed < 0)
				return std::move(path);

			const HazardEntry& hit = hazards->hazards[crossed];
			const bool linkSegment = (path->flags[crossedSeg] & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0;

			if (detours == 0 && hazardAttempt < maxHazardRetries)
			{
				bool blockedAny = false;
				for (int i = 0; i < numPolys; ++i)
				{
					dtPolyRef ref = polys[i];
					if (ref == startRef || ref == endRef)
						continue;

					auto it = hazards->hardPartial.find(ref);
					if (it != hazards->hardPartial.end() && (it->second & HazardBit(crossed)))
					{
						m_filter.AddExtraBlocked(ref);
						blockedAny = true;
					}
				}

				if (blockedAny)
				{
					SPDLOG_DEBUG("Path crosses hazard '{}', rerouting (attempt {})", hit.name, hazardAttempt + 1);
					preBlockPath = std::move(path);
					repath = true;
					break;
				}
			}

			if (linkSegment || detours >= MAX_HAZARD_DETOURS
				|| !TryHazardDetour(*path, crossedSeg, *hazards, crossed, demotedMask, extents))
			{
				return failHazard(fmt::format("No path around hazard '{}'", hit.name));
			}

			SPDLOG_DEBUG("Path crosses hazard '{}', added a detour waypoint", hit.name);
		}

		if (!repath)
			return std::move(path);
	}
}

bool NavigationPath::TryHazardDetour(StraightPath& path, int segment, const HazardSnapshot& hazards,
	int hazardIndex, uint64_t skipMask, const glm::vec3& extents)
{
	if (segment < 0 || segment + 1 >= path.length || path.length + 1 > path.GetAllocatedSize())
		return false;

	const float heightExtent = nav::GetSettings().hazard_height_extent;
	const HazardEntry& h = hazards.hazards[hazardIndex];
	const glm::vec3 a = path.verts[segment];
	const glm::vec3 b = path.verts[segment + 1];
	const dtPolyRef aRef = path.polys[segment];
	const float ringRadius = h.hardRadius + std::max(1.5f, h.hardRadius * 0.1f);
	const float sampleHeight = (a.y + b.y) * 0.5f;

	struct Candidate { float cost; glm::vec3 pos; dtPolyRef ref; };
	std::vector<Candidate> candidates;

	// candidate waypoints on a ring just outside the hard radius
	constexpr int samples = 24;
	for (int i = 0; i < samples; ++i)
	{
		glm::vec2 p2 = h.shape.center + hazard::DirectionFromAngle(hazard::kTwoPi * i / samples) * ringRadius;
		glm::vec3 probe{ p2.x, sampleHeight, p2.y };
		glm::vec3 nearest;
		dtPolyRef ref = 0;

		m_query->findNearestPoly(glm::value_ptr(probe), glm::value_ptr(extents), &m_filter, &ref, glm::value_ptr(nearest));
		if (!ref || glm::distance(glm::vec2{ nearest.x, nearest.z }, p2) > 1.0f)
			continue; // off the mesh here

		if (hazards.FindContaining(nearest, heightExtent, skipMask) >= 0
			|| hazards.FindCrossing(a, nearest, heightExtent, skipMask) >= 0
			|| hazards.FindCrossing(nearest, b, heightExtent, skipMask) >= 0)
		{
			continue;
		}

		// stay inside the room (when the segment starts and ends in it; otherwise the room is lost anyway)
		const std::vector<glm::vec2>* room = m_filter.GetBoundary();
		if (room && hazard::PointInPolygon(glm::vec2{ a.x, a.z }, *room) && hazard::PointInPolygon(glm::vec2{ b.x, b.z }, *room))
		{
			const glm::vec2 n2{ nearest.x, nearest.z };
			if (hazard::SegmentLeavesPolygon(glm::vec2{ a.x, a.z }, n2, *room)
				|| hazard::SegmentLeavesPolygon(n2, glm::vec2{ b.x, b.z }, *room))
			{
				continue;
			}
		}

		candidates.push_back({ glm::distance(a, nearest) + glm::distance(nearest, b), nearest, ref });
	}

	std::sort(candidates.begin(), candidates.end(),
		[](const Candidate& l, const Candidate& r) { return l.cost < r.cost; });

	auto walkable = [&](dtPolyRef fromRef, const glm::vec3& from, const glm::vec3& to)
	{
		dtRaycastHit hit;
		std::memset(&hit, 0, sizeof(hit));
		dtStatus status = m_query->raycast(fromRef, glm::value_ptr(from), glm::value_ptr(to), &m_filter, 0, &hit);
		return dtStatusSucceed(status) && hit.t == FLT_MAX;
	};

	for (const Candidate& c : candidates)
	{
		if (!walkable(aRef, a, c.pos) || !walkable(c.ref, c.pos, b))
			continue;

		// insert after `segment`
		for (int i = path.length; i > segment + 1; --i)
		{
			path.verts[i] = path.verts[i - 1];
			path.flags[i] = path.flags[i - 1];
			path.polys[i] = path.polys[i - 1];
		}
		path.verts[segment + 1] = c.pos;
		path.flags[segment + 1] = 0;
		path.polys[segment + 1] = c.ref;
		++path.length;
		return true;
	}

	return false;
}

bool NavigationPath::GetPortal(dtPolyRef from, dtPolyRef to, glm::vec3& left, glm::vec3& right) const
{
	const dtMeshTile* tile = nullptr;
	const dtPoly* poly = nullptr;
	if (!m_navMesh || dtStatusFailed(m_navMesh->getTileAndPolyByRef(from, &tile, &poly))
		|| poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
	{
		return false;
	}

	for (unsigned int i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
	{
		const dtLink& link = tile->links[i];
		if (link.ref != to)
			continue;

		const float* v0 = &tile->verts[poly->verts[link.edge] * 3];
		const float* v1 = &tile->verts[poly->verts[link.edge + 1 == poly->vertCount ? 0 : link.edge + 1] * 3];
		const glm::vec3 a = glm::make_vec3(v0), b = glm::make_vec3(v1);
		left = a;
		right = b;

		// at a tile border the neighbour may share only part of the edge
		if (link.side != 0xff && (link.bmin != 0 || link.bmax != 255))
		{
			constexpr float s = 1.0f / 255.0f;
			left = glm::mix(a, b, link.bmin * s);
			right = glm::mix(a, b, link.bmax * s);
		}
		return true;
	}
	return false;
}

bool NavigationPath::PathLeavesBoundary(const StraightPath& path, const std::vector<glm::vec2>& room) const
{
	for (int i = 0; i + 1 < path.length; ++i)
	{
		const glm::vec2 a{ path.verts[i].x, path.verts[i].z };
		const glm::vec2 b{ path.verts[i + 1].x, path.verts[i + 1].z };
		if (path.flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION)
		{
			if (!hazard::PointInPolygon(b, room))
				return true;
		}
		else if (hazard::SegmentLeavesPolygon(a, b, room))
		{
			return true;
		}
	}
	return false;
}

void NavigationPath::KeepPathInBoundary(StraightPath& path, const dtPolyRef* polys, int numPolys, const glm::vec3& extents)
{
	const std::vector<glm::vec2>* roomPtr = m_filter.GetBoundary();
	if (!roomPtr || path.length < 2 || numPolys < 1)
		return;
	const std::vector<glm::vec2>& room = *roomPtr;

	// only when we start inside (the mover only sets a room then) and the path actually leaves it
	auto xz = [](const glm::vec3& v) { return glm::vec2{ v.x, v.z }; };
	if (!hazard::PointInPolygon(xz(path.verts[0]), room) || !PathLeavesBoundary(path, room))
		return;

	bool hasLinks = false;
	for (int i = 0; i < path.length; ++i)
		hasLinks |= (path.flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0;

	// 1. String-pull through the corridor's portals, each clipped to the part inside the room (and kept a
	//    little off the room's line). The funnel can then only bend at points inside the room; in a room
	//    without inner corners the whole path stays inside. Off-mesh links would need splitting the corridor;
	//    they're rare inside a room, so such paths skip this step.
	if (!hasLinks && numPolys > 1)
	{
		const int nportals = numPolys + 1;
		std::vector<glm::vec3> lefts, rights;
		std::vector<dtPolyRef> refs;
		lefts.reserve(nportals);
		rights.reserve(nportals);
		refs.reserve(nportals);

		const glm::vec3 start = path.verts[0];
		const glm::vec3 end = path.verts[path.length - 1];
		lefts.push_back(start);
		rights.push_back(start);
		refs.push_back(polys[0]);

		bool ok = true;
		for (int i = 0; i + 1 < numPolys; ++i)
		{
			glm::vec3 l, r;
			if (!GetPortal(polys[i], polys[i + 1], l, r))
			{
				ok = false;
				break;
			}

			float t0 = 0.f, t1 = 1.f;
			if (hazard::ClipSegmentToPolygon(xz(l), xz(r), room, t0, t1))
			{
				const float len = glm::distance(xz(l), xz(r));
				if (len > 0.01f)
				{
					const float inset = std::min(1.f, (t1 - t0) * len * 0.25f) / len;
					if (t0 > 0.f) t0 += inset;
					if (t1 < 1.f) t1 -= inset;
				}
				const glm::vec3 nl = glm::mix(l, r, t0), nr = glm::mix(l, r, t1);
				l = nl;
				r = nr;
			}
			lefts.push_back(l);
			rights.push_back(r);
			refs.push_back(polys[i + 1]);
		}
		lefts.push_back(end);
		rights.push_back(end);
		refs.push_back(polys[numPolys - 1]);

		if (ok)
		{
			// the "simple stupid funnel", with Detour's left/right convention (as in findStraightPath)
			std::vector<glm::vec3> pts{ start };
			std::vector<dtPolyRef> ptRefs{ polys[0] };
			glm::vec3 apex = start, portalLeft = start, portalRight = start;
			int apexIndex = 0, leftIndex = 0, rightIndex = 0;
			const int maxPts = path.GetAllocatedSize() - 1;

			for (int i = 1; i < nportals && static_cast<int>(pts.size()) < maxPts; ++i)
			{
				const glm::vec3& left = lefts[i];
				const glm::vec3& right = rights[i];

				if (dtTriArea2D(glm::value_ptr(apex), glm::value_ptr(portalRight), glm::value_ptr(right)) <= 0.f)
				{
					if (dtVequal(glm::value_ptr(apex), glm::value_ptr(portalRight))
						|| dtTriArea2D(glm::value_ptr(apex), glm::value_ptr(portalLeft), glm::value_ptr(right)) > 0.f)
					{
						portalRight = right;
						rightIndex = i;
					}
					else
					{
						// right over left: the left point is a corner
						apex = portalLeft;
						apexIndex = leftIndex;
						pts.push_back(apex);
						ptRefs.push_back(refs[apexIndex]);
						portalLeft = portalRight = apex;
						leftIndex = rightIndex = apexIndex;
						i = apexIndex;
						continue;
					}
				}

				if (dtTriArea2D(glm::value_ptr(apex), glm::value_ptr(portalLeft), glm::value_ptr(left)) >= 0.f)
				{
					if (dtVequal(glm::value_ptr(apex), glm::value_ptr(portalLeft))
						|| dtTriArea2D(glm::value_ptr(apex), glm::value_ptr(portalRight), glm::value_ptr(left)) < 0.f)
					{
						portalLeft = left;
						leftIndex = i;
					}
					else
					{
						apex = portalRight;
						apexIndex = rightIndex;
						pts.push_back(apex);
						ptRefs.push_back(refs[apexIndex]);
						portalLeft = portalRight = apex;
						leftIndex = rightIndex = apexIndex;
						i = apexIndex;
						continue;
					}
				}
			}

			if (!dtVequal(glm::value_ptr(pts.back()), glm::value_ptr(end)))
			{
				pts.push_back(end);
				ptRefs.push_back(polys[numPolys - 1]);
			}

			if (pts.size() >= 2 && static_cast<int>(pts.size()) <= path.GetAllocatedSize())
			{
				path.length = static_cast<int>(pts.size());
				for (int i = 0; i < path.length; ++i)
				{
					path.verts[i] = pts[i];
					path.polys[i] = ptRefs[i];
					path.flags[i] = 0;
				}
				path.flags[0] = DT_STRAIGHTPATH_START;
				path.flags[path.length - 1] = DT_STRAIGHTPATH_END;
				path.cursor = 1;
			}
		}
	}

	// 2. A concave room (an L, a T, a cross) can still be cut across inside a single
	//    large polygon. Bend each leg that leaves the room around the room's inner corners.
	const std::vector<glm::vec2> corners = hazard::PolygonInnerCorners(room, 1.5f);
	if (!corners.empty())
	{
		auto walkable = [&](dtPolyRef fromRef, const glm::vec3& from, const glm::vec3& to)
		{
			dtRaycastHit hit;
			std::memset(&hit, 0, sizeof(hit));
			dtStatus status = m_query->raycast(fromRef, glm::value_ptr(from), glm::value_ptr(to), &m_filter, 0, &hit);
			return dtStatusSucceed(status) && hit.t == FLT_MAX;
		};

		int i = 0;
		for (int guard = 0; i + 1 < path.length && guard < 64; ++guard)
		{
			const glm::vec3 a = path.verts[i];
			const glm::vec3 b = path.verts[i + 1];
			if ((path.flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION)
				|| !hazard::SegmentLeavesPolygon(xz(a), xz(b), room)
				|| !hazard::PointInPolygon(xz(a), room))
			{
				++i;
				continue;
			}

			// the inner corner that a can see (inside the room, on the mesh) giving the shortest way to b
			float bestCost = FLT_MAX;
			glm::vec3 bestPos{ 0.f };
			dtPolyRef bestRef = 0;
			for (const glm::vec2& c : corners)
			{
				if (hazard::SegmentLeavesPolygon(xz(a), c, room))
					continue;

				const glm::vec3 probe{ c.x, (a.y + b.y) * 0.5f, c.y };
				glm::vec3 nearest;
				dtPolyRef ref = 0;
				m_query->findNearestPoly(glm::value_ptr(probe), glm::value_ptr(extents), &m_filter, &ref, glm::value_ptr(nearest));
				if (!ref || glm::distance(xz(nearest), c) > 1.5f || !hazard::PointInPolygon(xz(nearest), room))
					continue;
				if (glm::distance(xz(nearest), xz(a)) < 0.5f || glm::distance(xz(nearest), xz(b)) < 0.5f)
					continue;

				float cost = glm::distance(a, nearest) + glm::distance(nearest, b);
				if (hazard::SegmentLeavesPolygon(xz(nearest), xz(b), room))
					cost += 1000.f; // needs another corner after this one
				if (cost >= bestCost || !walkable(path.polys[i], a, nearest))
					continue;

				bestCost = cost;
				bestPos = nearest;
				bestRef = ref;
			}

			if (!bestRef || path.length + 1 > path.GetAllocatedSize())
			{
				++i;
				continue;
			}

			for (int k = path.length; k > i + 1; --k)
			{
				path.verts[k] = path.verts[k - 1];
				path.flags[k] = path.flags[k - 1];
				path.polys[k] = path.polys[k - 1];
			}
			path.verts[i + 1] = bestPos;
			path.flags[i + 1] = 0;
			path.polys[i + 1] = bestRef;
			++path.length;
			++i; // a -> corner is inside; check corner -> b next
		}
	}

	if (PathLeavesBoundary(path, room))
		SPDLOG_DEBUG("Path still leaves room at some point (no way to keep it inside)");
}

void NavigationPath::UpdatePathProperties()
{
	if (!m_currentPath)
	{
		m_followingLink = false;
		return;
	}

	// Check the current path node. Cursor points at the current dest,
	// so the previous point will be our current node.
	auto node = m_currentPath->GetNode(std::max(0, m_currentPath->cursor - 1));

	// we following a link if the current node is an off-mesh connection
	bool wasFollowingLink = m_followingLink;
	m_followingLink = (std::get<uint8_t>(node) == DT_STRAIGHTPATH_OFFMESH_CONNECTION);

	// announce ledge drops as they are taken
	if (m_followingLink && !wasFollowingLink && m_navMesh)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusSucceed(m_navMesh->getTileAndPolyByRef(std::get<dtPolyRef>(node), &tile, &poly))
			&& poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION && IsDropPolyArea(poly->getArea()))
		{
			float drop = GetOffMeshLinkDrop(tile->verts, poly->verts);
			if (drop > 0.f)
				SPDLOG_INFO("Dropping {:.0f} ft{}", drop, IsPlayerLevitating() ? " (levitating)" : "");
		}
	}
}

bool NavigationPath::PathHasForbiddenDrop() const
{
	if (!m_currentPath || !m_navMesh)
		return false;

	for (int i = m_currentPath->cursor > 0 ? m_currentPath->cursor - 1 : 0; i < m_currentPath->length; ++i)
	{
		if (!(m_currentPath->flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION))
			continue;

		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusSucceed(m_navMesh->getTileAndPolyByRef(m_currentPath->polys[i], &tile, &poly))
			&& poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION && IsDropPolyArea(poly->getArea())
			&& !m_filter.IsDropAllowed(tile, poly))
		{
			return true;
		}
	}
	return false;
}

float NavigationPath::GetPathTraversalDistance() const
{
	float result = 0.f;

	if (!m_destinationInfo || !m_destinationInfo->valid)
		return -1.f;

	for (int i = 0; i < m_currentPath->length - 1; ++i)
	{
		const float* first = GetRawPosition(i);
		const float* second = GetRawPosition(i + 1);

		// accumulate the distance
		result += dtVdist(first, second);
	}

	return result;
}

glm::vec3 NavigationPath::GetDestination() const
{
	return m_destinationInfo ? m_destinationInfo->eqDestinationPos : glm::vec3{};
}

//----------------------------------------------------------------------------

NavigationLine::NavigationLine()
{
}

NavigationLine::~NavigationLine()
{
	InvalidateDeviceObjects();
}

void NavigationLine::SetNavigationPath(NavigationPath* path)
{
	m_path = path;

	if (m_visible && m_path)
	{
		GenerateBuffers();
	}
	else
	{
		ReleasePath();
	}
}

bool NavigationLine::CreateDeviceObjects()
{
	// The shaders belong to the render backend, the vertex buffer is created on demand.
	if (m_visible)
		m_loaded = true;
	return true;
}

void NavigationLine::InvalidateDeviceObjects()
{
	ReleasePath();
	m_loaded = false;
}

void NavigationLine::ReleasePath()
{
	if (m_vertexBuffer)
	{
		m_vertexBuffer->Release();
		m_vertexBuffer = nullptr;
	}
}

void NavigationLine::Render()
{
	RenderBackend* renderer = GetRenderBackend();
	if (!m_loaded || !renderer)
		return;
	if (m_needsUpdate && m_path)
		GenerateBuffers();
	if (!m_vertexBuffer)
		return;

	const LineStyle& style = gNavigationLineStyle;
	auto color = [](const ImColor& c, float opacity) { return glm::vec4{ c.Value.x, c.Value.y, c.Value.z, opacity }; };
	float innerWidth = style.lineWidth - (2 * style.borderWidth);

	renderer->BindVolumeLines(m_vertexBuffer, sizeof(TVertex));

	// Same passes as the VolumeLine technique in VolumeLines.fx
	for (int pass = 0; pass < 4; ++pass)
	{
		switch (pass)
		{
		case 0: // hidden
			if (style.hiddenOpacity == 0)
				continue;
			renderer->SetVolumeLinePass(pass, color(style.hiddenColor, style.hiddenOpacity), color(style.hiddenColor, style.hiddenOpacity), innerWidth);
			break;

		case 1: // visible
			renderer->SetVolumeLinePass(pass, color(style.visibleColor, style.opacity), color(style.linkColor, style.opacity), innerWidth);
			break;

		case 2: // border - hidden
			if (style.hiddenOpacity == 0)
				continue;
			renderer->SetVolumeLinePass(pass, color(style.borderColor, style.hiddenOpacity), color(style.borderColor, style.hiddenOpacity), style.lineWidth);
			break;

		case 3: // border - visible
			renderer->SetVolumeLinePass(pass, color(style.borderColor, style.opacity), color(style.borderColor, style.opacity), style.lineWidth);
			break;
		}

		for (auto& cmd : m_commands)
		{
			renderer->DrawVolumeLine(cmd.StartVertex, cmd.PrimitiveCount);
		}
	}

	renderer->EndVolumeLines();
}

void NavigationLine::GenerateBuffers()
{
	const std::vector<int>& renderPath = m_path->GetRenderPath();
	int size = (int)renderPath.size();

	if (size <= 0)
		return;

	int bufferLength = (size - 1) * 4;
	TVertex* vertexDest = nullptr;

	RenderBackend* renderer = GetRenderBackend();
	if (!renderer)
		return;

#if HAS_DIRECTX_9
	if (!m_vertexBuffer || size > m_lastSize)
	{
		if (m_vertexBuffer) {
			m_vertexBuffer->Release();
		}

		HRESULT hr = renderer->GetDevice()->CreateVertexBuffer(bufferLength * sizeof(TVertex),
			D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT,
			&m_vertexBuffer, nullptr);

		if (FAILED(hr))
		{
			m_vertexBuffer = nullptr;
			return;
		}
	}

	m_lastSize = size;

	if (m_vertexBuffer->Lock(0, bufferLength * sizeof(TVertex), (void**)&vertexDest, D3DLOCK_DISCARD) < 0)
		return;
#else
	if (!m_vertexBuffer || size > m_lastSize)
	{
		ReleasePath();

		D3D11_BUFFER_DESC desc = {};
		desc.ByteWidth = bufferLength * sizeof(TVertex);
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

		if (FAILED(renderer->GetDevice()->CreateBuffer(&desc, nullptr, &m_vertexBuffer)))
			return;
	}

	m_lastSize = size;

	D3D11_MAPPED_SUBRESOURCE mapped;
	if (FAILED(renderer->GetContext()->Map(m_vertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
		return;
	vertexDest = static_cast<TVertex*>(mapped.pData);
#endif

	glm::vec3* pt = &m_path->m_currentPath->verts[0];
	uint8_t* flags = &m_path->m_currentPath->flags[0];

	int index = 0;
	m_commands.resize(size - 1);

	for (int node = 0; node < size - 1; ++node, ++pt)
	{
		int i = renderPath[node];
		float type = 0.f;

		// this point
		glm::vec3 v0;
		if (i == -1) // use starting pos for first point
		{
			v0.x = m_startPos.z;
			v0.y = m_startPos.x;
			v0.z = m_startPos.y + 1;

			if (m_path->m_followingLink)
				type = 1.0f;
		}
		else
		{
			v0.x = pt[0].z;
			v0.y = pt[0].x;
			v0.z = pt[0].y + 1;

			if (flags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION)
				type = 1.0f;
		}

		// next point
		glm::vec3 v1;
		v1.x = pt[1].z;
		v1.y = pt[1].x;
		v1.z = pt[1].y + 1;

		// following point
		glm::vec3 nextPos;
		int nextIdx = node < size - 2 ? 2 : 1;
		nextPos.x = pt[nextIdx].z;
		nextPos.y = pt[nextIdx].x;
		nextPos.z = pt[nextIdx].y + 1;

		// previous point
		glm::vec3 prevPos;
		int prevIdx = node > 0 ? -1 : 0;
		prevPos.x = pt[prevIdx].z;
		prevPos.y = pt[prevIdx].x;
		prevPos.z = pt[prevIdx].y + 1;

		vertexDest[index + 0].pos = v0;
		vertexDest[index + 0].otherPos = v1;
		vertexDest[index + 0].thickness = -m_thickness;
		vertexDest[index + 0].adjPos = prevPos;
		vertexDest[index + 0].adjHint = prevIdx;
		vertexDest[index + 0].type = type;

		vertexDest[index + 1].pos = v1;
		vertexDest[index + 1].otherPos = v0;
		vertexDest[index + 1].thickness = m_thickness;
		vertexDest[index + 1].adjPos = nextPos;
		vertexDest[index + 1].adjHint = nextIdx - 1;
		vertexDest[index + 1].type = type;

		vertexDest[index + 2].pos = v0;
		vertexDest[index + 2].otherPos = v1;
		vertexDest[index + 2].thickness = m_thickness;
		vertexDest[index + 2].adjPos = prevPos;
		vertexDest[index + 2].adjHint = prevIdx;
		vertexDest[index + 2].type = type;

		vertexDest[index + 3].pos = v1;
		vertexDest[index + 3].otherPos = v0;
		vertexDest[index + 3].thickness = -m_thickness;
		vertexDest[index + 3].adjPos = nextPos;
		vertexDest[index + 3].adjHint = nextIdx - 1;
		vertexDest[index + 3].type = type;

		m_commands[node].StartVertex = index;
		m_commands[node].PrimitiveCount = 2; // 2 triangles in a strip
		index += 4;
	}

#if HAS_DIRECTX_9
	m_vertexBuffer->Unlock();
#else
	renderer->GetContext()->Unmap(m_vertexBuffer, 0);
#endif
	m_needsUpdate = false;
}

void NavigationLine::SetThickness(float thickness)
{
	if (thickness != m_thickness)
	{
		m_thickness = thickness;
		Update();
	}
}

void NavigationLine::SetVisible(bool visible)
{
	if (m_visible != visible)
	{
		m_visible = visible;

		if (m_visible)
		{
			m_needsUpdate = true;
			CreateDeviceObjects();
		}
		else
		{
			ReleasePath();
		}
	}
}

void NavigationLine::SetCurrentPos(const glm::vec3& currentPos)
{
	if (m_startPos != currentPos)
	{
		m_startPos = currentPos;
		m_needsUpdate = true;
	}
}

void NavigationLine::Update()
{
	if (nav::GetSettings().show_nav_path)
	{
		m_needsUpdate = true;
	}
}

bool NavPathFilter::IsDropAllowed(const dtMeshTile* tile, const dtPoly* poly) const
{
	if (!m_dropLinksEnabled)
		return false;

	// a link placed landing-first would "drop" upward: levitation can't climb either, so never take it
	float drop = GetOffMeshLinkDrop(tile->verts, poly->verts);
	if (drop <= 0.f)
		return false;

	if (m_levitating)
		return true;

	if (m_dropsRequireLevitate || poly->getArea() == static_cast<uint8_t>(PolyArea::LevDrop))
		return false;

	return drop <= m_maxSafeDrop;
}

bool NavPathFilter::passFilter(const dtPolyRef ref, const dtMeshTile* tile, const dtPoly* poly) const
{
	if (m_searchRadius > 0 && !IsPolyWithinRadius(tile, poly))
		return false;

	if (m_boundary && !IsPolyInBoundary(tile, poly))
		return false;

	// Drop links carry the Disabled flag so older builds skip them; decide here instead of the flag check.
	if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION && IsDropPolyArea(poly->getArea()))
		return IsDropAllowed(tile, poly);

	if (m_hazards && ref != m_exemptStart && ref != m_exemptEnd)
	{
		if (!m_extraBlocked.empty() && m_extraBlocked.count(ref))
			return false;

		auto it = m_hazards->hardFull.find(ref);
		if (it != m_hazards->hardFull.end() && (it->second & ~m_demotedMask) != 0)
			return false;
	}

	return dtQueryFilter::passFilter(ref, tile, poly);
}

float NavPathFilter::getCost(const float* pa, const float* pb,
	const dtPolyRef prevRef, const dtMeshTile* prevTile, const dtPoly* prevPoly,
	const dtPolyRef curRef, const dtMeshTile* curTile, const dtPoly* curPoly,
	const dtPolyRef nextRef, const dtMeshTile* nextTile, const dtPoly* nextPoly) const
{
	float cost = dtQueryFilter::getCost(pa, pb, prevRef, prevTile, prevPoly,
		curRef, curTile, curPoly, nextRef, nextTile, nextPoly);

	if (m_hazards)
	{
		// all multipliers are >= 1, which keeps the A* heuristic admissible
		float mult = 1.f;

		auto costIt = m_hazards->costMult.find(curRef);
		if (costIt != m_hazards->costMult.end())
			mult = costIt->second;

		if (m_demotedMask)
		{
			auto fullIt = m_hazards->hardFull.find(curRef);
			if (fullIt != m_hazards->hardFull.end() && (fullIt->second & m_demotedMask) != 0)
				mult = std::max(mult, m_insideCostMult);
		}

		cost *= mult;
	}

	return cost;
}

void NavPathFilter::SetHazards(std::shared_ptr<const HazardSnapshot> hazards, uint64_t demotedMask, float insideCostMult)
{
	m_hazards = std::move(hazards);
	m_demotedMask = demotedMask;
	m_insideCostMult = std::max(1.f, insideCostMult);
}

void NavPathFilter::ClearPathLocalState()
{
	m_exemptStart = 0;
	m_exemptEnd = 0;
	m_extraBlocked.clear();
}

bool NavPathFilter::IsPolyWithinRadius(const dtMeshTile* tile, const dtPoly* poly) const
{
	// 2D test on the mesh x/z plane (EQ x/y), like a radius drawn on the map - height is ignored.
	// A polygon passes if any part of it is within the radius. Testing only its centre would reject a
	// large polygon that contains the origin, and then even the start position can't be found.
	const float radiusSqr = static_cast<float>(m_searchRadius) * static_cast<float>(m_searchRadius);
	const float* origin = glm::value_ptr(m_searchOrigin);
	const int nverts = poly->vertCount;

	float verts[DT_VERTS_PER_POLYGON * 3];
	for (int i = 0; i < nverts; ++i)
		dtVcopy(&verts[i * 3], &tile->verts[poly->verts[i] * 3]);

	// Off-mesh connections are a line between two points: both ends must be inside
	if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION || nverts < 3)
	{
		for (int i = 0; i < nverts; ++i)
		{
			if (dtVdist2DSqr(origin, &verts[i * 3]) > radiusSqr)
				return false;
		}
		return true;
	}

	float edgeDistSqr[DT_VERTS_PER_POLYGON];
	float edgeT[DT_VERTS_PER_POLYGON];
	if (dtDistancePtPolyEdgesSqr(origin, verts, nverts, edgeDistSqr, edgeT))
		return true; // origin is inside the polygon

	for (int i = 0; i < nverts; ++i)
	{
		if (edgeDistSqr[i] <= radiusSqr)
			return true;
	}
	return false;
}

bool NavPathFilter::IsPolyInBoundary(const dtMeshTile* tile, const dtPoly* poly) const
{
	// 2D, like the radius test. A polygon passes if any part of it is inside the room: large polygons
	// along the edge stay usable (the start position can always be found), and the mover only picks
	// destinations inside the room itself.
	const std::vector<glm::vec2>& room = *m_boundary;
	if (room.size() < 3)
		return true;

	std::vector<glm::vec2> verts;
	verts.reserve(poly->vertCount);
	for (int i = 0; i < poly->vertCount; ++i)
	{
		const float* v = &tile->verts[poly->verts[i] * 3];
		verts.emplace_back(v[0], v[2]);
	}

	// Off-mesh connections are a line between two points: both ends must be inside
	if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION || verts.size() < 3)
	{
		return std::all_of(verts.begin(), verts.end(),
			[&](const glm::vec2& v) { return hazard::PointInPolygon(v, room); });
	}

	return hazard::PolygonsOverlap(verts, room);
}

//----------------------------------------------------------------------------
