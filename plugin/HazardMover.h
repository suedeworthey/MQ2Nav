//
// HazardMover.h
//
// Hazard autonomy (/nav hazard on): moves the character out of hazards on its own, with a human-like
// reaction delay and a varied escape point, pausing other things that steer the character meanwhile,
// and resumes the navigation command that was running before.
//

#pragma once

#include "plugin/MQ2Navigation.h"   // NavEndReason

#include <mq/base/Signal.h>
#include <glm/glm.hpp>

#include "plugin/HazardManager.h"   // HazardLureSpec

#include <chrono>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

class HazardMover
{
public:
	explicit HazardMover(HazardManager* manager);
	~HazardMover();

	void Initialize();
	void Shutdown();
	void OnPulse();
	void OnBeginZone();

	void SetEnabled(bool enabled);
	bool IsEnabled() const { return m_enabled; }

	// an autonomous move is in progress (HazardMoveStarted .. HazardMoveFinished)
	bool IsMoveActive() const { return m_moveActive; }

	// prefer escape spots near a spawn (see HazardManager::RequestAnchor)
	int RequestAnchor(uint32_t spawnId, float radius, uint32_t ttlMs);
	void ClearAnchor(int anchorId);

	// /nav lure (see HazardLure.cpp). Runs whether or not autonomy is on; replaces a running lure.
	bool StartLure(const HazardLureSpec& spec);
	// End the lure now, or afterSeconds from now. finished: a lure that is holding the mob counts as done
	// (goes to its return point); otherwise, and while it waits or leads the mob, it's canceled.
	void StopLure(const char* why, bool finished = false, float afterSeconds = 0.f);
	bool IsLureActive() const { return m_lure.phase != LurePhase::None; }
	void PrintLureStatus() const;

	const char* GetStateName() const;
	void DebugUI();

private:
	enum class State { Idle, Pending, Moving };

	enum class LurePhase
	{
		None,
		Waiting,    // for the mob and the aura to show up
		Luring,     // positioning so the mob's straight line to us crosses the aura
		Holding,    // (hold) standing just outside the aura so the mob stays in it to hit us
	};

	struct LureState
	{
		HazardLureSpec spec;
		LurePhase phase = LurePhase::None;
		std::chrono::steady_clock::time_point started;
		std::chrono::steady_clock::time_point luringSince;

		int auraRuleId = 0;
		bool auraRuleOwned = false;   // a transient rule we added for the aura
		int mobRuleId = 0;            // transient avoid rule around the mob (always ours)
		uint32_t auraSpawnId = 0;
		uint32_t mobSpawnId = 0;

		// mobs that were already up when the lure started count once they come for us
		struct Approach { float dist; std::chrono::steady_clock::time_point at; };
		std::unordered_map<uint32_t, Approach> approach;

		// "the mob stopped in the aura"
		glm::vec2 lastMobPos{ 0.f };
		std::chrono::steady_clock::time_point mobStillSince;
		bool mobMoved = false;        // it has started moving (a fresh spawn standing still isn't trapped)

		bool haveTarget = false;
		glm::vec3 target{ 0.f };      // EQ coordinates of the spot we're going to (or standing at)
		std::chrono::steady_clock::time_point nextPlan;
		std::string lastProblem;      // logged once

		// hold
		std::chrono::steady_clock::time_point holdingSince;
		std::chrono::steady_clock::time_point mobOutSince;  // the mob is outside the aura since (zero: it's in)
		std::chrono::steady_clock::time_point nextFace;

		// /nav lure stop after=<s>
		std::chrono::steady_clock::time_point stopAt;       // zero: none
		bool stopFinished = false;
		std::string stopWhy;
	};

	// How bad a spot is under the rules' priorities (HazardRule::priority): the highest priority it breaks
	// (inside an avoid hazard, outside every zone of a seek rule), then the sum of them, then soft rings it's
	// in (only counted while soft breaches are evaded). Lower is better. Autonomy only moves you to a spot
	// that is better than where you stand, so a hazard of lower priority is stood in when every way out of
	// it breaks something more important.
	struct Violation
	{
		float worst = 0.f;
		float total = 0.f;
		int soft = 0;

		bool operator<(const Violation& o) const
		{
			if (worst != o.worst) return worst < o.worst;
			if (total != o.total) return total < o.total;
			return soft < o.soft;
		}
	};

