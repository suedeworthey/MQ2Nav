//
// HazardManager.cpp
//

#include "pch.h"
#include "HazardManager.h"

#include "common/NavMesh.h"
#include "plugin/DebugDrawDX.h"
#include "plugin/HazardMover.h"
#include "plugin/MapAPI.h"
#include "plugin/MQ2Navigation.h"
#include "plugin/PluginSettings.h"
#include "plugin/RenderHandler.h"
#include "plugin/Utilities.h"

#include <mq/base/String.h>
#include <DetourNavMeshQuery.h>
#include <imgui.h>
#include <spdlog/spdlog.h>

#include <cfloat>
#include <sstream>

using namespace std::chrono_literals;

//============================================================================

namespace {

struct SpawnTypeName { const char* name; int type; };

const SpawnTypeName s_spawnTypeNames[] = {
	{ "any", -1 },
	{ "pc", PC },
	{ "npc", NPC },
	{ "pet", PET },
	{ "mercenary", MERCENARY },
	{ "merc", MERCENARY },
	{ "untargetable", UNTARGETABLE },
	{ "aura", AURA },
	{ "object", OBJECT },
	{ "chest", CHEST },
	{ "trap", TRAP },
	{ "trigger", TRIGGER },
	{ "timer", TIMER },
	{ "banner", BANNER },
	{ "campfire", CAMPFIRE },
	{ "corpse", CORPSE },
	{ "mount", MOUNT },
	{ "flyer", FLYER },
	{ "item", ITEM },
};

bool ParseSpawnType(std::string_view text, int& out)
{
	for (const auto& entry : s_spawnTypeNames)
	{
		if (mq::ci_equals(text, entry.name))
		{
			out = entry.type;
			return true;
		}
	}
	return false;
}

const char* SpawnTypeToString(int type)
{
	for (const auto& entry : s_spawnTypeNames)
	{
		if (entry.type == type)
			return entry.name;
	}
	return "?";
}

bool ParseRadius(std::string_view text, float& out)
{
	if (mq::ci_equals(text, "rampage"))
	{
		out = kHazardRadiusRampage;
		return true;
	}
	if (mq::ci_equals(text, "default"))
	{
		out = kHazardRadiusDefault;
		return true;
	}
	float value = GetFloatFromString(text, -1.f);
	if (value <= 0.f)
		return false;
	out = value;
	return true;
}

std::string RadiusToString(float r)
{
	if (r == kHazardRadiusRampage) return "rampage";
	if (r < 0.f) return "default";
	return fmt::format("{:g}", r);
}

bool ParseBool(std::string_view text, bool& out)
{
	if (mq::ci_equals(text, "on") || mq::ci_equals(text, "true") || text == "1") { out = true; return true; }
	if (mq::ci_equals(text, "off") || mq::ci_equals(text, "false") || text == "0") { out = false; return true; }
	return false;
}

bool ParseArc(std::string_view text, float& centerDeg, float& widthDeg)
{
	if (mq::ci_equals(text, "front")) { centerDeg = 0.f; widthDeg = 90.f; return true; }
	if (mq::ci_equals(text, "back") || mq::ci_equals(text, "behind")) { centerDeg = 180.f; widthDeg = 90.f; return true; }
	if (mq::ci_equals(text, "left")) { centerDeg = 90.f; widthDeg = 90.f; return true; }
	if (mq::ci_equals(text, "right")) { centerDeg = -90.f; widthDeg = 90.f; return true; }
	if (mq::ci_equals(text, "full") || mq::ci_equals(text, "none")) { centerDeg = 0.f; widthDeg = 360.f; return true; }

	// "<center>,<width>"
	size_t comma = text.find(',');
	if (comma == std::string_view::npos)
		return false;
	float c = GetFloatFromString(text.substr(0, comma), FLT_MAX);
	float w = GetFloatFromString(text.substr(comma + 1), -1.f);
	if (c == FLT_MAX || w <= 0.f || w > 360.f)
		return false;
	centerDeg = c;
	widthDeg = w;
	return true;
}

glm::vec2 To2D(const glm::vec3& meshPos) { return { meshPos.x, meshPos.z }; }

glm::vec3 PlayerMeshPos()
{
	PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
	if (!me)
		return glm::vec3{ 0.f };
	return { me->X, me->FloorHeight, me->Y };
}

class PolyCollector : public dtPolyQuery
{
public:
	struct Item { const dtMeshTile* tile; const dtPoly* poly; dtPolyRef ref; };
	std::vector<Item> items;

	void process(const dtMeshTile* tile, dtPoly** polys, dtPolyRef* refs, int count) override
	{
		for (int i = 0; i < count; ++i)
			items.push_back({ tile, polys[i], refs[i] });
	}
};

std::string ZoneSection(int zoneId)
{
	return fmt::format("Hazards:{}", GetShortZone(zoneId));
}

} // namespace

//============================================================================

uint64_t HazardSnapshot::DemotableMask(const glm::vec3& meshPos, float heightExtent) const
{
	uint64_t mask = 0;
	glm::vec2 p = To2D(meshPos);
	// bit 63 is shared by every hazard past 62, so it is never demoted
	for (size_t i = 0; i < hazards.size() && i < 63; ++i)
	{
		const HazardEntry& h = hazards[i];
		if (h.mode == HazardMode::Avoid
			&& h.inside == HazardInsideAction::Flee
			&& std::fabs(meshPos.y - h.height) <= heightExtent
			&& hazard::PointInShape(h.shape, p, h.hardRadius))
		{
			mask |= HazardBit(i);
		}
	}
	return mask;
}

uint64_t HazardSnapshot::CrossableMask(float priority, const glm::vec3& startMeshPos, float heightExtent) const
{
	uint64_t mask = 0;
	if (priority <= 1.f)
		return mask; // nothing ranks below the lowest priority
	glm::vec2 p = To2D(startMeshPos);
	for (size_t i = 0; i < hazards.size() && i < 63; ++i)
	{
		const HazardEntry& h = hazards[i];
		if (h.mode != HazardMode::Avoid || std::isinf(h.priority) || h.priority >= priority)
			continue;
		if (h.inside == HazardInsideAction::Hold
			&& std::fabs(startMeshPos.y - h.height) <= heightExtent
			&& hazard::PointInShape(h.shape, p, h.hardRadius))
		{
			continue;
		}
		mask |= HazardBit(i);
	}
	return mask;
}

int HazardSnapshot::FindContaining(const glm::vec3& meshPos, float heightExtent, uint64_t skipMask) const
{
	glm::vec2 p = To2D(meshPos);
	for (size_t i = 0; i < hazards.size(); ++i)
	{
		if (i < 63 && (skipMask & HazardBit(i)))
			continue;
		const HazardEntry& h = hazards[i];
		if (h.mode != HazardMode::Avoid)
			continue;
		if (std::fabs(meshPos.y - h.height) <= heightExtent && hazard::PointInShape(h.shape, p, h.hardRadius))
			return static_cast<int>(i);
	}
	return -1;
}

bool HazardSnapshot::SatisfiesSeek(size_t index, const glm::vec3& meshPos, float heightExtent) const
{
	const HazardEntry& h = hazards[index];
	if (std::fabs(meshPos.y - h.height) > heightExtent)
		return false;

	glm::vec2 p = To2D(meshPos);
	if (!hazard::PointInShape(h.shape, p, h.hardRadius))
		return false;

	// not closer than the inner radius (e.g. "behind the boss, but out of its melee")
	return h.softRadius <= 0.f || glm::distance(p, h.shape.center) >= h.softRadius;
}

int HazardSnapshot::FindCrossing(const glm::vec3& a, const glm::vec3& b, float heightExtent, uint64_t skipMask) const
{
	glm::vec2 a2 = To2D(a), b2 = To2D(b);
	for (size_t i = 0; i < hazards.size(); ++i)
	{
		if (i < 63 && (skipMask & HazardBit(i)))
			continue;
		const HazardEntry& h = hazards[i];
		if (h.mode != HazardMode::Avoid)
			continue;
		if (std::fabs(a.y - h.height) > heightExtent && std::fabs(b.y - h.height) > heightExtent)
			continue;
		if (hazard::SegmentIntersectsShape(a2, b2, h.shape, h.hardRadius))
			return static_cast<int>(i);
	}
	return -1;
}

//============================================================================

std::shared_ptr<const HazardSnapshot> GetHazardSnapshot()
{
	if (!g_mq2Nav)
		return nullptr;
	return g_mq2Nav->Get<HazardManager>()->GetSnapshot();
}

std::shared_ptr<const HazardSnapshot> GetPathingHazardSnapshot()
{
	// "/nav hazard pathing off" only takes hazards out of path calculations; tracking, autonomy and the
	// inside/distance queries keep using the snapshot
	if (!nav::GetSettings().hazards_enabled)
		return nullptr;
	return GetHazardSnapshot();
}

uint64_t GetHazardVersion()
{
	if (!g_mq2Nav)
		return 0;
	// toggling hazards on/off changes the effective version too
	return g_mq2Nav->Get<HazardManager>()->GetVersion() * 2 + (nav::GetSettings().hazards_enabled ? 1 : 0);
}

//============================================================================

HazardManager::HazardManager()
	: m_mover(std::make_unique<HazardMover>(this))
{
}

HazardManager::~HazardManager() = default;

void HazardManager::Initialize()
{
	m_mover->Initialize();

	if (NavMesh* mesh = g_mq2Nav->Get<NavMesh>())
	{
		m_meshChangedConn = mesh->OnNavMeshChanged.Connect([this]()
		{
			for (Instance& inst : m_instances)
				inst.polysValid = false;
			m_dirty = true;

			// The published snapshot holds poly refs of the old mesh, and the active path repaths on this
			// same signal: republish now (we connect before any path does, so this runs first).
			RebuildSnapshot();
			m_overlayDirty = true;
		});
	}

	m_overlay = std::make_unique<RenderGroup>();
	g_renderHandler->AddRenderable(m_overlay.get());
}

void HazardManager::Shutdown()
{
	m_mover->Shutdown();

	if (m_overlay)
	{
		g_renderHandler->RemoveRenderable(m_overlay.get());
		m_overlay.reset();
	}

	m_mapCircles.clear();
	m_roomMapLine.reset();
	m_instances.clear();
	m_snapshot.reset();
	m_meshChangedConn.Disconnect();
}

void HazardManager::OnBeginZone()
{
	m_mover->OnBeginZone();
	m_spawnSeen.clear();
	ClearInstances();
}

std::chrono::steady_clock::time_point HazardManager::GetSpawnSeenTime(uint32_t spawnId) const
{
	auto it = m_spawnSeen.find(spawnId);
	return it != m_spawnSeen.end() ? it->second : clock::time_point{};
}

const HazardRule* HazardManager::FindAvoidRule(std::string_view pattern) const
{
	for (const HazardRule& rule : m_rules)
	{
		if (rule.enabled && rule.ConfiguredMode() == HazardMode::Avoid && rule.mode == HazardMode::Avoid
			&& !rule.groundItem && mq::ci_equals(rule.pattern, pattern))
		{
			return &rule;
		}
	}
	return nullptr;
}

std::shared_ptr<const std::vector<glm::vec2>> HazardManager::GetMoveBoundary() const
{
	if (!m_activeOutline)
		return nullptr;

	// outside the room, limiting moves to it would leave nowhere to go
	glm::vec3 me = PlayerMeshPos();
	if (!hazard::PointInPolygon(glm::vec2{ me.x, me.z }, *m_activeOutline))
		return nullptr;
	return m_activeOutline;
}

bool HazardManager::StartLure(const HazardLureSpec& spec)
{
	return m_mover->StartLure(spec);
}

void HazardManager::StopLure(float afterSeconds, const char* why)
{
	m_mover->StopLure(why, true, afterSeconds);
}

void HazardManager::CancelLure(const char* why)
{
	m_mover->StopLure(why);
}

bool HazardManager::IsLureActive() const
{
	return m_mover->IsLureActive();
}

void HazardManager::SetAutonomy(bool enabled)
{
	m_autonomy = enabled;
	m_mover->SetEnabled(enabled);
	SaveRules();
	SPDLOG_INFO("Hazard autonomy {} for {}", enabled ? "enabled" : "disabled", GetShortZone(m_zoneId));
}

bool HazardManager::IsAutonomyEnabled() const
{
	return m_autonomy;
}

bool HazardManager::IsHazardMoveActive() const
{
	return m_mover->IsMoveActive();
}

int HazardManager::RequestAnchor(uint32_t spawnId, float radius, uint32_t ttlMs)
{
	return m_mover->RequestAnchor(spawnId, radius, ttlMs);
}

void HazardManager::ClearAnchor(int anchorId)
{
	m_mover->ClearAnchor(anchorId);
}

void HazardManager::SetZoneId(int zoneId)
{
	if (zoneId == m_zoneId)
		return;

	ClearInstances();
	LoadRules(zoneId);
}

void HazardManager::ClearInstances()
{
	m_instances.clear();
	m_dirty = true;
	m_overlayDirty = true;
	m_rescanRequested = true;

	// publish an empty snapshot right away so nothing paths against stale positions
	RebuildSnapshot();
	UpdateVisuals();
}

//----------------------------------------------------------------------------

void HazardManager::OnPulse()
{
	// timed trigger changes ending; this marks the snapshot dirty, picked up by the refresh below
	ProcessReverts();

	// the mover reads the snapshot published on the previous refresh
	m_mover->OnPulse();

	if (m_measure.active)
		UpdateMeasure();

	if (m_rules.empty() && m_instances.empty())
	{
		if (m_snapshot)
		{
			m_dirty = true;
			RebuildSnapshot();
			UpdateVisuals();
		}
		return;
	}

	if (!nav::ValidIngame(false) || gZoning)
		return;

	auto& settings = nav::GetSettings();
	clock::time_point now = clock::now();

	bool refreshed = false;
	if (m_rescanRequested || now - m_lastRescan >= std::chrono::milliseconds(settings.hazard_rescan_ms))
	{
		Rescan();
		m_lastRescan = now;
		m_rescanRequested = false;
		refreshed = true;
	}

	if (refreshed || now - m_lastRefresh >= std::chrono::milliseconds(settings.hazard_refresh_ms))
	{
		RefreshInstances();
		m_lastRefresh = now;

		if (m_dirty)
			RebuildSnapshot();

		UpdateVisuals();
	}
}

void HazardManager::OnAddSpawn(PlayerClient* pSpawn)
{
	if (!pSpawn)
		return;

	// when it appeared: a lure picks the aura that spawned around the time of your emote
	m_spawnSeen[pSpawn->SpawnID] = clock::now();

	if (m_rules.empty())
		return;

	// Name and SpawnID are valid here, but position may not be final yet; RefreshInstances fixes that.
	MatchSpawn(pSpawn);
}

void HazardManager::OnRemoveSpawn(PlayerClient* pSpawn)
{
	if (pSpawn)
		m_spawnSeen.erase(pSpawn->SpawnID);

	auto it = std::remove_if(m_instances.begin(), m_instances.end(),
		[pSpawn](const Instance& inst) { return inst.ptr == pSpawn; });

	if (it != m_instances.end())
	{
		m_instances.erase(it, m_instances.end());
		m_dirty = true;
		m_overlayDirty = true;
	}
}

void HazardManager::OnAddGroundItem(EQGroundItem* pItem)
{
	if (!pItem || m_rules.empty())
		return;

	MatchGroundItem(pItem);
}

void HazardManager::OnRemoveGroundItem(EQGroundItem* pItem)
{
	if (!pItem)
		return;

	const uint32_t dropId = static_cast<uint32_t>(pItem->DropID);
	auto it = std::remove_if(m_instances.begin(), m_instances.end(),
		[dropId](const Instance& inst) { return inst.ground && inst.spawnId == dropId; });

	if (it != m_instances.end())
	{
		m_instances.erase(it, m_instances.end());
		m_dirty = true;
		m_overlayDirty = true;
	}
}

//----------------------------------------------------------------------------

const HazardRule* HazardManager::FindRule(int id) const
{
	for (const HazardRule& rule : m_rules)
	{
		if (rule.id == id)
			return &rule;
	}
	return nullptr;
}

bool HazardManager::RuleMatches(const HazardRule& rule, PlayerClient* pSpawn) const
{
	if (!rule.enabled || rule.groundItem || rule.pattern.empty())
		return false;

	if (pSpawn == pLocalPlayer || pSpawn == pControlledPlayer)
		return false;

	if (mq::ci_find_substr(pSpawn->Name, rule.pattern) == -1
		&& mq::ci_find_substr(pSpawn->DisplayedName, rule.pattern) == -1)
	{
		return false;
	}

	const int spawnType = static_cast<int>(GetSpawnType(pSpawn));
	if (rule.spawnType != -1 && spawnType != rule.spawnType)
		return false;

	// a dead hazard isn't one ("Lord Boss's corpse" still contains "Lord Boss"), unless type=corpse
	if (rule.spawnType == -1 && spawnType == static_cast<int>(CORPSE))
		return false;

	return FiltersMatch(rule, pSpawn);
}

bool HazardManager::FiltersMatch(const HazardRule& rule, PlayerClient* pSpawn) const
{
	// race=: tells apart spawns that share a name (e.g. a red and a green aura)
	if (rule.race >= 0 && pSpawn->GetRace() != rule.race)
		return false;

	// where=: any spawn property, read through the ${Spawn} TLO
	if (!rule.whereMember.empty())
	{
		char buffer[MAX_STRING] = { 0 };
		strcpy_s(buffer, fmt::format("${{Spawn[id {}].{}}}", pSpawn->SpawnID, rule.whereMember).c_str());
		ParseMacroData(buffer, MAX_STRING);

		const std::string_view value{ buffer };
		if (rule.whereOp == "~")
			return mq::ci_find_substr(value, rule.whereValue) != -1;
		const bool equal = mq::ci_equals(value, rule.whereValue);
		return rule.whereOp == "!=" ? !equal : equal;
	}
	return true;
}

bool HazardManager::ParseWhere(std::string_view text, HazardRule& rule, std::string& error)
{
	while (!text.empty() && text.front() == '"') text.remove_prefix(1);
	while (!text.empty() && text.back() == '"') text.remove_suffix(1);

	size_t pos = text.find("!=");
	size_t opLen = 2;
	std::string op = "!=";
	if (pos == std::string_view::npos)
	{
		pos = text.find_first_of("=~");
		opLen = 1;
		op = pos == std::string_view::npos ? "" : std::string(1, text[pos]);
	}
	if (pos == std::string_view::npos || pos == 0)
	{
		error = fmt::format("bad where '{}' (<Member>=<value>, <Member>!=<value> or <Member>~<value>, e.g. where=ActorDef=RED_AURA)", text);
		return false;
	}

	std::string member{ text.substr(0, pos) };
	std::string value{ text.substr(pos + opLen) };
	// it ends up in ${Spawn[id N].<member>} and in the rule's INI line
	if (member.find_first_of("${}| ") != std::string::npos || value.find('|') != std::string::npos)
	{
		error = fmt::format("bad where '{}': the member can't contain $ {{ }} | or spaces, the value can't contain |", text);
		return false;
	}

	rule.where = std::string(text);
	rule.whereMember = std::move(member);
	rule.whereOp = std::move(op);
	rule.whereValue = std::move(value);
	return true;
}

