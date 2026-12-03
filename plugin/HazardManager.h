//
// HazardManager.h
//
// Tracks spawns that must be avoided ("hazards") and publishes a snapshot of their shapes and the
// navmesh polygons they affect. Every path computation (active /nav paths, path length and
// reachability queries from other plugins) reads the snapshot through NavPathFilter.
//

#pragma once

#include "common/NavModule.h"
#include "plugin/HazardGeometry.h"

#include <mq/base/Signal.h>
#include <DetourNavMesh.h>
#include <glm/glm.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class RenderGroup;
class dtNavMeshQuery;
class HazardMover;
namespace nav { class MapCircle; }
namespace eqlib { class PlayerClient; class EQGroundItem; }

//----------------------------------------------------------------------------

// radius value meaning "melee range between me and the spawn + rampage margin"
constexpr float kHazardRadiusRampage = -2.f;
// radius value meaning "use the default from settings"
constexpr float kHazardRadiusDefault = -1.f;

enum class HazardMode : uint8_t { Avoid, Seek };
enum class HazardInsideAction : uint8_t { Flee, Hold };

// Where autonomy goes when it gets you out of this hazard (return=), instead of the nearest safe spot
// around it. If nothing near the return point is safe and reachable, the usual escape is used.
enum class HazardReturnType : uint8_t
{
	None,
	Loc,        // a fixed spot (return="y x [z]" or return=here)
	Waypoint,   // a /nav waypoint, looked up when it's needed (return=wp:<name>)
	Group,      // the middle of your group members that aren't in a hazard (return=group)
	Raid,       // the same for your raid (return=raid)
	Spawn,      // the nearest spawn whose name contains the text, e.g. the main tank (return=spawn:<name>)
};

struct HazardReturn
{
	HazardReturnType type = HazardReturnType::None;
	glm::vec3 eqPos{ 0.f };   // Loc: EQ x, y, z
	bool hasZ = false;        // Loc: z given (otherwise your own floor height is used)
	std::string name;         // Waypoint / Spawn

	bool IsSet() const { return type != HazardReturnType::None; }
};

struct HazardRule
{
	int id = 0;
	HazardMode mode = HazardMode::Avoid;
	std::string pattern;                 // case-insensitive substring of Name or DisplayedName
	int spawnType = -1;                  // eSpawnType, -1 = any
	bool groundItem = false;             // match ground items (type=ground) instead of spawns

	// Avoid: hard = never enter, soft = preferred standoff (cost penalty between hard and soft).
	// Seek:  hard = stay within this radius ("radius="), soft = but not closer than this (optional).
	float hard = kHazardRadiusDefault;
	float soft = kHazardRadiusDefault;
	float arcCenterDeg = 0.f;            // relative to the spawn's facing; 0 = front, 180 = back
	float arcWidthDeg = 360.f;           // 360 = full circle
	HazardInsideAction inside = HazardInsideAction::Flee;
	HazardReturn returnTo;               // avoid only: where autonomy goes when escaping (return=)
	bool sticky = true;                  // keep tracking a matched spawn even if its name/type changes
	bool enabled = true;
	bool transient = false;              // added through the API without persisting

	// set while a trigger has changed mode/enabled: the values to save (and restore) instead
	std::optional<HazardMode> savedMode;
	std::optional<bool> savedEnabled;

	bool IsFullCircle() const { return arcWidthDeg >= 359.9f; }

	// the mode the user configured, ignoring a trigger's temporary change
	HazardMode ConfiguredMode() const { return savedMode.value_or(mode); }
};

// What a trigger does to its rule(s) when its chat text is seen.
enum class HazardTriggerAction : uint8_t { Seek, Avoid, Enable, Disable };

constexpr float kMaxTriggerSeconds = 86400.f;

struct HazardTrigger
{
	int id = 0;
	std::string text;                    // chat text; #*# is a wildcard, otherwise "contains"
	HazardTriggerAction action = HazardTriggerAction::Avoid;
	std::string target;                  // rule name (exact, case-insensitive)
	std::optional<HazardMode> onlyMode;  // only rules configured with this mode (only=avoid|seek)
	float seconds = 0.f;                 // > 0: undo after this long

	// text split at #*#, done once (Compile) instead of for every chat line
	std::vector<std::string> segments;
	bool anchoredStart = false;
	bool anchoredEnd = false;
	bool hasWildcard = false;

	void Compile();
	bool Matches(std::string_view line) const;
	bool Targets(const HazardRule& rule) const;
};

// One hazard in a published snapshot. Seek entries never affect pathing; only the mover uses them.
struct HazardEntry
{
	HazardMode mode = HazardMode::Avoid;
	hazard::Shape shape;
	float hardRadius = 0.f;      // seek: outer radius (stay within)
	float softRadius = 0.f;      // seek: inner radius (not closer than)
	float height = 0.f;          // navmesh y of the floor under the spawn
	glm::vec3 eqPos{ 0.f };
	HazardInsideAction inside = HazardInsideAction::Flee;
	int ruleId = 0;
	uint32_t spawnId = 0;
	std::string name;
};

