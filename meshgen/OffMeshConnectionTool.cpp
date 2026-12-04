//
// OffMeshConnectionTool.cpp
//

#include "OffMeshConnectionTool.h"

#include "common/NavMeshData.h"
#include "meshgen/InputGeom.h"
#include "meshgen/NavMeshTool.h"
#include "meshgen/ImGuiWidgets.h"
#include "imgui/ImGuiUtils.h"

#include <Recast.h>
#include <RecastDebugDraw.h>
#include <DetourDebugDraw.h>

#include <fmt/format.h>
#include <imgui/imgui.h>
#include <imgui/misc/cpp/imgui_stdlib.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/norm.hpp>

OffMeshConnectionTool::OffMeshConnectionTool()
{
}

OffMeshConnectionTool::~OffMeshConnectionTool()
{
	// the state outlives the tool: don't leave a hovered preview row highlighted
	if (m_state)
		m_state->m_dropHighlight = -1;
}

void OffMeshConnectionTool::init(NavMeshTool* meshTool)
{
	m_meshTool = meshTool;

	m_state = (OffMeshConnectionToolState*)m_meshTool->getToolState(type());
	if (!m_state)
	{
		m_state = new OffMeshConnectionToolState();
		m_meshTool->setToolState(type(), m_state);
	}

	m_state->init(m_meshTool);
}

void OffMeshConnectionTool::reset()
{
	m_editing = false;
	m_state->reset();
}

void OffMeshConnectionTool::handleMenu()
{
	auto navMesh = m_meshTool->GetNavMesh();
	if (!navMesh) return;

	// show list of existing connections
	ImGui::Text("%d Connections", navMesh->GetConnectionCount());
	ImGui::BeginChild("ConnectionList", ImVec2(0, 200), true);

	ImGuiStyle& style = ImGui::GetStyle();
	float w = ImGui::GetContentRegionAvail().x;
	float spacing = style.ItemInnerSpacing.x;
	float button_sz = ImGui::GetFrameHeight();

	for (size_t i = 0; i < navMesh->GetConnectionCount(); ++i)
	{
		OffMeshConnection* conn = navMesh->GetConnection(i);
		const PolyAreaType& area = navMesh->GetPolyArea(conn->areaType);
		ImGui::PushID((int)i);

		std::string connName;
		if (conn->name.empty())
		{
			if (conn->bidirectional)
				connName = "Connection";
			else
				connName = "One-Way Connection";
		}
		else
			connName = conn->name;

		if (!conn->valid)
			connName += " *INVALID*";

		ImColor textColor(255, 255, 255);

		std::string areaName;
		if (!area.valid)
			areaName = fmt::format("Invalid Area {}", conn->areaType);
		else if (area.name.empty())
			areaName = fmt::format("Area {}", conn->areaType);
		else
			areaName = fmt::format("{}", area.name);

		if (!area.valid || !conn->valid)
		{
			textColor = ImColor(255, 0, 0);
		}

		std::string label = fmt::format("{:04}: {} ({})", conn->id, connName, areaName);
		bool selected = (m_state->m_currentConnectionId == conn->id);

		ImGui::PushStyleColor(ImGuiCol_Text, (ImVec4)textColor);

		if (ImGui::Selectable(label.c_str(), &selected))
		{
			if (selected)
			{
				m_state->reset();
				m_state->m_editConnection = *conn;
				m_state->m_currentConnectionId = conn->id;
				m_editing = false;
			}
		}
		ImGui::PopStyleColor(1);

		ImGui::PopID();
	}
	ImGui::EndChild();

	{
		ImGui::BeginChild("##buttons", ImVec2(0, 30), false);
		ImGui::Columns(3, 0, false);

		ImGui::NextColumn();
		ImGui::NextColumn();

		if (!m_editing
			&& m_state->m_currentConnectionId != 0
			&& ImGuiEx::ColoredButton("Delete", ImVec2(-1, 0), 0.0))
		{
			auto modifiedTiles = navMesh->GetTilesIntersectingConnection(m_state->m_currentConnectionId);
			navMesh->DeleteConnectionById(m_state->m_currentConnectionId);

			if (!modifiedTiles.empty())
			{
				m_meshTool->RebuildTiles(modifiedTiles);
			}

			reset();
		}

		ImGui::Columns(1);
		ImGui::EndChild();
	}

	ImGui::NewLine();

	// Edit / Properties frame
	{
		if (m_state->m_currentConnectionId != 0)
		{
			ImGui::TextColored(ImColor(255, 255, 0), "Connection %d:", m_state->m_currentConnectionId);
		}
		else
		{
			ImGui::TextColored(ImColor(255, 255, 0), "New Connection Properties:");
		}
		ImGui::Separator();

		// ledge drops are always one-way (the mesh build enforces it too)
		const bool isDrop = IsDropPolyArea(m_state->m_editConnection.areaType);
		ImGui::BeginDisabled(isDrop);
		if (ImGui::Checkbox("Bi-directional", &m_state->m_editConnection.bidirectional))
		{
			m_state->m_modified = true;
		}
		ImGui::EndDisabled();

		uint8_t previousArea = m_state->m_editConnection.areaType;
		if (AreaTypeCombo(navMesh.get(), &m_state->m_editConnection.areaType, true))
		{
			m_state->m_modified = true;

			// ledge drops only work downward: default them to one-way
			if (IsDropPolyArea(m_state->m_editConnection.areaType) && !IsDropPolyArea(previousArea))
				m_state->m_editConnection.bidirectional = false;
		}

		if (IsDropPolyArea(m_state->m_editConnection.areaType))
		{
			ImGui::TextWrapped("Drop links are one-way: place the first point on the ledge and the second "
				"where you land. MQ2Nav only takes them when the fall is within the safe drop height "
				"(\"Drop\") or while levitating.");
		}

		if (ImGui::InputText("Name (optional)", &m_state->m_editConnection.name))
		{
			m_state->m_modified = true;
		}

		if (m_state->m_currentConnectionId == 0)
		{
			ImGui::TextColored(ImColor(0, 255, 0), "Place two points to complete a connection");
		}
		else if (!m_state->m_editConnection.valid)
		{
			ImGui::TextColored(ImColor(255, 0, 0), "Connection is not valid. A connection can only extend between two adjacent tiles. Delete it and try again.");
		}

		if (m_state->m_currentConnectionId != 0 && m_state->m_modified && ImGui::Button("Save Changes"))
		{
			if (OffMeshConnection* conn = navMesh->GetConnectionById(m_state->m_currentConnectionId))
			{
				conn->name = m_state->m_editConnection.name;

				bool update = false;
				if (conn->areaType != m_state->m_editConnection.areaType)
				{
					conn->areaType = m_state->m_editConnection.areaType;
					update = true;
				}
				if (conn->bidirectional != m_state->m_editConnection.bidirectional)
				{
					conn->bidirectional = m_state->m_editConnection.bidirectional;
					update = true;
				}

				if (update)
				{
					auto modifiedTiles = m_state->UpdateConnection(conn);
					if (!modifiedTiles.empty())
					{
						m_meshTool->RebuildTiles(modifiedTiles);
					}
				}
			}

			m_state->m_modified = false;
		}
	}

	ImGui::NewLine();
	DrawDropLinkGenerator();
}

