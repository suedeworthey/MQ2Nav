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

#include <chrono>
#include <memory>
#include <random>
#include <string>
#include <vector>

class HazardManager;
struct HazardSnapshot;
struct HazardReturn;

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

	const char* GetStateName() const;
	void DebugUI();

private:
	enum class State { Idle, Pending, Moving };

	struct Candidate
	{
		glm::vec3 eqPos{ 0.f };
		float pathLength = 0.f;
		float score = 0.f;
	};

	using clock = std::chrono::steady_clock;

	void OnNavigationEnded(const std::shared_ptr<DestinationInfo>& info, NavEndReason reason);
	void OnMovementKey();

	// index of the hazard the player should get out of, or -1
	int FindHazardToEscape(const HazardSnapshot& snapshot, const glm::vec3& meshPos, bool* hardBreach) const;

	bool PlanAndStart(const HazardSnapshot& snapshot, int hazardIndex, bool hardBreach);
	void AbortMove(NavEndReason reason);   // stop our own move and finish it
	// pathLength extends the move's timeout, so a far-away return point isn't given up on
	bool BeginMove(const glm::vec3& eqTarget, const std::string& hazardName, bool seek, int ruleId, float pathLength);

	// escape to the rule's return point (return=); false if no safe, reachable spot is near it
	bool PlanReturn(const HazardSnapshot& snapshot, int hazardIndex, const HazardReturn& ret);
	// where the return point is right now, in EQ coordinates (z only meaningful when *hasZ)
	bool ResolveReturnPoint(const HazardSnapshot& snapshot, const HazardReturn& ret, glm::vec3& eqPos, bool* hasZ) const;
	// is a spot one autonomy would immediately want to leave again (inside a hard radius, or a soft one
	// when soft breaches are evaded)?
	bool IsUnsafeSpot(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const;

	// seek: index of the entry to move into (nearest one of the first unsatisfied seek rule), or -1
	int FindSeekTarget(const HazardSnapshot& snapshot, const glm::vec3& meshPos) const;
	bool PlanSeek(const HazardSnapshot& snapshot, int seekIndex);

	// score adjustments shared by escape and seek candidates
	float AnchorBonus(const glm::vec3& candidateEQ);
	float SeekBonus(const HazardSnapshot& snapshot, const glm::vec3& candidateMesh) const;
	void FinishMove(NavEndReason reason);
	void TryResume();

	void RunStartCommands();
	void RunEndCommands();

	float Random01();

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
	bool m_moveIsSeek = false;
	int m_moveRuleId = 0;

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
	bool m_pausedCwtn = false;
	bool m_warnedCwtnUnknown = false;
	std::string m_cwtnClass;

	std::vector<Candidate> m_lastCandidates;
	uint32_t m_lastFailedSpawnId = 0;
	int m_lastReturnFailedRuleId = 0;      // "return point unusable" is logged once per rule

	std::mt19937 m_rng;

	mq::Signal<const std::shared_ptr<DestinationInfo>&, NavEndReason>::ScopedConnection m_endedConn;
	mq::Signal<>::ScopedConnection m_keyConn;
};
