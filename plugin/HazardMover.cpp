//
// HazardMover.cpp
//

#include "pch.h"
#include "HazardMover.h"

#include "common/NavMesh.h"
#include "plugin/HazardManager.h"
#include "plugin/KeybindHandler.h"
#include "plugin/MQ2Navigation.h"
#include "plugin/NavigationPath.h"
#include "plugin/PluginSettings.h"
#include "plugin/Utilities.h"
#include "plugin/Waypoints.h"

#include <mq/base/String.h>
#include <DetourNavMeshQuery.h>
#include <imgui.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

using namespace std::chrono_literals;

namespace {

constexpr const char* kHazardTag = "hazard";
// an interrupted command older than this isn't resumed
constexpr auto kResumeMaxAge = 30s;

glm::vec3 PlayerMeshPosition()
{
	PlayerClient* me = GetCharInfo() ? GetCharInfo()->pSpawn : nullptr;
	return me ? glm::vec3{ me->X, me->FloorHeight, me->Y } : glm::vec3{ 0.f };
}

void RunCommandList(const std::string& commands)
{
	for (std::string_view part : mq::split_view(commands, ';'))
	{
		std::string cmd(part);
		mq::trim(cmd);
		if (!cmd.empty())
			EzCommand(cmd.c_str());
	}
}

bool InputString(const char* label, std::string& value)
{
	char buffer[512] = { 0 };
	strncpy_s(buffer, value.c_str(), _TRUNCATE);
	if (ImGui::InputText(label, buffer, sizeof(buffer)))
	{
		value = buffer;
		return true;
	}
	return false;
}

// CWTN class plugin names (RedGuides resource list); their commands use the class code (/brd, /clr, /enc).
const char* CwtnPluginName(const std::string& classCode)
{
	static const std::pair<const char*, const char*> plugins[] = {
		{ "brd", "MQ2Bard" }, { "ber", "MQ2BerZerker" }, { "bst", "MQ2Bst" }, { "clr", "MQ2Cleric" },
		{ "dru", "MQ2Druid" }, { "enc", "MQ2Enchanter" }, { "shd", "MQ2Eskay" }, { "mag", "MQ2Mage" },
		{ "mnk", "MQ2Monk" }, { "nec", "MQ2Necro" }, { "pal", "MQ2Paladin" }, { "rng", "MQ2Ranger" },
		{ "rog", "MQ2Rogue" }, { "shm", "MQ2Shaman" }, { "war", "MQ2War" }, { "wiz", "MQ2Wizard" },
	};
	for (const auto& [code, name] : plugins)
	{
		if (classCode == code)
			return name;
	}
	return nullptr;
}

enum class CwtnPauseState { Running, Paused, Unknown };

// The CWTN class plugins register the CWTN TLO; ${CWTN.Paused} is TRUE/FALSE. Anything else (the TLO isn't
// registered yet: "NULL") is unknown, and then we don't touch the plugin: pausing and resuming it could
// un-pause a plugin the player paused.
CwtnPauseState GetCwtnPauseState()
{
	char buffer[MAX_STRING] = "${CWTN.Paused}";
	ParseMacroData(buffer, MAX_STRING);
	if (mq::ci_equals(buffer, "TRUE"))
		return CwtnPauseState::Paused;
	if (mq::ci_equals(buffer, "FALSE"))
		return CwtnPauseState::Running;
	return CwtnPauseState::Unknown;
}

// ${CWTN.ModeID}: the mode number the CWTN plugin is in, or -1 if it can't be read
int GetCwtnModeId()
{
	char buffer[MAX_STRING] = "${CWTN.ModeID}";
	ParseMacroData(buffer, MAX_STRING);
	if (!buffer[0] || !IsNumber(buffer))
		return -1;
	return GetIntFromString(buffer, -1);
}

std::string ReplaceToken(std::string text, const std::string& token, const std::string& value)
{
	for (size_t pos = text.find(token); pos != std::string::npos; pos = text.find(token, pos + value.size()))
		text.replace(pos, token.size(), value);
	return text;
}

std::string ReplaceClass(std::string text, const std::string& classCode)
{
	return ReplaceToken(std::move(text), "{class}", classCode);
}

// your class's three-letter code in lower case (war, enc, ...), or empty
std::string MyClassCode()
{
	if (!pLocalPlayer || !pEverQuest)
		return {};
	const char* code = pEverQuest->GetClassThreeLetterCode(static_cast<EQClass>(pLocalPlayer->GetClass()));
	std::string classCode = code ? code : "";
	std::transform(classCode.begin(), classCode.end(), classCode.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return classCode;
}

} // namespace

//============================================================================

HazardMover::HazardMover(HazardManager* manager)
	: m_manager(manager)
	, m_rng(std::random_device{}())
{
}

HazardMover::~HazardMover() = default;

void HazardMover::Initialize()
{
	m_endedConn = g_mq2Nav->NavigationEnded.Connect(
		[this](const std::shared_ptr<DestinationInfo>& info, NavEndReason reason) { OnNavigationEnded(info, reason); });

	if (auto* keybinds = g_mq2Nav->Get<KeybindHandler>())
		m_keyConn = keybinds->OnMovementKeyPressed.Connect([this]() { OnMovementKey(); });
}

void HazardMover::Shutdown()
{
	m_lure = LureState{};

	if (m_moveActive)
	{
		// observers are promised one Finished per Started, also when MQ2Nav unloads mid-move
		m_moveActive = false;
		RunEndCommands();
		DispatchMoveEvent(nav::NavObserverEvent::HazardMoveFinished);
	}
	RestoreCwtn("MQ2Nav unloading");

	m_endedConn.Disconnect();
	m_keyConn.Disconnect();
	m_moveDest.reset();
	m_resume.reset();
	m_moveActive = false;
	m_state = State::Idle;
}

void HazardMover::OnBeginZone()
{
	// The lure's transient rules go with the zone's rules.
	if (IsLureActive())
		SPDLOG_INFO("Lure: stopped (zoning)");
	m_lure = LureState{};

	// The plugin's zone reset ended any path of ours, but a move can be open without one (a lure standing
	// between replans or holding, or a finish still pending): close it, so the paused macro/CWTN are
	// resumed and observers get their HazardMoveFinished.
	if (m_moveActive)
		FinishMove(NavEndReason::Canceled);
	RestoreCwtn("zoning");
	m_moveDest.reset();
	m_finishPending = false;
	m_resume.reset();
	m_resumePending = false;
	m_state = State::Idle;
	m_lastCandidates.clear();
}

void HazardMover::SetEnabled(bool enabled)
{
	m_enabled = enabled;
	if (enabled)
		return;

	if (m_state == State::Pending)
		m_state = State::Idle;

	// OnPulse stops watching the move once autonomy is off, so end it now: otherwise a move whose
	// path ends without a reset would leave IsHazardMoveActive() (and the paused macro/CWTN) stuck.
	// A lure isn't part of autonomy and keeps going.
	if (m_moveActive && !m_finishPending && !IsLureActive())
		AbortMove(NavEndReason::Canceled);
	if (!IsLureActive())
		RestoreCwtn("autonomy off");
}

const char* HazardMover::GetStateName() const
{
	if (m_lure.phase == LurePhase::Waiting)
		return "lure: waiting";
	if (m_lure.phase == LurePhase::Luring)
		return "luring";
	if (m_lure.phase == LurePhase::Holding)
		return "lure: holding";

	switch (m_state)
	{
	case State::Idle: return "idle";
	case State::Pending: return "reacting";
	case State::Moving: return "moving out";
	}
	return "?";
}

float HazardMover::Random01()
{
	return std::uniform_real_distribution<float>(0.f, 1.f)(m_rng);
}

int HazardMover::ReactionDelayMs(int minMs, int maxMs)
{
	if (maxMs <= minMs)
		return minMs;

	// Human reaction times aren't spread evenly: they bunch up a little above the fastest possible and
	// trail off towards slow ones. A log-normal on top of the minimum gives that shape; with 250-1000
	// the median is about 0.5 s, three quarters land between 0.4 and 0.7 s, and 1-2% take over 0.9 s.
	const float range = static_cast<float>(maxMs - minMs);
	const float median = 0.35f * range;
	std::normal_distribution<float> normal(0.f, 0.5f);
	for (int attempt = 0; attempt < 8; ++attempt)
	{
		float delay = median * std::exp(normal(m_rng));
		if (delay <= range)
			return minMs + static_cast<int>(delay);
	}

	return std::uniform_int_distribution<int>(minMs, maxMs)(m_rng);
}

//----------------------------------------------------------------------------

int HazardMover::FindHazardToEscape(const HazardSnapshot& snapshot, const glm::vec3& meshPos, bool* hardBreach) const
{
	auto& settings = nav::GetSettings();
	glm::vec2 p{ meshPos.x, meshPos.z };
	int softHit = -1;

	for (size_t i = 0; i < snapshot.hazards.size(); ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];

		// inside=hold means "stay put if caught in it"; seek zones aren't escaped from
		if (h.mode != HazardMode::Avoid || h.inside != HazardInsideAction::Flee)
			continue;
		if (std::fabs(meshPos.y - h.height) > settings.hazard_height_extent)
			continue;

		if (hazard::PointInShape(h.shape, p, h.hardRadius))
		{
			*hardBreach = true;
			return static_cast<int>(i);
		}

		if (softHit < 0 && settings.hazard_evade_soft && h.softRadius > h.hardRadius
			&& hazard::PointInShape(h.shape, p, h.softRadius))
		{
			softHit = static_cast<int>(i);
		}
	}