void HazardManager::InspectSpawns(std::string_view pattern) const
{
	if (pattern.empty())
	{
		SPDLOG_ERROR("Usage: /nav hazard inspect \"<name>\"");
		return;
	}

	std::vector<PlayerClient*> spawns;
	for (PlayerClient* pSpawn = pSpawnManager ? pSpawnManager->FirstSpawn : nullptr; pSpawn; pSpawn = pSpawn->GetNext())
	{
		if (pSpawn == pLocalPlayer || pSpawn == pControlledPlayer)
			continue;
		if (mq::ci_find_substr(pSpawn->Name, pattern) != -1 || mq::ci_find_substr(pSpawn->DisplayedName, pattern) != -1)
			spawns.push_back(pSpawn);
	}
	if (spawns.empty())
	{
		WriteChatf(PLUGIN_MSG "No spawn matches \ay%.*s\ax.", static_cast<int>(pattern.size()), pattern.data());
		return;
	}
	constexpr size_t kMaxSpawns = 8;
	if (spawns.size() > kMaxSpawns)
		spawns.resize(kMaxSpawns);

	// ${Spawn} members that can tell look-alikes apart (position, distance and health aren't useful)
	static const char* kMembers[] = {
		"Name", "CleanName", "Surname", "Title", "Suffix", "Type", "Race", "Race.ID", "Body", "Class", "Gender",
		"Level", "Height", "MaxRange", "Light", "ActorDef", "Animation", "Holding", "Look", "State", "StandState",
		"PlayerState", "SpawnStatus", "Targetable", "Named", "Aggressive", "IsSummoned", "TemporaryPet", "Owner",
		"Master", "Mount", "Deity", "Guild", "ConColor", "Primary", "Secondary", "Casting",
		"Equipment[0]", "Equipment[1]", "Equipment[2]", "Equipment[3]", "Equipment[4]", "Equipment[5]",
		"Equipment[6]", "Equipment[7]", "Equipment[8]",
	};

	glm::vec3 me = GetMyPosition();
	WriteChatf(PLUGIN_MSG "\ao%d spawn(s)\ax match \ay%.*s\ax:", static_cast<int>(spawns.size()),
		static_cast<int>(pattern.size()), pattern.data());
	for (PlayerClient* pSpawn : spawns)
	{
		float dist = glm::distance(glm::vec2(me.x, me.y), glm::vec2(pSpawn->X, pSpawn->Y));
		WriteChatf(PLUGIN_MSG "  \at%u\ax %s, dist \ag%.1f\ax", pSpawn->SpawnID, pSpawn->DisplayedName, dist);
	}

	std::string same;
	int differing = 0;
	for (const char* member : kMembers)
	{
		std::vector<std::string> values;
		for (PlayerClient* pSpawn : spawns)
		{
			char buffer[MAX_STRING] = { 0 };
			strcpy_s(buffer, fmt::format("${{Spawn[id {}].{}}}", pSpawn->SpawnID, member).c_str());
			ParseMacroData(buffer, MAX_STRING);
			values.emplace_back(buffer);
		}

		const bool allSame = std::all_of(values.begin(), values.end(), [&](const std::string& v) { return v == values[0]; });
		if (allSame && spawns.size() > 1)
		{
			if (values[0] != "NULL" && !values[0].empty())
				same += fmt::format("{}{}={}", same.empty() ? "" : ", ", member, values[0]);
			continue;
		}

		++differing;
		std::string line;
		for (size_t i = 0; i < spawns.size(); ++i)
			line += fmt::format("{}\at{}\ax={}", i ? ", " : "", spawns[i]->SpawnID, values[i]);
		WriteChatf(PLUGIN_MSG "  \ay%s\ax: %s", member, line.c_str());
	}

	if (spawns.size() > 1)
	{
		if (!same.empty())
			WriteChatf(PLUGIN_MSG "  \a-wsame: %s\ax", same.c_str());
		if (differing)
			WriteChatf(PLUGIN_MSG "  Use a property that differs: \agrace=<id>\ax or \agwhere=<Member>=<value>\ax (also != and ~ for contains).");
		else
			WriteChatf(PLUGIN_MSG "  \arNo listed property differs.\ax Try again while they look different, or try another member: \ag${Spawn[id <id>].<Member>}\ax");
	}
}

//----------------------------------------------------------------------------
// /nav hazard measure: find an aura's real radius by walking in and out of it

namespace {

std::string SpellName(int spellId)
{
	if (EQ_Spell* pSpell = GetSpellByID(spellId))
		return pSpell->Name;
	return fmt::format("spell {}", spellId);
}

std::string FormatDistance(float dist)
{
	return dist < 0.f ? std::string("(no spawn)") : fmt::format("{:.1f}", dist);
}

} // namespace

std::unordered_set<int> HazardManager::CurrentBuffIds()
{
	std::unordered_set<int> ids;
	if (PcProfile* pProfile = GetPcProfile())
	{
		// long buffs, then short buffs (songs)
		const int count = pProfile->GetMaxEffects();
		for (int i = 0; i < count; ++i)
		{
			const int spellId = pProfile->GetEffect(i).SpellID;
			if (spellId > 0)
				ids.insert(spellId);
		}
	}
	return ids;
}

float HazardManager::MeasureRecentMax() const
{
	// the server applies a pulse a moment before the client hears of it: if you were walking in, you were
	// farther out when it actually hit, so the largest distance of the last second brackets the radius
	const clock::time_point cutoff = clock::now() - std::chrono::seconds(1);
	float recent = -1.f;
	for (const auto& [at, dist] : m_measure.history)
	{
		if (at >= cutoff)
			recent = std::max(recent, dist);
	}
	return recent;
}

void HazardManager::StartMeasure(std::string_view pattern, std::string_view chatText)
{
	if (pattern.empty())
	{
		SPDLOG_ERROR("Usage: /nav hazard measure \"<name>\" [chat=<text>]  |  /nav hazard measure off");
		return;
	}

	m_measure = MeasureState{};
	m_measure.active = true;
	m_measure.pattern = std::string(pattern);
	m_measure.chatText = chatText.empty() ? m_measure.pattern : std::string(chatText);
	m_measure.buffs = CurrentBuffIds(); // only what changes from now on is reported
	m_measure.started = clock::now();

	WriteChatf(PLUGIN_MSG "Measuring distance to \ay%s\ax. Walk slowly into and out of it: every buff or debuff that lands or fades, "
		"and every chat line with \ay%s\ax, is logged with your distance. \ag/nav hazard measure\ax shows the results so far, "
		"\ag/nav hazard measure off\ax ends with a summary.", m_measure.pattern.c_str(), m_measure.chatText.c_str());
	UpdateMeasure();
}

void HazardManager::StopMeasure()
{
	if (!m_measure.active)
	{
		WriteChatf(PLUGIN_MSG "Not measuring. Start with \ag/nav hazard measure \"<name>\"\ax.");
		return;
	}
	MeasureStatus();
	m_measure = MeasureState{};
	WriteChatf(PLUGIN_MSG "Stopped measuring.");
}

void HazardManager::MeasureStatus() const
{
	if (!m_measure.active)
	{
		WriteChatf(PLUGIN_MSG "Not measuring. Start with \ag/nav hazard measure \"<name>\"\ax.");
		return;
	}

	const auto secs = std::chrono::duration_cast<std::chrono::seconds>(clock::now() - m_measure.started).count();
	if (m_measure.spawnId)
		WriteChatf(PLUGIN_MSG "Measuring \ay%s\ax for %llds: nearest is \at%s\ax (id %u), \ag%.1f\ax away.", m_measure.pattern.c_str(),
			static_cast<long long>(secs), m_measure.spawnName.c_str(), m_measure.spawnId, m_measure.distance);
	else
		WriteChatf(PLUGIN_MSG "Measuring \ay%s\ax for %llds: no spawn with that name right now.", m_measure.pattern.c_str(),
			static_cast<long long>(secs));

	std::vector<const MeasureSpellStats*> landed;
	for (const auto& [id, stats] : m_measure.stats)
	{
		if (stats.landed > 0 && stats.farthestLanded >= 0.f)
			landed.push_back(&stats);
	}
	std::sort(landed.begin(), landed.end(), [](const MeasureSpellStats* a, const MeasureSpellStats* b) {
		return a->farthestLanded > b->farthestLanded;
	});

	if (landed.empty() && m_measure.chatLines == 0)
	{
		WriteChatf(PLUGIN_MSG "  Nothing has landed on you near it yet.");
		return;
	}

	for (const MeasureSpellStats* stats : landed)
	{
		std::string faded = stats->faded > 0 && stats->nearestFaded < std::numeric_limits<float>::max()
			? fmt::format(", faded {}x (closest {:.1f})", stats->faded, stats->nearestFaded)
			: std::string();
		WriteChatf(PLUGIN_MSG "  \ag%s\ax: landed %dx at %.1f to \ay%.1f\ax (\ay%.1f\ax in the second before)%s",
			stats->name.c_str(), stats->landed, stats->nearestLanded, stats->farthestLanded,
			std::max(stats->farthestLanded, stats->farthestLandedRecent), faded.c_str());
	}
	if (m_measure.chatLines > 0)
	{
		WriteChatf(PLUGIN_MSG "  chat with \ay%s\ax: %dx at %.1f to \ay%.1f\ax", m_measure.chatText.c_str(), m_measure.chatLines,
			m_measure.chatNearest, m_measure.chatFarthest);
	}
	if (!landed.empty())
	{
		WriteChatf(PLUGIN_MSG "  The aura's radius is about the farthest distance its debuff landed at (the two yellow numbers bracket it; "
			"walk in slower to narrow them). Use a little more for \aghard=\ax. Buffs from other sources show up here too.");
	}
}

void HazardManager::UpdateMeasure()
{
	if (!nav::ValidIngame(false) || gZoning)
		return;

	const clock::time_point now = clock::now();
	const glm::vec3 me = GetMyPosition();

	// nearest spawn with that name; distance is 2D from its center, the same way hard= and radius= are measured
	PlayerClient* nearest = nullptr;
	float best = std::numeric_limits<float>::max();
	for (PlayerClient* pSpawn = pSpawnManager ? pSpawnManager->FirstSpawn : nullptr; pSpawn; pSpawn = pSpawn->GetNext())
	{
		if (pSpawn == pLocalPlayer || pSpawn == pControlledPlayer)
			continue;
		if (mq::ci_find_substr(pSpawn->Name, m_measure.pattern) == -1
			&& mq::ci_find_substr(pSpawn->DisplayedName, m_measure.pattern) == -1)
			continue;
		const float dist = glm::distance(glm::vec2(me.x, me.y), glm::vec2(pSpawn->X, pSpawn->Y));
		if (dist < best)
		{
			best = dist;
			nearest = pSpawn;
		}
	}

	if (nearest && nearest->SpawnID != m_measure.spawnId)
	{
		m_measure.spawnId = nearest->SpawnID;
		m_measure.spawnName = nearest->DisplayedName;
		m_measure.history.clear();
		WriteChatf(PLUGIN_MSG "measure: nearest \ay%s\ax is now \at%s\ax (id %u), \ag%.1f\ax away", m_measure.pattern.c_str(),
			nearest->DisplayedName, nearest->SpawnID, best);
	}
	else if (!nearest && m_measure.spawnId)
	{
		m_measure.spawnId = 0;
		m_measure.spawnName.clear();
		m_measure.history.clear();
		WriteChatf(PLUGIN_MSG "measure: no \ay%s\ax around any more", m_measure.pattern.c_str());
	}
	m_measure.distance = nearest ? best : -1.f;

	if (nearest)
		m_measure.history.emplace_back(now, best);
	const clock::time_point keep = now - std::chrono::milliseconds(1500);
	m_measure.history.erase(std::remove_if(m_measure.history.begin(), m_measure.history.end(),
		[&](const auto& sample) { return sample.first < keep; }), m_measure.history.end());

	std::unordered_set<int> current = CurrentBuffIds();
	const float dist = m_measure.distance;
	for (int spellId : current)
	{
		if (m_measure.buffs.count(spellId))
			continue;

		MeasureSpellStats& stats = m_measure.stats[spellId];
		if (stats.name.empty())
			stats.name = SpellName(spellId);
		const float recent = MeasureRecentMax();
		++stats.landed;
		if (dist >= 0.f)
		{
			stats.nearestLanded = std::min(stats.nearestLanded, dist);
			stats.farthestLanded = std::max(stats.farthestLanded, dist);
			stats.farthestLandedRecent = std::max(stats.farthestLandedRecent, recent);
			WriteChatf(PLUGIN_MSG "measure: \ag+ %s\ax landed at \ay%.1f\ax (up to %.1f in the second before)",
				stats.name.c_str(), dist, std::max(dist, recent));
		}
		else
		{
			WriteChatf(PLUGIN_MSG "measure: \ag+ %s\ax landed, no \ay%s\ax around", stats.name.c_str(), m_measure.pattern.c_str());
		}
	}
	for (int spellId : m_measure.buffs)
	{
		if (current.count(spellId))
			continue;

		MeasureSpellStats& stats = m_measure.stats[spellId];
		if (stats.name.empty())
			stats.name = SpellName(spellId);
		++stats.faded;
		if (dist >= 0.f)
			stats.nearestFaded = std::min(stats.nearestFaded, dist);
		WriteChatf(PLUGIN_MSG "measure: \ar- %s\ax faded at %s", stats.name.c_str(), FormatDistance(dist).c_str());
	}
	m_measure.buffs = std::move(current);
}

void HazardManager::MeasureChat(std::string_view line)
{
	if (m_measure.chatText.empty() || mq::ci_find_substr(line, m_measure.chatText) == -1)
		return;

	const float dist = m_measure.distance;
	++m_measure.chatLines;
	if (dist >= 0.f)
	{
		m_measure.chatNearest = std::min(m_measure.chatNearest, dist);
		m_measure.chatFarthest = std::max(m_measure.chatFarthest, dist);
	}
	std::string_view shown = line.substr(0, 160);
	WriteChatf(PLUGIN_MSG "measure: chat at \ay%s\ax: \a-w%.*s\ax", FormatDistance(dist).c_str(),
		static_cast<int>(shown.size()), shown.data());
}

void HazardManager::MatchSpawn(PlayerClient* pSpawn)
{
	// A spawn is tracked by at most one avoid rule and one seek rule: the newest matching rule of each mode
	// replaces older ones for it (two rules on one PC don't stack; a boss can still have an avoid rule on its
	// front and a seek rule behind it).
	const HazardRule* newest[2] = { nullptr, nullptr };
	for (const HazardRule& rule : m_rules)
	{
		if (!RuleMatches(rule, pSpawn))
			continue;
		const HazardRule*& slot = newest[rule.mode == HazardMode::Seek ? 1 : 0];
		if (!slot || rule.id > slot->id)
			slot = &rule;
	}

	for (const HazardRule* winner : newest)
	{
		if (!winner)
			continue;
		const HazardRule& rule = *winner;

		// this spawn's instances from older rules of the same mode give way
		auto replaced = std::remove_if(m_instances.begin(), m_instances.end(), [&](const Instance& inst)
		{
			if (inst.ground || inst.spawnId != pSpawn->SpawnID || inst.ruleId == rule.id)
				return false;
			const HazardRule* other = FindRule(inst.ruleId);
			return other && other->mode == rule.mode;
		});
		if (replaced != m_instances.end())
		{
			SPDLOG_DEBUG("Hazard: rule {} replaces older rules for {} ({})", rule.id, pSpawn->DisplayedName, pSpawn->SpawnID);
			m_instances.erase(replaced, m_instances.end());
			m_dirty = true;
			m_overlayDirty = true;
		}

		bool exists = std::any_of(m_instances.begin(), m_instances.end(),
			[&](const Instance& inst) { return inst.ruleId == rule.id && inst.spawnId == pSpawn->SpawnID; });
		if (exists)
			continue;

		Instance inst;
		inst.ruleId = rule.id;
		inst.spawnId = pSpawn->SpawnID;
		inst.ptr = pSpawn;
		inst.name = pSpawn->Name;
		inst.type = pSpawn->Type;
		inst.race = pSpawn->GetRace();
		UpdateInstanceState(inst, rule, pSpawn);
		m_instances.push_back(std::move(inst));
		m_dirty = true;
		m_overlayDirty = true;

		SPDLOG_DEBUG("Hazard: tracking {} ({}) for rule {}", pSpawn->DisplayedName, pSpawn->SpawnID, rule.id);
	}
}

bool HazardManager::GroundRuleMatches(const HazardRule& rule, EQGroundItem* pItem) const
{
	if (!rule.enabled || !rule.groundItem || rule.pattern.empty() || !pItem)
		return false;

	// the actor name (e.g. IT10650_ACTORDEF) or the friendly name shown for the item
	if (mq::ci_find_substr(pItem->Name, rule.pattern) != -1)
		return true;

	char friendly[MAX_STRING] = { 0 };
	GetFriendlyNameForGroundItem(pItem, friendly, sizeof(friendly));
	return mq::ci_find_substr(friendly, rule.pattern) != -1;
}

void HazardManager::MatchGroundItem(EQGroundItem* pItem)
{
	for (const HazardRule& rule : m_rules)
	{
		if (!GroundRuleMatches(rule, pItem))
			continue;

		const uint32_t dropId = static_cast<uint32_t>(pItem->DropID);
		bool exists = std::any_of(m_instances.begin(), m_instances.end(),
			[&](const Instance& inst) { return inst.ruleId == rule.id && inst.ground && inst.spawnId == dropId; });
		if (exists)
			continue;

		char friendly[MAX_STRING] = { 0 };
		GetFriendlyNameForGroundItem(pItem, friendly, sizeof(friendly));

		Instance inst;
		inst.ruleId = rule.id;
		inst.spawnId = dropId;
		inst.ground = true;
		inst.name = friendly[0] ? friendly : pItem->Name;
		inst.eqPos = { pItem->X, pItem->Y, pItem->Z };
		inst.floorHeight = pItem->Z;
		inst.heading = pItem->Heading;
		ResolveRadii(inst, rule, nullptr);
		m_instances.push_back(std::move(inst));
		m_dirty = true;
		m_overlayDirty = true;

		SPDLOG_DEBUG("Hazard: tracking ground item {} ({}) for rule {}", pItem->Name, dropId, rule.id);
	}
}

void HazardManager::Rescan()
{
	if (pSpawnManager)
	{
		for (PlayerClient* pSpawn = pSpawnManager->FirstSpawn; pSpawn; pSpawn = pSpawn->GetNext())
			MatchSpawn(pSpawn);
	}

	bool anyGroundRules = std::any_of(m_rules.begin(), m_rules.end(),
		[](const HazardRule& r) { return r.enabled && r.groundItem; });
	if (anyGroundRules && pItemList)
	{
		for (EQGroundItem* pItem = pItemList->Top; pItem; pItem = pItem->pNext)
			MatchGroundItem(pItem);
	}
}