// Bit for hazard index i in the owner masks. Hazards past 63 share the last bit and are never demoted.
inline uint64_t HazardBit(size_t index) { return 1ull << (index < 63 ? index : 63); }

struct HazardSnapshot
{
	uint64_t version = 0;
	std::vector<HazardEntry> hazards;

	// polygon -> mask of hazards whose hard radius fully contains it (blocked)
	std::unordered_map<dtPolyRef, uint64_t> hardFull;
	// polygon -> mask of hazards whose hard radius partly overlaps it (allowed, penalized, post-checked)
	std::unordered_map<dtPolyRef, uint64_t> hardPartial;
	// polygon -> path cost multiplier from soft rings and hard boundaries (>= 1)
	std::unordered_map<dtPolyRef, float> costMult;

	// Mask of hazards the position is inside that a path may leave ("demoted" to a cost): only
	// inside=flee hazards with their own bit (index < 63). inside=hold hazards stay hard, so a player
	// standing in one holds position.
	uint64_t DemotableMask(const glm::vec3& meshPos, float heightExtent) const;

	// index of the first avoid hazard (outside skipMask) whose hard shape contains the position, or -1
	int FindContaining(const glm::vec3& meshPos, float heightExtent, uint64_t skipMask = 0) const;

	// index of the first avoid hazard (outside skipMask) whose hard shape the segment crosses, or -1
	int FindCrossing(const glm::vec3& a, const glm::vec3& b, float heightExtent, uint64_t skipMask = 0) const;

	// is the position inside seek entry `index` (within its radius and arc, not closer than its inner radius)?
	bool SatisfiesSeek(size_t index, const glm::vec3& meshPos, float heightExtent) const;
};

//----------------------------------------------------------------------------

class HazardManager : public NavModule
{
public:
	HazardManager();
	~HazardManager() override;

	void Initialize() override;
	void Shutdown() override;
	void OnPulse() override;
	void OnBeginZone() override;
	void SetZoneId(int zoneId) override;

	void OnAddSpawn(eqlib::PlayerClient* pSpawn);
	void OnRemoveSpawn(eqlib::PlayerClient* pSpawn);
	void OnAddGroundItem(eqlib::EQGroundItem* pItem);
	void OnRemoveGroundItem(eqlib::EQGroundItem* pItem);

	//------------------------------------------------------------------------
	// rules

	// parse "<name> [type=..] [hard=..|radius=..] [soft=..] [arc=..] [inside=..] [sticky=..]" for a mode
	bool ParseRule(std::string_view args, HazardMode mode, HazardRule& out, std::string& error) const;

	int AddRule(HazardRule rule);                  // returns the new rule id
	bool RemoveRule(int id);
	int RemoveRulesByPattern(std::string_view pattern, const HazardMode* mode = nullptr);
	// transientOnly: only rules added through the API. mode: only rules of that mode (null = all)
	void ClearRules(bool transientOnly = false, const HazardMode* mode = nullptr);
	bool SetRuleEnabled(int id, bool enabled);
	bool SetRuleMode(int id, HazardMode mode);
	bool SetRuleReturn(int id, const HazardReturn& ret);

	const std::vector<HazardRule>& GetRules() const { return m_rules; }
	const HazardRule* GetRule(int id) const { return FindRule(id); }

	// parse a return= value ("here", "y x [z]", "wp:<name>", "group", "raid", "spawn:<name>", "none")
	static bool ParseReturn(std::string_view text, HazardReturn& out, std::string& error);
	static std::string ReturnToString(const HazardReturn& ret);
	std::string DescribeRule(const HazardRule& rule) const;

	//------------------------------------------------------------------------
	// triggers: chat text that changes rules (persisted per zone)

	// parse "\"<text>\" seek|avoid|enable|disable <rule id|\"name\"> [only=avoid|seek] [for=<seconds>]"
	// (a rule id is turned into that rule's name and mode, since ids change when rules are removed)
	bool ParseTrigger(std::string_view args, HazardTrigger& out, std::string& error) const;
	int AddTrigger(HazardTrigger trigger);
	bool RemoveTrigger(int id);
	void ClearTriggers();
	std::string DescribeTrigger(const HazardTrigger& trigger) const;

	// a chat line arrived (also used by /nav trigger test); returns how many triggers fired.
	// Lines spoken by players are ignored unless HazardTriggerFromPlayers is set or this is a test.
	int OnIncomingChat(std::string_view line, bool isTest = false);

	//------------------------------------------------------------------------
	// pathing

	// null when there are no hazards
	std::shared_ptr<const HazardSnapshot> GetSnapshot() const { return m_snapshot; }

	// changes every time the snapshot is republished
	uint64_t GetVersion() const { return m_version; }

	bool IsPlayerInsideHazard(std::string* hazardName = nullptr) const;

	// 2D distance from an EQ position to the nearest hard avoid shape: < 0 if inside, FLT_MAX if none
	float GetHazardDistance(const glm::vec3& eqPos) const;

	//------------------------------------------------------------------------
	// autonomy (persisted per zone)

	void SetAutonomy(bool enabled);
	bool IsAutonomyEnabled() const;
	bool IsHazardMoveActive() const;