//----------------------------------------------------------------------------
// drop link generator

void OffMeshConnectionTool::DrawDropLinkGenerator()
{
	// set again below while a row is hovered
	m_state->m_dropHighlight = -1;
	m_state->ValidateDropPreview();

	if (!ImGui::CollapsingHeader("Generate drop links"))
		return;

	DropLinkSettings& s = m_state->m_dropSettings;

	ImGui::TextWrapped("Finds ledges (and optionally window sills) with lower navmesh below and proposes "
		"one-way drop links where dropping saves a long walk. Review the preview, then add them.");

	ImGui::DragFloatRange2("Drop height", &s.minDrop, &s.maxDrop, 0.5f, 1.f, 1000.f, "min %.0f", "max %.0f");
	ImGui::DragFloat("Safe drop height", &s.safeDrop, 0.5f, 1.f, 1000.f, "%.0f");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Up to this height: \"Drop\" (taken if MQ2Nav's MaxSafeDropHeight allows it).\nHigher: \"Drop (levitate)\", only taken while levitating.");
	ImGui::DragFloat("Minimum shortcut", &s.minShortcut, 1.f, 0.f, 1000.f, "%.0f");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Only where walking down is at least this much longer than the drop.");
	ImGui::DragFloat("Sample spacing", &s.sampleSpacing, 0.25f, 1.f, 50.f, "%.1f");
	ImGui::DragFloat("Landing distance", &s.probeDistance, 0.25f, 0.5f, 30.f, "%.1f");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("How far past the ledge (plus the agent radius) to land.");
	ImGui::DragFloat("Minimum separation", &s.minSeparation, 0.5f, 1.f, 200.f, "%.0f");

	ImGui::Checkbox("Drop over low walls / window sills", &s.sills);
	if (s.sills)
	{
		ImGui::DragFloat("Highest sill", &s.sillHeight, 0.25f, 0.5f, 30.f, "%.1f");
		ImGui::DragFloat("Sill depth", &s.sillDepth, 0.25f, 0.f, 30.f, "%.1f");
	}

	s.minDrop = std::max(1.f, s.minDrop);
	s.maxDrop = std::max(s.minDrop + 1.f, s.maxDrop);
	s.sampleSpacing = std::max(1.f, s.sampleSpacing);

	auto navMesh = m_meshTool->GetNavMesh();
	const bool canSearch = navMesh && navMesh->GetNavMesh() && m_meshTool->getInputGeom()
		&& !m_meshTool->isBuildingTiles();

	ImGui::BeginDisabled(!canSearch);
	if (ImGui::Button("Find drop links"))
		FindDropLinks();
	ImGui::EndDisabled();

	ImGui::SameLine();
	ImGui::BeginDisabled(!navMesh || m_meshTool->isBuildingTiles());
	if (ImGui::Button("Remove generated links"))
		RemoveGeneratedDropLinks();
	ImGui::EndDisabled();
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Delete every connection named \"%s <height>\" (links added by this generator).\nRename a link to keep it.", DROP_LINK_GENERATED_PREFIX);

	if (!m_state->m_dropMessage.empty())
		ImGui::TextWrapped("%s", m_state->m_dropMessage.c_str());

	if (!m_state->m_dropSearched)
		return;

	auto& candidates = m_state->m_dropCandidates;
	const DropLinkStats& st = m_state->m_dropStats;
	ImGui::Text("%d found in %.0f ms", static_cast<int>(candidates.size()), st.timeMs);
	if (ImGui::IsItemHovered())
	{
		ImGui::SetTooltip("%d open edges, %d probes, %d landings\n%d blocked by geometry, %d not a shortcut, %d next to another link",
			st.boundaryEdges, st.probes, st.landings, st.blocked, st.noShortcut, st.tooClose);
	}

	if (candidates.empty())
		return;

	if (ImGui::SmallButton("All"))
		for (auto& c : candidates) c.selected = true;
	ImGui::SameLine();
	if (ImGui::SmallButton("None"))
		for (auto& c : candidates) c.selected = false;
	ImGui::SameLine();
	if (ImGui::SmallButton("Only Drop"))
		for (auto& c : candidates) c.selected = !c.levitate;

	ImGui::BeginChild("DropCandidates", ImVec2(0, 200), true);
	for (size_t i = 0; i < candidates.size(); ++i)
	{
		DropLinkCandidate& c = candidates[i];
		ImGui::PushID(static_cast<int>(i));
		std::string walk = c.walkDistance < 0.f ? std::string("long or no walk") : fmt::format("walk {:.0f}", c.walkDistance);
		std::string label = fmt::format("{:.0f} ft{}{}, {} ({:.0f} {:.0f} {:.0f})", c.height,
			c.levitate ? " levitate" : "", c.overSill ? " over sill" : "", walk,
			c.start.x, c.start.z, c.start.y);
		ImGui::Checkbox(label.c_str(), &c.selected);
		if (ImGui::IsItemHovered())
			m_state->m_dropHighlight = static_cast<int>(i);
		ImGui::PopID();
	}
	ImGui::EndChild();

	int selected = static_cast<int>(std::count_if(candidates.begin(), candidates.end(),
		[](const DropLinkCandidate& c) { return c.selected; }));

	ImGui::BeginDisabled(selected == 0 || m_meshTool->isBuildingTiles());
	if (ImGui::Button(fmt::format("Add {} link(s)", selected).c_str()))
		AddDropLinks();
	ImGui::EndDisabled();
	ImGui::SameLine();
	if (ImGui::Button("Clear preview"))
		m_state->ClearDropPreview();
}

