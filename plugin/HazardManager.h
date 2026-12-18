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
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class RenderGroup;
class DebugDrawDX;
class dtNavMeshQuery;
class HazardMover;
namespace nav { class MapCircle; class MapLine; }
namespace eqlib { class PlayerClient; class EQGroundItem; }

//----------------------------------------------------------------------------

// radius value meaning "melee range between me and the spawn + rampage margin"
constexpr float kHazardRadiusRampage = -2.f;
// radius value meaning "use the default from settings"
constexpr float kHazardRadiusDefault = -1.f;

enum class HazardMode : uint8_t { Avoid, Seek };
enum class HazardInsideAction : uint8_t { Flee, Hold };

// Priority (priority=): how much a rule matters when autonomy can't satisfy every rule at once. 1 and up,
// or infinite ("inf"): a rule that never gives way. An avoid rule's hazard may be stood in, or crossed, to
// satisfy a rule of higher priority; a seek zone may be left for one. Avoid rules default to infinite, so
// they keep their "never enter" meaning until given a number; seek rules default to 1.
constexpr float kHazardPriorityInfinite = std::numeric_limits<float>::infinity();
constexpr float kHazardPriorityDefault = 0.f;   // stored value: the default for the rule's mode
constexpr float kHazardSeekDefaultPriority = 1.f;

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
	int race = -1;                       // race=: only spawns of this race (same-named auras of different colors), -1 = any
	// where=<Member><op><value>: only spawns whose ${Spawn[id N].<Member>} compares so: = equals, != differs,
	// ~ contains (case-insensitive). Re-checked while tracked, so a spawn that changes (a green aura turning
	// red) moves to the rule that matches it now. Empty = no condition.
	std::string where;
	std::string whereMember;
	std::string whereOp;
	std::string whereValue;
	bool groundItem = false;             // match ground items (type=ground) instead of spawns

	// Avoid: hard = never enter, soft = preferred standoff (cost penalty between hard and soft).
	// Seek:  hard = stay within this radius ("radius="), soft = but not closer than this (optional).
	float hard = kHazardRadiusDefault;
	float soft = kHazardRadiusDefault;
	float arcCenterDeg = 0.f;            // relative to the spawn's facing; 0 = front, 180 = back
	float arcWidthDeg = 360.f;           // 360 = full circle
	HazardInsideAction inside = HazardInsideAction::Flee;
	HazardReturn returnTo;               // avoid only: where autonomy goes when escaping (return=)
	float priority = kHazardPriorityDefault;   // priority=: >= 1, kHazardPriorityInfinite, or the default
	// despawn=stop|walk (avoid): whether an escape stops once the spawn it flees despawns; unset = the
	// global HazardEscapeStopOnDespawn
	std::optional<bool> despawnStop;
	bool sticky = true;                  // keep tracking a matched spawn even if its name/type changes
	bool enabled = true;
	bool transient = false;              // added through the API without persisting (or by a lure)
	bool lure = false;                   // a lure's own (transient) rule: not cleared with the API's rules

	// set while a trigger has changed mode/enabled: the values to save (and restore) instead
	std::optional<HazardMode> savedMode;
	std::optional<bool> savedEnabled;

	bool IsFullCircle() const { return arcWidthDeg >= 359.9f; }

	// the mode the user configured, ignoring a trigger's temporary change
	HazardMode ConfiguredMode() const { return savedMode.value_or(mode); }

	// the priority in effect: the configured one, or the default for the current mode (a trigger that
	// switches an avoid rule to seek also switches its default)
	float EffectivePriority() const
	{
		if (priority != kHazardPriorityDefault)
			return priority;
		return mode == HazardMode::Avoid ? kHazardPriorityInfinite : kHazardSeekDefaultPriority;
	}
};

// A room (/nav room): a polygon on the map that autonomous moves (escapes, return points, seek zones,
// lures) never leave while you're inside it. Corners are EQ (x, y, z); z is only used for drawing.
struct HazardRoom
{
	std::string name;
	std::vector<glm::vec3> corners;
};

// /nav lure: let a mob that chases you run into an aura (a trap) without entering the aura yourself.
struct HazardLureSpec
{
	std::string mob;          // name (substring) of the mob that chases you
	std::string aura;         // name (substring) of the aura to lead it into
	float keep = 30.f;        // stay at least this far from the mob
	float avoid = -1.f;       // aura radius to stay out of when no avoid rule exists for it (-1 = HazardDefaultHard)
	float trap = -1.f;        // the lure is done once the mob is this close to the aura's centre (-1 = the aura radius)
	float waitSeconds = 15.f; // how long to wait for the mob and the aura to show up
	float timeoutSeconds = 60.f;
	// hold: once the mob is in, stand just outside the aura and let it hit you there, so it stays in
	// (a tank). Ends when holdSeconds pass (0 = no limit), the mob or the aura is gone, the mob leaves the
	// aura, or the lure is stopped (/nav lure stop [after=<s>], e.g. from a trigger on the next emote).
	bool hold = false;
	float holdSeconds = 0.f;
	float edge = 2.f;         // while holding: how far outside the aura's radius to stand
	HazardReturn returnTo;    // where to go afterwards (return=)
};