	*hardBreach = false;
	return softHit;
}

int HazardMover::FindUncrossable(const HazardSnapshot& snapshot, const glm::vec3& meshPos, float limit) const
{
	const float heightExtent = nav::GetSettings().hazard_height_extent;
	glm::vec2 p{ meshPos.x, meshPos.z };
	for (size_t i = 0; i < snapshot.hazards.size(); ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];
		if (h.mode != HazardMode::Avoid || h.inside != HazardInsideAction::Flee || h.priority <= limit)
			continue;
		if (std::fabs(meshPos.y - h.height) <= heightExtent && hazard::PointInShape(h.shape, p, h.hardRadius))
			return static_cast<int>(i);
	}
	return -1;
}

HazardMover::Violation HazardMover::Assess(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const
{
	auto& settings = nav::GetSettings();
	const float heightExtent = settings.hazard_height_extent;
	glm::vec2 p{ meshPos.x, meshPos.z };
	Violation v;

	// seek rules: broken when outside every one of the rule's zones
	struct SeekRule { int ruleId; float priority; bool satisfied; };
	std::vector<SeekRule> seekRules;

	for (size_t i = 0; i < snapshot.hazards.size(); ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];
		if (h.mode == HazardMode::Seek)
		{
			auto it = std::find_if(seekRules.begin(), seekRules.end(), [&](const SeekRule& r) { return r.ruleId == h.ruleId; });
			if (it == seekRules.end())
			{
				seekRules.push_back({ h.ruleId, h.priority, false });
				it = seekRules.end() - 1;
			}
			if (!it->satisfied && snapshot.SatisfiesSeek(i, meshPos, heightExtent))
				it->satisfied = true;
			continue;
		}

		if (std::fabs(meshPos.y - h.height) > heightExtent)
			continue;
		if (hazard::PointInShape(h.shape, p, h.hardRadius))
		{
			v.worst = std::max(v.worst, h.priority);
			v.total += h.priority;
		}
		else if (settings.hazard_evade_soft && h.inside == HazardInsideAction::Flee && h.softRadius > h.hardRadius
			&& hazard::PointInShape(h.shape, p, h.softRadius))
		{
			++v.soft;
		}
	}

	for (const SeekRule& r : seekRules)
	{
		if (!r.satisfied)
		{
			v.worst = std::max(v.worst, r.priority);
			v.total += r.priority;
		}
	}
	return v;
}