void OffMeshConnectionTool::FindDropLinks()
{
	auto navMesh = m_meshTool->GetNavMesh();
	InputGeom* geom = m_meshTool->getInputGeom();
	if (!navMesh || !navMesh->GetNavMesh() || !geom)
		return;

	m_state->m_dropCandidates = GenerateDropLinks(*navMesh->GetNavMesh(), *geom, navMesh->GetNavMeshConfig(),
		m_state->m_dropSettings, navMesh->GetConnections(), m_state->m_dropStats);
	m_state->m_dropSearched = true;
	m_state->m_dropGeom = geom;
	m_state->m_dropMesh = navMesh->GetNavMesh().get();
	m_state->m_dropMessage.clear();
}

void OffMeshConnectionTool::AddDropLinks()
{
	auto navMesh = m_meshTool->GetNavMesh();
	if (!navMesh)
		return;

	std::vector<dtTileRef> tiles;
	int added = 0, failed = 0;
	auto& candidates = m_state->m_dropCandidates;

	for (DropLinkCandidate& c : candidates)
	{
		if (!c.selected)
			continue;

		auto connection = std::make_unique<OffMeshConnection>();
		connection->start = c.start;
		connection->end = c.end;
		connection->areaType = static_cast<uint8_t>(c.levitate ? PolyArea::LevDrop : PolyArea::Drop);
		connection->bidirectional = false;
		connection->name = GeneratedDropLinkName(c.height);
		connection->valid = false;

		OffMeshConnection* conn = navMesh->AddConnection(std::move(connection));
		std::vector<dtTileRef> connTiles = m_state->UpdateConnection(conn);
		if (!conn->valid)
		{
			// leave it in the preview (deselected) so it isn't silently lost
			navMesh->DeleteConnectionById(conn->id);
			c.selected = false;
			++failed;
			continue;
		}

		// UpdateConnection returns the start tiles; the landing's tiles change too
		auto endTiles = navMesh->GetTileRefsForPoint(c.end);
		tiles.insert(tiles.end(), connTiles.begin(), connTiles.end());
		tiles.insert(tiles.end(), endTiles.begin(), endTiles.end());
		c.selected = true;
		++added;
	}

	m_state->RebuildTiles(std::move(tiles));

	// added ones are now connections; what's left is unselected or failed
	candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
		[](const DropLinkCandidate& c) { return c.selected; }), candidates.end());

	m_state->m_dropMessage = failed
		? fmt::format("Added {} link(s). {} couldn't be added (no navmesh tile at an end, or the ends are more "
			"than one tile apart); they're left unselected in the list.", added, failed)
		: fmt::format("Added {} link(s).", added);

	if (candidates.empty())
		m_state->m_dropSearched = false;
}