void HazardManager::ResolveRadii(Instance& inst, const HazardRule& rule, PlayerClient* pSpawn)
{
	auto& settings = nav::GetSettings();

	auto resolve = [&](float value, float defaultValue) -> float
	{
		if (value == kHazardRadiusRampage)
		{
			PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
			float melee = (me && pSpawn) ? GetMeleeRange(me, pSpawn) : 14.f;
			return melee + settings.hazard_rampage_margin;
		}
		return value > 0.f ? value : defaultValue;
	};

	float hard, soft;
	if (rule.mode == HazardMode::Seek)
	{
		// An avoid rule flipped to seek by a trigger uses its own hard radius (default: the avoid default),
		// so the seek zone matches the red ring the player sees. Its soft is an avoid-style standoff
		// outside hard, not an inner limit.
		if (rule.ConfiguredMode() == HazardMode::Avoid)
		{
			hard = resolve(rule.hard, settings.hazard_default_hard);
			soft = 0.f;
		}
		else
		{
			// outer: stay within; inner: but not closer than (0 = no inner limit)
			hard = resolve(rule.hard, settings.hazard_seek_default_radius);
			soft = std::clamp(resolve(rule.soft, 0.f), 0.f, hard * 0.9f);
		}
	}
	else
	{
		hard = resolve(rule.hard, settings.hazard_default_hard);
		float softDefault = hard + std::max(0.f, settings.hazard_default_soft - settings.hazard_default_hard);
		soft = std::max(hard, resolve(rule.soft, softDefault));
	}

	if (std::fabs(hard - inst.hardRadius) > 0.05f || std::fabs(soft - inst.softRadius) > 0.05f)
		m_overlayDirty = true;

	inst.hardRadius = hard;
	inst.softRadius = soft;
}

void HazardManager::UpdateInstanceState(Instance& inst, const HazardRule& rule, PlayerClient* pSpawn)
{
	glm::vec3 pos = GetSpawnPosition(pSpawn);
	if (glm::distance(pos, inst.eqPos) > 0.05f || std::fabs(pSpawn->Heading - inst.heading) > 0.5f)
		m_overlayDirty = true;

	inst.eqPos = pos;
	inst.floorHeight = pSpawn->FloorHeight;
	inst.heading = pSpawn->Heading;

	ResolveRadii(inst, rule, pSpawn);
}

void HazardManager::RefreshInstances()
{
	auto& settings = nav::GetSettings();
	const float headingEpsilon = settings.hazard_heading_epsilon_deg * 512.f / 360.f;

	// The cached polygon classification bakes in these settings. They can change from the panel,
	// /nav ini or /nav load: reclassify everything when they do, even hazards that never move.
	const glm::vec3 classifyKey{ settings.hazard_soft_cost_mult, settings.hazard_boundary_cost_mult,
		settings.hazard_height_extent };
	if (classifyKey != m_classifyKey)
	{
		m_classifyKey = classifyKey;
		for (Instance& inst : m_instances)
			inst.polysValid = false;
		m_dirty = true;
	}

	for (auto it = m_instances.begin(); it != m_instances.end();)
	{
		Instance& inst = *it;
		const HazardRule* rule = FindRule(inst.ruleId);

		if (inst.ground)
		{
			// Walk the ground item list directly: GetGroundSpawnByID would reset MQ's shared ground search
			// (breaking ${Ground} iteration and /itemtarget) and honor /zfilter, unlike Rescan.
			EQGroundItem* pItem = nullptr;
			if (rule && rule->enabled && pItemList)
			{
				for (EQGroundItem* p = pItemList->Top; p; p = p->pNext)
				{
					if (static_cast<uint32_t>(p->DropID) == inst.spawnId)
					{
						pItem = p;
						break;
					}
				}
			}

			if (!pItem)
			{
				it = m_instances.erase(it);
				m_dirty = true;
				m_overlayDirty = true;
				continue;
			}

			glm::vec3 eqPos{ pItem->X, pItem->Y, pItem->Z };
			if (glm::distance(eqPos, inst.eqPos) > 0.05f)
				m_overlayDirty = true;
			inst.eqPos = eqPos;
			inst.floorHeight = pItem->Z;
			inst.heading = pItem->Heading;
			ResolveRadii(inst, *rule, nullptr);

			if (glm::distance(inst.eqPos, inst.pathedPos) > settings.hazard_move_epsilon
				|| std::fabs(inst.hardRadius - inst.pathedHard) > 0.25f
				|| std::fabs(inst.softRadius - inst.pathedSoft) > 0.25f)
			{
				inst.polysValid = false;
				m_dirty = true;
			}
			++it;
			continue;
		}

		PlayerClient* pSpawn = GetSpawnByID(inst.spawnId);

		// gone, or the id now belongs to a different spawn object: drop it and let the rescan re-match
		if (!rule || !rule->enabled || !pSpawn || pSpawn != inst.ptr)
		{
			it = m_instances.erase(it);
			m_dirty = true;
			m_overlayDirty = true;
			continue;
		}

		// died: a corpse is never a hazard (sticky or not), unless the rule asks for corpses
		if (GetSpawnType(pSpawn) == CORPSE && rule->spawnType != static_cast<int>(CORPSE))
		{
			SPDLOG_DEBUG("Hazard: {} ({}) died - dropping", inst.name, inst.spawnId);
			it = m_instances.erase(it);
			m_dirty = true;
			m_overlayDirty = true;
			continue;
		}

		// race= / where= tell look-alikes apart (a red and a green aura), and a spawn can change between them:
		// those are checked whether or not the rule is sticky. The rescan hands it to the rule it matches now.
		if (!FiltersMatch(*rule, pSpawn))
		{
			SPDLOG_DEBUG("Hazard: {} ({}) no longer matches rule {}'s race/where - dropping", inst.name, inst.spawnId, rule->id);
			it = m_instances.erase(it);
			m_dirty = true;
			m_overlayDirty = true;
			m_rescanRequested = true;
			continue;
		}

		// same object, changed identity (renamed/retyped to defeat matching)
		int race = pSpawn->GetRace();
		if (inst.name != pSpawn->Name || inst.type != pSpawn->Type || inst.race != race)
		{
			if (!rule->sticky && !RuleMatches(*rule, pSpawn))
			{
				SPDLOG_INFO("Hazard: {} ({}) changed to {} and no longer matches rule {} - dropping",
					inst.name, inst.spawnId, pSpawn->Name, rule->id);
				it = m_instances.erase(it);
				m_dirty = true;
				m_overlayDirty = true;
				continue;
			}

			SPDLOG_INFO("Hazard: {} ({}) changed to {} (type {} -> {}) - still tracking",
				inst.name, inst.spawnId, pSpawn->Name, inst.type, pSpawn->Type);
			inst.name = pSpawn->Name;
			inst.type = pSpawn->Type;
			inst.race = race;
			inst.renamed = true;
		}

		UpdateInstanceState(inst, *rule, pSpawn);

		// hysteresis: only republish when the change matters
		float headingDelta = std::fabs(inst.heading - inst.pathedHeading);
		headingDelta = std::min(headingDelta, 512.f - headingDelta);
		if (glm::distance(inst.eqPos, inst.pathedPos) > settings.hazard_move_epsilon
			|| (!rule->IsFullCircle() && headingDelta > headingEpsilon)
			|| std::fabs(inst.hardRadius - inst.pathedHard) > 0.25f
			|| std::fabs(inst.softRadius - inst.pathedSoft) > 0.25f)
		{
			inst.polysValid = false;
			m_dirty = true;
		}

		++it;
	}
}

//----------------------------------------------------------------------------

void HazardManager::RebuildSnapshot()
{
	m_dirty = false;
	++m_version;

	if (m_instances.empty())
	{
		m_snapshot.reset();
		m_lastPolyCount = 0;
		return;
	}

	auto start = clock::now();
	auto snapshot = std::make_shared<HazardSnapshot>();
	snapshot->version = m_version;

	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh && mesh->IsNavMeshLoaded() ? mesh->GetNavMeshQuery() : nullptr;

	if (m_instances.size() > 63)
	{
		SPDLOG_WARN("Hazard: {} hazards tracked; hazards past 63 can't be exited when standing inside them",
			m_instances.size());
	}

	int reclassified = 0;

	for (Instance& inst : m_instances)
	{
		const HazardRule* rule = FindRule(inst.ruleId);
		if (!rule)
			continue;

		// Hazards that haven't changed past the hysteresis thresholds keep their pathed values and
		// cached polygon classification; only the ones that changed are re-queried.
		if (!inst.polysValid)
		{
			inst.pathedPos = inst.eqPos;
			inst.pathedHeading = inst.heading;
			inst.pathedHard = inst.hardRadius;
			inst.pathedSoft = inst.softRadius;
		}

		HazardEntry entry;
		entry.mode = rule->mode;
		entry.shape.center = { inst.pathedPos.x, inst.pathedPos.y };
		entry.shape.facing = hazard::HeadingToRadians(inst.pathedHeading);
		entry.shape.arcCenter = hazard::DegToRad(rule->arcCenterDeg);
		entry.shape.arcHalfWidth = rule->IsFullCircle() ? hazard::kPi : hazard::DegToRad(rule->arcWidthDeg * 0.5f);
		entry.hardRadius = inst.pathedHard;
		entry.softRadius = inst.pathedSoft;
		entry.height = inst.floorHeight;
		entry.eqPos = inst.pathedPos;
		entry.inside = rule->inside;
		entry.priority = rule->EffectivePriority();
		entry.ruleId = inst.ruleId;
		entry.spawnId = inst.spawnId;
		entry.name = inst.name;

		if (!inst.polysValid)
		{
			if (rule->mode != HazardMode::Avoid)
			{
				// seek zones don't affect pathing
				inst.polys.clear();
				inst.polysValid = true;
			}
			else if (query)
			{
				ClassifyPolys(inst, entry.shape, query.get());
				++reclassified;
			}
		}

		size_t index = snapshot->hazards.size();
		uint64_t bit = HazardBit(index);
		snapshot->hazards.push_back(std::move(entry));

		for (const Instance::CachedPoly& p : inst.polys)
		{
			switch (p.kind)
			{
			case Instance::PolyKind::HardFull:
				snapshot->hardFull[p.ref] |= bit;
				break;
			case Instance::PolyKind::HardPartial:
				snapshot->hardPartial[p.ref] |= bit;
				[[fallthrough]];
			case Instance::PolyKind::Soft:
			{
				float& mult = snapshot->costMult[p.ref];
				mult = std::max({ mult, 1.f, p.mult });
				break;
			}
			}
		}
	}

	m_lastPolyCount = snapshot->hardFull.size() + snapshot->hardPartial.size() + snapshot->costMult.size();
	m_lastBuildMs = std::chrono::duration<double, std::milli>(clock::now() - start).count();
	m_snapshot = std::move(snapshot);

	SPDLOG_DEBUG("Hazard: snapshot v{} with {} hazards ({} re-queried), {} polys in {:.2f}ms",
		m_version, m_snapshot->hazards.size(), reclassified, m_lastPolyCount, m_lastBuildMs);
}