void HazardMover::OnPulse()
{
	// finish a move that ended last pulse (deferred out of the NavigationEnded callback, so observers
	// receiving HazardMoveFinished may start their own commands)
	if (m_finishPending)
	{
		m_finishPending = false;
		if (!HandleLureMoveEnded(m_finishReason))
			FinishMove(m_finishReason);
	}

	// put the CWTN plugin back once clear of hazards (whether or not autonomy is on: a lure overrides it too)
	UpdateCwtnRestore(clock::now());

	if (m_resumePending)
	{
		m_resumePending = false;
		TryResume();
		return;
	}

	// A lure runs whether or not autonomy is on. While it waits for the mob, getting out of hazards works
	// as with autonomy on (the aura may spawn on you); once it leads the mob, it does all the moving.
	if (IsLureActive())
	{
		if (nav::ValidIngame(true) && !gZoning)
			LurePulse(GetHazardSnapshot());
		if (m_lure.phase == LurePhase::Luring || m_lure.phase == LurePhase::Holding)
			return;
	}
	const bool lureWaiting = m_lure.phase == LurePhase::Waiting;

	if (!nav::ValidIngame(true) || gZoning)
		return;

	if (!m_enabled && !lureWaiting)
	{
		// with autonomy off, a move it didn't start (the walk to a lure's return point) is still watched
		if (m_state == State::Moving && m_moveActive && !m_finishPending)
			SuperviseMove(clock::now());
		return;
	}

	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	if (!mesh || !mesh->IsNavMeshLoaded())
		return;

	auto snapshot = GetHazardSnapshot();
	clock::time_point now = clock::now();
	auto& settings = nav::GetSettings();
	glm::vec3 meshPos = PlayerMeshPosition();

	switch (m_state)
	{
	case State::Idle:
	{
		// forget an interrupted command that is too old to resume sensibly
		if (m_resume && now - m_resumeSavedAt > kResumeMaxAge)
			m_resume.reset();

		if (!snapshot || now < m_suppressedUntil)
		{
			m_seekUnsatisfied = false;
			return;
		}

		int minMs = settings.hazard_reaction_min_ms;
		int maxMs = std::max(minMs, settings.hazard_reaction_max_ms);
		// noticedAt: when the situation began. Time already spent since then (the seek grace) is part of
		// the reaction, not added on top of it, so leaving a seek zone is answered as quickly as a hazard.
		auto startReacting = [&](bool seek, const std::string& name, clock::time_point noticedAt)
		{
			int delay = ReactionDelayMs(minMs, maxMs);
			m_deadline = std::max(now, noticedAt + std::chrono::milliseconds(delay));
			m_pendingSeek = seek;
			m_state = State::Pending;
			SPDLOG_DEBUG("Hazard autonomy: {} '{}', reaction {}ms, moving in {}ms", seek ? "outside seek zone" : "inside", name,
				delay, std::chrono::duration_cast<std::chrono::milliseconds>(m_deadline - now).count());
		};

		// getting out of an avoid hazard comes first
		bool breach = false;
		const int insideIndex = FindHazardToEscape(*snapshot, meshPos, &breach);
		int index = insideIndex;
		// standing in a hazard on purpose (every way out breaks something more important): until the next
		// look, seek zones are still looked after
		if (index >= 0 && m_escapeHeldByPriority && now < m_noEscapeUntil)
			index = -1;
		if (index >= 0)
		{
			if (now < m_noEscapeUntil)
				return;

			// a hard breach always gets a reaction; soft-only evasion respects the retarget throttle
			if (!breach && now - m_lastMoveStart < std::chrono::milliseconds(settings.hazard_retarget_min_ms))
				return;

			m_pendingSpawnId = snapshot->hazards[index].spawnId;
			startReacting(false, snapshot->hazards[index].name, now);
			return;
		}
		if (insideIndex < 0)
		{
			m_lastFailedSpawnId = 0;
			m_escapeHeldByPriority = false;
		}

		// Then getting into a seek zone, after being outside it for the grace period. Never while another
		// navigation command is running: the player (or a plugin) going somewhere wins over seeking,
		// otherwise the two would keep interrupting each other.
		// (seek zones are autonomy only, not for a lure that's waiting with autonomy off)
		int seekIndex = !m_enabled || g_mq2Nav->IsActive() ? -1 : FindSeekTarget(*snapshot, meshPos);
		if (seekIndex < 0)
		{
			m_seekUnsatisfied = false;
			m_lastSeekFailedSpawnId = 0;
			return;
		}

		if (now < m_noSeekUntil)
			return;

		if (!m_seekUnsatisfied)
		{
			m_seekUnsatisfied = true;
			m_seekUnsatisfiedSince = now;
		}

		if (now - m_seekUnsatisfiedSince < std::chrono::milliseconds(settings.hazard_seek_grace_ms)
			|| now - m_lastMoveStart < std::chrono::milliseconds(std::min(1000, settings.hazard_retarget_min_ms)))
		{
			return;
		}

		m_pendingSpawnId = snapshot->hazards[seekIndex].spawnId;
		startReacting(true, snapshot->hazards[seekIndex].name, m_seekUnsatisfiedSince);
		return;
	}

	case State::Pending:
	{
		if (!snapshot)
		{
			m_state = State::Idle;
			return;
		}

		// an avoid breach always wins over a pending seek (unless it's one we're standing in on purpose)
		bool breach = false;
		int index = FindHazardToEscape(*snapshot, meshPos, &breach);
		if (index >= 0 && m_pendingSeek && m_escapeHeldByPriority && now < m_noEscapeUntil)
			index = -1;
		// (a navigation command started meanwhile cancels a pending seek)
		int seekIndex = index < 0 && m_pendingSeek && !g_mq2Nav->IsActive() ? FindSeekTarget(*snapshot, meshPos) : -1;
		if (index < 0 && seekIndex < 0)
		{
			m_state = State::Idle; // it moved away (or we did)
			return;
		}

		if (now < m_deadline)
			return;

		m_state = State::Idle;
		m_seekUnsatisfied = false;
		if (index >= 0)
			PlanAndStart(*snapshot, index, breach);
		else
			PlanSeek(*snapshot, seekIndex);
		return;
	}

	case State::Moving:
	{
		if (!m_moveActive)
		{
			m_state = State::Idle;
			return;
		}

		if (!SuperviseMove(now))
			return;

		if (!snapshot || now - m_lastMoveStart <= 500ms)
			return;

		// a replan that found nothing isn't retried every frame (each one paths a dozen candidates)
		if (now < m_nextReplan)
			return;

		const float heightExtent = settings.hazard_height_extent;
		glm::vec3 targetMesh{ m_moveTarget.x, m_moveTarget.z, m_moveTarget.y };

		// the target got worse than when it was picked: a hazard moved onto it or a new one appeared, or a
		// seek zone it was in moved away
		const bool targetWorse = m_moveTargetViolation < Assess(*snapshot, targetMesh);

		if (m_moveIsSeek)
		{
			// caught on the way by an avoid hazard that matters more than what this move is fixing: getting out
			// wins (hazards it may cross, or was already standing in, don't count)
			int index = FindUncrossable(*snapshot, meshPos, m_moveCrossBelow);
			if (index >= 0)
			{
				SPDLOG_DEBUG("Hazard autonomy: hazard on the way into the seek zone, getting out first");
				if (!PlanAndStart(*snapshot, index, true))
					m_nextReplan = now + 1s;
				return;
			}

			// the zone moved or turned (e.g. "behind the boss"): pick a spot in it again
			bool targetStillGood = !targetWorse;
			if (targetStillGood)
			{
				targetStillGood = false;
				for (size_t i = 0; i < snapshot->hazards.size(); ++i)
				{
					if (snapshot->hazards[i].mode == HazardMode::Seek && snapshot->hazards[i].ruleId == m_moveRuleId
						&& snapshot->SatisfiesSeek(i, targetMesh, heightExtent))
					{
						targetStillGood = true;
						break;
					}
				}
			}

			if (!targetStillGood)
			{
				// is the zone we were heading for still there? (the aura despawned, its rule was disabled or
				// switched by a trigger, or a where= filter stopped matching)
				const bool zoneGone = std::none_of(snapshot->hazards.begin(), snapshot->hazards.end(),
					[&](const HazardEntry& h) { return h.mode == HazardMode::Seek && h.ruleId == m_moveRuleId; });

				int seekIndex = FindSeekTarget(*snapshot, meshPos);
				if (seekIndex >= 0)
				{
					if (zoneGone)
						SPDLOG_INFO("Hazard: '{}' is gone, moving into '{}' instead", m_moveHazardName, snapshot->hazards[seekIndex].name);
					else
						SPDLOG_DEBUG("Hazard autonomy: seek spot moved, replanning");
					if (!PlanSeek(*snapshot, seekIndex))
						m_nextReplan = now + 1s;
				}
				else
				{
					// Nothing left to seek: the zone is gone, or we're already standing in it (the spot we were
					// heading for no longer is). Stop here rather than walk on to a spot that means nothing now;
					// ending it as reached resumes the command the move interrupted.
					if (zoneGone)
						SPDLOG_INFO("Hazard: '{}' is gone, stopping", m_moveHazardName);
					else
						SPDLOG_DEBUG("Hazard autonomy: already in '{}', stopping", m_moveHazardName);
					AbortMove(NavEndReason::Reached);
				}
			}
			return;
		}

		// the hazard we're fleeing is gone (despawned, or its rule turned off): with nothing else to get out
		// of, stop here instead of walking on to a spot picked for a hazard that isn't there any more.
		// A return= move still finishes: the camp or the raid is where the player wants to be anyway.
		// The rule's despawn= wins over the global setting (a rule removed meanwhile: the global one).
		const HazardRule* fledRule = m_manager->GetRule(m_moveRuleId);
		const bool stopOnDespawn = fledRule && fledRule->despawnStop
			? *fledRule->despawnStop : settings.hazard_escape_stop_on_despawn;
		if (stopOnDespawn && !m_moveIsReturn)
		{
			const bool fledGone = std::none_of(snapshot->hazards.begin(), snapshot->hazards.end(),
				[&](const HazardEntry& h)
				{
					return h.mode == HazardMode::Avoid && h.ruleId == m_moveRuleId
						&& (m_moveSpawnId == 0 || h.spawnId == m_moveSpawnId);
				});
			if (fledGone)
			{
				bool breach = false;
				if (FindHazardToEscape(*snapshot, meshPos, &breach) < 0)
				{
					SPDLOG_INFO("Hazard: '{}' is gone, stopping", m_moveHazardName);
					AbortMove(NavEndReason::Reached);
					return;
				}
			}
		}

		// the escape point became worse (the hazard moved onto it, or a new one appeared): pick another
		if (targetWorse)
		{
			bool breach = false;
			int index = FindHazardToEscape(*snapshot, meshPos, &breach);
			if (index >= 0)
			{
				SPDLOG_DEBUG("Hazard autonomy: escape point is no longer safe, replanning");
				if (!PlanAndStart(*snapshot, index, breach))
					m_nextReplan = now + 1s;
			}
		}
		return;
	}
	}
}

//----------------------------------------------------------------------------