void OffMeshConnectionTool::RemoveGeneratedDropLinks()
{
	auto navMesh = m_meshTool->GetNavMesh();
	if (!navMesh)
		return;

	std::vector<uint32_t> ids;
	for (const auto& conn : navMesh->GetConnections())
	{
		if (IsGeneratedDropLinkName(conn->name))
			ids.push_back(conn->id);
	}

	std::vector<dtTileRef> tiles;
	for (uint32_t id : ids)
	{
		auto connTiles = navMesh->GetTilesIntersectingConnection(id);
		tiles.insert(tiles.end(), connTiles.begin(), connTiles.end());
		navMesh->DeleteConnectionById(id);
	}

	if (std::find(ids.begin(), ids.end(), m_state->m_currentConnectionId) != ids.end())
		reset();

	m_state->RebuildTiles(std::move(tiles));
	m_state->m_dropMessage = fmt::format("Removed {} generated link(s).", ids.size());
}

void OffMeshConnectionTool::handleClick(const glm::vec3& s, const glm::vec3& p, bool shift)
{
	if (!m_meshTool) return; // ??

	if (!m_editing)
	{
		// starting a new connection: keep the properties chosen in the "New Connection" panel
		// (area, direction, name), otherwise picking "Drop" before clicking would be lost
		OffMeshConnection newProperties = m_state->m_editConnection;
		bool keepProperties = m_state->m_currentConnectionId == 0;

		reset();

		if (keepProperties)
		{
			m_state->m_editConnection.areaType = newProperties.areaType;
			m_state->m_editConnection.bidirectional = newProperties.bidirectional;
			m_state->m_editConnection.name = newProperties.name;
		}
	}
	m_editing = true;

	auto navMesh = m_meshTool->GetNavMesh();
	std::vector<dtTileRef> modifiedTiles = m_state->handleConnectionClick(p, shift);

	if (!modifiedTiles.empty())
	{
		m_editing = false;
		m_meshTool->RebuildTiles(modifiedTiles);
	}
}