void HazardManager::ClassifyPolys(Instance& inst, const hazard::Shape& shape, dtNavMeshQuery* query)
{
	auto& settings = nav::GetSettings();
	const float hardR = inst.pathedHard;
	const float softR = inst.pathedSoft;

	inst.polys.clear();
	inst.polysValid = true;

	// the floor under the spawn, so tall or levitating hazards still affect the ground beneath them
	const float center[3] = { shape.center.x, inst.floorHeight, shape.center.y };
	const float extents[3] = { softR, settings.hazard_height_extent, softR };

	dtQueryFilter queryFilter; // all polygons
	PolyCollector collector;
	query->queryPolygons(center, extents, &queryFilter, &collector);

	std::vector<glm::vec2> polyVerts;
	for (const PolyCollector::Item& item : collector.items)
	{
		if (item.poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
			continue;

		polyVerts.clear();
		for (int v = 0; v < item.poly->vertCount; ++v)
		{
			const float* pv = &item.tile->verts[item.poly->verts[v] * 3];
			polyVerts.emplace_back(pv[0], pv[2]);
		}

		bool fullyInside = false;
		if (hazard::PolygonOverlapsShape(polyVerts, shape, hardR, &fullyInside))
		{
			if (fullyInside)
				inst.polys.push_back({ item.ref, Instance::PolyKind::HardFull, 1.f });
			else
				inst.polys.push_back({ item.ref, Instance::PolyKind::HardPartial, settings.hazard_boundary_cost_mult });
		}
		else if (softR > hardR && hazard::PolygonOverlapsShape(polyVerts, shape, softR, nullptr))
		{
			// graded: the closer to the hard radius, the more expensive
			float dist = hazard::DistancePointPolygon(shape.center, polyVerts);
			float t = std::clamp((softR - dist) / (softR - hardR), 0.f, 1.f);
			inst.polys.push_back({ item.ref, Instance::PolyKind::Soft, 1.f + settings.hazard_soft_cost_mult * t });
		}
	}
}

//----------------------------------------------------------------------------

void HazardManager::UpdateVisuals()
{
	auto& settings = nav::GetSettings();
	const float heightOffset = 0.5f;

	// in-world overlay (current positions, independent of snapshot hysteresis; only when something moved)
	if (m_overlay && m_overlayDirty)
	{
		m_overlayDirty = false;
		m_overlay->Reset();

		if (settings.hazard_show_overlay && (!m_instances.empty() || !m_rooms.empty()))
		{
			DebugDrawDX dd(m_overlay.get());
			std::vector<glm::vec2> outline;
			const float thickness = settings.hazard_overlay_thickness;

			// one pass for the shaded bands (quads), one for the edge lines on top. D3D draws lines a single
			// pixel wide whatever width is asked for, so the band is what makes a ring stand out.
			for (int pass = 0; pass < 2; ++pass)
			{
				const bool bands = pass == 0;
				if (bands && thickness <= 0.f)
					continue;

				dd.begin(bands ? DU_DRAW_QUADS : DU_DRAW_LINES, 2.0f);
				if (!bands)
					DrawRoom(dd);
				for (const Instance& inst : m_instances)
				{
					const HazardRule* rule = FindRule(inst.ruleId);
					if (!rule)
						continue;

					hazard::Shape shape;
					shape.center = { inst.eqPos.x, inst.eqPos.y };
					shape.facing = hazard::HeadingToRadians(inst.heading);
					shape.arcCenter = hazard::DegToRad(rule->arcCenterDeg);
					shape.arcHalfWidth = rule->IsFullCircle() ? hazard::kPi : hazard::DegToRad(rule->arcWidthDeg * 0.5f);
					const float y = inst.floorHeight + heightOffset;

					auto drawOutline = [&](float r, unsigned int color)
					{
						hazard::OutlinePoints(shape, r, 48, outline);
						for (size_t i = 1; i < outline.size(); ++i)
						{
							dd.vertex(outline[i - 1].x, y, outline[i - 1].y, color);
							dd.vertex(outline[i].x, y, outline[i].y, color);
						}
					};

					// both windings, so neither DX9 nor DX11 culls it whichever side you look from
					auto quad = [&](glm::vec2 a, glm::vec2 b, glm::vec2 c, glm::vec2 d, unsigned int color)
					{
						const float by = y - 0.05f; // just under the line, so the line stays crisp
						dd.vertex(a.x, by, a.y, color); dd.vertex(b.x, by, b.y, color);
						dd.vertex(c.x, by, c.y, color); dd.vertex(d.x, by, d.y, color);
						dd.vertex(d.x, by, d.y, color); dd.vertex(c.x, by, c.y, color);
						dd.vertex(b.x, by, b.y, color); dd.vertex(a.x, by, a.y, color);
					};

					// a band 'thickness' wide just inside the outline at radius r
					auto drawBand = [&](float r, unsigned int color)
					{
						if (r <= 0.1f)
							return;
						const float width = std::min(thickness, r);
						const float inner = (r - width) / r;
						hazard::OutlinePoints(shape, r, 48, outline);

						const bool full = shape.IsFullCircle();
						const size_t first = full ? 0 : 1;                  // arcs start and end at the center
						const size_t last = full ? outline.size() - 1 : outline.size() - 2;
						for (size_t i = first; i < last; ++i)
						{
							glm::vec2 a = outline[i], b = outline[i + 1];
							quad(a, b, shape.center + (b - shape.center) * inner, shape.center + (a - shape.center) * inner, color);
						}
						if (!full && last > first)
						{
							// the two straight sides of a wedge, shaded on the inside
							const glm::vec2 mid = outline[(first + last) / 2];
							for (glm::vec2 edge : { outline[first], outline[last] })
							{
								glm::vec2 dir = edge - shape.center;
								const float len = glm::length(dir);
								if (len < 0.01f)
									continue;
								dir /= len;
								glm::vec2 perp{ -dir.y, dir.x };
								if (glm::dot(perp, mid - shape.center) < 0.f)
									perp = -perp;
								quad(shape.center, edge, edge + perp * width, shape.center + perp * width, color);
							}
						}
					};

					auto draw = [&](float r, int red, int green, int blue, int lineAlpha, int bandAlpha)
					{
						if (bands)
							drawBand(r, DXColor(red, green, blue, bandAlpha));
						else
							drawOutline(r, DXColor(red, green, blue, lineAlpha));
					};

					if (rule->mode == HazardMode::Seek)
					{
						// green: stay within; pale green: not closer than
						draw(inst.hardRadius, 40, 220, 60, 255, 130);
						if (inst.softRadius > 0.1f)
							draw(inst.softRadius, 160, 255, 160, 160, 60);
					}
					else
					{
						draw(inst.hardRadius, 255, 40, 40, 255, 130);
						if (inst.softRadius > inst.hardRadius + 0.1f)
							draw(inst.softRadius, 255, 220, 0, 200, 60);
					}
				}
				dd.end();
			}
		}
	}

	// the active room's outline on the map (only when it changes)
	if (m_roomMapDirty)
	{
		m_roomMapDirty = false;
		m_roomMapLine.reset();

		auto active = std::find_if(m_rooms.begin(), m_rooms.end(),
			[&](const HazardRoom& r) { return mq::ci_equals(r.name, m_activeRoom); });
		if (settings.hazard_show_map && active != m_rooms.end() && active->corners.size() >= 2)
		{
			m_roomMapLine = std::make_unique<nav::MapLine>();
			m_roomMapLine->SetColor(0xff00c8ff);
			m_roomMapLine->SetLayer(settings.hazard_map_layer);
			for (const glm::vec3& c : active->corners)
				m_roomMapLine->AddPoint({ c.x, c.z, c.y }); // map lines take navmesh coordinates
			if (active->corners.size() >= 3)
				m_roomMapLine->AddPoint({ active->corners[0].x, active->corners[0].z, active->corners[0].y });
		}
	}

	// map circles (only when the snapshot changes, map lines are comparatively expensive)
	if (!settings.hazard_show_map || m_instances.empty())
	{
		m_mapCircles.clear();
		m_mapVersion = 0;
		return;
	}

	if (m_mapVersion == m_version)
		return;
	m_mapVersion = m_version;

	size_t needed = m_instances.size() * 2;
	while (m_mapCircles.size() < needed)
		m_mapCircles.push_back(std::make_unique<nav::MapCircle>());
	m_mapCircles.resize(needed);

	for (size_t i = 0; i < m_instances.size(); ++i)
	{
		const Instance& inst = m_instances[i];
		const HazardRule* rule = FindRule(inst.ruleId);
		const bool seek = rule && rule->mode == HazardMode::Seek;

		nav::MapCircle* hard = m_mapCircles[i * 2].get();
		hard->SetColor(seek ? 0xff28dc3c : 0xffff2828);
		hard->SetLayer(settings.hazard_map_layer);
		hard->SetCircle(inst.eqPos, inst.hardRadius);

		nav::MapCircle* soft = m_mapCircles[i * 2 + 1].get();
		bool drawSecond = seek ? inst.softRadius > 0.1f : inst.softRadius > inst.hardRadius + 0.1f;
		if (drawSecond)
		{
			soft->SetColor(seek ? 0xffa0ffa0 : 0xffffdc00);
			soft->SetLayer(settings.hazard_map_layer);
			soft->SetCircle(inst.eqPos, inst.softRadius);
		}
		else
		{
			soft->Clear();
		}
	}
}

//----------------------------------------------------------------------------

bool HazardManager::IsPlayerInsideHazard(std::string* hazardName) const
{
	auto snapshot = m_snapshot;
	if (!snapshot)
		return false;

	int index = snapshot->FindContaining(PlayerMeshPos(), nav::GetSettings().hazard_height_extent);
	if (index < 0)
		return false;

	if (hazardName)
		*hazardName = snapshot->hazards[index].name;
	return true;
}

float HazardManager::GetHazardDistance(const glm::vec3& eqPos) const
{
	auto snapshot = m_snapshot;
	if (!snapshot)
		return FLT_MAX;

	float best = FLT_MAX;
	glm::vec2 p{ eqPos.x, eqPos.y };
	for (const HazardEntry& h : snapshot->hazards)
	{
		if (h.mode != HazardMode::Avoid || std::fabs(eqPos.z - h.height) > nav::GetSettings().hazard_height_extent)
			continue;
		if (hazard::PointInShape(h.shape, p, h.hardRadius))
			return -1.f;
		best = std::min(best, hazard::DistanceToShape(h.shape, p, h.hardRadius));
	}
	return best;
}

//============================================================================
// rules

bool HazardManager::ParseReturn(std::string_view text, HazardReturn& out, std::string& error)
{
	// spaces and surrounding quotes (the command passes the rest of the line through as typed)
	while (!text.empty() && (text.front() == ' ' || text.front() == '"')) text.remove_prefix(1);
	while (!text.empty() && (text.back() == ' ' || text.back() == '"')) text.remove_suffix(1);

	HazardReturn ret;
	auto startsWith = [&](std::string_view prefix)
	{
		return text.size() >= prefix.size() && mq::ci_equals(text.substr(0, prefix.size()), prefix);
	};

	if (text.empty() || mq::ci_equals(text, "none") || mq::ci_equals(text, "off"))
	{
		out = ret;
		return true;
	}

	if (text.find('|') != std::string_view::npos)
	{
		error = "return= can't contain '|'";
		return false;
	}

	if (mq::ci_equals(text, "group"))
	{
		ret.type = HazardReturnType::Group;
	}
	else if (mq::ci_equals(text, "raid"))
	{
		ret.type = HazardReturnType::Raid;
	}
	else if (mq::ci_equals(text, "here"))
	{
		PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
		if (!me)
		{
			error = "return=here needs you to be in game";
			return false;
		}
		ret.type = HazardReturnType::Loc;
		ret.eqPos = { me->X, me->Y, me->FloorHeight };
		ret.hasZ = true;
	}
	else if (startsWith("wp:") || startsWith("waypoint:"))
	{
		ret.type = HazardReturnType::Waypoint;
		ret.name = std::string(text.substr(text.find(':') + 1));
	}
	else if (startsWith("spawn:"))
	{
		ret.type = HazardReturnType::Spawn;
		ret.name = std::string(text.substr(text.find(':') + 1));
	}
	else
	{
		// "y x [z]", the same order as /nav loc and /loc; spaces or commas
		std::string_view coords = startsWith("loc:") ? text.substr(4) : text;
		std::string normalized(coords);
		std::replace(normalized.begin(), normalized.end(), ',', ' ');

		std::vector<float> values;
		for (std::string_view part : mq::split_view(normalized, ' '))
		{
			if (part.empty())
				continue;
			float value = GetFloatFromString(part, FLT_MAX);
			if (value == FLT_MAX)
			{
				values.clear();
				break;
			}
			values.push_back(value);
		}

		if (values.size() != 2 && values.size() != 3)
		{
			error = fmt::format("bad return '{}' (here|group|raid|wp:<name>|spawn:<name>|\"<y> <x> [z]\"|none)", text);
			return false;
		}

		ret.type = HazardReturnType::Loc;
		ret.eqPos = { values[1], values[0], values.size() == 3 ? values[2] : 0.f };
		ret.hasZ = values.size() == 3;
	}

	if ((ret.type == HazardReturnType::Waypoint || ret.type == HazardReturnType::Spawn) && ret.name.empty())
	{
		error = fmt::format("return={} needs a name", ret.type == HazardReturnType::Waypoint ? "wp:" : "spawn:");
		return false;
	}

	out = ret;
	return true;
}

std::string HazardManager::ReturnToString(const HazardReturn& ret)
{
	switch (ret.type)
	{
	case HazardReturnType::None: return {};
	case HazardReturnType::Group: return "group";
	case HazardReturnType::Raid: return "raid";
	case HazardReturnType::Waypoint: return fmt::format("wp:{}", ret.name);
	case HazardReturnType::Spawn: return fmt::format("spawn:{}", ret.name);
	case HazardReturnType::Loc:
		return ret.hasZ
			? fmt::format("loc:{:.2f} {:.2f} {:.2f}", ret.eqPos.y, ret.eqPos.x, ret.eqPos.z)
			: fmt::format("loc:{:.2f} {:.2f}", ret.eqPos.y, ret.eqPos.x);
	}
	return {};
}

bool HazardManager::ParseRule(std::string_view args, HazardMode mode, HazardRule& out, std::string& error) const
{
	char line[MAX_STRING] = { 0 };
	strncpy_s(line, args.data(), std::min(args.size(), sizeof(line) - 1));
	char buffer[MAX_STRING] = { 0 };

	HazardRule rule;
	rule.mode = mode;

	GetArg(buffer, line, 1);
	rule.pattern = buffer;
	if (rule.pattern.empty())
	{
		error = "missing spawn name";
		return false;
	}
	if (rule.pattern.find('|') != std::string::npos)
	{
		error = "spawn name can't contain '|'";
		return false;
	}

	for (int idx = 2;; ++idx)
	{
		GetArg(buffer, line, idx);
		if (!buffer[0])
			break;

		std::string_view arg{ buffer };
		size_t eq = arg.find('=');
		std::string_view key = arg.substr(0, eq);
		std::string_view value = eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);

		if (mq::ci_equals(key, "type"))
		{
			if (mq::ci_equals(value, "ground"))
			{
				rule.groundItem = true;
				rule.spawnType = -1;
			}
			else if (!ParseSpawnType(value, rule.spawnType))
			{
				error = fmt::format("unknown type '{}'", value);
				return false;
			}
		}
		else if (mq::ci_equals(key, "hard") || mq::ci_equals(key, "radius"))
		{
			if (!ParseRadius(value, rule.hard)) { error = fmt::format("bad radius '{}'", value); return false; }
		}
		else if (mq::ci_equals(key, "soft"))
		{
			if (!ParseRadius(value, rule.soft)) { error = fmt::format("bad radius '{}'", value); return false; }
		}
		else if (mq::ci_equals(key, "arc"))
		{
			if (!ParseArc(value, rule.arcCenterDeg, rule.arcWidthDeg))
			{
				error = fmt::format("bad arc '{}' (front|back|left|right|<centerDeg>,<widthDeg>)", value);
				return false;
			}
		}
		else if (mq::ci_equals(key, "inside") && mode == HazardMode::Avoid)
		{
			if (mq::ci_equals(value, "flee")) rule.inside = HazardInsideAction::Flee;
			else if (mq::ci_equals(value, "hold")) rule.inside = HazardInsideAction::Hold;
			else { error = fmt::format("bad inside '{}' (flee|hold)", value); return false; }
		}
		else if (mq::ci_equals(key, "return"))
		{
			if (mode != HazardMode::Avoid)
			{
				error = "return= only applies to avoid rules";
				return false;
			}
			if (!ParseReturn(value, rule.returnTo, error))
				return false;
		}
		else if (mq::ci_equals(key, "sticky"))
		{
			if (!ParseBool(value, rule.sticky)) { error = fmt::format("bad sticky '{}'", value); return false; }
		}
		else if (mq::ci_equals(key, "race"))
		{
			if (!IsNumber(std::string(value).c_str()) || GetIntFromString(value, -1) < 0)
			{
				error = fmt::format("bad race '{}' (a race id, e.g. from ${{Spawn[...].Race.ID}} or /nav avoid list)", value);
				return false;
			}
			rule.race = GetIntFromString(value, -1);
		}
		else if (mq::ci_equals(key, "where"))
		{
			if (rule.groundItem)
			{
				error = "where= only applies to spawns, not type=ground";
				return false;
			}
			if (!ParseWhere(value, rule, error))
				return false;
		}
		else if (mq::ci_equals(key, "priority") || mq::ci_equals(key, "prio"))
		{
			if (!ParsePriority(value, rule.priority))
			{
				error = fmt::format("bad priority '{}' (a number from 1 up, inf, or default)", value);
				return false;
			}
		}
		else if (mq::ci_equals(key, "despawn"))
		{
			if (mode != HazardMode::Avoid)
			{
				error = "despawn= only applies to avoid rules (a seek move always stops when its zone is gone)";
				return false;
			}
			if (!ParseDespawn(value, rule.despawnStop))
			{
				error = fmt::format("bad despawn '{}' (stop, walk or default)", value);
				return false;
			}
		}
		else
		{
			error = fmt::format("unknown option '{}'", arg);
			return false;
		}
	}

	out = rule;
	return true;
}

bool HazardManager::ParsePriority(std::string_view text, float& out)
{
	if (mq::ci_equals(text, "inf") || mq::ci_equals(text, "infinite") || mq::ci_equals(text, "infinity")
		|| mq::ci_equals(text, "never") || mq::ci_equals(text, "max"))
	{
		out = kHazardPriorityInfinite;
		return true;
	}
	if (mq::ci_equals(text, "default"))
	{
		out = kHazardPriorityDefault;
		return true;
	}
	if (text.empty() || !IsNumber(std::string(text).c_str()))
		return false;

	float value = GetFloatFromString(text, 0.f);
	if (!(value >= 1.f) || std::isinf(value))
		return false;
	out = value;
	return true;
}

std::string HazardManager::PriorityToString(float priority)
{
	if (priority == kHazardPriorityDefault)
		return "default";
	if (std::isinf(priority))
		return "inf";
	return fmt::format("{:g}", priority);
}

bool HazardManager::ParseDespawn(std::string_view text, std::optional<bool>& out)
{
	if (mq::ci_equals(text, "stop"))
		out = true;
	else if (mq::ci_equals(text, "walk") || mq::ci_equals(text, "continue") || mq::ci_equals(text, "finish"))
		out = false;
	else if (mq::ci_equals(text, "default") || text.empty())
		out.reset();
	else
		return false;
	return true;
}

const char* HazardManager::DespawnToString(const std::optional<bool>& stop)
{
	return !stop ? "default" : *stop ? "stop" : "walk";
}

bool HazardManager::SetRuleDespawnStop(int id, std::optional<bool> stop)
{
	for (HazardRule& rule : m_rules)
	{
		if (rule.id == id)
		{
			rule.despawnStop = stop;
			if (!rule.transient)
				SaveRules();
			return true;
		}
	}
	return false;
}

bool HazardManager::SetRulePriority(int id, float priority)
{
	for (HazardRule& rule : m_rules)
	{
		if (rule.id == id)
		{
			rule.priority = priority;
			m_dirty = true;   // snapshot entries carry the priority
			if (!rule.transient)
				SaveRules();
			return true;
		}
	}
	return false;
}

int HazardManager::FindSameRule(const HazardRule& rule) const
{
	for (const HazardRule& existing : m_rules)
	{
		if (!existing.transient
			&& existing.ConfiguredMode() == rule.mode
			&& mq::ci_equals(existing.pattern, rule.pattern)
			&& existing.groundItem == rule.groundItem
			&& existing.spawnType == rule.spawnType
			&& existing.race == rule.race
			&& mq::ci_equals(existing.where, rule.where))
		{
			return existing.id;
		}
	}
	return 0;
}

bool HazardManager::ReplaceRule(int id, const HazardRule& rule)
{
	auto it = std::find_if(m_rules.begin(), m_rules.end(), [id](const HazardRule& r) { return r.id == id; });
	if (it == m_rules.end())
		return false;

	HazardRule replacement = rule;
	replacement.id = id;
	*it = replacement;

	// radii, arcs and priority may all have changed: track its spawns from scratch
	m_reverts.erase(std::remove_if(m_reverts.begin(), m_reverts.end(),
		[id](const RuleRevert& r) { return r.ruleId == id; }), m_reverts.end());
	m_instances.erase(std::remove_if(m_instances.begin(), m_instances.end(),
		[id](const Instance& inst) { return inst.ruleId == id; }), m_instances.end());
	m_rescanRequested = true;
	m_dirty = true;
	m_overlayDirty = true;
	m_mapVersion = 0;

	if (!replacement.transient)
		SaveRules();
	return true;
}

int HazardManager::AddRule(HazardRule rule)
{
	rule.id = m_nextRuleId++;
	m_rules.push_back(rule);
	m_rescanRequested = true;

	if (!rule.transient)
		SaveRules();

	return rule.id;
}

bool HazardManager::RemoveRule(int id)
{
	auto it = std::find_if(m_rules.begin(), m_rules.end(), [id](const HazardRule& r) { return r.id == id; });
	if (it == m_rules.end())
		return false;

	bool persisted = !it->transient;
	m_rules.erase(it);
	m_reverts.erase(std::remove_if(m_reverts.begin(), m_reverts.end(),
		[id](const RuleRevert& r) { return r.ruleId == id; }), m_reverts.end());
	m_instances.erase(std::remove_if(m_instances.begin(), m_instances.end(),
		[id](const Instance& inst) { return inst.ruleId == id; }), m_instances.end());
	m_dirty = true;
	m_overlayDirty = true;

	if (persisted)
		SaveRules();
	return true;
}

int HazardManager::RemoveRulesByPattern(std::string_view pattern, const HazardMode* mode)
{
	std::vector<int> ids;
	for (const HazardRule& rule : m_rules)
	{
		if (mq::ci_equals(rule.pattern, pattern) && (!mode || rule.ConfiguredMode() == *mode))
			ids.push_back(rule.id);
	}
	for (int id : ids)
		RemoveRule(id);
	return static_cast<int>(ids.size());
}

void HazardManager::ClearRules(bool transientOnly, const HazardMode* mode)
{
	if (transientOnly || mode)
	{
		std::vector<int> ids;
		for (const HazardRule& rule : m_rules)
		{
			if ((!transientOnly || (rule.transient && !rule.lure)) && (!mode || rule.ConfiguredMode() == *mode))
				ids.push_back(rule.id);
		}
		for (int id : ids)
			RemoveRule(id);
		return;
	}

	m_rules.clear();
	m_instances.clear();
	m_reverts.clear();
	m_dirty = true;
	m_overlayDirty = true;
	SaveRules();
}

bool HazardManager::SetRuleEnabled(int id, bool enabled)
{
	for (HazardRule& rule : m_rules)
	{
		if (rule.id == id)
		{
			rule.enabled = enabled;
			m_rescanRequested = true;
			m_dirty = true;

			// the user's choice is the new base: no trigger override, and a timed trigger reverts to this
			rule.savedEnabled.reset();
			for (RuleRevert& revert : m_reverts)
			{
				if (revert.ruleId == id && revert.enabled)
					revert.enabled = enabled;
			}

			if (!rule.transient)
				SaveRules();
			return true;
		}
	}
	return false;
}

bool HazardManager::SetRuleMode(int id, HazardMode mode)
{
	for (HazardRule& rule : m_rules)
	{
		if (rule.id == id)
		{
			if (rule.mode == mode)
				return true;

			rule.mode = mode;

			// radii and polygon classification depend on the mode
			for (Instance& inst : m_instances)
			{
				if (inst.ruleId == id)
					inst.polysValid = false;
			}
			m_rescanRequested = true;
			m_dirty = true;
			m_overlayDirty = true;
			m_mapVersion = 0;
			return true;
		}
	}
	return false;
}

bool HazardManager::SetRuleReturn(int id, const HazardReturn& ret)
{
	for (HazardRule& rule : m_rules)
	{
		if (rule.id == id)
		{
			// only the mover reads it, when it plans the next escape: nothing to rebuild
			rule.returnTo = ret;
			if (!rule.transient)
				SaveRules();
			return true;
		}
	}
	return false;
}

std::string HazardManager::DescribeRule(const HazardRule& rule) const
{
	std::string text = fmt::format("{} \"{}\"", rule.mode == HazardMode::Seek ? "seek" : "avoid", rule.pattern);
	if (rule.groundItem)
		text += " type=ground";
	else if (rule.spawnType != -1)
		text += fmt::format(" type={}", SpawnTypeToString(rule.spawnType));
	if (rule.race >= 0)
		text += fmt::format(" race={}", rule.race);
	if (!rule.where.empty())
		text += rule.where.find(' ') != std::string::npos ? fmt::format(" where=\"{}\"", rule.where) : fmt::format(" where={}", rule.where);
	if (rule.mode == HazardMode::Seek)
		text += fmt::format(" radius={} soft={}", RadiusToString(rule.hard), RadiusToString(rule.soft));
	else
		text += fmt::format(" hard={} soft={}", RadiusToString(rule.hard), RadiusToString(rule.soft));
	if (!rule.IsFullCircle())
		text += fmt::format(" arc={:g},{:g}", rule.arcCenterDeg, rule.arcWidthDeg);
	if (rule.inside == HazardInsideAction::Hold)
		text += " inside=hold";
	if (rule.returnTo.IsSet())
	{
		std::string ret = ReturnToString(rule.returnTo);
		text += ret.find(' ') != std::string::npos ? fmt::format(" return=\"{}\"", ret) : fmt::format(" return={}", ret);
	}
	if (rule.priority != kHazardPriorityDefault)
		text += fmt::format(" priority={}", PriorityToString(rule.priority));
	if (rule.despawnStop)
		text += fmt::format(" despawn={}", DespawnToString(rule.despawnStop));
	if (!rule.sticky)
		text += " sticky=off";
	return text;
}

//----------------------------------------------------------------------------
// lure