	struct Candidate
	{
		glm::vec3 eqPos{ 0.f };
		float pathLength = 0.f;
		float score = 0.f;
		Violation violation;

		// fewer/less important rules broken first, then the usual score
		bool BetterThan(const Candidate& o) const
		{
			if (violation < o.violation) return true;
			if (o.violation < violation) return false;
			return score < o.score;
		}
	};

	using clock = std::chrono::steady_clock;

	void OnNavigationEnded(const std::shared_ptr<DestinationInfo>& info, NavEndReason reason);
	void OnMovementKey();

	// index of the hazard the player should get out of, or -1
	int FindHazardToEscape(const HazardSnapshot& snapshot, const glm::vec3& meshPos, bool* hardBreach) const;
	// index of an inside=flee avoid hazard containing the position whose priority is above limit (one that
	// matters more than what the current move is fixing), or -1
	int FindUncrossable(const HazardSnapshot& snapshot, const glm::vec3& meshPos, float limit) const;
	Violation Assess(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const;

	bool PlanAndStart(const HazardSnapshot& snapshot, int hazardIndex, bool hardBreach);
	void AbortMove(NavEndReason reason);   // stop our own move and finish it
	// pathLength extends the move's timeout, so a far-away return point isn't given up on. verb replaces
	// "moving out of"/"moving into"; quiet keeps frequent replans (lure) out of chat. crossBelow: avoid
	// hazards of lower priority may be crossed (see DestinationInfo::hazardCrossBelow).
	bool BeginMove(const glm::vec3& eqTarget, const std::string& hazardName, bool seek, int ruleId, float pathLength,
		const char* verb = nullptr, bool quiet = false, float crossBelow = 0.f);

	// path length to an EQ position under the rules of an autonomous move (hazards, room); -1 if none
	float PathLengthTo(const glm::vec3& eqPos, float crossBelow = 0.f) const;
	// is an (EQ X, EQ Y) spot inside the room boundary (or is there none)?
	static bool InsideBoundary(const std::vector<glm::vec2>* boundary, const glm::vec2& eqXY);

	// escape to the rule's return point (return=); false if no safe, reachable spot is near it
	bool PlanReturn(const HazardSnapshot& snapshot, int hazardIndex, const HazardReturn& ret);
	// go to a return point; label/ruleId name the move, failKey logs "can't use it" once per key
	bool PlanReturnTo(const HazardSnapshot& snapshot, const HazardReturn& ret, const std::string& label, int ruleId,
		int failKey, const char* fallback, bool* resolved = nullptr);
	// where the return point is right now, in EQ coordinates (z only meaningful when *hasZ)
	bool ResolveReturnPoint(const HazardSnapshot& snapshot, const HazardReturn& ret, glm::vec3& eqPos, bool* hasZ) const;
	// is a spot one autonomy would immediately want to leave again (inside a hard radius, or a soft one
	// when soft breaches are evaded)?
	bool IsUnsafeSpot(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const;

	// seek: index of the entry to move into (nearest one of the first unsatisfied seek rule), or -1
	int FindSeekTarget(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const;
	bool PlanSeek(const HazardSnapshot& snapshot, int seekIndex);

	// score adjustment shared by escape and seek candidates (seek zones count through Assess)
	float AnchorBonus(const glm::vec3& candidateEQ);
	void FinishMove(NavEndReason reason);
	void TryResume();
	// HazardMoveStarted/Finished, with a command state of our own (the nav command's may be gone by then)
	void DispatchMoveEvent(nav::NavObserverEvent event);
	// the move must still be the active, unpaused command and not past its deadline; ends it otherwise.
	// False if it ended.
	bool SuperviseMove(clock::time_point now);

	void RunStartCommands();
	void RunEndCommands();

	// lure (HazardLure.cpp)
	void LurePulse(const std::shared_ptr<const HazardSnapshot>& snapshot);
	bool HandleLureMoveEnded(NavEndReason reason);   // true if the lure took care of it
	int FindLureAura(const HazardSnapshot& snapshot);
	PlayerClient* FindLureMob();
	bool PlanLure(const HazardSnapshot& snapshot, int auraIndex, PlayerClient* mob);
	void StartHold(PlayerClient* mob, const HazardEntry& aura, const std::string& how);
	bool PlanHold(const HazardSnapshot& snapshot, int auraIndex, PlayerClient* mob);
	void EndLure(NavEndReason reason, const std::string& why);
	void LureProblem(const std::string& problem);    // log once until it changes

	float Random01();
	int ReactionDelayMs(int minMs, int maxMs);   // human-like reaction time in [minMs, maxMs]

	HazardManager* m_manager;
	bool m_enabled = false;
	State m_state = State::Idle;

	clock::time_point m_deadline;          // Pending: when to move
	clock::time_point m_suppressedUntil;   // don't act before this
	clock::time_point m_lastMoveStart;     // retarget throttle
	clock::time_point m_noEscapeUntil;     // after "no safe spot": don't search again before this
	clock::time_point m_noSeekUntil;       // after "no reachable seek spot": same, for seeking
	clock::time_point m_nextReplan;        // while moving: earliest retry after a replan found nothing
	uint32_t m_lastSeekFailedSpawnId = 0;
	clock::time_point m_moveDeadline;      // give up on a move that doesn't arrive by then
	uint32_t m_pendingSpawnId = 0;

	// NavigationEnded is handled on the next pulse (observers may not start commands inside it)
	bool m_finishPending = false;
	NavEndReason m_finishReason = NavEndReason::Replaced;

	// the autonomous move in progress
	std::shared_ptr<DestinationInfo> m_moveDest;
	bool m_moveActive = false;
	std::string m_moveHazardName;
	glm::vec3 m_moveTarget{ 0.f };
	std::string m_moveCommand;             // for the observer events' command state
	bool m_moveIsSeek = false;
	int m_moveRuleId = 0;
	uint32_t m_moveSpawnId = 0;            // the spawn (or ground item) an escape is fleeing; 0 if not known
	bool m_moveIsReturn = false;           // heading for a rule's return= point rather than the nearest safe spot
	float m_moveCrossBelow = 0.f;          // hazards below this priority are crossed on purpose
	Violation m_moveTargetViolation;       // how good the target was when planned: replan if it gets worse

	// the last escape found no spot better than staying (every way out breaks a rule of higher priority):
	// while that holds, seek zones are still looked after
	bool m_escapeHeldByPriority = false;

	// seek state
	bool m_pendingSeek = false;
	bool m_seekUnsatisfied = false;
	clock::time_point m_seekUnsatisfiedSince;

	struct Anchor
	{
		int id;
		uint32_t spawnId;
		float radius;
		clock::time_point expires;
	};
	std::vector<Anchor> m_anchors;
	int m_nextAnchorId = 1;

	// the command that was running before, to resume afterwards
	std::shared_ptr<DestinationInfo> m_resume;
	uint32_t m_resumeSpawnId = 0;
	bool m_resumePaused = false;
	bool m_resumePending = false;
	clock::time_point m_resumeSavedAt;     // stale commands aren't resumed

	// what RunStartCommands paused, so RunEndCommands only resumes those
	bool m_pausedMacro = false;

	// The CWTN class plugin, paused or switched to another mode (HazardCWTNAction) for hazard moves. It isn't
	// put back when one move ends, but once no move is running or about to start and you've been out of
	// hazards for HazardCWTNRestoreMs, so a string of moves doesn't toggle it back and forth.
	struct CwtnOverride
	{
		bool active = false;
		std::string classCode;
		bool paused = false;          // we paused it
		int previousMode = -1;        // we switched it from this mode (${CWTN.ModeID})
		int setMode = -1;             // ...to this one
	};
	CwtnOverride m_cwtn;
	clock::time_point m_cwtnClearSince;   // zero: not clear (moving, reacting, or in a hazard)
	bool m_warnedCwtnUnknown = false;

	void OverrideCwtn();
	// put the CWTN plugin back as it was, unless the player changed it meanwhile
	void RestoreCwtn(const char* why);
	void UpdateCwtnRestore(clock::time_point now);

	std::vector<Candidate> m_lastCandidates;
	uint32_t m_lastFailedSpawnId = 0;
	int m_lastReturnFailedRuleId = 0;      // "return point unusable" is logged once per rule

	LureState m_lure;

	std::mt19937 m_rng;

	mq::Signal<const std::shared_ptr<DestinationInfo>&, NavEndReason>::ScopedConnection m_endedConn;
	mq::Signal<>::ScopedConnection m_keyConn;
};