void OffMeshConnectionTool::handleUpdate(float /*dt*/)
{
}

void OffMeshConnectionTool::handleRender()
{
}

void OffMeshConnectionTool::handleRenderOverlay(const glm::mat4& proj,
	const glm::mat4& model, const glm::ivec4& view)
{
	// Draw start and end point labels
	if (m_state->m_hitPosSet)
	{
		glm::vec3 pos = glm::project(m_state->m_hitPos, model, proj, view);

		mq::imgui::RenderText((int)pos.x + 5, -((int)pos.y - 5), ImVec4(0, 0, 0, 220), "Start");
	}

	// Tool help
	if (!m_state->m_hitPosSet)
	{
		ImGui::TextColored(ImVec4(255, 255, 255, 192),
			"LMB: Create new connection.\nSHIFT+LMB: Click to delete existing connection.");
	}
	else
	{
		ImGui::TextColored(ImVec4(255, 255, 255, 192),
			"LMB: Set connection end point and finish.");
	}
}

//============================================================================

void OffMeshConnectionToolState::init(NavMeshTool* meshTool)
{
	m_meshTool = meshTool;
}

void OffMeshConnectionToolState::reset()
{
	m_hitPosSet = false;
	m_currentConnectionId = 0;
	m_editConnection = OffMeshConnection{};
	m_modified = false;
}

void OffMeshConnectionToolState::ClearDropPreview()
{
	m_dropCandidates.clear();
	m_dropSearched = false;
	m_dropHighlight = -1;
	m_dropGeom = nullptr;
	m_dropMesh = nullptr;
}

void OffMeshConnectionToolState::ValidateDropPreview()
{
	if (!m_dropSearched)
		return;

	// another zone was loaded or the mesh was rebuilt from scratch: the preview's coordinates are stale
	auto navMesh = m_meshTool->GetNavMesh();
	const void* mesh = navMesh ? navMesh->GetNavMesh().get() : nullptr;
	if (m_meshTool->getInputGeom() != m_dropGeom || mesh != m_dropMesh)
	{
		ClearDropPreview();
		m_dropMessage.clear();
	}
}

void OffMeshConnectionToolState::RebuildTiles(std::vector<dtTileRef> tiles)
{
	std::sort(tiles.begin(), tiles.end());
	tiles.erase(std::unique(tiles.begin(), tiles.end()), tiles.end());
	if (!tiles.empty())
		m_meshTool->RebuildTiles(tiles);
}

void OffMeshConnectionToolState::handleRender()
{
	ValidateDropPreview();

	auto navMesh = m_meshTool->GetNavMesh();
	const auto& connections = navMesh->GetConnections();

	DebugDrawGL dd;
	const float s = navMesh->GetNavMeshConfig().agentRadius;

	if (m_hitPosSet)
		duDebugDrawCross(&dd, m_hitPos[0], m_hitPos[1] + 0.1f, m_hitPos[2], s, duRGBA(0, 0, 0, 128), 2.0f);

	unsigned int conColor = duRGBA(0, 192, 128, 192);
	unsigned int badColor = duRGBA(192, 0, 128, 192);
	unsigned int activeColor = duRGBA(255, 255, 0, 192);
	unsigned int baseColor = duRGBA(0, 0, 0, 64);
	dd.depthMask(false);

	dd.begin(DU_DRAW_LINES, 2.0f);

	for (const auto& connection : connections)
	{
		const glm::vec3& from = connection->start;
		const glm::vec3& to = connection->end;

		dd.vertex(glm::value_ptr(from), baseColor);
		dd.vertex(glm::value_ptr(from + glm::vec3(0.0f, 0.2f, 0.0f)), connection->id == m_currentConnectionId ? activeColor : baseColor);

		dd.vertex(glm::value_ptr(to), baseColor);
		dd.vertex(glm::value_ptr(to + glm::vec3(0.0f, 0.2f, 0.0f)), connection->id == m_currentConnectionId ? activeColor : baseColor);

		duAppendCircle(&dd, from.x, from.y + 0.1f, from.z, s, connection->id == m_currentConnectionId ? activeColor : baseColor);
		duAppendCircle(&dd, to.x, to.y + 0.1f, to.z, s, connection->id == m_currentConnectionId ? activeColor : baseColor);

		duAppendArc(&dd, from.x, from.y, from.z, to.x, to.y, to.z, 0.25f,
			connection->bidirectional ? 4.f : 0.0f, 4.f,
			connection->id == m_currentConnectionId ? activeColor : connection->valid ? conColor : badColor);
	}

	// drop link preview: orange = Drop, purple = Drop (levitate), grey = not selected
	for (size_t i = 0; i < m_dropCandidates.size(); ++i)
	{
		const DropLinkCandidate& c = m_dropCandidates[i];
		unsigned int color = static_cast<int>(i) == m_dropHighlight ? activeColor
			: !c.selected ? duRGBA(128, 128, 128, 128)
			: c.levitate ? duRGBA(170, 80, 255, 220) : duRGBA(255, 140, 0, 220);

		duAppendCircle(&dd, c.start.x, c.start.y + 0.1f, c.start.z, s * 0.5f, color);
		duAppendCircle(&dd, c.end.x, c.end.y + 0.1f, c.end.z, s * 0.5f, color);
		duAppendArc(&dd, c.start.x, c.start.y, c.start.z, c.end.x, c.end.y, c.end.z, 0.25f, 0.f, 4.f, color);
	}

	dd.end();
	dd.depthMask(true);
}

