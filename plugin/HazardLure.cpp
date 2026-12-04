//
// HazardLure.cpp
//
// /nav lure: a mob chases you and has to be led into an aura (a trap) without you entering it.
//
// The mob is assumed to walk straight at you. Standing anywhere on the far side of the aura, so that the
// line from the mob to you passes through the aura's centre, makes it walk through the aura. Several times
// a second we sample spots around the aura, keep the ones that are safe (outside every avoid hazard,
// inside the room, at least `keep` from the mob) and score them by how close the mob->spot line passes to
// the centre. Walking around the aura to reach such a spot is what leads the mob onto the right side; as
// it closes in, the spot moves further out so it never gets nearer than `keep`. A temporary avoid rule
// around the mob keeps our paths away from it.
//

#include "pch.h"
#include "HazardMover.h"

#include "common/NavMesh.h"
#include "plugin/HazardManager.h"
#include "plugin/MQ2Navigation.h"
#include "plugin/NavigationPath.h"
#include "plugin/PluginSettings.h"
#include "plugin/Utilities.h"

#include <mq/base/String.h>
#include <DetourNavMeshQuery.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

using namespace std::chrono_literals;

namespace {

constexpr auto kLurePlanInterval = 250ms;
// an aura that appeared up to this long before the lure started still counts as the new one; if none
// is new, the newest is used once this much time has passed
constexpr auto kAuraGrace = 3s;
// a mob that was already up counts once it came this much closer within the window
constexpr float kApproachUnits = 4.f;
constexpr auto kApproachWindow = 1500ms;
// a mob standing still this long at the aura's edge is trapped too ("the boss falls over")
constexpr auto kMobStillTime = 2s;
// holding: a mob out of the aura this long has been let go (or got away); the hold is over
constexpr auto kMobOutTime = 3s;
// holding: how often to turn toward the mob (so its hits land in front, where they can be blocked)
constexpr auto kFaceInterval = 1s;

PlayerClient* Me()
{
	return pControlledPlayer ? pControlledPlayer : pLocalPlayer;
}

glm::vec3 MyMeshPosition()
{
	PlayerClient* me = Me();
	return me ? glm::vec3{ me->X, me->FloorHeight, me->Y } : glm::vec3{ 0.f };
}

bool NameMatches(PlayerClient* pSpawn, const std::string& pattern)
{
	return mq::ci_find_substr(pSpawn->Name, pattern) != -1 || mq::ci_find_substr(pSpawn->DisplayedName, pattern) != -1;
}

} // namespace

//============================================================================

bool HazardMover::StartLure(const HazardLureSpec& spec)
{
	if (!nav::GetSettings().hazards_enabled)
	{
		SPDLOG_ERROR("Lure: hazard pathing is off, so paths would cross the aura. Turn it on first: /nav hazard pathing on");
		return false;
	}

	if (IsLureActive())
		EndLure(NavEndReason::Replaced, "a new lure replaces it");

	LureState lure;
	lure.spec = spec;
	lure.phase = LurePhase::Waiting;
	lure.started = clock::now();
	lure.nextPlan = lure.started;

	// You must stay out of the aura: use its avoid rule, or add a temporary one (it stays for the rest of
	// the zone, so you keep avoiding the aura afterwards; the next lure reuses it).
	if (const HazardRule* existing = m_manager->FindAvoidRule(spec.aura))
	{
		lure.auraRuleId = existing->id;
	}
	else
	{
		HazardRule rule;
		rule.pattern = spec.aura;
		rule.hard = spec.avoid > 0.f ? spec.avoid : kHazardRadiusDefault;
		rule.transient = true;
		rule.lure = true;
		lure.auraRuleId = m_manager->AddRule(rule);
		lure.auraRuleOwned = true;
		SPDLOG_INFO("Lure: avoiding \"{}\" (hard {}) for this zone", spec.aura,
			spec.avoid > 0.f ? fmt::format("{:g}", spec.avoid) : std::string("default"));
	}

	m_lure = std::move(lure);
	SPDLOG_INFO("Lure: waiting up to {:g}s for \"{}\" to come for you, to lead it into \"{}\"",
		spec.waitSeconds, spec.mob, spec.aura);
	return true;
}