// What a trigger does to its rule(s) when its chat text is seen.
enum class HazardTriggerAction : uint8_t { Seek, Avoid, Enable, Disable, Lure };

constexpr float kMaxTriggerSeconds = 86400.f;

struct HazardTrigger
{
	int id = 0;
	std::string text;                    // chat text; #*# is a wildcard, otherwise "contains"; {me} = your name
	HazardTriggerAction action = HazardTriggerAction::Avoid;
	std::string target;                  // rule name (exact, case-insensitive); for lure: the lure spec
	std::optional<HazardMode> onlyMode;  // only rules configured with this mode (only=avoid|seek)
	float seconds = 0.f;                 // > 0: undo after this long

	// text split at #*#, done once (Compile) instead of for every chat line
	std::vector<std::string> segments;
	bool anchoredStart = false;
	bool anchoredEnd = false;
	bool hasWildcard = false;
	std::string compiledFor;             // the name {me} was replaced with

	bool UsesMe() const;
	void Compile(std::string_view myName = {});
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
	float priority = kHazardPriorityInfinite;   // the rule's effective priority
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

	// Mask of avoid hazards below `priority` that an autonomous move may cross (passable, expensive) on its
	// way to fixing something more important. Never infinite ones, never ones past index 62, and not an
	// inside=hold hazard the position is in (standing still is what that rule is for).
	uint64_t CrossableMask(float priority, const glm::vec3& startMeshPos, float heightExtent) const;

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
	// a saved rule for the same spawns as `rule` (same name, mode, type and race), or 0
	int FindSameRule(const HazardRule& rule) const;
	// replace a rule's settings, keeping its id (adding a rule that already exists)
	bool ReplaceRule(int id, const HazardRule& rule);
	bool RemoveRule(int id);
	int RemoveRulesByPattern(std::string_view pattern, const HazardMode* mode = nullptr);
	// transientOnly: only rules added through the API. mode: only rules of that mode (null = all)
	void ClearRules(bool transientOnly = false, const HazardMode* mode = nullptr);
	bool SetRuleEnabled(int id, bool enabled);
	bool SetRuleMode(int id, HazardMode mode);
	bool SetRuleReturn(int id, const HazardReturn& ret);
	bool SetRulePriority(int id, float priority);
	bool SetRuleDespawnStop(int id, std::optional<bool> stop);

	// parse a despawn= value: stop, walk, or default (unset)
	static bool ParseDespawn(std::string_view text, std::optional<bool>& out);
	static const char* DespawnToString(const std::optional<bool>& stop);

	// parse a where= value ("<Member>=<value>", "<Member>!=<value>", "<Member>~<value>") into the rule
	static bool ParseWhere(std::string_view text, HazardRule& rule, std::string& error);

	// /nav hazard inspect: compare the spawns matching a name, property by property, to find what tells
	// look-alikes apart (for race= or where=)
	void InspectSpawns(std::string_view pattern) const;

	// /nav hazard measure: while on, log your distance to the nearest spawn matching a name whenever a
	// buff or debuff lands on you or fades, and on chat lines with a given text, to find an aura's radius
	void StartMeasure(std::string_view pattern, std::string_view chatText);
	void StopMeasure();
	void MeasureStatus() const;
	bool IsMeasuring() const { return m_measure.active; }

	// parse a priority= value: a number >= 1, "inf"/"infinite"/"never", or "default"
	static bool ParsePriority(std::string_view text, float& out);
	static std::string PriorityToString(float priority);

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
	// rooms (persisted per zone)

	const std::vector<HazardRoom>& GetRooms() const { return m_rooms; }
	const std::string& GetActiveRoomName() const { return m_activeRoom; }

	// The active room's outline as (EQ X, EQ Y) points, but only while the player is inside it (outside
	// it, limiting moves to it would strand you). Autonomous moves stay inside this. null = no limit.
	std::shared_ptr<const std::vector<glm::vec2>> GetMoveBoundary() const;

	//------------------------------------------------------------------------
	// lure