bool HazardManager::ParseLure(std::string_view args, HazardLureSpec& out, std::string& error) const
{
	char line[MAX_STRING] = { 0 };
	strncpy_s(line, args.data(), std::min(args.size(), sizeof(line) - 1));
	char buffer[MAX_STRING] = { 0 };

	HazardLureSpec spec;

	GetArg(buffer, line, 1);
	spec.mob = buffer;

	// "<mob>" into "<aura>"; the "into" is optional
	int idx = 2;
	GetArg(buffer, line, idx++);
	if (mq::ci_equals(buffer, "into"))
		GetArg(buffer, line, idx++);
	spec.aura = buffer;

	if (spec.mob.empty() || spec.aura.empty() || spec.aura.find('=') != std::string::npos)
	{
		error = "expected \"<mob>\" into \"<aura>\"";
		return false;
	}
	if (spec.mob.find('|') != std::string::npos || spec.aura.find('|') != std::string::npos)
	{
		error = "names can't contain '|'";
		return false;
	}

	for (;; ++idx)
	{
		GetArg(buffer, line, idx);
		if (!buffer[0])
			break;

		std::string_view arg{ buffer };
		size_t eq = arg.find('=');
		std::string_view key = arg.substr(0, eq);
		std::string_view value = eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);

		auto number = [&](float& target, float minValue, float maxValue) -> bool
		{
			float v = GetFloatFromString(value, -1.f);
			if (v < minValue || v > maxValue)
			{
				error = fmt::format("bad {} '{}' ({:g} to {:g})", key, value, minValue, maxValue);
				return false;
			}
			target = v;
			return true;
		};

		if (mq::ci_equals(key, "keep")) { if (!number(spec.keep, 1.f, 500.f)) return false; }
		else if (mq::ci_equals(key, "avoid") || mq::ci_equals(key, "hard")) { if (!number(spec.avoid, 1.f, 500.f)) return false; }
		else if (mq::ci_equals(key, "trap")) { if (!number(spec.trap, 0.5f, 500.f)) return false; }
		else if (mq::ci_equals(key, "wait")) { if (!number(spec.waitSeconds, 0.f, 600.f)) return false; }
		else if (mq::ci_equals(key, "timeout")) { if (!number(spec.timeoutSeconds, 1.f, 600.f)) return false; }
		else if (mq::ci_equals(key, "hold"))
		{
			spec.hold = true;
			spec.holdSeconds = 0.f;
			if (!value.empty() && !number(spec.holdSeconds, 0.f, kMaxTriggerSeconds))
				return false;
		}
		else if (mq::ci_equals(key, "edge")) { if (!number(spec.edge, 0.f, 50.f)) return false; }
		else if (mq::ci_equals(key, "return"))
		{
			if (!ParseReturn(value, spec.returnTo, error))
				return false;
		}
		else
		{
			error = fmt::format("unknown option '{}' (keep=, avoid=, trap=, wait=, timeout=, hold[=], edge=, return=)", arg);
			return false;
		}
	}

	out = spec;
	return true;
}

std::string HazardManager::DescribeLure(const HazardLureSpec& spec) const
{
	std::string text = fmt::format("\"{}\" into \"{}\" keep={:g}", spec.mob, spec.aura, spec.keep);
	if (spec.avoid > 0.f)
		text += fmt::format(" avoid={:g}", spec.avoid);
	if (spec.trap > 0.f)
		text += fmt::format(" trap={:g}", spec.trap);
	text += fmt::format(" wait={:g} timeout={:g}", spec.waitSeconds, spec.timeoutSeconds);
	if (spec.hold)
	{
		text += spec.holdSeconds > 0.f ? fmt::format(" hold={:g}", spec.holdSeconds) : std::string(" hold");
		text += fmt::format(" edge={:g}", spec.edge);
	}
	if (spec.returnTo.IsSet())
	{
		std::string ret = ReturnToString(spec.returnTo);
		text += ret.find(' ') != std::string::npos ? fmt::format(" return=\"{}\"", ret) : fmt::format(" return={}", ret);
	}
	return text;
}

bool HazardManager::ParseLureStop(std::string_view args, float& afterSeconds, std::string& error)
{
	char line[MAX_STRING] = { 0 };
	strncpy_s(line, args.data(), std::min(args.size(), sizeof(line) - 1));
	char buffer[MAX_STRING] = { 0 };

	GetArg(buffer, line, 1);
	if (!mq::ci_equals(buffer, "stop"))
		return false;

	afterSeconds = 0.f;
	for (int idx = 2;; ++idx)
	{
		GetArg(buffer, line, idx);
		if (!buffer[0])
			break;

		std::string_view arg{ buffer };
		if (mq::ci_starts_with(arg, "after="))
		{
			std::string_view value = arg.substr(6);
			float v = GetFloatFromString(value, -1.f);
			if (v < 0.f || v > kMaxTriggerSeconds)
			{
				error = fmt::format("bad after '{}' (0 to {:g} seconds)", value, kMaxTriggerSeconds);
				return true;
			}
			afterSeconds = v;
		}
		else
		{
			error = fmt::format("unknown option '{}' (stop [after=<seconds>])", arg);
			return true;
		}
	}
	error.clear();
	return true;
}

//----------------------------------------------------------------------------
// triggers

namespace {

const char* TriggerActionName(HazardTriggerAction action)
{
	switch (action)
	{
	case HazardTriggerAction::Seek: return "seek";
	case HazardTriggerAction::Avoid: return "avoid";
	case HazardTriggerAction::Enable: return "enable";
	case HazardTriggerAction::Disable: return "disable";
	case HazardTriggerAction::Lure: return "lure";
	}
	return "?";
}

bool ParseTriggerAction(std::string_view text, HazardTriggerAction& out)
{
	if (mq::ci_equals(text, "seek")) { out = HazardTriggerAction::Seek; return true; }
	if (mq::ci_equals(text, "avoid")) { out = HazardTriggerAction::Avoid; return true; }
	if (mq::ci_equals(text, "enable") || mq::ci_equals(text, "on")) { out = HazardTriggerAction::Enable; return true; }
	if (mq::ci_equals(text, "disable") || mq::ci_equals(text, "off")) { out = HazardTriggerAction::Disable; return true; }
	if (mq::ci_equals(text, "lure")) { out = HazardTriggerAction::Lure; return true; }
	return false;
}

constexpr std::string_view kMeToken = "{me}";

// your name as it appears in chat (emotes address you by it)
std::string MyChatName()
{
	PlayerClient* me = pLocalPlayer;
	return me ? std::string(me->DisplayedName) : std::string();
}

bool ParseModeName(std::string_view text, HazardMode& out)
{
	if (mq::ci_equals(text, "avoid")) { out = HazardMode::Avoid; return true; }
	if (mq::ci_equals(text, "seek")) { out = HazardMode::Seek; return true; }
	return false;
}

// Is this a line a player said (say/shout/tell/group/raid/guild/ooc/auction/channel/emote)? Those
// mustn't fire triggers by default, or anyone could walk the character into a hazard by typing the text.
bool IsPlayerChatLine(std::string_view line)
{
	// your own chat ("You say, ...", "You tell ...") - but not "You feel the ground tremble", which
	// is how many encounter emotes address you
	static constexpr std::string_view ownChat[] = {
		"You say,", "You say out of character,", "You shout,", "You auction,", "You tell ", "You told ",
	};
	for (std::string_view prefix : ownChat)
	{
		if (mq::ci_starts_with(line, prefix))
			return true;
	}
	if (mq::ci_starts_with(line, "You "))
		return false;

	size_t space = line.find(' ');
	if (space == std::string_view::npos || space == 0)
		return false;

	// player names are one word; NPC names usually aren't, and an NPC found by its first word is allowed
	std::string speaker{ line.substr(0, space) };
	if (speaker.back() == ',')
		speaker.pop_back();
	if (PlayerClient* pSpawn = GetSpawnByName(speaker.c_str()))
		return pSpawn->Type == SPAWN_PLAYER;

	// speaker isn't in the zone: only cross-zone player channels are a problem
	std::string_view rest = line.substr(space);
	static constexpr std::string_view playerChannels[] = {
		" tells you,", " tells the group,", " tells the raid,", " tells the guild,", " tells the fellowship,",
		" says out of character,", " auctions,",
	};
	for (std::string_view channel : playerChannels)
	{
		if (mq::ci_starts_with(rest, channel))
			return true;
	}

	// "Name tells General:1, '...'"
	if (mq::ci_starts_with(rest, " tells "))
	{
		size_t colon = rest.find(':');
		size_t comma = rest.find(',');
		if (colon != std::string_view::npos && comma != std::string_view::npos && colon < comma)
			return true;
	}
	return false;
}

} // namespace

bool HazardTrigger::UsesMe() const
{
	return mq::ci_find_substr(text, kMeToken) != -1;
}

// Split the text at #*# once: "#*#feel the pull#*#" -> segments "feel the pull", not anchored. {me} is
// replaced with your name (until we know it, it stays as is and matches nothing real).
void HazardTrigger::Compile(std::string_view myName)
{
	constexpr std::string_view wildcard = "#*#";
	std::string expanded = text;
	if (!myName.empty())
	{
		for (int pos; (pos = mq::ci_find_substr(expanded, kMeToken)) != -1;)
			expanded.replace(pos, kMeToken.size(), myName);
	}
	compiledFor = std::string(myName);
	std::string_view pattern = expanded;

	segments.clear();
	hasWildcard = pattern.find(wildcard) != std::string_view::npos;
	if (!hasWildcard)
	{
		segments.emplace_back(pattern);
		anchoredStart = anchoredEnd = false;
		return;
	}

	std::vector<std::string_view> parts;
	size_t start = 0;
	for (size_t pos; (pos = pattern.find(wildcard, start)) != std::string_view::npos; start = pos + wildcard.size())
		parts.push_back(pattern.substr(start, pos - start));
	parts.push_back(pattern.substr(start));

	anchoredStart = !parts.front().empty();
	anchoredEnd = !parts.back().empty();
	for (std::string_view part : parts)
	{
		if (!part.empty())
			segments.emplace_back(part);
	}
}

// Case-insensitive. Without #*#, the text only has to appear somewhere in the line.
bool HazardTrigger::Matches(std::string_view line) const
{
	if (segments.empty())
		return false;

	if (!hasWildcard)
		return mq::ci_find_substr(line, segments.front()) != -1;

	size_t cursor = 0;
	const size_t last = segments.size() - 1;
	for (size_t i = 0; i < segments.size(); ++i)
	{
		std::string_view part = segments[i];

		if (i == 0 && anchoredStart)
		{
			if (!mq::ci_starts_with(line, part))
				return false;
			cursor = part.size();
			continue;
		}

		if (i == last && anchoredEnd)
		{
			return line.size() >= cursor + part.size()
				&& mq::ci_equals(line.substr(line.size() - part.size()), part);
		}

		int found = mq::ci_find_substr(line.substr(cursor), part);
		if (found == -1)
			return false;
		cursor += found + part.size();
	}
	return true;
}

bool HazardTrigger::Targets(const HazardRule& rule) const
{
	return mq::ci_equals(rule.pattern, target) && (!onlyMode || rule.ConfiguredMode() == *onlyMode);
}

bool HazardManager::ParseTrigger(std::string_view args, HazardTrigger& out, std::string& error) const
{
	char line[MAX_STRING] = { 0 };
	strncpy_s(line, args.data(), std::min(args.size(), sizeof(line) - 1));
	char buffer[MAX_STRING] = { 0 };

	HazardTrigger trigger;

	GetArg(buffer, line, 1);
	trigger.text = buffer;
	if (trigger.text.empty())
	{
		error = "missing chat text";
		return false;
	}
	if (trigger.text.find('|') != std::string::npos)
	{
		error = "chat text can't contain '|'";
		return false;
	}
	{
		std::string literal = trigger.text;
		for (size_t pos; (pos = literal.find("#*#")) != std::string::npos;)
			literal.erase(pos, 3);
		if (literal.find_first_not_of(' ') == std::string::npos)
		{
			error = "chat text needs some text besides #*# (it would match every line)";
			return false;
		}
	}

	GetArg(buffer, line, 2);
	if (!ParseTriggerAction(buffer, trigger.action))
	{
		error = fmt::format("unknown action '{}' (seek|avoid|enable|disable|lure)", buffer);
		return false;
	}

	// lure: the rest of the line is the lure, checked now and parsed again when the trigger fires
	// (so return=here means where you stand then)
	if (trigger.action == HazardTriggerAction::Lure)
	{
		std::string spec = GetNextArg(line, 2);
		mq::trim(spec);
		if (spec.find('|') != std::string::npos)
		{
			error = "the lure can't contain '|'";
			return false;
		}
		float after = 0.f;
		HazardLureSpec lure;
		if (ParseLureStop(spec, after, error))
		{
			if (!error.empty())
				return false;
		}
		else if (!ParseLure(spec, lure, error))
		{
			return false;
		}

		trigger.target = spec;
		trigger.Compile(MyChatName());
		out = trigger;
		return true;
	}

	GetArg(buffer, line, 3);
	trigger.target = buffer;
	if (trigger.target.empty() || trigger.target.find('|') != std::string::npos)
	{
		error = "missing rule id or name";
		return false;
	}

	// ids are renumbered when rules are removed and the zone reloads: store the rule's name and mode
	const bool byId = IsNumber(buffer) && FindRule(GetIntFromString(buffer, 0)) != nullptr;
	if (byId)
	{
		const HazardRule* rule = FindRule(GetIntFromString(buffer, 0));
		if (rule->pattern.find('|') != std::string::npos)
		{
			error = "that rule's name can't be used in a trigger";
			return false;
		}
		trigger.target = rule->pattern;
		trigger.onlyMode = rule->ConfiguredMode();
	}

	for (int idx = 4;; ++idx)
	{
		GetArg(buffer, line, idx);
		if (!buffer[0])
			break;

		std::string_view arg{ buffer };
		if (mq::ci_starts_with(arg, "for="))
		{
			trigger.seconds = GetFloatFromString(arg.substr(4), -1.f);
			if (trigger.seconds <= 0.f || trigger.seconds > kMaxTriggerSeconds)
			{
				error = fmt::format("bad duration '{}' (1 to {:g} seconds)", arg, kMaxTriggerSeconds);
				return false;
			}
		}
		else if (mq::ci_starts_with(arg, "only="))
		{
			HazardMode only;
			if (!ParseModeName(arg.substr(5), only))
			{
				error = fmt::format("bad option '{}' (only=avoid|seek)", arg);
				return false;
			}
			if (byId && *trigger.onlyMode != only)
			{
				error = "only= doesn't match the mode of that rule";
				return false;
			}
			trigger.onlyMode = only;
		}
		else
		{
			error = fmt::format("unknown option '{}'", arg);
			return false;
		}
	}

	trigger.Compile(MyChatName());
	out = trigger;
	return true;
}

int HazardManager::AddTrigger(HazardTrigger trigger)
{
	trigger.id = m_nextTriggerId++;
	m_triggers.push_back(trigger);
	SaveRules();
	return trigger.id;
}

bool HazardManager::RemoveTrigger(int id)
{
	auto it = std::find_if(m_triggers.begin(), m_triggers.end(), [id](const HazardTrigger& t) { return t.id == id; });
	if (it == m_triggers.end())
		return false;

	m_triggers.erase(it);
	SaveRules();
	return true;
}

void HazardManager::ClearTriggers()
{
	m_triggers.clear();
	SaveRules();
}

std::string HazardManager::DescribeTrigger(const HazardTrigger& trigger) const
{
	if (trigger.action == HazardTriggerAction::Lure)
		return fmt::format("\"{}\" lure {}", trigger.text, trigger.target);

	std::string text = fmt::format("\"{}\" {} \"{}\"", trigger.text, TriggerActionName(trigger.action), trigger.target);
	if (trigger.onlyMode)
		text += trigger.onlyMode == HazardMode::Seek ? " only=seek" : " only=avoid";
	if (trigger.seconds > 0.f)
		text += fmt::format(" for={:g}", trigger.seconds);
	return text;
}

int HazardManager::OnIncomingChat(std::string_view line, bool isTest)
{
	if (m_measure.active && !isTest && !line.empty())
		MeasureChat(line);

	if (m_triggers.empty() || line.empty())
		return 0;

	bool checkedSpeaker = false;
	int fired = 0;
	std::string myName;
	for (HazardTrigger& trigger : m_triggers)
	{
		// {me}: compiled for the current character's name (loaded before we knew it, or you switched)
		if (trigger.UsesMe())
		{
			if (myName.empty())
				myName = MyChatName();
			if (!myName.empty() && trigger.compiledFor != myName)
				trigger.Compile(myName);
		}

		if (!trigger.Matches(line))
			continue;

		// only look up the speaker once something matched; most lines match nothing
		if (!checkedSpeaker)
		{
			checkedSpeaker = true;
			if (!isTest && !nav::GetSettings().hazard_trigger_from_players && IsPlayerChatLine(line))
			{
				SPDLOG_DEBUG("Hazard trigger ignored, line is from a player: {}", line);
				return 0;
			}
		}

		FireTrigger(trigger);
		++fired;
	}
	return fired;
}

void HazardManager::ApplyRuleOverride(HazardRule& rule, std::optional<HazardMode> mode, std::optional<bool> enabled)
{
	// remember what the user configured, so saving the zone keeps it and we can put it back
	if (mode && !rule.savedMode)
		rule.savedMode = rule.mode;
	if (enabled && !rule.savedEnabled)
		rule.savedEnabled = rule.enabled;

	if (mode)
		SetRuleMode(rule.id, *mode);

	if (enabled && rule.enabled != *enabled)
	{
		rule.enabled = *enabled;
		m_rescanRequested = true;
		m_dirty = true;
		m_overlayDirty = true;
	}

	// back to what was configured: no override left
	if (rule.savedMode && *rule.savedMode == rule.mode)
		rule.savedMode.reset();
	if (rule.savedEnabled && *rule.savedEnabled == rule.enabled)
		rule.savedEnabled.reset();
}

void HazardManager::FireTrigger(const HazardTrigger& trigger)
{
	if (trigger.action == HazardTriggerAction::Lure)
	{
		HazardLureSpec lure;
		std::string error;
		float after = 0.f;
		if (ParseLureStop(trigger.target, after, error))
		{
			if (!error.empty())
			{
				SPDLOG_ERROR("Hazard trigger {}: bad lure stop ({})", trigger.id, error);
				return;
			}
			if (!m_mover->IsLureActive())
				return;
			SPDLOG_INFO("Hazard trigger {}: lure {}", trigger.id, trigger.target);
			StopLure(after, after > 0.f ? "the stop timer ran out" : "a trigger stopped it");
			return;
		}
		if (!ParseLure(trigger.target, lure, error))
		{
			SPDLOG_ERROR("Hazard trigger {}: bad lure ({})", trigger.id, error);
			return;
		}
		SPDLOG_INFO("Hazard trigger {}: lure {}", trigger.id, DescribeLure(lure));
		StartLure(lure);
		return;
	}

	std::optional<HazardMode> mode;
	std::optional<bool> enabled;
	switch (trigger.action)
	{
	case HazardTriggerAction::Seek: mode = HazardMode::Seek; enabled = true; break;
	case HazardTriggerAction::Avoid: mode = HazardMode::Avoid; enabled = true; break;
	case HazardTriggerAction::Enable: enabled = true; break;
	case HazardTriggerAction::Disable: enabled = false; break;
	}

	int changed = 0;

	for (HazardRule& rule : m_rules)
	{
		if (!trigger.Targets(rule))
			continue;

		auto revert = std::find_if(m_reverts.begin(), m_reverts.end(),
			[&](const RuleRevert& r) { return r.ruleId == rule.id; });

		if (trigger.seconds > 0.f)
		{
			// timed: remember each value from before its first change; the later deadline wins
			auto at = clock::now() + std::chrono::milliseconds(static_cast<int64_t>(
				std::min(trigger.seconds, kMaxTriggerSeconds) * 1000.f));
			if (revert == m_reverts.end())
			{
				m_reverts.push_back({ rule.id, std::nullopt, std::nullopt, at });
				revert = std::prev(m_reverts.end());
			}
			else
			{
				revert->at = std::max(revert->at, at);
			}

			if (mode && !revert->mode)
				revert->mode = rule.mode;
			if (enabled && !revert->enabled)
				revert->enabled = rule.enabled;
		}
		else if (revert != m_reverts.end())
		{
			// a permanent change only cancels the revert of what it changes
			if (mode)
				revert->mode.reset();
			if (enabled)
				revert->enabled.reset();
			if (!revert->mode && !revert->enabled)
				m_reverts.erase(revert);
		}

		ApplyRuleOverride(rule, mode, enabled);
		++changed;
	}

	if (changed)
	{
		SPDLOG_INFO("Hazard trigger {}: {} \"{}\"{}", trigger.id, TriggerActionName(trigger.action), trigger.target,
			trigger.seconds > 0.f ? fmt::format(" for {:g}s", trigger.seconds) : "");
	}
	else
	{
		SPDLOG_WARN("Hazard trigger {} fired, but no rule matches \"{}\"", trigger.id, trigger.target);
	}
}