void HazardMover::StopLure(const char* why, bool finished, float afterSeconds)
{
	if (!IsLureActive())
		return;

	if (afterSeconds > 0.f)
	{
		m_lure.stopAt = clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<float>(afterSeconds));
		m_lure.stopFinished = finished;
		m_lure.stopWhy = why;
		SPDLOG_INFO("Lure: stopping in {:g}s", afterSeconds);
		return;
	}

	EndLure(finished && m_lure.phase == LurePhase::Holding ? NavEndReason::Reached : NavEndReason::Canceled, why);
}

void HazardMover::EndLure(NavEndReason reason, const std::string& why)
{
	if (!IsLureActive())
		return;

	LureState lure = std::move(m_lure);
	m_lure = LureState{};

	if (lure.mobRuleId)
		m_manager->RemoveRule(lure.mobRuleId);

	if (reason == NavEndReason::Reached)
		SPDLOG_INFO("Lure: done, {}", why);
	else
		SPDLOG_WARN("Lure: stopped, {}", why);

	// afterwards: the return point, as one continuous hazard move
	if (reason == NavEndReason::Reached && lure.spec.returnTo.IsSet())
	{
		auto snapshot = GetHazardSnapshot();
		const HazardSnapshot empty;
		if (PlanReturnTo(snapshot ? *snapshot : empty, lure.spec.returnTo, lure.spec.aura, lure.auraRuleId, -1, "staying here"))
			return;
	}

	if (m_moveActive)
		AbortMove(reason);
	m_state = State::Idle;
}

bool HazardMover::HandleLureMoveEnded(NavEndReason reason)
{
	if (m_lure.phase != LurePhase::Luring && m_lure.phase != LurePhase::Holding)
		return false;

	switch (reason)
	{
	case NavEndReason::Reached:
		// standing at the spot; the next plan moves us when the mob gets closer
		m_state = State::Idle;
		return true;

	case NavEndReason::Failed:
		// a hazard blocked the way there: pick again right away
		m_lure.haveTarget = false;
		m_lure.nextPlan = clock::now();
		m_state = State::Idle;
		return true;

	case NavEndReason::Canceled:
		EndLure(NavEndReason::Canceled, "navigation was stopped");
		return true;

	case NavEndReason::Replaced:
		EndLure(NavEndReason::Replaced, "another navigation command took over");
		return true;
	}
	return false;
}

void HazardMover::LureProblem(const std::string& problem)
{
	if (m_lure.lastProblem != problem)
	{
		SPDLOG_WARN("Lure: {}", problem);
		m_lure.lastProblem = problem;
	}
}

void HazardMover::PrintLureStatus() const
{
	if (!IsLureActive())
	{
		WriteChatf(PLUGIN_MSG "No lure running.");
		return;
	}

	const LureState& lure = m_lure;
	auto elapsed = std::chrono::duration<float>(clock::now() - lure.started).count();
	if (lure.phase == LurePhase::Waiting)
	{
		WriteChatf(PLUGIN_MSG "Lure: waiting for \ag%s\ax (to lead into \ag%s\ax), %.0fs of %.0fs",
			lure.spec.mob.c_str(), lure.spec.aura.c_str(), elapsed, lure.spec.waitSeconds);
		return;
	}

	PlayerClient* mob = GetSpawnByID(lure.mobSpawnId);
	PlayerClient* me = Me();
	float mobDist = mob && me ? glm::distance(glm::vec2{ mob->X, mob->Y }, glm::vec2{ me->X, me->Y }) : -1.f;
	const std::string stopping = lure.stopAt != clock::time_point{}
		? fmt::format(", stopping in {:.0f}s", std::max(0.f, std::chrono::duration<float>(lure.stopAt - clock::now()).count()))
		: std::string();
	if (lure.phase == LurePhase::Holding)
	{
		const float held = std::chrono::duration<float>(clock::now() - lure.holdingSince).count();
		WriteChatf(PLUGIN_MSG "Lure: holding \ag%s\ax in \ag%s\ax, mob %.0f away, %.0fs%s%s",
			mob ? mob->DisplayedName : lure.spec.mob.c_str(), lure.spec.aura.c_str(), mobDist, held,
			lure.spec.holdSeconds > 0.f ? fmt::format(" of {:g}s", lure.spec.holdSeconds).c_str() : " (until stopped or gone)",
			stopping.c_str());
		return;
	}
	WriteChatf(PLUGIN_MSG "Lure: leading \ag%s\ax into \ag%s\ax, mob %.0f away, %.0fs of %.0fs",
		mob ? mob->DisplayedName : lure.spec.mob.c_str(), lure.spec.aura.c_str(), mobDist,
		std::chrono::duration<float>(clock::now() - lure.luringSince).count(), lure.spec.timeoutSeconds);
}