void OffMeshConnectionToolState::handleRenderOverlay(const glm::mat4& proj, const glm::mat4& model, const glm::ivec4& view)
{

}

std::vector<dtTileRef> OffMeshConnectionToolState::handleConnectionClick(const glm::vec3& p, bool shift)
{
	std::vector<dtTileRef> modifiedTiles;
	auto navMesh = m_meshTool->GetNavMesh();

	if (shift)
	{
		// Delete
		uint32_t nearestId = 0;
		const auto& connections = navMesh->GetConnections();

		// Find nearest link end-point
		float nearestDistance = FLT_MAX;

		for (const auto& connection : connections)
		{
			float d = glm::distance2(p, connection->start);
			if (d < nearestDistance)
			{
				nearestDistance = d;
				nearestId = connection->id;

				continue; // skip checking end, since it would have same id if closer.
			}

			d = glm::distance2(p, connection->end);
			if (d < nearestDistance)
			{
				nearestDistance = d;
				nearestId = connection->id;
			}
		}

		if (nearestId != 0
			&& glm::sqrt(nearestDistance) < navMesh->GetNavMeshConfig().agentRadius)
		{
			modifiedTiles = navMesh->GetTilesIntersectingConnection(nearestId);

			navMesh->DeleteConnectionById(nearestId);
		}
	}
	else
	{
		// Create
		if (!m_hitPosSet)
		{
			m_hitPos = p;
			m_hitPosSet = true;
		}
		else
		{
			m_hitPosSet = false;

			auto connection = std::make_unique<OffMeshConnection>(m_editConnection);
			connection->start = m_hitPos;
			connection->end = p;
			connection->valid = false;

			auto conn = navMesh->AddConnection(std::move(connection));
			modifiedTiles = UpdateConnection(conn);

			reset();
			m_currentConnectionId = conn->id;
		}
	}

	return modifiedTiles;
}

std::vector<dtTileRef> OffMeshConnectionToolState::UpdateConnection(OffMeshConnection* conn)
{
	auto navMesh = m_meshTool->GetNavMesh();

	auto modifiedTiles = navMesh->GetTileRefsForPoint(conn->start);
	auto endTiles = navMesh->GetTileRefsForPoint(conn->end);
	std::copy(modifiedTiles.begin(), modifiedTiles.end(), std::back_inserter(endTiles));

	if (!modifiedTiles.empty())
	{
		int bminx = INT_MAX, bmaxx = 0;
		int bminy = INT_MAX, bmaxy = 0;

		for (dtTileRef ref : endTiles)
		{
			const dtMeshTile* tile = navMesh->GetNavMesh()->getTileByRef(ref);
			if (!tile)
			{
				break;
			}

			bminx = std::min(bminx, tile->header->x);
			bminy = std::min(bminy, tile->header->y);

			bmaxx = std::max(bmaxx, tile->header->x);
			bmaxy = std::max(bmaxy, tile->header->y);
		}

		if (std::abs(bmaxx - bminx) <= 1 && std::abs(bmaxy - bminy) <= 1)
			conn->valid = true;
	}

	if (conn->valid)
		return modifiedTiles;

	return {};
}