	// prefer escape spots within `radius` of a spawn (e.g. a healer staying in range of an emergency
	// target) for ttlMs. Repeated requests for the same spawn refresh it. Returns the anchor id.
	int RequestAnchor(uint32_t spawnId, float radius, uint32_t ttlMs);
	void ClearAnchor(int anchorId);

	//------------------------------------------------------------------------
	// commands / ui

	// handles "/nav avoid ..." and "/nav hazard ..."; returns false if the line isn't a hazard command
	bool HandleCommand(const char* line);

	void DebugUI();

private:
	struct Instance
	{
		int ruleId = 0;
		uint32_t spawnId = 0;                // spawn id, or ground item DropID when ground
		bool ground = false;
		eqlib::PlayerClient* ptr = nullptr;  // spawns only
		std::string name;
		uint8_t type = 0;
		int race = 0;
		bool renamed = false;

		glm::vec3 eqPos{ 0.f };
		float floorHeight = 0.f;     // the floor under the spawn; tall/levitating spawns still block it
		float heading = 0.f;
		float hardRadius = 0.f;
		float softRadius = 0.f;

		// values the published snapshot was built from (for hysteresis)
		glm::vec3 pathedPos{ 0.f };
		float pathedHeading = 0.f;
		float pathedHard = 0.f;
		float pathedSoft = 0.f;

		// polygon classification for the pathed values, reused until this hazard changes
		enum class PolyKind : uint8_t { HardFull, HardPartial, Soft };
		struct CachedPoly { dtPolyRef ref; PolyKind kind; float mult; };
		std::vector<CachedPoly> polys;
		bool polysValid = false;
	};

	const HazardRule* FindRule(int id) const;
	bool RuleMatches(const HazardRule& rule, eqlib::PlayerClient* pSpawn) const;
	bool GroundRuleMatches(const HazardRule& rule, eqlib::EQGroundItem* pItem) const;
	void MatchSpawn(eqlib::PlayerClient* pSpawn);
	void MatchGroundItem(eqlib::EQGroundItem* pItem);
	void ResolveRadii(Instance& inst, const HazardRule& rule, eqlib::PlayerClient* pSpawn);
	void Rescan();
	void RefreshInstances();
	void UpdateInstanceState(Instance& inst, const HazardRule& rule, eqlib::PlayerClient* pSpawn);
	void ClassifyPolys(Instance& inst, const hazard::Shape& shape, dtNavMeshQuery* query);
	void RebuildSnapshot();
	void UpdateVisuals();
	void ClearInstances();

	void LoadRules(int zoneId);
	void SaveRules();
	std::string SerializeRule(const HazardRule& rule) const;
	bool DeserializeRule(std::string_view data, HazardRule& out) const;
	std::string SerializeTrigger(const HazardTrigger& trigger) const;
	bool DeserializeTrigger(std::string_view data, HazardTrigger& out) const;

	void FireTrigger(const HazardTrigger& trigger);
	void ApplyRuleOverride(HazardRule& rule, std::optional<HazardMode> mode, std::optional<bool> enabled);
	void ProcessReverts();
	void PrintTriggers() const;

	void PrintRules(HazardMode mode) const;
	void PrintStatus() const;

	using clock = std::chrono::steady_clock;

	std::vector<HazardRule> m_rules;
	int m_nextRuleId = 1;
	int m_zoneId = -1;

	std::vector<HazardTrigger> m_triggers;
	int m_nextTriggerId = 1;

	// trigger changes with for=N: what to put back, and when
	// only the parts a timed trigger changed are put back
	struct RuleRevert
	{
		int ruleId;
		std::optional<HazardMode> mode;
		std::optional<bool> enabled;
		std::chrono::steady_clock::time_point at;
	};
	std::vector<RuleRevert> m_reverts;

	std::vector<Instance> m_instances;
	// settings the cached polygon classification was built with (soft mult, boundary mult, height extent)
	glm::vec3 m_classifyKey{ -1.f };
	bool m_dirty = true;             // snapshot needs a rebuild
	bool m_overlayDirty = true;      // in-world overlay needs a redraw
	bool m_rescanRequested = true;

	std::shared_ptr<const HazardSnapshot> m_snapshot;
	uint64_t m_version = 1;
	double m_lastBuildMs = 0.0;
	size_t m_lastPolyCount = 0;

	clock::time_point m_lastRefresh;
	clock::time_point m_lastRescan;

	std::unique_ptr<HazardMover> m_mover;
	bool m_autonomy = false;   // loaded per zone

	std::unique_ptr<RenderGroup> m_overlay;
	std::vector<std::unique_ptr<nav::MapCircle>> m_mapCircles;
	uint64_t m_mapVersion = 0;

	mq::Signal<>::ScopedConnection m_meshChangedConn;
};

// The current snapshot, whether or not hazards apply to pathing (autonomy, inside/distance queries).
std::shared_ptr<const HazardSnapshot> GetHazardSnapshot();
// The snapshot for path calculations: null while hazard pathing is off (HazardsEnabled).
std::shared_ptr<const HazardSnapshot> GetPathingHazardSnapshot();
uint64_t GetHazardVersion();