//----------------------------------------------------------------------------

int HazardMover::FindLureAura(const HazardSnapshot& snapshot)
{
	// Yours is the one that appeared around the time of your emote. If none appeared then (the lure was
	// started late, or by hand), the newest one, after a short grace period.
	const clock::time_point now = clock::now();
	const glm::vec3 meshPos = MyMeshPosition();
	int best = -1;
	bool bestNew = false;
	float bestKey = FLT_MAX;

	for (size_t i = 0; i < snapshot.hazards.size(); ++i)
	{
		const HazardEntry& h = snapshot.hazards[i];
		if (h.ruleId != m_lure.auraRuleId || h.mode != HazardMode::Avoid)
			continue;

		const clock::time_point seen = m_manager->GetSpawnSeenTime(h.spawnId);
		const bool known = seen != clock::time_point{};
		const bool isNew = known && seen >= m_lure.started - kAuraGrace;
		float key = !known ? 1e9f
			: std::fabs(std::chrono::duration<float>(seen - m_lure.started).count());
		key += 0.001f * glm::distance(glm::vec2{ meshPos.x, meshPos.z }, h.shape.center); // ties: the nearest

		if (best < 0 || (isNew && !bestNew) || (isNew == bestNew && key < bestKey))
		{
			best = static_cast<int>(i);
			bestNew = isNew;
			bestKey = key;
		}
	}

	if (best >= 0 && !bestNew && now - m_lure.started < kAuraGrace)
		return -1; // give the new one a moment to show up
	return best;
}

PlayerClient* HazardMover::FindLureMob()
{
	// A matching spawn that appeared since the lure started (the nearest), or one that was already up
	// and is now coming for us (a boss that drops aggro and chases you).
	PlayerClient* me = Me();
	if (!me || !pSpawnManager)
		return nullptr;

	const clock::time_point now = clock::now();
	const glm::vec2 me2{ me->X, me->Y };
	PlayerClient* bestNew = nullptr;
	float bestNewDist = FLT_MAX;
	PlayerClient* approaching = nullptr;
	float approachingDist = FLT_MAX;

	for (PlayerClient* pSpawn = pSpawnManager->FirstSpawn; pSpawn; pSpawn = pSpawn->GetNext())
	{
		if (pSpawn == pLocalPlayer || pSpawn == pControlledPlayer)
			continue;
		const eSpawnType type = GetSpawnType(pSpawn);
		if (type == PC || type == CORPSE || pSpawn->SpawnID == m_lure.auraSpawnId)
			continue;
		if (!NameMatches(pSpawn, m_lure.spec.mob))
			continue;

		const float dist = glm::distance(me2, glm::vec2{ pSpawn->X, pSpawn->Y });
		const clock::time_point seen = m_manager->GetSpawnSeenTime(pSpawn->SpawnID);
		if (seen != clock::time_point{} && seen >= m_lure.started - 1s)
		{
			if (dist < bestNewDist)
			{
				bestNew = pSpawn;
				bestNewDist = dist;
			}
			continue;
		}

		auto [it, inserted] = m_lure.approach.try_emplace(pSpawn->SpawnID, LureState::Approach{ dist, now });
		if (!inserted && now - it->second.at >= kApproachWindow)
		{
			if (it->second.dist - dist >= kApproachUnits && dist < approachingDist)
			{
				approaching = pSpawn;
				approachingDist = dist;
			}
			it->second = { dist, now };
		}
	}

	return bestNew ? bestNew : approaching;
}

//----------------------------------------------------------------------------

