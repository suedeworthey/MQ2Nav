//
// DropLinkGenerator.h
//
// Finds places where a character can drop off a ledge (or out of a window) onto lower navmesh and
// proposes one-way Drop / Drop (levitate) connections for them. The results are ordinary off-mesh
// connections: the author reviews them, adds them to the mesh and can delete any of them afterwards.
//

#pragma once

#include "common/NavMeshData.h"

#include <glm/glm.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

class dtNavMesh;
class InputGeom;

struct DropLinkSettings
{
	float minDrop = 8.f;             // smaller height differences are steps/slopes, not drops
	float maxDrop = 150.f;           // don't look further down than this
	float safeDrop = 20.f;           // up to this: "Drop", above it: "Drop (levitate)"
	float minShortcut = 30.f;        // the walking route must be this much longer than the drop
	float sampleSpacing = 4.f;       // distance between probes along a ledge
	float probeDistance = 3.f;       // how far past the ledge (beyond the agent radius) to land
	float minSeparation = 15.f;      // don't place links closer together than this
	bool sills = false;              // also drop over low walls / window sills
	float sillHeight = 6.f;          // highest sill (above the ledge floor) to drop over
	float sillDepth = 6.f;           // extra distance to look for the landing past a sill
};

struct DropLinkCandidate
{
	glm::vec3 start;                 // on the ledge
	glm::vec3 end;                   // landing spot
	float height = 0.f;              // start.y - end.y
	float walkDistance = -1.f;       // walking route length, -1 = no walking route
	bool levitate = false;           // too high for a plain Drop
	bool overSill = false;
	bool selected = true;            // added when the author applies the preview
};

struct DropLinkStats
{
	int boundaryEdges = 0;
	int probes = 0;
	int landings = 0;
	int blocked = 0;
	int noShortcut = 0;
	int tooClose = 0;
	float timeMs = 0.f;
};

std::vector<DropLinkCandidate> GenerateDropLinks(
	const dtNavMesh& navMesh,
	InputGeom& geom,
	const NavMeshConfig& config,
	const DropLinkSettings& settings,
	const std::vector<std::unique_ptr<OffMeshConnection>>& existing,
	DropLinkStats& stats);

// Generated connections are named "auto drop <height>", so they can be found (and removed) later.
// Renaming one keeps it out of "Remove generated links".
constexpr const char* DROP_LINK_GENERATED_PREFIX = "auto drop";

std::string GeneratedDropLinkName(float height);
bool IsGeneratedDropLinkName(std::string_view name);