void HazardManager::ProcessReverts()
{
	if (m_reverts.empty())
		return;

	clock::time_point now = clock::now();
	for (auto it = m_reverts.begin(); it != m_reverts.end();)
	{
		if (now < it->at)
		{
			++it;
			continue;
		}

		RuleRevert revert = *it;
		it = m_reverts.erase(it);

		for (HazardRule& rule : m_rules)
		{
			if (rule.id == revert.ruleId)
			{
				ApplyRuleOverride(rule, revert.mode, revert.enabled);
				SPDLOG_INFO("Hazard trigger timed out: rule {} is back to {}{}", rule.id,
					rule.mode == HazardMode::Seek ? "seek" : "avoid", rule.enabled ? "" : " (disabled)");
				break;
			}
		}
	}
}

void HazardManager::PrintTriggers() const
{
	if (m_triggers.empty())
	{
		WriteChatf(PLUGIN_MSG "No hazard triggers for \ag%s\ax.", GetShortZone(m_zoneId));
		return;
	}

	WriteChatf(PLUGIN_MSG "Hazard triggers for \ag%s\ax:", GetShortZone(m_zoneId));
	for (const HazardTrigger& trigger : m_triggers)
		WriteChatf(PLUGIN_MSG "  \at%d\ax: %s", trigger.id, DescribeTrigger(trigger).c_str());
}

//----------------------------------------------------------------------------
// persistence: [Hazards:<shortzone>] RuleN=mode|pattern|type|hard|soft|arcCenter|arcWidth|inside|sticky|enabled
//                                    TriggerN=action|target|seconds|text

std::string HazardManager::SerializeTrigger(const HazardTrigger& trigger) const
{
	const char* only = !trigger.onlyMode ? "any" : trigger.onlyMode == HazardMode::Seek ? "seek" : "avoid";
	return fmt::format("{}|{}|{:g}|{}|{}", TriggerActionName(trigger.action), trigger.target, trigger.seconds,
		only, trigger.text);
}

// action|target|seconds|only|text
bool HazardManager::DeserializeTrigger(std::string_view data, HazardTrigger& out) const
{
	std::vector<std::string_view> parts = mq::split_view(data, '|');
	if (parts.size() != 5)
		return false;

	HazardTrigger trigger;
	if (!ParseTriggerAction(parts[0], trigger.action))
		return false;
	trigger.target = std::string(parts[1]);
	trigger.seconds = std::clamp(GetFloatFromString(parts[2], 0.f), 0.f, kMaxTriggerSeconds);

	HazardMode only;
	if (ParseModeName(parts[3], only))
		trigger.onlyMode = only;
	else if (!mq::ci_equals(parts[3], "any"))
		return false;

	trigger.text = std::string(parts[4]);
	if (trigger.target.empty() || trigger.text.empty())
		return false;

	trigger.Compile(MyChatName());
	out = trigger;
	return true;
}

std::string HazardManager::SerializeRule(const HazardRule& rule) const
{
	// a trigger's temporary change isn't saved: write what the user configured
	const HazardMode mode = rule.savedMode.value_or(rule.mode);
	const bool enabled = rule.savedEnabled.value_or(rule.enabled);

	// the return point (11th), priority (12th) and race (13th) are optional: rule lines without them
	// (older builds) still load. The extra fields are only written when set.
	std::string line = fmt::format("{}|{}|{}|{}|{}|{:g}|{:g}|{}|{}|{}|{}",
		mode == HazardMode::Avoid ? "avoid" : "seek",
		rule.pattern,
		rule.groundItem ? "ground" : SpawnTypeToString(rule.spawnType),
		RadiusToString(rule.hard),
		RadiusToString(rule.soft),
		rule.arcCenterDeg,
		rule.arcWidthDeg,
		rule.inside == HazardInsideAction::Hold ? "hold" : "flee",
		rule.sticky ? 1 : 0,
		enabled ? 1 : 0,
		ReturnToString(rule.returnTo));
	// fields after the last one that's set are left off
	const int extras = rule.despawnStop ? 4 : !rule.where.empty() ? 3 : rule.race >= 0 ? 2
		: rule.priority != kHazardPriorityDefault ? 1 : 0;
	if (extras >= 1)
		line += fmt::format("|{}", PriorityToString(rule.priority));
	if (extras >= 2)
		line += rule.race >= 0 ? fmt::format("|{}", rule.race) : std::string("|");
	if (extras >= 3)
		line += fmt::format("|{}", rule.where);
	if (extras >= 4)
		line += fmt::format("|{}", DespawnToString(rule.despawnStop));
	return line;
}

bool HazardManager::DeserializeRule(std::string_view data, HazardRule& out) const
{
	std::vector<std::string_view> parts = mq::split_view(data, '|');
	if (parts.size() < 10)
		return false;

	HazardRule rule;
	if (mq::ci_equals(parts[0], "avoid")) rule.mode = HazardMode::Avoid;
	else if (mq::ci_equals(parts[0], "seek")) rule.mode = HazardMode::Seek;
	else return false;

	rule.pattern = std::string(parts[1]);
	if (rule.pattern.empty())
		return false;
	if (mq::ci_equals(parts[2], "ground"))
		rule.groundItem = true;
	else if (!ParseSpawnType(parts[2], rule.spawnType))
		return false;
	if (!ParseRadius(parts[3], rule.hard) || !ParseRadius(parts[4], rule.soft))
		return false;

	rule.arcCenterDeg = GetFloatFromString(parts[5], 0.f);
	rule.arcWidthDeg = std::clamp(GetFloatFromString(parts[6], 360.f), 1.f, 360.f);
	rule.inside = mq::ci_equals(parts[7], "hold") ? HazardInsideAction::Hold : HazardInsideAction::Flee;
	rule.sticky = parts[8] != "0";
	rule.enabled = parts[9] != "0";

	if (parts.size() >= 11 && rule.mode == HazardMode::Avoid)
	{
		std::string error;
		if (!ParseReturn(parts[10], rule.returnTo, error))
			SPDLOG_WARN("Hazard: ignoring the return point of rule \"{}\": {}", rule.pattern, error);
	}

	if (parts.size() >= 12 && !ParsePriority(parts[11], rule.priority))
		SPDLOG_WARN("Hazard: ignoring the priority '{}' of rule \"{}\"", parts[11], rule.pattern);
	if (parts.size() >= 13 && !parts[12].empty())
		rule.race = GetIntFromString(parts[12], -1);
	if (parts.size() >= 14 && !parts[13].empty())
	{
		std::string error;
		if (!ParseWhere(parts[13], rule, error))
			SPDLOG_WARN("Hazard: ignoring the where= of rule \"{}\": {}", rule.pattern, error);
	}
	if (parts.size() >= 15 && !ParseDespawn(parts[14], rule.despawnStop))
		SPDLOG_WARN("Hazard: ignoring the despawn= '{}' of rule \"{}\"", parts[14], rule.pattern);

	out = rule;
	return true;
}

void HazardManager::LoadRules(int zoneId)
{
	m_zoneId = zoneId;
	m_rules.clear();
	m_nextRuleId = 1;
	m_triggers.clear();
	m_nextTriggerId = 1;
	m_reverts.clear();
	m_rooms.clear();
	m_activeRoom.clear();
	m_rescanRequested = true;
	m_dirty = true;
	m_autonomy = false;
	m_mover->SetEnabled(false);

	// rooms are drawn and limit moves as soon as they're loaded
	struct RoomsLoaded
	{
		HazardManager* self;
		~RoomsLoaded() { self->RoomsChanged(false); }
	} roomsLoaded{ this };

	if (zoneId == -1)
		return;

	std::string section = ZoneSection(zoneId);
	char keys[MAX_STRING * 10] = { 0 };
	char value[MAX_STRING] = { 0 };

	if (!::GetPrivateProfileStringA(section.c_str(), nullptr, "", keys, sizeof(keys), INIFileName))
		return;

	for (const char* key = keys; *key; key += strlen(key) + 1)
	{
		::GetPrivateProfileStringA(section.c_str(), key, "", value, sizeof(value), INIFileName);

		if (!_stricmp(key, "Autonomy"))
		{
			m_autonomy = GetIntFromString(value, 0) != 0;
			m_mover->SetEnabled(m_autonomy);
			continue;
		}

		if (!_stricmp(key, "ActiveRoom"))
		{
			m_activeRoom = value;
			continue;
		}

		// RoomN=name|y x z,y x z,...
		if (!_strnicmp(key, "Room", 4))
		{
			std::vector<std::string_view> parts = mq::split_view(value, '|');
			HazardRoom room;
			if (!parts.empty() && parts.size() <= 2 && !parts[0].empty())
			{
				room.name = std::string(parts[0]);
				for (std::string_view corner : mq::split_view(parts.size() == 2 ? parts[1] : std::string_view{}, ','))
				{
					std::vector<std::string_view> xyz = mq::split_view(corner, ' ');
					if (xyz.size() != 3)
						continue;
					room.corners.emplace_back(GetFloatFromString(xyz[1], 0.f), GetFloatFromString(xyz[0], 0.f),
						GetFloatFromString(xyz[2], 0.f));
				}
				m_rooms.push_back(std::move(room));
			}
			else
			{
				SPDLOG_WARN("Hazard: ignoring invalid room {}={} in [{}]", key, value, section);
			}
			continue;
		}

		if (!_strnicmp(key, "Trigger", 7))
		{
			HazardTrigger trigger;
			if (DeserializeTrigger(value, trigger))
			{
				trigger.id = m_nextTriggerId++;
				m_triggers.push_back(trigger);
			}
			else
			{
				SPDLOG_WARN("Hazard: ignoring invalid trigger {}={} in [{}]", key, value, section);
			}
			continue;
		}

		HazardRule rule;
		if (DeserializeRule(value, rule))
		{
			rule.id = m_nextRuleId++;
			m_rules.push_back(rule);
		}
		else
		{
			SPDLOG_WARN("Hazard: ignoring invalid rule {}={} in [{}]", key, value, section);
		}
	}

	if (!m_rules.empty() || !m_triggers.empty())
	{
		SPDLOG_INFO("Loaded {} hazard rule(s) and {} trigger(s) for {}{}", m_rules.size(), m_triggers.size(),
			GetShortZone(zoneId), m_autonomy ? " (autonomy on)" : "");
	}
}

void HazardManager::SaveRules()
{
	if (m_zoneId == -1)
		return;

	std::string section = ZoneSection(m_zoneId);

	// rewrite the whole section so removed rules disappear
	std::string data;
	if (m_autonomy)
	{
		data += "Autonomy=1";
		data.push_back('\0');
	}

	int n = 1;
	for (const HazardRule& rule : m_rules)
	{
		if (rule.transient)
			continue;
		data += fmt::format("Rule{}={}", n++, SerializeRule(rule));
		data.push_back('\0');
	}

	n = 1;
	for (const HazardTrigger& trigger : m_triggers)
	{
		data += fmt::format("Trigger{}={}", n++, SerializeTrigger(trigger));
		data.push_back('\0');
	}

	n = 1;
	for (const HazardRoom& room : m_rooms)
	{
		std::string corners;
		for (const glm::vec3& c : room.corners)
		{
			if (!corners.empty())
				corners.push_back(',');
			corners += fmt::format("{:.2f} {:.2f} {:.2f}", c.y, c.x, c.z);
		}
		data += fmt::format("Room{}={}|{}", n++, room.name, corners);
		data.push_back('\0');
	}
	if (!m_activeRoom.empty())
	{
		data += fmt::format("ActiveRoom={}", m_activeRoom);
		data.push_back('\0');
	}

	if (data.empty())
	{
		::WritePrivateProfileStringA(section.c_str(), nullptr, nullptr, INIFileName);
	}
	else
	{
		data.push_back('\0');
		::WritePrivateProfileSectionA(section.c_str(), data.c_str(), INIFileName);
	}
}

//============================================================================
// commands

void HazardManager::PrintRules(HazardMode mode) const
{
	const bool seek = mode == HazardMode::Seek;
	const char* kind = seek ? "seek" : "avoid";

	// listed under the mode the user configured, even while a trigger has switched it
	bool any = std::any_of(m_rules.begin(), m_rules.end(), [mode](const HazardRule& r) { return r.ConfiguredMode() == mode; });
	if (!any)
	{
		WriteChatf(PLUGIN_MSG "No %s rules for \ag%s\ax.", kind, GetShortZone(m_zoneId));
		return;
	}

	glm::vec3 me = GetMyPosition();
	WriteChatf(PLUGIN_MSG "%s rules for \ag%s\ax:", seek ? "Seek" : "Avoid", GetShortZone(m_zoneId));
	for (const HazardRule& rule : m_rules)
	{
		if (rule.ConfiguredMode() != mode)
			continue;

		const bool seekNow = rule.mode == HazardMode::Seek;
		std::string overridden;
		if (rule.savedMode || rule.savedEnabled)
			overridden = fmt::format(" \ao[trigger: {}{}]\ax", seekNow ? "seek" : "avoid", rule.enabled ? "" : ", off");

		WriteChatf(PLUGIN_MSG "  \at%d\ax: %s%s%s%s", rule.id, DescribeRule(rule).c_str(),
			rule.enabled ? "" : " \ar[disabled]\ax", rule.lure ? " \a-w[lure]\ax" : rule.transient ? " \a-w[api]\ax" : "", overridden.c_str());

		for (const Instance& inst : m_instances)
		{
			if (inst.ruleId != rule.id)
				continue;

			float dist = glm::distance(glm::vec2(me.x, me.y), glm::vec2(inst.eqPos.x, inst.eqPos.y));
			const char* state = seekNow
				? (dist <= inst.hardRadius && dist >= inst.softRadius ? " \ag[IN ZONE]\ax" : "")
				: (dist <= inst.hardRadius ? " \ar[INSIDE]\ax" : "");
			// the race tells apart spawns that share a name (race=)
			std::string race = inst.ground ? std::string() : fmt::format(" race {}", inst.race);
			WriteChatf(PLUGIN_MSG "      \ay%s\ax (%s%u%s) dist \ag%.1f\ax %s %.1f soft %.1f%s%s",
				inst.name.c_str(), inst.ground ? "ground " : "", inst.spawnId, race.c_str(), dist,
				seekNow ? "radius" : "hard", inst.hardRadius, inst.softRadius, state,
				inst.renamed ? " \ao[renamed]\ax" : "");
		}
	}
}

void HazardManager::PrintStatus() const
{
	auto& settings = nav::GetSettings();
	std::string insideName;
	bool inside = IsPlayerInsideHazard(&insideName);

	WriteChatf(PLUGIN_MSG "Hazards: pathing \a%s%s\ax, %d rule(s), %d tracked, snapshot v%llu (%d polys, %.2fms)",
		settings.hazards_enabled ? "g" : "r", settings.hazards_enabled ? "on" : "off",
		static_cast<int>(m_rules.size()), static_cast<int>(m_instances.size()),
		m_version, static_cast<int>(m_lastPolyCount), m_lastBuildMs);
	WriteChatf(PLUGIN_MSG "  Autonomy \a%s%s\ax for %s, mover %s, pauses macro \a%s%s\ax, CWTN \a%s%s\ax",
		m_autonomy ? "g" : "r", m_autonomy ? "on" : "off", GetShortZone(m_zoneId), m_mover->GetStateName(),
		settings.hazard_pause_macro ? "g" : "r", settings.hazard_pause_macro ? "on" : "off",
		settings.hazard_pause_cwtn ? "g" : "r",
		settings.hazard_pause_cwtn ? nav::CwtnActionToString(settings.hazard_cwtn_action).c_str() : "off");
	if (inside)
		WriteChatf(PLUGIN_MSG "  You are \arINSIDE\ax %s", insideName.c_str());
	if (!m_activeRoom.empty())
	{
		WriteChatf(PLUGIN_MSG "  Room \ag%s\ax%s", m_activeRoom.c_str(), !m_activeOutline ? " (needs 3 corners)"
			: GetMoveBoundary() ? ", you're inside it" : ", \ayyou're outside it\ax (not limiting moves)");
	}
	if (m_mover->IsLureActive())
		m_mover->PrintLureStatus();
}

//----------------------------------------------------------------------------
// rooms

HazardRoom* HazardManager::FindRoom(std::string_view name)
{
	for (HazardRoom& room : m_rooms)
	{
		if (mq::ci_equals(room.name, name))
			return &room;
	}
	return nullptr;
}

void HazardManager::RoomsChanged(bool save)
{
	m_activeOutline.reset();
	for (const HazardRoom& room : m_rooms)
	{
		if (room.corners.size() >= 3 && mq::ci_equals(room.name, m_activeRoom))
		{
			auto outline = std::make_shared<std::vector<glm::vec2>>();
			for (const glm::vec3& c : room.corners)
				outline->emplace_back(c.x, c.y);
			m_activeOutline = std::move(outline);
			break;
		}
	}

	m_overlayDirty = true;
	m_roomMapDirty = true;
	if (save)
		SaveRules();
	UpdateVisuals();
}

void HazardManager::PrintRooms() const
{
	if (m_rooms.empty())
	{
		WriteChatf(PLUGIN_MSG "No rooms for \ag%s\ax. /nav room add \"<name>\", then /nav room corner \"<name>\" in each corner.",
			GetShortZone(m_zoneId));
		return;
	}

	WriteChatf(PLUGIN_MSG "Rooms for \ag%s\ax:", GetShortZone(m_zoneId));
	for (const HazardRoom& room : m_rooms)
	{
		const bool active = mq::ci_equals(room.name, m_activeRoom);
		WriteChatf(PLUGIN_MSG "  \at%s\ax: %d corner(s)%s%s", room.name.c_str(), static_cast<int>(room.corners.size()),
			active ? " \ag(active)\ax" : "", room.corners.size() < 3 ? " \ay(needs at least 3)\ax" : "");
	}
}

void HazardManager::DrawRoom(DebugDrawDX& dd) const
{
	for (const HazardRoom& room : m_rooms)
	{
		if (room.corners.size() < 2)
			continue;

		const bool active = mq::ci_equals(room.name, m_activeRoom);
		const unsigned int color = active ? DXColor(0, 200, 255, 255) : DXColor(0, 120, 160, 140);
		const size_t n = room.corners.size();
		const size_t edges = n >= 3 ? n : n - 1; // closed once it's a polygon
		for (size_t i = 0; i < edges; ++i)
		{
			const glm::vec3& a = room.corners[i];
			const glm::vec3& b = room.corners[(i + 1) % n];
			dd.vertex(a.x, a.z + 0.5f, a.y, color);
			dd.vertex(b.x, b.z + 0.5f, b.y, color);
		}
	}
}