bool HazardMover::PlanAndStart(const HazardSnapshot& snapshot, int hazardIndex, bool hardBreach)
{
	auto& settings = nav::GetSettings();
	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh ? mesh->GetNavMeshQuery() : nullptr;
	if (!query)
		return false;

	const HazardEntry& hazard = snapshot.hazards[hazardIndex];
	const glm::vec3 meshPos = PlayerMeshPosition();
	const float heightExtent = settings.hazard_height_extent;

	// The rule names a place to go (a camp spot, the rest of the raid): try that first. If nothing near
	// it is safe and reachable, fall through to the nearest safe spot around the hazard.
	if (const HazardRule* rule = m_manager->GetRule(hazard.ruleId); rule && rule->returnTo.IsSet())
	{
		const HazardReturn ret = rule->returnTo;
		if (PlanReturn(snapshot, hazardIndex, ret))
			return true;
	}

	// Only spots better than staying put count (see Violation): normally that means outside every hazard,
	// but a hazard of lower priority may be stood in, or crossed, when that keeps something more important.
	const Violation here = Assess(snapshot, meshPos);
	(void)hardBreach;

	// Rings to look on: around this hazard, and around every other one we're inside too. When hazards
	// overlap (two rules on one spawn, or a big aura around a small one), the way out of the inner one is
	// beyond the outer one.
	std::vector<int> rings{ hazardIndex };
	for (size_t i = 0; i < snapshot.hazards.size() && rings.size() < 4; ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];
		if (static_cast<int>(i) != hazardIndex && h.mode == HazardMode::Avoid
			&& std::fabs(meshPos.y - h.height) <= heightExtent
			&& hazard::PointInShape(h.shape, glm::vec2{ meshPos.x, meshPos.z }, h.hardRadius))
		{
			rings.push_back(static_cast<int>(i));
		}
	}

	const int count = settings.hazard_candidate_count;
	dtQueryFilter filter; // projection only
	const float extents[3] = { 2.f, heightExtent, 2.f };
	const auto boundary = m_manager->GetMoveBoundary();

	m_lastCandidates.clear();
	Candidate best;
	bool found = false;
	bool worseOnly = false;   // spots existed, but none better than staying

	for (int ringIndex : rings)
	{
		const HazardEntry& ring = snapshot.hazards[ringIndex];

		// Standoff: just outside the hard radius plus a random part of the soft band, so the spot differs
		// every time (and isn't always the same exact distance). When soft breaches are evaded too, the spot
		// has to be outside the soft radius, or we'd just move to another spot that triggers again.
		const float margin = std::max(2.f, ring.hardRadius * 0.05f);
		const bool beyondSoft = settings.hazard_evade_soft && ring.softRadius > ring.hardRadius;
		const float baseRadius = beyondSoft ? ring.softRadius : ring.hardRadius;
		const float band = beyondSoft
			? std::max(2.f, (ring.softRadius - ring.hardRadius) * 0.3f)
			: std::max(0.f, ring.softRadius - ring.hardRadius);
		const float angleJitter = Random01() * hazard::kTwoPi;

		for (int i = 0; i < count; ++i)
		{
			float angle = angleJitter + hazard::kTwoPi * i / count;
			float radius = baseRadius + margin + band * Random01();
			glm::vec2 p2 = ring.shape.center + hazard::DirectionFromAngle(angle) * radius;
			if (!InsideBoundary(boundary.get(), p2))
				continue; // outside the room

			// project onto the mesh near our own floor
			float probe[3] = { p2.x, meshPos.y, p2.y };
			float nearest[3];
			dtPolyRef ref = 0;
			query->findNearestPoly(probe, extents, &filter, &ref, nearest);
			if (!ref || glm::distance(glm::vec2{ nearest[0], nearest[2] }, p2) > 2.f)
				continue;

			glm::vec3 candidateMesh{ nearest[0], nearest[1], nearest[2] };
			if (std::fabs(candidateMesh.y - meshPos.y) > heightExtent)
				continue; // different floor
			if (beyondSoft && hazard::PointInShape(ring.shape, glm::vec2{ candidateMesh.x, candidateMesh.z }, ring.softRadius))
				continue; // projection pulled it back into the soft band

			const Violation violation = Assess(snapshot, candidateMesh);
			if (std::isinf(violation.worst))
				continue; // inside a hazard that never gives way
			if (!(violation < here))
			{
				worseOnly = true;
				continue; // no better than staying: inside a hazard that matters as much, or out of a seek zone that matters more
			}

			glm::vec3 eqPos{ candidateMesh.x, candidateMesh.z, candidateMesh.y };
			float length = PathLengthTo(eqPos, here.worst);
			if (length < 0.f)
				continue;

			// prefer spots away from other hazards
			float otherDistance = 50.f;
			glm::vec2 c2{ candidateMesh.x, candidateMesh.z };
			for (size_t j = 0; j < snapshot.hazards.size(); ++j)
			{
				if (std::find(rings.begin(), rings.end(), static_cast<int>(j)) != rings.end())
					continue;
				const HazardEntry& other = snapshot.hazards[j];
				if (other.mode != HazardMode::Avoid)
					continue; // seek zones are places we *want* to be (Assess)
				if (std::fabs(candidateMesh.y - other.height) > heightExtent)
					continue;
				otherDistance = std::min(otherDistance, hazard::DistanceToShape(other.shape, c2, other.hardRadius));
			}

			Candidate c;
			c.eqPos = eqPos;
			c.pathLength = length;
			c.violation = violation;
			c.score = length
				- settings.hazard_other_hazard_weight * otherDistance
				+ settings.hazard_candidate_random_weight * length * Random01()
				- AnchorBonus(eqPos);
			m_lastCandidates.push_back(c);

			if (!found || c.BetterThan(best))
			{
				best = c;
				found = true;
			}
		}
	}

	if (!found)
	{
		if (m_lastFailedSpawnId != hazard.spawnId)
		{
			if (worseOnly)
				SPDLOG_INFO("Hazard autonomy: staying in '{}': every way out breaks a rule of the same or higher priority", hazard.name);
			else
				SPDLOG_WARN("Hazard autonomy: no safe spot found to get out of '{}', holding position", hazard.name);
			m_lastFailedSpawnId = hazard.spawnId;
		}

		// the search is expensive: don't repeat it every reaction delay, even for a hard breach
		m_noEscapeUntil = clock::now() + std::chrono::milliseconds(std::max(1000, settings.hazard_retarget_min_ms));
		m_escapeHeldByPriority = worseOnly;
		return false;
	}

	m_lastFailedSpawnId = 0;
	m_escapeHeldByPriority = false;
	const uint32_t spawnId = hazard.spawnId; // (BeginMove may publish a new snapshot)
	if (!BeginMove(best.eqPos, hazard.name, false, hazard.ruleId, best.pathLength, nullptr, false, here.worst))
		return false;
	m_moveSpawnId = spawnId;
	return true;
}