void HazardMover::LurePulse(const std::shared_ptr<const HazardSnapshot>& snapshot)
{
	LureState& lure = m_lure;
	const clock::time_point now = clock::now();

	// /nav lure stop after=<s>
	if (lure.stopAt != clock::time_point{} && now >= lure.stopAt)
	{
		const std::string why = lure.stopWhy;
		StopLure(why.c_str(), lure.stopFinished);
		return;
	}

	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	if (!mesh || !mesh->IsNavMeshLoaded())
	{
		EndLure(NavEndReason::Failed, "no navmesh for this zone");
		return;
	}

	if (lure.phase == LurePhase::Waiting)
	{
		if (now - lure.started > std::chrono::duration<float>(lure.spec.waitSeconds))
		{
			const bool haveAura = snapshot && FindLureAura(*snapshot) >= 0;
			EndLure(NavEndReason::Failed, !haveAura
				? fmt::format("no \"{}\" showed up", lure.spec.aura)
				: fmt::format("no \"{}\" came for you", lure.spec.mob));
			return;
		}

		// (looking for the mob walks the whole spawn list: not every frame)
		if (now < lure.nextPlan)
			return;
		lure.nextPlan = now + kLurePlanInterval;

		int auraIndex = snapshot ? FindLureAura(*snapshot) : -1;
		PlayerClient* mob = FindLureMob();

		if (auraIndex >= 0 && mob)
		{
			const HazardEntry& aura = snapshot->hazards[auraIndex];
			lure.auraSpawnId = aura.spawnId;
			lure.mobSpawnId = mob->SpawnID;
			lure.phase = LurePhase::Luring;
			lure.luringSince = now;
			lure.nextPlan = now;
			lure.lastMobPos = { mob->X, mob->Y };
			lure.mobStillSince = now;

			// keep our paths away from the mob: a temporary avoid rule around it (hard: half of keep, soft: keep)
			HazardRule rule;
			rule.pattern = mob->Name;
			rule.spawnType = static_cast<int>(GetSpawnType(mob));
			rule.hard = std::max(1.f, lure.spec.keep * 0.5f);
			rule.soft = std::max(rule.hard, lure.spec.keep);
			rule.transient = true;
			rule.lure = true;
			lure.mobRuleId = m_manager->AddRule(rule);

			SPDLOG_INFO("Lure: {} is coming for you, leading it into {}", mob->DisplayedName, aura.name);
		}
		return;
	}

	// luring or holding
	const bool holding = lure.phase == LurePhase::Holding;
	if (!holding && now - lure.luringSince > std::chrono::duration<float>(lure.spec.timeoutSeconds))
	{
		EndLure(NavEndReason::Failed, fmt::format("the mob didn't reach the aura within {:g}s", lure.spec.timeoutSeconds));
		return;
	}

	// our move must not be paused (the player did that, e.g. with a movement key and auto-pause)
	if (m_moveActive && g_mq2Nav->IsActive() && g_mq2Nav->IsPaused())
	{
		auto active = g_mq2Nav->GetActivePath();
		if (active && active->GetDestinationInfo() == m_moveDest)
		{
			EndLure(NavEndReason::Canceled, "navigation was paused");
			return;
		}
	}

	// Another command started while we stood still between moves (or held): it wins. (Our own path being
	// replaced is handled in HandleLureMoveEnded.) Before our first move, a command that was already
	// running is simply replaced by it, and resumed afterwards.
	if (m_moveActive && !m_finishPending && g_mq2Nav->IsActive())
	{
		auto active = g_mq2Nav->GetActivePath();
		if (!active || !m_moveDest || active->GetDestinationInfo() != m_moveDest)
		{
			EndLure(NavEndReason::Replaced, "another navigation command took over");
			return;
		}
	}

	PlayerClient* mob = GetSpawnByID(lure.mobSpawnId);
	if (!mob || GetSpawnType(mob) == CORPSE)
	{
		EndLure(NavEndReason::Reached, "the mob is gone");
		return;
	}

	int auraIndex = -1;
	if (snapshot)
	{
		for (size_t i = 0; i < snapshot->hazards.size(); ++i)
		{
			const HazardEntry& h = snapshot->hazards[i];
			if (h.ruleId == lure.auraRuleId && h.spawnId == lure.auraSpawnId)
			{
				auraIndex = static_cast<int>(i);
				break;
			}
		}
	}
	if (auraIndex < 0)
	{
		// while holding, the aura going away is how many holds end
		EndLure(holding ? NavEndReason::Reached : NavEndReason::Failed, "the aura is gone");
		return;
	}

	const HazardEntry& aura = snapshot->hazards[auraIndex];
	const glm::vec2 mob2{ mob->X, mob->Y };
	const float trap = lure.spec.trap > 0.f ? lure.spec.trap : aura.hardRadius;
	const float mobToAura = glm::distance(mob2, aura.shape.center);
	// "at the aura": in it, or right at its edge (partly in)
	const float edgeTolerance = std::max(5.f, aura.hardRadius * 0.25f);

	if (holding)
	{
		if (lure.spec.holdSeconds > 0.f && now - lure.holdingSince >= std::chrono::duration<float>(lure.spec.holdSeconds))
		{
			EndLure(NavEndReason::Reached, fmt::format("held {} for {:g}s", mob->DisplayedName, lure.spec.holdSeconds));
			return;
		}

		// it got out (freed by the event, or we lost it): the hold is over, don't chase it back in
		if (mobToAura > aura.hardRadius + edgeTolerance)
		{
			if (lure.mobOutSince == clock::time_point{})
				lure.mobOutSince = now;
			else if (now - lure.mobOutSince >= kMobOutTime)
			{
				EndLure(NavEndReason::Reached, fmt::format("{} left {}", mob->DisplayedName, aura.name));
				return;
			}
		}
		else
		{
			lure.mobOutSince = {};
		}

		if (now < lure.nextPlan)
			return;
		lure.nextPlan = now + kLurePlanInterval;
		PlanHold(*snapshot, auraIndex, mob);
		return;
	}

	if (mobToAura <= trap)
	{
		if (lure.spec.hold)
			StartHold(mob, aura, "is in");
		else
			EndLure(NavEndReason::Reached, fmt::format("{} is in {}", mob->DisplayedName, aura.name));
		return;
	}

	// stopped at the edge (some traps stop the mob as soon as it touches them)
	if (glm::distance(mob2, lure.lastMobPos) > 1.f)
	{
		lure.lastMobPos = mob2;
		lure.mobStillSince = now;
		lure.mobMoved = true;
	}
	else if (lure.mobMoved && now - lure.mobStillSince >= kMobStillTime
		&& mobToAura <= aura.hardRadius + edgeTolerance)
	{
		if (lure.spec.hold)
			StartHold(mob, aura, "stopped at");
		else
			EndLure(NavEndReason::Reached, fmt::format("{} stopped at {}", mob->DisplayedName, aura.name));
		return;
	}

	if (now < lure.nextPlan)
		return;
	lure.nextPlan = now + kLurePlanInterval;

	PlanLure(*snapshot, auraIndex, mob);
}