	// parse "\"<mob>\" into \"<aura>\" [keep=<n>] [avoid=<n>] [trap=<n>] [wait=<s>] [timeout=<s>]
	// [hold[=<s>]] [edge=<n>] [return=<where>]"
	bool ParseLure(std::string_view args, HazardLureSpec& out, std::string& error) const;
	std::string DescribeLure(const HazardLureSpec& spec) const;
	// parse "stop [after=<s>]" (a trigger's or /nav lure's stop). False if args isn't a stop; true if it
	// is, with error set when its options are bad.
	static bool ParseLureStop(std::string_view args, float& afterSeconds, std::string& error);

	bool StartLure(const HazardLureSpec& spec);
	// End the lure now, or afterSeconds from now. A lure that is holding the mob counts as done (it goes to
	// its return point); one still waiting or leading the mob is canceled.
	void StopLure(float afterSeconds = 0.f, const char* why = "stopped");
	// /nav stop or /nav pause while a lure stands still (no path to stop): cancel it, also when holding
	void CancelLure(const char* why);
	bool IsLureActive() const;

	// When a spawn appeared (OnAddSpawn), or a default time_point if it was already there when we started.
	std::chrono::steady_clock::time_point GetSpawnSeenTime(uint32_t spawnId) const;

	// the avoid rule for exactly this name (enabled, configured as avoid), or null
	const HazardRule* FindAvoidRule(std::string_view pattern) const;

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
	// the rule's race= and where= conditions (checked again while a spawn is tracked)
	bool FiltersMatch(const HazardRule& rule, eqlib::PlayerClient* pSpawn) const;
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

	HazardRoom* FindRoom(std::string_view name);
	void RoomsChanged(bool save = true);   // rebuild the active outline, redraw, save
	void PrintRooms() const;
	bool HandleRoomCommand(const char* sub, char* mutableLine);
	bool HandleLureCommand(const char* sub, char* mutableLine);
	void DrawRoom(DebugDrawDX& dd) const;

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

	// /nav hazard measure
	struct MeasureSpellStats
	{
		std::string name;
		int landed = 0;
		int faded = 0;
		float nearestLanded = std::numeric_limits<float>::max(); // closest you were when it landed
		float farthestLanded = -1.f;       // farthest you were when it landed
		float farthestLandedRecent = -1.f; // farthest you were in the second before it landed
		float nearestFaded = std::numeric_limits<float>::max();     // closest you were when it faded
	};
	struct MeasureState
	{
		bool active = false;
		std::string pattern;
		std::string chatText;
		std::unordered_set<int> buffs;                      // spell ids on you at the last check
		std::unordered_map<int, MeasureSpellStats> stats;   // by spell id
		std::vector<std::pair<clock::time_point, float>> history; // distance over the last second or so
		uint32_t spawnId = 0;
		std::string spawnName;
		float distance = -1.f;
		int chatLines = 0;
		float chatNearest = std::numeric_limits<float>::max();
		float chatFarthest = -1.f;
		clock::time_point started;
	};
	MeasureState m_measure;
	void UpdateMeasure();
	void MeasureChat(std::string_view line);
	float MeasureRecentMax() const;
	static std::unordered_set<int> CurrentBuffIds();

	std::shared_ptr<const HazardSnapshot> m_snapshot;
	uint64_t m_version = 1;
	double m_lastBuildMs = 0.0;
	size_t m_lastPolyCount = 0;

	clock::time_point m_lastRefresh;
	clock::time_point m_lastRescan;

	std::unique_ptr<HazardMover> m_mover;
	bool m_autonomy = false;   // loaded per zone

	std::vector<HazardRoom> m_rooms;
	std::string m_activeRoom;
	std::shared_ptr<const std::vector<glm::vec2>> m_activeOutline;   // active room, >= 3 corners

	// when each spawn appeared (lure: the aura that spawned around the emote is yours)
	std::unordered_map<uint32_t, clock::time_point> m_spawnSeen;

	std::unique_ptr<RenderGroup> m_overlay;
	std::vector<std::unique_ptr<nav::MapCircle>> m_mapCircles;
	uint64_t m_mapVersion = 0;
	std::unique_ptr<nav::MapLine> m_roomMapLine;
	bool m_roomMapDirty = true;

	mq::Signal<>::ScopedConnection m_meshChangedConn;
};

// The current snapshot, whether or not hazards apply to pathing (autonomy, inside/distance queries).
std::shared_ptr<const HazardSnapshot> GetHazardSnapshot();
// The snapshot for path calculations: null while hazard pathing is off (HazardsEnabled).
std::shared_ptr<const HazardSnapshot> GetPathingHazardSnapshot();
uint64_t GetHazardVersion();