bool HazardManager::HandleRoomCommand(const char* sub, char* mutableLine)
{
	char name[MAX_STRING] = { 0 };
	GetArg(name, mutableLine, 3);

	auto needName = [&](const char* usage)
	{
		if (name[0])
			return true;
		SPDLOG_ERROR("Usage: /nav room {}", usage);
		return false;
	};

	if (!_stricmp(sub, "add"))
	{
		if (!needName("add \"<name>\""))
			return true;
		if (strpbrk(name, "|,"))
		{
			SPDLOG_ERROR("Room names can't contain '|' or ','");
			return true;
		}
		if (FindRoom(name))
		{
			SPDLOG_ERROR("Room \"{}\" already exists", name);
			return true;
		}

		m_rooms.push_back({ name, {} });
		if (m_activeRoom.empty())
			m_activeRoom = name;
		RoomsChanged();
		SPDLOG_INFO("Added room \"{}\"{}. Stand in each corner (in order around the room) and use /nav room corner \"{}\"",
			name, mq::ci_equals(m_activeRoom, name) ? " (active)" : "", name);
		return true;
	}

	if (!_stricmp(sub, "corner"))
	{
		if (!needName("corner \"<name>\" [<y> <x> [<z>]]"))
			return true;
		HazardRoom* room = FindRoom(name);
		if (!room)
		{
			SPDLOG_ERROR("No room \"{}\" (/nav room add \"{}\" first)", name, name);
			return true;
		}

		// your position, or "y x [z]" like /loc
		glm::vec3 corner{ 0.f };
		char y[MAX_STRING] = { 0 }, x[MAX_STRING] = { 0 }, z[MAX_STRING] = { 0 };
		GetArg(y, mutableLine, 4);
		GetArg(x, mutableLine, 5);
		GetArg(z, mutableLine, 6);
		PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
		if (y[0])
		{
			float fy = GetFloatFromString(y, FLT_MAX), fx = GetFloatFromString(x, FLT_MAX);
			if (fy == FLT_MAX || fx == FLT_MAX)
			{
				SPDLOG_ERROR("Usage: /nav room corner \"<name>\" [<y> <x> [<z>]]");
				return true;
			}
			float fz = z[0] ? GetFloatFromString(z, 0.f) : (me ? me->FloorHeight : 0.f);
			corner = { fx, fy, fz };
		}
		else if (me)
		{
			corner = { me->X, me->Y, me->FloorHeight };
		}
		else
		{
			return true;
		}

		room->corners.push_back(corner);
		RoomsChanged();
		SPDLOG_INFO("Room \"{}\": corner {} at {:.1f}, {:.1f}{}", room->name, room->corners.size(), corner.y, corner.x,
			room->corners.size() < 3 ? " (at least 3 needed)" : "");
		return true;
	}

	if (!_stricmp(sub, "circle"))
	{
		// a round room: 24 corners around a centre (your position, or "y x [z]")
		constexpr const char* usage = "circle \"<name>\" <radius> [<y> <x> [<z>]]";
		if (!needName(usage))
			return true;
		if (strpbrk(name, "|,"))
		{
			SPDLOG_ERROR("Room names can't contain '|' or ','");
			return true;
		}

		char radiusArg[MAX_STRING] = { 0 }, y[MAX_STRING] = { 0 }, x[MAX_STRING] = { 0 }, z[MAX_STRING] = { 0 };
		GetArg(radiusArg, mutableLine, 4);
		GetArg(y, mutableLine, 5);
		GetArg(x, mutableLine, 6);
		GetArg(z, mutableLine, 7);
		const float radius = GetFloatFromString(radiusArg, -1.f);
		if (radius < 5.f || radius > 5000.f)
		{
			SPDLOG_ERROR("Usage: /nav room {} (radius 5 to 5000)", usage);
			return true;
		}

		PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
		glm::vec3 center{ 0.f };
		if (y[0])
		{
			float fy = GetFloatFromString(y, FLT_MAX), fx = GetFloatFromString(x, FLT_MAX);
			if (fy == FLT_MAX || fx == FLT_MAX)
			{
				SPDLOG_ERROR("Usage: /nav room {}", usage);
				return true;
			}
			center = { fx, fy, z[0] ? GetFloatFromString(z, 0.f) : (me ? me->FloorHeight : 0.f) };
		}
		else if (me)
		{
			center = { me->X, me->Y, me->FloorHeight };
		}
		else
		{
			return true;
		}

		HazardRoom* room = FindRoom(name);
		if (!room)
		{
			m_rooms.push_back({ name, {} });
			room = &m_rooms.back();
			if (m_activeRoom.empty())
				m_activeRoom = name;
		}

		constexpr int kSegments = 24;
		room->corners.clear();
		for (int i = 0; i < kSegments; ++i)
		{
			const glm::vec2 p = glm::vec2{ center.x, center.y } + hazard::DirectionFromAngle(hazard::kTwoPi * i / kSegments) * radius;
			room->corners.emplace_back(p.x, p.y, center.z);
		}
		RoomsChanged();
		SPDLOG_INFO("Room \"{}\": circle of radius {:g} around {:.1f}, {:.1f}{}", room->name, radius, center.y, center.x,
			mq::ci_equals(m_activeRoom, room->name) ? " (active)" : "");
		return true;
	}

	if (!_stricmp(sub, "undo"))
	{
		if (!needName("undo \"<name>\""))
			return true;
		HazardRoom* room = FindRoom(name);
		if (!room || room->corners.empty())
		{
			SPDLOG_ERROR("No corner to remove in \"{}\"", name);
			return true;
		}
		room->corners.pop_back();
		RoomsChanged();
		SPDLOG_INFO("Room \"{}\": removed the last corner, {} left", room->name, room->corners.size());
		return true;
	}

	if (!_stricmp(sub, "use"))
	{
		if (!needName("use \"<name>\""))
			return true;
		HazardRoom* room = FindRoom(name);
		if (!room)
		{
			SPDLOG_ERROR("No room \"{}\"", name);
			return true;
		}
		m_activeRoom = room->name;
		RoomsChanged();
		SPDLOG_INFO("Room \"{}\" is active: autonomous moves stay inside it while you are{}", room->name,
			room->corners.size() < 3 ? " (once it has 3 corners)" : "");
		return true;
	}

	if (!_stricmp(sub, "off"))
	{
		m_activeRoom.clear();
		RoomsChanged();
		SPDLOG_INFO("No active room");
		return true;
	}

	if (!_stricmp(sub, "remove") || !_stricmp(sub, "delete"))
	{
		if (!needName("remove \"<name>\""))
			return true;
		auto it = std::find_if(m_rooms.begin(), m_rooms.end(),
			[&](const HazardRoom& r) { return mq::ci_equals(r.name, name); });
		if (it == m_rooms.end())
		{
			SPDLOG_ERROR("No room \"{}\"", name);
			return true;
		}
		if (mq::ci_equals(it->name, m_activeRoom))
			m_activeRoom.clear();
		m_rooms.erase(it);
		RoomsChanged();
		SPDLOG_INFO("Removed room \"{}\"", name);
		return true;
	}

	if (!_stricmp(sub, "list") || !sub[0])
	{
		PrintRooms();
		return true;
	}

	SPDLOG_ERROR("Usage: /nav room add|corner|circle|undo|use|remove \"<name>\", /nav room off, /nav room list");
	return true;
}

//----------------------------------------------------------------------------
// lure commands

bool HazardManager::HandleLureCommand(const char* sub, char* mutableLine)
{
	if (!_stricmp(sub, "stop"))
	{
		float after = 0.f;
		std::string error;
		const char* rest = GetNextArg(mutableLine, 1);
		ParseLureStop(rest ? rest : "stop", after, error);
		if (!error.empty())
		{
			SPDLOG_ERROR("Usage: /nav lure stop [after=<seconds>] ({})", error);
			return true;
		}
		if (m_mover->IsLureActive())
			StopLure(after, after > 0.f ? "the stop timer ran out" : "stopped");
		else
			SPDLOG_INFO("No lure running");
		return true;
	}

	if (!_stricmp(sub, "status") || !sub[0])
	{
		m_mover->PrintLureStatus();
		return true;
	}

	const char* rest = GetNextArg(mutableLine, 1);
	HazardLureSpec spec;
	std::string error;
	if (!ParseLure(rest ? rest : "", spec, error))
	{
		SPDLOG_ERROR("Invalid lure: {}", error);
		SPDLOG_ERROR("Usage: /nav lure \"<mob>\" into \"<aura>\" [keep=<n>] [avoid=<n>] [trap=<n>] [wait=<s>] [timeout=<s>] [hold[=<s>]] [edge=<n>] [return=<where>]");
		return true;
	}

	m_mover->StartLure(spec);
	return true;
}

static void HazardHelp()
{
	WriteChatf(PLUGIN_MSG "\aoHazard Commands:\ax");
	WriteChatf(PLUGIN_MSG "\ag/nav avoid add \"<name>\" [type=npc|untargetable|aura|object|...] [hard=<n>|rampage] [soft=<n>|rampage] [arc=front|back|left|right|<center>,<width>] [inside=flee|hold] [return=...] [priority=<n>|inf] [race=<id>] [where=<Member>=<value>] [despawn=stop|walk] [sticky=on|off]\ax");
	WriteChatf(PLUGIN_MSG "    avoid every spawn whose name contains <name>. hard = never enter, soft = keep this far if possible.");
	WriteChatf(PLUGIN_MSG "    race=<id> / where=<Member>=<value> (also != and ~ for contains, on any ${Spawn} member) tell apart same-named spawns, e.g. a red and a green aura; checked live. \ag/nav hazard inspect \"<name>\"\ax shows which properties differ.");
	WriteChatf(PLUGIN_MSG "    Adding the same rule again replaces it; a spawn is tracked by its newest avoid rule and newest seek rule only.");
	WriteChatf(PLUGIN_MSG "    inside=flee (default) lets paths leave the hazard when you're caught in it; inside=hold refuses to move.");
	WriteChatf(PLUGIN_MSG "    return=here|group|raid|wp:<name>|spawn:<name>|\"<y> <x> [z]\" - with autonomy on, escape to this spot instead of the nearest safe one.");
	WriteChatf(PLUGIN_MSG "\ag/nav avoid remove <id|\"name\">\ax, \ag/nav avoid list\ax, \ag/nav avoid clear\ax, \ag/nav avoid enable|disable <id>\ax");
	WriteChatf(PLUGIN_MSG "\ag/nav avoid return <id|\"name\"> <here|group|raid|wp:<name>|spawn:<name>|\"<y> <x> [z]\"|none>\ax - set or clear a rule's return point");
	WriteChatf(PLUGIN_MSG "\ag/nav seek add \"<name>\" [type=...] [radius=<n>|rampage] [soft=<n>] [arc=back|...] [priority=<n>]\ax - with autonomy on, go to and stay within radius of the spawn (not closer than soft). Also remove/list/clear/enable/disable.");
	WriteChatf(PLUGIN_MSG "\ag/nav avoid|seek priority <id|\"name\"> <n|inf|default>\ax - when rules conflict, the higher priority wins: autonomy stands in or crosses a hazard of lower priority to satisfy a higher one. Avoid rules default to inf (never), seek rules to 1.");
	WriteChatf(PLUGIN_MSG "  type=ground matches ground items (by actor or display name).");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard on|off\ax - autonomy for this zone: get out of hazards without a nav command. Turns stick/moveto/follow off and pauses a macro/CWTN plugin while moving (macro/CWTN are resumed; set HazardMoveEndCommands to restore follow)");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard cwtn on|off|pause|manual|vorpal|<mode>\ax - during those moves, pause your CWTN class plugin or switch it to that mode (default: pause; only if ${CWTN.Paused} is FALSE). It's put back as it was once you're clear of hazards (HazardCWTNRestoreMs).");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard despawnstop on|off\ax - stop an escape where it is once the hazard it flees despawns and you're in no other hazard (default on); off walks on to the safe spot. return= moves always finish. Per rule: despawn=stop|walk, or \ag/nav avoid despawn <id|\"name\"> stop|walk|default\ax.");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard inspect \"<name>\"\ax - compare every spawn with that name, property by property, to find what tells them apart");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard measure \"<name>\" [chat=<text>]\ax - log your distance to it whenever a buff or debuff lands or fades (or chat mentions it), to find its radius; \agoff\ax for a summary");
	WriteChatf(PLUGIN_MSG "\ag/nav hazard status|rescan\ax, \ag/nav hazard pathing on|off\ax, \ag/nav hazard show on|off\ax, \ag/nav hazard thickness <ft>\ax, \ag/nav hazard map on|off\ax");
	WriteChatf(PLUGIN_MSG "\ag/nav trigger add \"<chat text>\" seek|avoid|enable|disable <rule id|\"name\"> [only=avoid|seek] [for=<seconds>]\ax - change a rule when a line with this text shows up in chat (#*# = wildcard, {me} = your name). Lines from players are ignored (HazardTriggerFromPlayers).");
	WriteChatf(PLUGIN_MSG "\ag/nav trigger add \"<chat text>\" lure \"<mob>\" into \"<aura>\" [options]\ax - start a lure when the line shows up, e.g. \"#*#{me}#*#\". Action \aglure stop [after=<s>]\ax ends one.");
	WriteChatf(PLUGIN_MSG "\ag/nav trigger list\ax, \ag/nav trigger remove <id>\ax, \ag/nav trigger clear\ax, \ag/nav trigger test \"<line>\"\ax");
	WriteChatf(PLUGIN_MSG "\ag/nav lure \"<mob>\" into \"<aura>\" [keep=<n>] [avoid=<n>] [trap=<n>] [wait=<s>] [timeout=<s>] [hold[=<s>]] [edge=<n>] [return=<where>]\ax - let the mob chase you into the aura without entering it yourself; hold keeps it there (a tank standing at the edge). \ag/nav lure stop [after=<s>]\ax, \ag/nav lure status\ax");
	WriteChatf(PLUGIN_MSG "\ag/nav room add|corner|circle|undo|use|remove \"<name>\"\ax, \ag/nav room off|list\ax - autonomous moves (escapes, seek, lure) stay inside the active room while you're in it");
	WriteChatf(PLUGIN_MSG "  Navigation option \aynoavoid\ax ignores hazards for one command.");
}