bool HazardMover::PlanLure(const HazardSnapshot& snapshot, int auraIndex, PlayerClient* mob)
{
	auto& settings = nav::GetSettings();
	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh ? mesh->GetNavMeshQuery() : nullptr;
	if (!query)
		return false;

	LureState& lure = m_lure;
	const HazardEntry& aura = snapshot.hazards[auraIndex];
	const float heightExtent = settings.hazard_height_extent;
	const glm::vec3 meshPos = MyMeshPosition();
	const glm::vec2 me2{ meshPos.x, meshPos.z };
	const glm::vec2 center = aura.shape.center;
	const glm::vec2 mob2{ mob->X, mob->Y };
	const float auraRadius = aura.hardRadius;
	const float keep = lure.spec.keep;
	const float trap = lure.spec.trap > 0.f ? lure.spec.trap : auraRadius;
	const float aim = std::max(1.f, trap * 0.5f);              // the mob's line should pass this close to the centre
	const float margin = std::max(3.f, auraRadius * 0.15f);    // how far outside the aura we stand

	// Direction from the mob through the aura. Standing past the aura along it puts the aura between us.
	// The further the mob still has to go, the closer to the aura we can stand: when it reaches the
	// centre it should still be `keep` away (plus a little).
	glm::vec2 toAura = center - mob2;
	const float mobToAura = glm::length(toAura);
	glm::vec2 dir = mobToAura > 0.01f ? toAura / mobToAura : glm::vec2{ 0.f, 1.f };
	const float standoff = std::max(auraRadius + margin, keep + 5.f - mobToAura);

	const auto boundary = m_manager->GetMoveBoundary();
	dtQueryFilter filter; // projection and the mob's straight line
	const float extents[3] = { 2.f, heightExtent, 2.f };

	// the mob's polygon, to check that its straight line to a spot isn't blocked by a wall
	dtPolyRef mobRef = 0;
	float mobNearest[3] = { 0.f, 0.f, 0.f };
	{
		const float probe[3] = { mob2.x, mob->FloorHeight, mob2.y };
		const float mobExtents[3] = { 5.f, heightExtent, 5.f };
		query->findNearestPoly(probe, mobExtents, &filter, &mobRef, mobNearest);
	}

	struct LureCandidate
	{
		glm::vec3 eqPos;
		float score;
	};
	std::vector<LureCandidate> candidates;

	auto consider = [&](const glm::vec2& p2, bool current)
	{
		if (!InsideBoundary(boundary.get(), p2))
			return;

		const float probe[3] = { p2.x, meshPos.y, p2.y };
		float nearest[3];
		dtPolyRef ref = 0;
		query->findNearestPoly(probe, extents, &filter, &ref, nearest);
		if (!ref || glm::distance(glm::vec2{ nearest[0], nearest[2] }, p2) > 3.f)
			return;

		const glm::vec3 candidateMesh{ nearest[0], nearest[1], nearest[2] };
		const glm::vec2 c2{ candidateMesh.x, candidateMesh.z };
		if (std::fabs(candidateMesh.y - meshPos.y) > heightExtent)
			return; // another floor
		if (glm::distance(c2, center) < auraRadius + margin * 0.5f)
			return; // too close to the aura
		if (snapshot.FindContaining(candidateMesh, heightExtent) >= 0)
			return; // inside a hazard (the aura, the mob's own ring, anything else)

		const float mobDist = glm::distance(c2, mob2);
		if (mobDist < keep * 0.75f)
			return;

		// how close the mob's straight line to this spot passes to the aura's centre
		const float lineDist = hazard::DistancePointSegment(center, mob2, c2);
		float score = 10.f * std::max(0.f, lineDist - aim) + 0.5f * lineDist
			+ 0.15f * glm::distance(c2, me2)                       // travel; path length is added for the best few
			+ (mobDist < keep ? 5.f * (keep - mobDist) : 0.f);

		// a wall between the mob and the spot makes it path around instead of walking through the aura
		if (mobRef)
		{
			dtRaycastHit hit;
			std::memset(&hit, 0, sizeof(hit));
			const float end[3] = { candidateMesh.x, candidateMesh.y, candidateMesh.z };
			if (dtStatusSucceed(query->raycast(mobRef, mobNearest, end, &filter, 0, &hit)) && hit.t != FLT_MAX)
				score += 50.f;
		}

		// where we already are or are heading keeps its place unless clearly beaten (no dithering)
		if (current)
			score = score * 0.85f - 1.f;

		candidates.push_back({ glm::vec3{ candidateMesh.x, candidateMesh.z, candidateMesh.y }, score });
	};

	// spots along the line through the aura, then fanned out around it: walls, corners, and the way
	// around the aura when we start on the wrong side
	static constexpr float kOffsetsDeg[] = { 0.f, 15.f, -15.f, 30.f, -30.f, 45.f, -45.f, 65.f, -65.f, 90.f, -90.f,
		120.f, -120.f, 150.f, -150.f, 180.f };
	for (float deg : kOffsetsDeg)
	{
		const glm::vec2 d = hazard::RotateDirection(dir, hazard::DegToRad(deg));
		for (float extra : { 0.f, 8.f })
			consider(center + d * (standoff + extra), false);
	}
	consider(me2, true);
	if (lure.haveTarget)
		consider(glm::vec2{ lure.target.x, lure.target.y }, true);

	if (candidates.empty())
	{
		LureProblem("no safe spot around the aura right now (walls, room, or other hazards)");
		return false;
	}

	std::sort(candidates.begin(), candidates.end(),
		[](const LureCandidate& a, const LureCandidate& b) { return a.score < b.score; });

	// the route there must stay out of the aura and away from the mob: path lengths for the best few
	m_lastCandidates.clear();
	const LureCandidate* best = nullptr;
	float bestTotal = FLT_MAX;
	float bestLength = 0.f;
	for (size_t i = 0; i < candidates.size() && i < 6; ++i)
	{
		const LureCandidate& c = candidates[i];
		const bool here = glm::distance(glm::vec2{ c.eqPos.x, c.eqPos.y }, me2) < 2.f;
		const float length = here ? 0.f : PathLengthTo(c.eqPos);
		if (length < 0.f)
			continue;

		const float total = c.score + 0.2f * length;
		m_lastCandidates.push_back({ c.eqPos, length, total });
		if (total < bestTotal)
		{
			best = &c;
			bestTotal = total;
			bestLength = length;
		}
	}

	if (!best)
	{
		LureProblem("can't reach a spot on the far side of the aura");
		return false;
	}
	lure.lastProblem.clear();

	const glm::vec2 best2{ best->eqPos.x, best->eqPos.y };
	auto active = g_mq2Nav->GetActivePath();
	const bool heading = m_moveDest && g_mq2Nav->IsActive() && active && active->GetDestinationInfo() == m_moveDest;

	// Already there, or already on the way there. The first plan always starts a move, even to where we
	// stand: that is what tells other plugins (HazardMoveStarted) to stop steering the character.
	if (m_moveActive
		&& ((!heading && glm::distance(best2, me2) < 2.f)
			|| (heading && lure.haveTarget && glm::distance(best2, glm::vec2{ lure.target.x, lure.target.y }) < 3.f)))
	{
		if (!heading)
		{
			lure.haveTarget = true;
			lure.target = best->eqPos;
		}
		return true;
	}

	const std::string label = fmt::format("{} into {}", mob->DisplayedName, aura.name);
	if (!BeginMove(best->eqPos, label, false, lure.auraRuleId, bestLength, "luring", true))
	{
		lure.haveTarget = false;
		return false;
	}

	lure.haveTarget = true;
	lure.target = best->eqPos;
	return true;
}