bool HazardMover::IsUnsafeSpot(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const
{
	auto& settings = nav::GetSettings();
	if (snapshot.FindContaining(meshPos, settings.hazard_height_extent) >= 0)
		return true;

	// with soft evasion on, a spot in a soft ring would trigger the next move right away
	bool breach = false;
	return settings.hazard_evade_soft && FindHazardToEscape(snapshot, meshPos, &breach) >= 0;
}

bool HazardMover::ResolveReturnPoint(const HazardSnapshot& snapshot, const HazardReturn& ret,
	glm::vec3& eqPos, bool* hasZ) const
{
	const float heightExtent = nav::GetSettings().hazard_height_extent;
	PlayerClient* me = pControlledPlayer ? pControlledPlayer : pLocalPlayer;
	*hasZ = true;

	switch (ret.type)
	{
	case HazardReturnType::None:
		return false;

	case HazardReturnType::Loc:
		eqPos = ret.eqPos;
		*hasZ = ret.hasZ;
		return true;

	case HazardReturnType::Waypoint:
	{
		nav::Waypoint wp;
		if (!nav::GetWaypoint(ret.name, wp))
			return false;
		eqPos = wp.location;
		return true;
	}

	case HazardReturnType::Spawn:
	{
		// the nearest living spawn whose name contains the text (not you)
		PlayerClient* best = nullptr;
		float bestDist = FLT_MAX;
		for (PlayerClient* pSpawn = pSpawnManager ? pSpawnManager->FirstSpawn : nullptr; pSpawn; pSpawn = pSpawn->GetNext())
		{
			if (pSpawn == pLocalPlayer || pSpawn == pControlledPlayer || GetSpawnType(pSpawn) == CORPSE)
				continue;
			if (mq::ci_find_substr(pSpawn->Name, ret.name) == -1 && mq::ci_find_substr(pSpawn->DisplayedName, ret.name) == -1)
				continue;

			float dist = me ? glm::distance(glm::vec2{ me->X, me->Y }, glm::vec2{ pSpawn->X, pSpawn->Y }) : 0.f;
			if (dist < bestDist)
			{
				best = pSpawn;
				bestDist = dist;
			}
		}
		if (!best)
			return false;
		eqPos = { best->X, best->Y, best->FloorHeight };
		return true;
	}

	case HazardReturnType::Group:
	case HazardReturnType::Raid:
	{
		// The middle of the others: members standing in a hazard don't count (they're about to leave it).
		std::vector<PlayerClient*> members;
		auto addMember = [&](PlayerClient* pSpawn)
		{
			if (!pSpawn || pSpawn == pLocalPlayer || pSpawn == pControlledPlayer || GetSpawnType(pSpawn) == CORPSE)
				return;
			if (std::find(members.begin(), members.end(), pSpawn) != members.end())
				return;
			glm::vec3 memberMesh{ pSpawn->X, pSpawn->FloorHeight, pSpawn->Y };
			if (snapshot.FindContaining(memberMesh, heightExtent) >= 0)
				return;
			members.push_back(pSpawn);
		};

		if (ret.type == HazardReturnType::Raid && pRaid)
		{
			for (int i = 0; i < MAX_RAID_SIZE; ++i)
			{
				if (pRaid->locations[i] && pRaid->raidMembers[i].Name[0])
					addMember(GetSpawnByName(pRaid->raidMembers[i].Name));
			}
		}

		// return=raid while not in a raid (or nobody else in it is here) uses the group
		if (members.empty() && pLocalPC)
		{
			for (int i = 1; i < MAX_GROUP_SIZE; ++i)
			{
				if (CGroupMember* member = pLocalPC->GetGroupMember(i))
					addMember(member->GetPlayer());
			}
		}

		if (members.empty())
			return false;

		glm::vec3 sum{ 0.f };
		for (PlayerClient* pSpawn : members)
			sum += glm::vec3{ pSpawn->X, pSpawn->Y, pSpawn->FloorHeight };
		eqPos = sum / static_cast<float>(members.size());
		return true;
	}
	}

	return false;
}

bool HazardMover::PlanReturn(const HazardSnapshot& snapshot, int hazardIndex, const HazardReturn& ret)
{
	const HazardEntry& hazard = snapshot.hazards[hazardIndex];
	const uint32_t spawnId = hazard.spawnId;
	if (!PlanReturnTo(snapshot, ret, hazard.name, hazard.ruleId, hazard.ruleId, "escaping to the nearest safe spot"))
		return false;
	m_moveSpawnId = spawnId;
	m_moveIsReturn = true;
	return true;
}

bool HazardMover::PlanReturnTo(const HazardSnapshot& snapshot, const HazardReturn& ret, const std::string& label,
	int ruleId, int failKey, const char* fallback, bool* resolved)
{
	auto& settings = nav::GetSettings();
	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh ? mesh->GetNavMeshQuery() : nullptr;
	if (resolved)
		*resolved = false;
	if (!query)
		return false;

	const glm::vec3 meshPos = PlayerMeshPosition();
	const std::string where = HazardManager::ReturnToString(ret);

	auto failOnce = [&](const char* why)
	{
		if (m_lastReturnFailedRuleId != failKey)
		{
			SPDLOG_INFO("Hazard autonomy: can't use the return point {} for '{}' ({}), {}", where, label, why, fallback);
			m_lastReturnFailedRuleId = failKey;
		}
		return false;
	};

	glm::vec3 point{ 0.f };
	bool hasZ = true;
	if (!ResolveReturnPoint(snapshot, ret, point, &hasZ))
	{
		return failOnce(ret.type == HazardReturnType::Waypoint ? "no such waypoint"
			: ret.type == HazardReturnType::Spawn ? "no such spawn" : "nobody else is here and out of hazards");
	}
	if (resolved)
		*resolved = true;

	// Without a height, look near your own floor, generously: the point can be on a ramp or a step.
	const float probeHeight = hasZ ? point.z : meshPos.y;
	const float verticalExtent = hasZ ? settings.hazard_height_extent : std::max(settings.hazard_height_extent, 50.f);
	const float extents[3] = { 2.f, verticalExtent, 2.f };
	dtQueryFilter filter; // projection only

	// the point itself first, then varied spots around it
	const int count = settings.hazard_candidate_count;
	const float spread = settings.hazard_return_radius;
	const auto boundary = m_manager->GetMoveBoundary();

	// a return spot is always clear of avoid hazards (IsUnsafeSpot), and must not be worse than staying
	// (e.g. out of a seek zone that matters more than the hazard being escaped)
	const Violation here = Assess(snapshot, meshPos);

	m_lastCandidates.clear();
	Candidate best;
	bool found = false;

	for (int i = 0; i < count; ++i)
	{
		glm::vec2 p2{ point.x, point.y };
		if (i > 0 && spread > 0.f)
		{
			// uniform over the disc
			float angle = Random01() * hazard::kTwoPi;
			float radius = spread * std::sqrt(Random01());
			p2 += hazard::DirectionFromAngle(angle) * radius;
		}
		else if (i > 0)
		{
			break; // no spread: only the point itself
		}
		if (!InsideBoundary(boundary.get(), p2))
			continue; // outside the room

		float probe[3] = { p2.x, probeHeight, p2.y };
		float nearest[3];
		dtPolyRef ref = 0;
		query->findNearestPoly(probe, extents, &filter, &ref, nearest);
		if (!ref || glm::distance(glm::vec2{ nearest[0], nearest[2] }, p2) > 2.f)
			continue;

		glm::vec3 candidateMesh{ nearest[0], nearest[1], nearest[2] };
		if (IsUnsafeSpot(snapshot, candidateMesh))
			continue;
		const Violation violation = Assess(snapshot, candidateMesh);
		if (here < violation)
			continue;

		glm::vec3 eqPos{ candidateMesh.x, candidateMesh.z, candidateMesh.y };
		float length = PathLengthTo(eqPos, here.worst);
		if (length < 0.f)
			continue;

		// The user picked the place, so stay close to it: distance from the point counts more than the
		// path length, which mostly breaks ties.
		float fromPoint = glm::distance(glm::vec2{ eqPos.x, eqPos.y }, glm::vec2{ point.x, point.y });

		Candidate c;
		c.eqPos = eqPos;
		c.pathLength = length;
		c.violation = violation;
		c.score = 2.f * fromPoint + 0.1f * length
			+ settings.hazard_candidate_random_weight * spread * Random01()
			- AnchorBonus(eqPos);
		m_lastCandidates.push_back(c);

		if (!found || c.BetterThan(best))
		{
			best = c;
			found = true;
		}
	}

	if (!found)
		return failOnce("no safe, reachable spot near it");

	m_lastReturnFailedRuleId = 0;
	m_lastFailedSpawnId = 0;
	m_escapeHeldByPriority = false;
	SPDLOG_DEBUG("Hazard autonomy: returning to {} ({:.1f} away by path)", where, best.pathLength);
	return BeginMove(best.eqPos, label, false, ruleId, best.pathLength, nullptr, false, here.worst);
}

float HazardMover::PathLengthTo(const glm::vec3& eqPos, float crossBelow) const
{
	auto dest = g_mq2Nav->ParseDestination(fmt::format("locxyz {:.2f} {:.2f} {:.2f}", eqPos.x, eqPos.y, eqPos.z),
		spdlog::level::off);
	if (!dest || !dest->valid)
		return -1.f;
	dest->boundary = m_manager->GetMoveBoundary();
	dest->hazardCrossBelow = crossBelow;
	return g_mq2Nav->GetNavigationPathLength(dest);
}

bool HazardMover::InsideBoundary(const std::vector<glm::vec2>* boundary, const glm::vec2& eqXY)
{
	return !boundary || boundary->size() < 3 || hazard::PointInPolygon(eqXY, *boundary);
}

int HazardMover::FindSeekTarget(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const
{
	const float heightExtent = nav::GetSettings().hazard_height_extent;
	glm::vec2 p{ meshPos.x, meshPos.z };

	// A rule is satisfied when we're inside any of its zones. Of the unsatisfied ones, the one with the
	// highest priority goes first (ties: snapshot order).
	int bestIndex = -1;
	float bestPriority = 0.f;
	std::vector<int> checkedRules;
	for (size_t i = 0; i < snapshot.hazards.size(); ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];
		if (h.mode != HazardMode::Seek
			|| std::find(checkedRules.begin(), checkedRules.end(), h.ruleId) != checkedRules.end())
		{
			continue;
		}
		checkedRules.push_back(h.ruleId);

		int nearest = -1;
		float nearestDist = FLT_MAX;
		bool satisfied = false;
		for (size_t j = i; j < snapshot.hazards.size() && !satisfied; ++j)
		{
			const HazardEntry& e = snapshot.hazards[j];
			if (e.mode != HazardMode::Seek || e.ruleId != h.ruleId)
				continue;
			if (snapshot.SatisfiesSeek(j, meshPos, heightExtent))
			{
				satisfied = true;
				break;
			}
			float d = glm::distance(p, e.shape.center);
			if (d < nearestDist)
			{
				nearestDist = d;
				nearest = static_cast<int>(j);
			}
		}

		if (!satisfied && nearest >= 0 && (bestIndex < 0 || h.priority > bestPriority))
		{
			bestIndex = nearest;
			bestPriority = h.priority;
		}
	}
	return bestIndex;
}

bool HazardMover::PlanSeek(const HazardSnapshot& snapshot, int seekIndex)
{
	auto& settings = nav::GetSettings();
	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh ? mesh->GetNavMeshQuery() : nullptr;
	if (!query)
		return false;

	const HazardEntry& zone = snapshot.hazards[seekIndex];
	const glm::vec3 meshPos = PlayerMeshPosition();
	const float heightExtent = settings.hazard_height_extent;

	// Only spots better than staying put count (see Violation). That keeps us in a seek zone we're already
	// in unless a spot satisfies both, or the other one matters more (so zones that don't overlap can't
	// make us shuttle between them), and out of avoid hazards unless this zone matters more than they do.
	const Violation here = Assess(snapshot, meshPos);
	bool worseOnly = false;   // spots existed, but none better than staying

	const float inner = zone.softRadius;
	const float outer = zone.hardRadius;
	const int count = settings.hazard_candidate_count;
	const float angleJitter = Random01() * hazard::kTwoPi;

	dtQueryFilter filter;
	const float extents[3] = { 2.f, heightExtent, 2.f };
	const auto boundary = m_manager->GetMoveBoundary();

	m_lastCandidates.clear();
	Candidate best;
	bool found = false;

	for (int i = 0; i < count; ++i)
	{
		// spread over the arc (or circle) and between the inner and outer radius, away from both edges
		float angle = zone.shape.IsFullCircle()
			? angleJitter + hazard::kTwoPi * i / count
			: zone.shape.ArcMidAngle() + (2.f * Random01() - 1.f) * zone.shape.arcHalfWidth * 0.8f;
		float radius = inner + (outer - inner) * (0.25f + 0.5f * Random01());
		glm::vec2 p2 = zone.shape.center + hazard::DirectionFromAngle(angle) * radius;
		if (!InsideBoundary(boundary.get(), p2))
			continue; // outside the room

		float probe[3] = { p2.x, zone.height, p2.y };
		float nearest[3];
		dtPolyRef ref = 0;
		query->findNearestPoly(probe, extents, &filter, &ref, nearest);
		if (!ref || glm::distance(glm::vec2{ nearest[0], nearest[2] }, p2) > 2.f)
			continue;

		glm::vec3 candidateMesh{ nearest[0], nearest[1], nearest[2] };
		if (!snapshot.SatisfiesSeek(seekIndex, candidateMesh, heightExtent))
			continue;
		const Violation violation = Assess(snapshot, candidateMesh);
		if (std::isinf(violation.worst))
			continue; // never into a hazard that never gives way
		if (!(violation < here))
		{
			worseOnly = true;
			continue; // inside a hazard, or out of another seek zone, that matters as much or more
		}

		glm::vec3 eqPos{ candidateMesh.x, candidateMesh.z, candidateMesh.y };
		float length = PathLengthTo(eqPos, here.worst);
		if (length < 0.f)
			continue;

		Candidate c;
		c.eqPos = eqPos;
		c.pathLength = length;
		c.violation = violation;
		c.score = length + settings.hazard_candidate_random_weight * length * Random01() - AnchorBonus(eqPos);
		m_lastCandidates.push_back(c);

		if (!found || c.BetterThan(best))
		{
			best = c;
			found = true;
		}
	}

	if (!found)
	{
		if (m_lastSeekFailedSpawnId != zone.spawnId)
		{
			if (worseOnly)
				SPDLOG_INFO("Hazard autonomy: staying put; every spot in '{}' is inside a hazard or out of a seek zone of the same or higher priority", zone.name);
			else
				SPDLOG_WARN("Hazard autonomy: no reachable spot in seek zone '{}' outside hazards", zone.name);
			m_lastSeekFailedSpawnId = zone.spawnId;
		}

		// seek failures throttle seeking only; escaping avoid hazards is never delayed by them
		m_noSeekUntil = clock::now() + std::chrono::milliseconds(std::max(1000, settings.hazard_retarget_min_ms));
		return false;
	}

	m_lastSeekFailedSpawnId = 0;
	return BeginMove(best.eqPos, zone.name, true, zone.ruleId, best.pathLength, nullptr, false, here.worst);
}

float HazardMover::AnchorBonus(const glm::vec3& candidateEQ)
{
	clock::time_point now = clock::now();
	m_anchors.erase(std::remove_if(m_anchors.begin(), m_anchors.end(),
		[now](const Anchor& a) { return now > a.expires; }), m_anchors.end());

	for (const Anchor& a : m_anchors)
	{
		PlayerClient* pSpawn = GetSpawnByID(a.spawnId);
		if (!pSpawn)
			continue;

		glm::vec2 spawn2{ pSpawn->X, pSpawn->Y };
		if (glm::distance(spawn2, glm::vec2{ candidateEQ.x, candidateEQ.y }) <= a.radius)
			return nav::GetSettings().hazard_anchor_weight;
	}
	return 0.f;
}


int HazardMover::RequestAnchor(uint32_t spawnId, float radius, uint32_t ttlMs)
{
	clock::time_point expires = clock::now() + std::chrono::milliseconds(ttlMs);
	for (Anchor& a : m_anchors)
	{
		if (a.spawnId == spawnId)
		{
			a.radius = radius;
			a.expires = expires;
			return a.id;
		}
	}

	Anchor a{ m_nextAnchorId++, spawnId, radius, expires };
	m_anchors.push_back(a);
	return a.id;
}

void HazardMover::ClearAnchor(int anchorId)
{
	m_anchors.erase(std::remove_if(m_anchors.begin(), m_anchors.end(),
		[anchorId](const Anchor& a) { return a.id == anchorId; }), m_anchors.end());
}

bool HazardMover::BeginMove(const glm::vec3& eqTarget, const std::string& hazardName, bool seek, int ruleId, float pathLength,
	const char* verbOverride, bool quiet, float crossBelow)
{
	// remember the command that was running, unless it's already one of ours
	if (g_mq2Nav->IsActive())
	{
		auto active = g_mq2Nav->GetActivePath();
		auto info = active ? active->GetDestinationInfo() : nullptr;
		if (info && info->tag != kHazardTag)
		{
			m_resume = info;
			m_resumePaused = g_mq2Nav->IsPaused();
			m_resumeSpawnId = info->pSpawn ? info->pSpawn->SpawnID : 0;
			m_resumeSavedAt = clock::now();
		}
	}
	else if (!m_moveActive)
	{
		// nothing running: don't later resume a command from some earlier, failed move
		m_resume.reset();
	}

	auto dest = g_mq2Nav->ParseDestination(
		fmt::format("locxyz {:.2f} {:.2f} {:.2f} | tag={}", eqTarget.x, eqTarget.y, eqTarget.z, kHazardTag),
		quiet ? spdlog::level::warn : spdlog::level::info);
	if (!dest || !dest->valid)
		return false;

	// autonomous moves stay in the room
	dest->boundary = m_manager->GetMoveBoundary();
	dest->hazardCrossBelow = crossBelow;

	const char* verb = verbOverride ? verbOverride : seek ? "moving into" : "moving out of";
	dest->command = fmt::format("hazard: {} '{}'", verb, hazardName);
	m_moveCommand = dest->command;

	// set before starting so the NavigationEnded for whatever we replace isn't mistaken for ours
	m_moveDest = dest;
	m_moveTarget = eqTarget;
	m_moveHazardName = hazardName;
	m_moveIsSeek = seek;
	m_moveRuleId = ruleId;
	m_moveSpawnId = 0;      // set by the caller once the move has started
	m_moveIsReturn = false;
	m_moveCrossBelow = crossBelow;
	if (auto snapshot = GetHazardSnapshot())
		m_moveTargetViolation = Assess(*snapshot, glm::vec3{ eqTarget.x, eqTarget.z, eqTarget.y });
	else
		m_moveTargetViolation = {};
	m_lastMoveStart = clock::now();

	g_mq2Nav->BeginNavigation(dest);

	auto active = g_mq2Nav->GetActivePath();
	bool started = g_mq2Nav->IsActive() && active && active->GetDestinationInfo() == dest;
	if (!started)
	{
		m_moveDest.reset();
		if (m_moveActive && !IsLureActive()) // a lure keeps its move open and tries again
			FinishMove(NavEndReason::Failed);
		else if (!m_moveActive && m_resume)
			m_resumePending = true; // we replaced the user's command; put it back

		if (quiet)
			SPDLOG_DEBUG("Hazard autonomy: couldn't start {} '{}'", verb, hazardName);
		else
			SPDLOG_WARN("Hazard autonomy: couldn't start {} '{}'", verb, hazardName);
		m_state = State::Idle;
		return false;
	}

	m_state = State::Moving;
	// the timeout plus time for the walk itself (at a slow 10 units/s), so a distant return point
	// isn't abandoned halfway
	m_moveDeadline = clock::now() + std::chrono::milliseconds(nav::GetSettings().hazard_move_timeout_ms)
		+ std::chrono::milliseconds(static_cast<int>(std::max(0.f, pathLength) * 100.f));

	// a replan continues the same hazard move: Started/Finished stay balanced
	if (!m_moveActive)
	{
		m_moveActive = true;
		RunStartCommands();
		SPDLOG_INFO("Hazard: {} '{}'", verb, hazardName);
		DispatchMoveEvent(nav::NavObserverEvent::HazardMoveStarted);
	}
	return true;
}

void HazardMover::OnNavigationEnded(const std::shared_ptr<DestinationInfo>& info, NavEndReason reason)
{
	if (!m_moveDest || info != m_moveDest)
		return;

	// handled on the next pulse; we're inside the plugin's reset here
	m_moveDest.reset();
	m_finishPending = true;
	m_finishReason = reason;
}

void HazardMover::AbortMove(NavEndReason reason)
{
	// clear our destination first so the NavigationEnded from the stop isn't treated as ours
	m_moveDest.reset();

	if (g_mq2Nav->IsActive())
	{
		auto active = g_mq2Nav->GetActivePath();
		auto info = active ? active->GetDestinationInfo() : nullptr;
		if (info && info->tag == kHazardTag)
			g_mq2Nav->Command_Navigate("stop");
	}

	FinishMove(reason);
}

void HazardMover::FinishMove(NavEndReason reason)
{
	m_moveDest.reset();
	m_finishPending = false;
	m_state = State::Idle;
	m_lastMoveStart = clock::now();

	if (!m_moveActive)
		return;

	m_moveActive = false;
	RunEndCommands();
	DispatchMoveEvent(nav::NavObserverEvent::HazardMoveFinished);

	switch (reason)
	{
	case NavEndReason::Reached:
		// resume what we interrupted (next pulse; starting a command inside NavigationEnded isn't allowed)
		if (m_resume)
			m_resumePending = true;
		break;

	case NavEndReason::Canceled:
		// the player stopped us: back off for a while and forget the old command. Keep a longer back-off
		// already running (a movement key press that paused the move sets its own).
		m_suppressedUntil = std::max(m_suppressedUntil,
			clock::now() + std::chrono::milliseconds(nav::GetSettings().hazard_stop_suppress_ms));
		m_resume.reset();
		break;

	case NavEndReason::Failed:
		// keep the old command; it resumes after a successful move
		break;

	case NavEndReason::Replaced:
		// someone issued a new command: theirs wins
		m_resume.reset();
		break;
	}
}

void HazardMover::DispatchMoveEvent(nav::NavObserverEvent event)
{
	// The nav command's own state points into its destination, which is gone by the time a move finishes
	// (and a lure's move may have no command running at all). This one only points at our members.
	nav::NavCommandState state{};
	state.command = m_moveCommand;
	state.destination = m_moveTarget;
	state.paused = false;
	state.type = nav::DestinationType::Location;
	state.tag = kHazardTag;
	g_mq2Nav->DispatchNavEvent(event, state);
}

bool HazardMover::SuperviseMove(clock::time_point now)
{
	// Our move must still be the active, unpaused command. Paths can also end without a reset
	// (e.g. the path came back empty), and the player may pause it (autopause): either way, end the
	// move so plugins waiting on IsHazardMoveActive() aren't blocked.
	auto active = g_mq2Nav->GetActivePath();
	bool ours = g_mq2Nav->IsActive() && active && active->GetDestinationInfo() == m_moveDest;
	if (!ours)
	{
		if (!m_finishPending)
			AbortMove(NavEndReason::Failed);
		return false;
	}

	if (g_mq2Nav->IsPaused())
	{
		AbortMove(NavEndReason::Canceled);
		return false;
	}

	if (now > m_moveDeadline)
	{
		SPDLOG_WARN("Hazard autonomy: didn't reach the escape point in time (rooted or stuck?), giving up");
		AbortMove(NavEndReason::Failed);
		return false;
	}
	return true;
}

void HazardMover::TryResume()
{
	auto resume = std::move(m_resume);
	m_resume.reset();

	if (!resume || g_mq2Nav->IsActive())
		return; // nothing to resume, or something else is running now

	// a command from long ago (e.g. before a long lure hold) isn't wanted any more
	if (clock::now() - m_resumeSavedAt > kResumeMaxAge)
	{
		SPDLOG_INFO("Hazard: not resuming navigation, it was interrupted too long ago");
		return;
	}

	// raw pointers in the saved destination may be stale by now
	if (resume->type == nav::DestinationType::Spawn)
	{
		PlayerClient* pSpawn = m_resumeSpawnId ? GetSpawnByID(m_resumeSpawnId) : nullptr;
		if (!pSpawn)
		{
			SPDLOG_INFO("Hazard: not resuming navigation, the target is gone");
			return;
		}
		resume->pSpawn = pSpawn;
	}
	else if (resume->type == nav::DestinationType::GroundItem && !resume->groundItem)
	{
		return;
	}

	resume->options.paused = m_resumePaused;
	SPDLOG_INFO("Hazard: resuming navigation");
	g_mq2Nav->BeginNavigation(resume);
}

void HazardMover::OnMovementKey()
{
	// the player is steering: don't fight them
	if (IsLureActive())
	{
		StopLure("you moved");
		return;
	}

	auto delay = std::chrono::milliseconds(nav::GetSettings().hazard_manual_input_suppress_ms);
	m_suppressedUntil = std::max(m_suppressedUntil, clock::now() + delay);

	if (m_state == State::Pending)
		m_state = State::Idle;
}

//----------------------------------------------------------------------------

void HazardMover::RunStartCommands()
{
	auto& settings = nav::GetSettings();

	m_pausedMacro = false;

	if (settings.hazard_pause_macro && gMacroBlock && !gMacroBlock->Paused)
	{
		EzCommand("/mqpause on");
		m_pausedMacro = true;
	}

	OverrideCwtn();
	RunCommandList(settings.hazard_move_start_commands);
}

void HazardMover::RunEndCommands()
{
	auto& settings = nav::GetSettings();

	RunCommandList(settings.hazard_move_end_commands);

	// the CWTN plugin is put back later, once you're clear of hazards (UpdateCwtnRestore)
	m_cwtnClearSince = {};

	if (m_pausedMacro)
	{
		EzCommand("/mqpause off");
		m_pausedMacro = false;
	}
}

void HazardMover::OverrideCwtn()
{
	auto& settings = nav::GetSettings();
	m_cwtnClearSince = {};
	if (m_cwtn.active || !settings.hazard_pause_cwtn)
		return; // still overridden from an earlier move: what it was before that is what gets restored

	const std::string classCode = MyClassCode();
	const char* pluginName = CwtnPluginName(classCode);
	if (!pluginName || !IsPluginLoaded(pluginName))
		return;

	// Only touch it when we know it's running: if the player paused it (or we can't tell), changing it and
	// putting it "back" afterwards would undo the player's choice.
	switch (GetCwtnPauseState())
	{
	case CwtnPauseState::Paused:
		return;

	case CwtnPauseState::Unknown:
		if (!m_warnedCwtnUnknown)
		{
			SPDLOG_WARN("Hazard autonomy: {} is loaded but ${{CWTN.Paused}} isn't TRUE/FALSE, so it's left alone during hazard moves (/nav hazard cwtn off hides this)",
				pluginName);
			m_warnedCwtnUnknown = true;
		}
		return;

	case CwtnPauseState::Running:
		break;
	}

	CwtnOverride cwtn;
	cwtn.classCode = classCode;

	if (settings.hazard_cwtn_action == nav::kCwtnActionPause)
	{
		RunCommandList(ReplaceClass(settings.hazard_cwtn_pause_command, classCode));
		cwtn.paused = true;
	}
	else
	{
		const int mode = GetCwtnModeId();
		if (mode < 0)
		{
			if (!m_warnedCwtnUnknown)
			{
				SPDLOG_WARN("Hazard autonomy: ${{CWTN.ModeID}} can't be read, so {} isn't switched to {} during hazard moves",
					pluginName, nav::CwtnActionToString(settings.hazard_cwtn_action));
				m_warnedCwtnUnknown = true;
			}
			return;
		}
		if (mode == settings.hazard_cwtn_action)
			return; // already in that mode: nothing to switch, nothing to put back

		RunCommandList(ReplaceToken(ReplaceClass(settings.hazard_cwtn_mode_command, classCode),
			"{mode}", std::to_string(settings.hazard_cwtn_action)));
		cwtn.previousMode = mode;
		cwtn.setMode = settings.hazard_cwtn_action;
	}

	cwtn.active = true;
	m_cwtn = cwtn;
	SPDLOG_DEBUG("Hazard: {} {} for hazard moves", pluginName, cwtn.paused ? "paused"
		: fmt::format("switched from mode {} to {}", cwtn.previousMode, cwtn.setMode));
}

void HazardMover::RestoreCwtn(const char* why)
{
	if (!m_cwtn.active)
		return;

	const CwtnOverride cwtn = m_cwtn;
	m_cwtn = {};
	m_cwtnClearSince = {};

	// the plugin may be gone (unloaded, or a different character), or the player may have changed it
	// meanwhile: then their choice stands
	const char* pluginName = CwtnPluginName(cwtn.classCode);
	if (!pluginName || !IsPluginLoaded(pluginName) || cwtn.classCode != MyClassCode())
		return;

	auto& settings = nav::GetSettings();
	if (cwtn.paused)
	{
		if (GetCwtnPauseState() == CwtnPauseState::Paused)
		{
			RunCommandList(ReplaceClass(settings.hazard_cwtn_resume_command, cwtn.classCode));
			SPDLOG_DEBUG("Hazard: {} resumed ({})", pluginName, why);
		}
		return;
	}

	if (cwtn.previousMode >= 0)
	{
		const int mode = GetCwtnModeId();
		if (mode != cwtn.setMode)
		{
			SPDLOG_INFO("Hazard: {} was switched to mode {} by someone else meanwhile, leaving it", pluginName, mode);
			return;
		}
		RunCommandList(ReplaceToken(ReplaceClass(settings.hazard_cwtn_mode_command, cwtn.classCode),
			"{mode}", std::to_string(cwtn.previousMode)));
		SPDLOG_DEBUG("Hazard: {} back to mode {} ({})", pluginName, cwtn.previousMode, why);
	}
}

void HazardMover::UpdateCwtnRestore(clock::time_point now)
{
	if (!m_cwtn.active)
		return;

	// Clear: no hazard move running, about to start, or waiting to finish; and not in a hazard autonomy
	// would get you out of (one you stand in on purpose, see m_escapeHeldByPriority, counts as clear).
	bool clear = !m_moveActive && !m_finishPending && m_state == State::Idle && !IsLureActive();
	if (clear && nav::ValidIngame(true) && !gZoning)
	{
		if (auto snapshot = GetHazardSnapshot())
		{
			bool breach = false;
			if (FindHazardToEscape(*snapshot, PlayerMeshPosition(), &breach) >= 0 && !m_escapeHeldByPriority)
				clear = false;
		}
	}

	if (!clear)
	{
		m_cwtnClearSince = {};
		return;
	}

	if (m_cwtnClearSince == clock::time_point{})
		m_cwtnClearSince = now;
	if (now - m_cwtnClearSince >= std::chrono::milliseconds(nav::GetSettings().hazard_cwtn_restore_ms))
		RestoreCwtn("clear of hazards");
}

//----------------------------------------------------------------------------

void HazardMover::DebugUI()
{
	auto& settings = nav::GetSettings();
	bool changed = false;

	bool enabled = m_enabled;
	if (ImGui::Checkbox("Autonomy: move out of hazards on my own (this zone)", &enabled))
		m_manager->SetAutonomy(enabled);

	ImGui::LabelText("Mover", "%s%s", GetStateName(), m_moveActive ? fmt::format(" ({})", m_moveHazardName).c_str() : "");

	if (IsLureActive())
	{
		ImGui::LabelText("Lure", "%s \"%s\" into \"%s\"", m_lure.phase == LurePhase::Waiting ? "waiting for" : m_lure.phase == LurePhase::Holding ? "holding" : "luring",
			m_lure.spec.mob.c_str(), m_lure.spec.aura.c_str());
		if (ImGui::SmallButton("Stop lure"))
			StopLure("stopped from the panel");
	}

	if (ImGui::TreeNode("Autonomy tuning"))
	{
		changed |= ImGui::DragIntRange2("Reaction (ms)", &settings.hazard_reaction_min_ms, &settings.hazard_reaction_max_ms, 10.f, 0, 5000);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Random delay before moving, like a player noticing. Most reactions land about a third of\n"
				"the way from min to max; a few take nearly the max. Time outside a seek zone counts towards it.");
		changed |= ImGui::DragInt("Min time between moves (ms)", &settings.hazard_retarget_min_ms, 10.f, 0, 10000);
		changed |= ImGui::Checkbox("Also move when only inside the soft radius", &settings.hazard_evade_soft);
		changed |= ImGui::Checkbox("Stop escaping when the hazard despawns", &settings.hazard_escape_stop_on_despawn);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("On: an escape stops where it is once the hazard it flees is gone and you're in no other hazard.\n"
				"Off: walk on to the safe spot. Moves to a rule's return= point always finish.");
		changed |= ImGui::DragInt("Escape points to consider", &settings.hazard_candidate_count, 0.2f, 4, 64);
		changed |= ImGui::DragFloat("Randomness", &settings.hazard_candidate_random_weight, 0.01f, 0.f, 2.f, "%.2f");
		changed |= ImGui::DragFloat("Prefer distance from other hazards", &settings.hazard_other_hazard_weight, 0.05f, 0.f, 5.f, "%.2f");
		changed |= ImGui::DragFloat("Spread around return points", &settings.hazard_return_radius, 0.5f, 0.f, 100.f, "%.1f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Rules with return= escape to a safe spot within this distance of their return point.");
		changed |= ImGui::DragInt("Back off after /nav stop (ms)", &settings.hazard_stop_suppress_ms, 10.f, 0, 30000);
		changed |= ImGui::DragInt("Back off after manual movement (ms)", &settings.hazard_manual_input_suppress_ms, 10.f, 0, 30000);
		ImGui::Separator();
		changed |= ImGui::Checkbox("Pause the running macro while moving", &settings.hazard_pause_macro);
		changed |= ImGui::Checkbox("Hold off the CWTN class plugin while moving", &settings.hazard_pause_cwtn);
		{
			// pause, or a mode: manual (0), vorpal (3), or another mode number
			const char* actions[] = { "pause", "manual (mode 0)", "vorpal (mode 3)", "other mode" };
			int selected = settings.hazard_cwtn_action == nav::kCwtnActionPause ? 0
				: settings.hazard_cwtn_action == nav::kCwtnModeManual ? 1
				: settings.hazard_cwtn_action == nav::kCwtnModeVorpal ? 2 : 3;
			if (ImGui::Combo("CWTN plugin during moves", &selected, actions, IM_ARRAYSIZE(actions)))
			{
				settings.hazard_cwtn_action = selected == 0 ? nav::kCwtnActionPause
					: selected == 1 ? nav::kCwtnModeManual
					: selected == 2 ? nav::kCwtnModeVorpal
					: std::max(settings.hazard_cwtn_action, 1);
				changed = true;
			}
			if (selected == 3)
				changed |= ImGui::SliderInt("CWTN mode", &settings.hazard_cwtn_action, 0, nav::kCwtnModeMax);
			if (m_cwtn.active)
				ImGui::TextDisabled("CWTN plugin is %s; restored once clear of hazards", m_cwtn.paused ? "paused"
					: fmt::format("in mode {} (was {})", m_cwtn.setMode, m_cwtn.previousMode).c_str());
		}
		changed |= ImGui::DragInt("Restore CWTN after clear for (ms)", &settings.hazard_cwtn_restore_ms, 10.f, 0, 30000);
		changed |= InputString("CWTN pause command", settings.hazard_cwtn_pause_command);
		changed |= InputString("CWTN resume command", settings.hazard_cwtn_resume_command);
		changed |= InputString("CWTN mode command", settings.hazard_cwtn_mode_command);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("{class} = your class code, {mode} = the mode number");
		changed |= InputString("Extra start commands", settings.hazard_move_start_commands);
		changed |= InputString("Extra end commands", settings.hazard_move_end_commands);
		ImGui::TextDisabled("Commands are ';'-separated. {class} = your class code (war, enc, ...).");
		ImGui::TreePop();
	}

	if (!m_lastCandidates.empty() && ImGui::TreeNode("Last escape candidates"))
	{
		for (const Candidate& c : m_lastCandidates)
		{
			ImGui::Text("(%.1f, %.1f, %.1f)  path %.1f  score %.1f", c.eqPos.y, c.eqPos.x, c.eqPos.z, c.pathLength, c.score);
		}
		ImGui::TreePop();
	}

	if (changed)
	{
		settings.hazard_reaction_max_ms = std::max(settings.hazard_reaction_min_ms, settings.hazard_reaction_max_ms);
		nav::SaveSettings(false);
	}
}