bool HazardManager::HandleCommand(const char* line)
{
	char mutableLine[MAX_STRING] = { 0 };
	strncpy_s(mutableLine, line, MAX_STRING - 1);
	char cmd[MAX_STRING] = { 0 };
	char sub[MAX_STRING] = { 0 };
	char arg[MAX_STRING] = { 0 };

	GetArg(cmd, mutableLine, 1);
	GetArg(sub, mutableLine, 2);
	GetArg(arg, mutableLine, 3);

	auto& settings = nav::GetSettings();

	if (!_stricmp(cmd, "avoid") || !_stricmp(cmd, "seek"))
	{
		const HazardMode mode = !_stricmp(cmd, "seek") ? HazardMode::Seek : HazardMode::Avoid;

		if (!_stricmp(sub, "add"))
		{
			const char* rest = GetNextArg(mutableLine, 2);
			HazardRule rule;
			std::string error;
			if (!ParseRule(rest ? rest : "", mode, rule, error))
			{
				SPDLOG_ERROR("Invalid {} rule: {}", cmd, error);
				HazardHelp();
				return true;
			}

			// the same rule again (same name, mode, type, race) replaces the old one instead of stacking on it
			if (int existing = FindSameRule(rule))
			{
				ReplaceRule(existing, rule);
				SPDLOG_INFO("Replaced hazard rule {}: {}", existing, DescribeRule(rule));
			}
			else
			{
				int id = AddRule(rule);
				SPDLOG_INFO("Added hazard rule {}: {}", id, DescribeRule(rule));
			}
			if (mode == HazardMode::Seek && !m_autonomy)
				SPDLOG_INFO("Seek rules only move you while autonomy is on: /nav hazard on");
			return true;
		}

		if (!_stricmp(sub, "remove") || !_stricmp(sub, "delete"))
		{
			if (!arg[0])
			{
				SPDLOG_ERROR("Usage: /nav {} remove <id|\"name\">", cmd);
				return true;
			}

			if (IsNumber(arg))
			{
				int id = GetIntFromString(arg, 0);
				const HazardRule* rule = FindRule(id);
				if (!rule || rule->ConfiguredMode() != mode)
					SPDLOG_ERROR("No {} rule with id {}", cmd, arg);
				else if (RemoveRule(id))
					SPDLOG_INFO("Removed {} rule {}", cmd, arg);
			}
			else
			{
				// only this mode: "/nav seek remove Boss" must not drop the avoid rule for the same boss
				int removed = RemoveRulesByPattern(arg, &mode);
				SPDLOG_INFO("Removed {} {} rule(s) for \"{}\"", removed, cmd, arg);
			}
			return true;
		}

		if (!_stricmp(sub, "enable") || !_stricmp(sub, "disable"))
		{
			bool enable = !_stricmp(sub, "enable");
			int id = GetIntFromString(arg, 0);
			const HazardRule* rule = FindRule(id);
			if (!rule || rule->ConfiguredMode() != mode)
				SPDLOG_ERROR("No {} rule with id {}", cmd, arg);
			else
				SetRuleEnabled(id, enable);
			return true;
		}

		// /nav avoid return <id|"name"> <here|group|raid|wp:<name>|spawn:<name>|"y x [z]"|none>
		if (!_stricmp(sub, "return") && mode == HazardMode::Avoid)
		{
			const char* rest = GetNextArg(mutableLine, 3);
			HazardReturn ret;
			std::string error;
			if (!arg[0] || !ParseReturn(rest ? rest : "", ret, error))
			{
				if (!error.empty())
					SPDLOG_ERROR("Invalid return point: {}", error);
				SPDLOG_ERROR("Usage: /nav avoid return <id|\"name\"> here|group|raid|wp:<name>|spawn:<name>|\"<y> <x> [z]\"|none");
				return true;
			}

			std::vector<int> ids;
			if (IsNumber(arg))
			{
				const HazardRule* rule = FindRule(GetIntFromString(arg, 0));
				if (rule && rule->ConfiguredMode() == HazardMode::Avoid)
					ids.push_back(rule->id);
			}
			else
			{
				for (const HazardRule& rule : m_rules)
				{
					if (mq::ci_equals(rule.pattern, arg) && rule.ConfiguredMode() == HazardMode::Avoid)
						ids.push_back(rule.id);
				}
			}

			if (ids.empty())
			{
				SPDLOG_ERROR("No avoid rule {}", arg);
				return true;
			}

			for (int id : ids)
			{
				SetRuleReturn(id, ret);
				SPDLOG_INFO("Rule {}: {}", id, ret.IsSet()
					? fmt::format("autonomy returns to {}", ReturnToString(ret))
					: std::string("return point cleared"));
			}
			return true;
		}

		// /nav avoid|seek priority <id|"name"> <n|inf|default>
		if (!_stricmp(sub, "priority") || !_stricmp(sub, "prio"))
		{
			char value[MAX_STRING] = { 0 };
			GetArg(value, mutableLine, 4);
			float priority = kHazardPriorityDefault;
			if (!arg[0] || !ParsePriority(value, priority))
			{
				SPDLOG_ERROR("Usage: /nav {} priority <id|\"name\"> <number from 1 up|inf|default>", cmd);
				return true;
			}

			std::vector<int> ids;
			for (const HazardRule& rule : m_rules)
			{
				if (rule.ConfiguredMode() != mode)
					continue;
				if (IsNumber(arg) ? rule.id == GetIntFromString(arg, 0) : mq::ci_equals(rule.pattern, arg))
					ids.push_back(rule.id);
			}
			if (ids.empty())
			{
				SPDLOG_ERROR("No {} rule {}", cmd, arg);
				return true;
			}

			for (int id : ids)
			{
				SetRulePriority(id, priority);
				const HazardRule* rule = FindRule(id);
				SPDLOG_INFO("Rule {}: priority {}{}", id, PriorityToString(rule->EffectivePriority()),
					priority == kHazardPriorityDefault ? " (default)" : "");
			}
			return true;
		}

		// /nav avoid despawn <id|"name"> stop|walk|default
		if (!_stricmp(sub, "despawn"))
		{
			char value[MAX_STRING] = { 0 };
			GetArg(value, mutableLine, 4);
			std::optional<bool> stop;
			if (mode != HazardMode::Avoid || !arg[0] || !value[0] || !ParseDespawn(value, stop))
			{
				SPDLOG_ERROR("Usage: /nav avoid despawn <id|\"name\"> stop|walk|default");
				return true;
			}

			std::vector<int> ids;
			for (const HazardRule& rule : m_rules)
			{
				if (rule.ConfiguredMode() != mode)
					continue;
				if (IsNumber(arg) ? rule.id == GetIntFromString(arg, 0) : mq::ci_equals(rule.pattern, arg))
					ids.push_back(rule.id);
			}
			if (ids.empty())
			{
				SPDLOG_ERROR("No {} rule {}", cmd, arg);
				return true;
			}

			for (int id : ids)
			{
				SetRuleDespawnStop(id, stop);
				SPDLOG_INFO("Rule {}: when it despawns, an escape {}", id,
					!stop ? fmt::format("follows the global setting ({})", settings.hazard_escape_stop_on_despawn ? "stop" : "walk")
					: *stop ? std::string("stops") : std::string("walks on to the safe spot"));
			}
			return true;
		}

		if (!_stricmp(sub, "clear"))
		{
			ClearRules(false, &mode);
			SPDLOG_INFO("Cleared {} rules for {}", cmd, GetShortZone(m_zoneId));
			return true;
		}

		if (!_stricmp(sub, "list") || !sub[0])
		{
			PrintRules(mode);
			return true;
		}

		HazardHelp();
		return true;
	}

	if (!_stricmp(cmd, "trigger") || !_stricmp(cmd, "triggers"))
	{
		if (!_stricmp(sub, "add"))
		{
			const char* rest = GetNextArg(mutableLine, 2);
			HazardTrigger trigger;
			std::string error;
			if (!ParseTrigger(rest ? rest : "", trigger, error))
			{
				SPDLOG_ERROR("Invalid trigger: {}", error);
				HazardHelp();
				return true;
			}

			int id = AddTrigger(trigger);
			SPDLOG_INFO("Added hazard trigger {}: {}", id, DescribeTrigger(trigger));

			if (trigger.action == HazardTriggerAction::Lure)
			{
				float after = 0.f;
				std::string stopError;
				if (!trigger.UsesMe() && !ParseLureStop(trigger.target, after, stopError))
					SPDLOG_INFO("Tip: put {{me}} in the text (e.g. \"#*#{{me}}#*#\") so only the character the emote names reacts");
				return true;
			}

			bool avoids = false, seeks = false;
			for (const HazardRule& rule : m_rules)
			{
				if (trigger.Targets(rule))
					(rule.ConfiguredMode() == HazardMode::Seek ? seeks : avoids) = true;
			}
			if (!avoids && !seeks)
				SPDLOG_WARN("No rule matches \"{}\" yet; the trigger does nothing until one does", trigger.target);
			else if (avoids && seeks)
				SPDLOG_WARN("Both an avoid and a seek rule are named \"{}\"; the trigger changes both. Add only=avoid or only=seek to pick one.", trigger.target);
			return true;
		}

		if (!_stricmp(sub, "remove") || !_stricmp(sub, "delete"))
		{
			if (!IsNumber(arg))
				SPDLOG_ERROR("Usage: /nav trigger remove <id>");
			else if (RemoveTrigger(GetIntFromString(arg, 0)))
				SPDLOG_INFO("Removed hazard trigger {}", arg);
			else
				SPDLOG_ERROR("No hazard trigger with id {}", arg);
			return true;
		}

		if (!_stricmp(sub, "clear"))
		{
			ClearTriggers();
			SPDLOG_INFO("Cleared hazard triggers for {}", GetShortZone(m_zoneId));
			return true;
		}

		if (!_stricmp(sub, "test"))
		{
			if (!arg[0])
			{
				SPDLOG_ERROR("Usage: /nav trigger test \"<chat line>\"");
				return true;
			}
			int fired = OnIncomingChat(arg, true);
			SPDLOG_INFO("Trigger test: {} trigger(s) fired", fired);
			return true;
		}

		if (!_stricmp(sub, "list") || !sub[0])
		{
			PrintTriggers();
			return true;
		}

		HazardHelp();
		return true;
	}

	if (!_stricmp(cmd, "room") || !_stricmp(cmd, "rooms"))
		return HandleRoomCommand(sub, mutableLine);

	if (!_stricmp(cmd, "lure"))
		return HandleLureCommand(sub, mutableLine);

	if (!_stricmp(cmd, "hazard") || !_stricmp(cmd, "hazards"))
	{
		bool value = false;

		if (!_stricmp(sub, "rescan"))
		{
			m_rescanRequested = true;
			SPDLOG_INFO("Rescanning spawns for hazards");
			return true;
		}

		// /nav hazard inspect "<name>": what tells same-named spawns apart
		if (!_stricmp(sub, "inspect") || !_stricmp(sub, "compare"))
		{
			InspectSpawns(arg);
			return true;
		}

		// /nav hazard measure "<name>" [chat=<text>] | off: find an aura's radius by walking in and out of it
		if (!_stricmp(sub, "measure"))
		{
			if (!arg[0])
				MeasureStatus();
			else if (!_stricmp(arg, "off") || !_stricmp(arg, "stop"))
				StopMeasure();
			else
			{
				char option[MAX_STRING] = { 0 };
				GetArg(option, mutableLine, 4);
				std::string_view chatText;
				if (!_strnicmp(option, "chat=", 5))
					chatText = option + 5;
				else if (option[0])
				{
					SPDLOG_ERROR("Unknown option '{}'. Usage: /nav hazard measure \"<name>\" [chat=<text>]", option);
					return true;
				}
				StartMeasure(arg, chatText);
			}
			return true;
		}

		// autonomy: /nav hazard on|off
		if (ParseBool(sub, value))
		{
			SetAutonomy(value);
			return true;
		}

		if (!_stricmp(sub, "pathing") && ParseBool(arg, value))
		{
			settings.hazards_enabled = value;
			nav::SaveSettings(false);
			SPDLOG_INFO("Hazard pathing {}", value ? "enabled" : "disabled");
			return true;
		}

		if (!_stricmp(sub, "show") && ParseBool(arg, value))
		{
			settings.hazard_show_overlay = value;
			m_overlayDirty = true;
			nav::SaveSettings(false);
			UpdateVisuals();
			return true;
		}

		// /nav hazard despawnstop on|off: an escape stops once the hazard it flees despawns
		if (!_stricmp(sub, "despawnstop"))
		{
			if (!ParseBool(arg, value))
			{
				WriteChatf(PLUGIN_MSG "Escapes %s when the hazard despawns. Usage: \ag/nav hazard despawnstop on|off\ax",
					settings.hazard_escape_stop_on_despawn ? "\agstop\ax" : "\aywalk on to the safe spot\ax");
				return true;
			}
			settings.hazard_escape_stop_on_despawn = value;
			nav::SaveSettings(false);
			SPDLOG_INFO("Hazard escapes {} when the hazard despawns", value ? "stop" : "walk on to the safe spot");
			return true;
		}

		// /nav hazard thickness <ft>: width of the shaded band inside each ring (0: thin lines only)
		if (!_stricmp(sub, "thickness"))
		{
			char* end = nullptr;
			const float feet = arg[0] ? std::strtof(arg, &end) : -1.f;
			if (!arg[0] || end == arg || *end || feet < 0.f || feet > 10.f)
			{
				WriteChatf(PLUGIN_MSG "Ring thickness is \ag%.1f\ax ft. Usage: \ag/nav hazard thickness <0-10>\ax (0: thin lines only)",
					settings.hazard_overlay_thickness);
				return true;
			}
			settings.hazard_overlay_thickness = feet;
			m_overlayDirty = true;
			nav::SaveSettings(false);
			UpdateVisuals();
			SPDLOG_INFO("Hazard ring thickness {:.1f} ft", feet);
			return true;
		}

		if (!_stricmp(sub, "map") && ParseBool(arg, value))
		{
			settings.hazard_show_map = value;
			nav::SaveSettings(false);
			m_mapVersion = 0;
			m_roomMapDirty = true;
			UpdateVisuals();
			return true;
		}

		// /nav hazard cwtn on|off|pause|manual|vorpal|<mode>
		if (!_stricmp(sub, "cwtn"))
		{
			int action = settings.hazard_cwtn_action;
			if (ParseBool(arg, value))
			{
				settings.hazard_pause_cwtn = value;
			}
			else if (nav::ParseCwtnAction(arg, action))
			{
				settings.hazard_pause_cwtn = true;
				settings.hazard_cwtn_action = action;
			}
			else
			{
				SPDLOG_ERROR("Usage: /nav hazard cwtn on|off|pause|manual|vorpal|<mode number>");
				return true;
			}
			nav::SaveSettings(false);
			if (!settings.hazard_pause_cwtn)
				SPDLOG_INFO("Hazard moves will leave the CWTN class plugin alone");
			else if (settings.hazard_cwtn_action == nav::kCwtnActionPause)
				SPDLOG_INFO("Hazard moves will pause the CWTN class plugin, and resume it once you're clear of hazards");
			else
				SPDLOG_INFO("Hazard moves will switch the CWTN class plugin to {} mode, and back once you're clear of hazards",
					nav::CwtnActionToString(settings.hazard_cwtn_action));
			return true;
		}

		if (!_stricmp(sub, "status") || !sub[0])
		{
			PrintStatus();
			return true;
		}

		HazardHelp();
		return true;
	}

	return false;
}

//============================================================================
// debug ui

void HazardManager::DebugUI()
{
	auto& settings = nav::GetSettings();
	bool changed = false;

	changed |= ImGui::Checkbox("Apply hazards to pathing", &settings.hazards_enabled);
	if (ImGui::Checkbox("Show overlay", &settings.hazard_show_overlay))
	{
		m_overlayDirty = true;
		changed = true;
	}
	ImGui::SameLine();
	if (ImGui::Checkbox("Show on map", &settings.hazard_show_map))
	{
		m_mapVersion = 0;
		m_roomMapDirty = true;
		changed = true;
	}
	if (settings.hazard_show_overlay)
	{
		if (ImGui::SliderFloat("Ring thickness (ft)", &settings.hazard_overlay_thickness, 0.f, 10.f, "%.1f"))
		{
			m_overlayDirty = true;
			changed = true;
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Shaded band drawn inside each ring in the world. 0 draws thin lines only.");
	}

	ImGui::LabelText("Snapshot", "v%llu, %d hazards, %d polys, %.2f ms", m_version,
		m_snapshot ? static_cast<int>(m_snapshot->hazards.size()) : 0,
		static_cast<int>(m_lastPolyCount), m_lastBuildMs);

	std::string insideName;
	ImGui::LabelText("Player", "%s", IsPlayerInsideHazard(&insideName)
		? fmt::format("INSIDE {}", insideName).c_str() : "clear");

	ImGui::Separator();
	m_mover->DebugUI();
	ImGui::Separator();

	if (pTarget && ImGui::Button("Avoid current target"))
	{
		HazardRule rule;
		rule.pattern = pTarget->DisplayedName;
		int id = AddRule(rule);
		SPDLOG_INFO("Added hazard rule {}: avoid {}", id, DescribeRule(rule));
	}

	ImGui::Separator();

	int removeId = 0;
	if (ImGui::BeginTable("##HazardRules", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
	{
		ImGui::TableSetupColumn("On");
		ImGui::TableSetupColumn("Id");
		ImGui::TableSetupColumn("Rule", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn("Tracked");
		ImGui::TableSetupColumn("");
		ImGui::TableHeadersRow();

		for (HazardRule& rule : m_rules)
		{
			ImGui::PushID(rule.id);
			ImGui::TableNextRow();

			ImGui::TableNextColumn();
			bool enabled = rule.enabled;
			if (ImGui::Checkbox("##enabled", &enabled))
				SetRuleEnabled(rule.id, enabled);

			ImGui::TableNextColumn();
			ImGui::Text("%d", rule.id);

			ImGui::TableNextColumn();
			ImGui::TextUnformatted(DescribeRule(rule).c_str());

			ImGui::TableNextColumn();
			int count = static_cast<int>(std::count_if(m_instances.begin(), m_instances.end(),
				[&](const Instance& inst) { return inst.ruleId == rule.id; }));
			ImGui::Text("%d", count);

			ImGui::TableNextColumn();
			if (ImGui::SmallButton("Remove"))
				removeId = rule.id;

			ImGui::PopID();
		}
		ImGui::EndTable();
	}

	if (removeId)
		RemoveRule(removeId);

	if (ImGui::TreeNode("Triggers"))
	{
		changed |= ImGui::Checkbox("Also react to lines from players", &settings.hazard_trigger_from_players);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Off: says, tells, shouts and emotes by players never fire triggers, so nobody can walk you into a hazard by typing the text.");

		int removeTrigger = 0;
		if (m_triggers.empty())
			ImGui::TextDisabled("No triggers. /nav trigger add \"<chat text>\" seek|avoid|enable|disable <rule>");

		for (const HazardTrigger& trigger : m_triggers)
		{
			ImGui::PushID(trigger.id);
			if (ImGui::SmallButton("Remove"))
				removeTrigger = trigger.id;
			ImGui::SameLine();
			ImGui::Text("%d: %s", trigger.id, DescribeTrigger(trigger).c_str());
			ImGui::PopID();
		}

		for (const RuleRevert& revert : m_reverts)
		{
			auto left = std::chrono::duration_cast<std::chrono::milliseconds>(revert.at - clock::now()).count();
			ImGui::TextColored(ImVec4(1.f, 0.8f, 0.3f, 1.f), "Rule %d reverts in %.1fs", revert.ruleId,
				std::max<long long>(0, left) / 1000.f);
		}

		if (removeTrigger)
			RemoveTrigger(removeTrigger);
		ImGui::TreePop();
	}

	if (ImGui::TreeNode("Rooms"))
	{
		if (m_rooms.empty())
			ImGui::TextDisabled("No rooms. /nav room add \"<name>\", then /nav room corner \"<name>\" in each corner.");

		std::string useRoom, removeRoom;
		bool turnOff = false;
		for (const HazardRoom& room : m_rooms)
		{
			ImGui::PushID(room.name.c_str());
			bool active = mq::ci_equals(room.name, m_activeRoom);
			if (ImGui::RadioButton("##active", active))
			{
				if (active)
					turnOff = true;
				else
					useRoom = room.name;
			}
			ImGui::SameLine();
			if (ImGui::SmallButton("Remove"))
				removeRoom = room.name;
			ImGui::SameLine();
			ImGui::Text("%s: %d corner(s)%s", room.name.c_str(), static_cast<int>(room.corners.size()),
				room.corners.size() < 3 ? " (needs 3)" : "");
			ImGui::PopID();
		}

		if (turnOff)
		{
			m_activeRoom.clear();
			RoomsChanged();
		}
		else if (!useRoom.empty())
		{
			m_activeRoom = useRoom;
			RoomsChanged();
		}
		if (!removeRoom.empty())
		{
			m_rooms.erase(std::remove_if(m_rooms.begin(), m_rooms.end(),
				[&](const HazardRoom& r) { return r.name == removeRoom; }), m_rooms.end());
			if (mq::ci_equals(removeRoom, m_activeRoom))
				m_activeRoom.clear();
			RoomsChanged();
		}

		if (m_activeOutline)
		{
			ImGui::TextDisabled(GetMoveBoundary() ? "You're inside the active room: autonomous moves stay in it."
				: "You're outside the active room: it doesn't limit moves until you're in it.");
		}
		ImGui::TreePop();
	}

	if (!m_instances.empty() && ImGui::TreeNode("Tracked spawns"))
	{
		glm::vec3 me = GetMyPosition();
		for (const Instance& inst : m_instances)
		{
			float dist = glm::distance(glm::vec2(me.x, me.y), glm::vec2(inst.eqPos.x, inst.eqPos.y));
			ImGui::Text("%s (%u) rule %d  dist %.1f  hard %.1f  soft %.1f%s%s", inst.name.c_str(), inst.spawnId,
				inst.ruleId, dist, inst.hardRadius, inst.softRadius,
				dist <= inst.hardRadius ? "  INSIDE" : "", inst.renamed ? "  renamed" : "");
		}
		ImGui::TreePop();
	}

	if (ImGui::TreeNode("Tuning"))
	{
		changed |= ImGui::DragFloat("Default hard radius", &settings.hazard_default_hard, 0.5f, 1.f, 500.f, "%.1f");
		changed |= ImGui::DragFloat("Default soft radius", &settings.hazard_default_soft, 0.5f, 1.f, 500.f, "%.1f");
		changed |= ImGui::DragFloat("Rampage margin", &settings.hazard_rampage_margin, 0.5f, 0.f, 100.f, "%.1f");
		changed |= ImGui::DragFloat("Soft cost multiplier", &settings.hazard_soft_cost_mult, 0.1f, 0.f, 50.f, "%.1f");
		changed |= ImGui::DragFloat("Boundary cost multiplier", &settings.hazard_boundary_cost_mult, 0.1f, 1.f, 50.f, "%.1f");
		changed |= ImGui::DragFloat("Inside cost multiplier", &settings.hazard_inside_cost_mult, 0.5f, 1.f, 200.f, "%.1f");
		changed |= ImGui::DragFloat("Height extent", &settings.hazard_height_extent, 0.5f, 1.f, 200.f, "%.1f");
		changed |= ImGui::DragInt("Refresh (ms)", &settings.hazard_refresh_ms, 10.f, 50, 5000);
		changed |= ImGui::DragInt("Rescan (ms)", &settings.hazard_rescan_ms, 10.f, 100, 10000);
		changed |= ImGui::DragFloat("Move epsilon", &settings.hazard_move_epsilon, 0.1f, 0.f, 20.f, "%.1f");
		changed |= ImGui::DragInt("Post-check iterations", &settings.hazard_postcheck_iterations, 0.2f, 0, 16);
		if (changed)
		{
			// radii and cost multipliers are baked into the cached polygon classification
			for (Instance& inst : m_instances)
				inst.polysValid = false;
			m_dirty = true;
			m_overlayDirty = true;
		}
		ImGui::TreePop();
	}

	if (changed)
		nav::SaveSettings(false);
}