//----------------------------------------------------------------------------
// hold: a tank stands just outside the aura and lets the mob hit it from inside

void HazardMover::StartHold(PlayerClient* mob, const HazardEntry& aura, const std::string& how)
{
	LureState& lure = m_lure;
	const clock::time_point now = clock::now();
	lure.phase = LurePhase::Holding;
	lure.holdingSince = now;
	lure.mobOutSince = {};
	lure.nextPlan = now;
	lure.nextFace = now;
	lure.haveTarget = false;
	lure.lastProblem.clear();

	// it is meant to reach us now: drop the ring that kept our paths away from it
	if (lure.mobRuleId)
	{
		m_manager->RemoveRule(lure.mobRuleId);
		lure.mobRuleId = 0;
	}

	SPDLOG_INFO("Lure: {} {} {}, holding it there{}", mob->DisplayedName, how, aura.name,
		lure.spec.holdSeconds > 0.f ? fmt::format(" for {:g}s", lure.spec.holdSeconds) : std::string());
}

bool HazardMover::PlanHold(const HazardSnapshot& snapshot, int auraIndex, PlayerClient* mob)
{
	auto& settings = nav::GetSettings();
	NavMesh* mesh = g_mq2Nav->Get<NavMesh>();
	std::shared_ptr<dtNavMeshQuery> query = mesh ? mesh->GetNavMeshQuery() : nullptr;
	if (!query)
		return false;

	LureState& lure = m_lure;
	const clock::time_point now = clock::now();
	const HazardEntry& aura = snapshot.hazards[auraIndex];
	const float heightExtent = settings.hazard_height_extent;
	const glm::vec3 meshPos = MyMeshPosition();
	const glm::vec2 me2{ meshPos.x, meshPos.z };
	const glm::vec2 center = aura.shape.center;
	const glm::vec2 mob2{ mob->X, mob->Y };
	const float auraRadius = aura.hardRadius;
	const float minRadius = auraRadius + std::max(0.25f, lure.spec.edge * 0.5f);
	const float standRadius = std::max(auraRadius + lure.spec.edge, minRadius + 0.25f);

	// Stand at the edge nearest the mob: whether it is stuck there or keeps coming for us, it ends up
	// between us and the centre, inside the aura, as long as its reach is longer than `edge`.
	glm::vec2 dir = mob2 - center;
	if (glm::length(dir) < 1.f)
		dir = me2 - center;
	dir = glm::length(dir) > 0.01f ? glm::normalize(dir) : glm::vec2{ 0.f, 1.f };

	const auto boundary = m_manager->GetMoveBoundary();
	dtQueryFilter filter;
	const float extents[3] = { 2.f, heightExtent, 2.f };

	struct HoldCandidate
	{
		glm::vec3 eqPos;
		float score;
	};
	std::vector<HoldCandidate> candidates;

	auto consider = [&](const glm::vec2& p2, bool current)
	{
		if (!InsideBoundary(boundary.get(), p2))
			return;

		const float probe[3] = { p2.x, meshPos.y, p2.y };
		float nearest[3];
		dtPolyRef ref = 0;
		query->findNearestPoly(probe, extents, &filter, &ref, nearest);
		if (!ref || glm::distance(glm::vec2{ nearest[0], nearest[2] }, p2) > 2.f)
			return;

		const glm::vec3 candidateMesh{ nearest[0], nearest[1], nearest[2] };
		const glm::vec2 c2{ candidateMesh.x, candidateMesh.z };
		if (std::fabs(candidateMesh.y - meshPos.y) > heightExtent)
			return; // another floor
		const float radius = glm::distance(c2, center);
		if (radius < minRadius)
			return; // in (or on the line of) the aura
		if (snapshot.FindContaining(candidateMesh, heightExtent) >= 0)
			return; // another hazard

		const float off = radius > 0.01f ? std::acos(std::clamp(glm::dot((c2 - center) / radius, dir), -1.f, 1.f)) : hazard::kPi;
		float score = 0.3f * hazard::RadToDeg(off)                 // around the aura from the mob's side
			+ 2.f * std::fabs(radius - standRadius)                 // off the edge
			+ 0.1f * glm::distance(c2, me2);                        // travel

		if (current)
			score = score * 0.85f - 1.f;

		candidates.push_back({ glm::vec3{ candidateMesh.x, candidateMesh.z, candidateMesh.y }, score });
	};

	static constexpr float kOffsetsDeg[] = { 0.f, 10.f, -10.f, 20.f, -20.f, 35.f, -35.f, 50.f, -50.f, 70.f, -70.f,
		90.f, -90.f, 120.f, -120.f, 150.f, -150.f, 180.f };
	for (float deg : kOffsetsDeg)
		consider(center + hazard::RotateDirection(dir, hazard::DegToRad(deg)) * standRadius, false);
	consider(me2, true);
	if (lure.haveTarget)
		consider(glm::vec2{ lure.target.x, lure.target.y }, true);

	if (candidates.empty())
	{
		LureProblem("no safe spot at the aura's edge to hold the mob from (walls, room, or other hazards)");
		return false;
	}

	std::sort(candidates.begin(), candidates.end(),
		[](const HoldCandidate& a, const HoldCandidate& b) { return a.score < b.score; });

	m_lastCandidates.clear();
	const HoldCandidate* best = nullptr;
	float bestTotal = FLT_MAX;
	float bestLength = 0.f;
	for (size_t i = 0; i < candidates.size() && i < 4; ++i)
	{
		const HoldCandidate& c = candidates[i];
		const bool here = glm::distance(glm::vec2{ c.eqPos.x, c.eqPos.y }, me2) < 2.f;
		const float length = here ? 0.f : PathLengthTo(c.eqPos);
		if (length < 0.f)
			continue;

		const float total = c.score + 0.2f * length;
		m_lastCandidates.push_back({ c.eqPos, length, total });
		if (total < bestTotal)
		{
			best = &c;
			bestTotal = total;
			bestLength = length;
		}
	}

	if (!best)
	{
		LureProblem("can't reach the aura's edge to hold the mob");
		return false;
	}
	lure.lastProblem.clear();

	const glm::vec2 best2{ best->eqPos.x, best->eqPos.y };
	auto active = g_mq2Nav->GetActivePath();
	const bool heading = m_moveDest && g_mq2Nav->IsActive() && active && active->GetDestinationInfo() == m_moveDest;

	// already there or on the way (a move must be open, so other plugins keep out of the way)
	if (m_moveActive
		&& ((!heading && glm::distance(best2, me2) < 2.f)
			|| (heading && lure.haveTarget && glm::distance(best2, glm::vec2{ lure.target.x, lure.target.y }) < 2.f)))
	{
		if (!heading)
		{
			lure.haveTarget = true;
			lure.target = best->eqPos;

			// standing: keep the mob in front (hits from behind can't be blocked or parried)
			PlayerClient* me = Me();
			if (me && now >= lure.nextFace)
			{
				lure.nextFace = now + kFaceInterval;
				const float facing = hazard::HeadingToRadians(me->Heading);
				const float bearing = hazard::Bearing(glm::vec2{ me->X, me->Y }, mob2);
				if (std::fabs(hazard::WrapAngle(bearing - facing)) > hazard::DegToRad(20.f))
					EzCommand(fmt::format("/squelch /face fast nolook id {}", mob->SpawnID).c_str());
			}
		}
		return true;
	}

	const std::string label = fmt::format("{} in {}", mob->DisplayedName, aura.name);
	if (!BeginMove(best->eqPos, label, false, lure.auraRuleId, bestLength, "holding", true))
	{
		lure.haveTarget = false;
		return false;
	}

	lure.haveTarget = true;
	lure.target = best->eqPos;
	return true;
}
