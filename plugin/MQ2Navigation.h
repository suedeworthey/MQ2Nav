//
// MQ2Navigation.h
//

#pragma once

#include "common/NavModule.h"
#include "plugin/MapAPI.h"
#include "../PluginAPI.h"

#include <mq/Plugin.h>
#include <mq/base/Signal.h>
#include <spdlog/common.h>

#include <memory>
#include <chrono>
#include <typeinfo>
#include <unordered_map>

#ifndef GLM_FORCE_RADIANS
#define GLM_FORCE_RADIANS
#endif
#ifndef GLM_FORCE_CTOR_INIT
#define GLM_FORCE_CTOR_INIT
#endif

#include <glm/glm.hpp>

#define PLUGIN_MSG "\ag[Nav]\ax "
#define PLUGIN_MSG_LOG(x) x "[Nav]\ax "

#if !defined(GAMESTATE_ZONING)
#define GAMESTATE_ZONING 4
#endif

enum class TabPage;
enum class HookStatus;

namespace spdlog {
	namespace sinks {
		class sink;
	}
}

//----------------------------------------------------------------------------

class dtNavMesh;
class MQ2NavigationPlugin;
class MQ2NavigationType;
class NavigationPath;
class NavigationLine;
class NavigationMapLine;
class ModelLoader;
class RenderHandler;
class NavMeshLoader;
class UiController;
class KeybindHandler;
class ImGuiRenderer;
class NavMesh;
class SwitchHandler;

class NavAPIImpl;
class NavAPI;

nav::NavAPI* GetNavAPI();

//----------------------------------------------------------------------------

using nav::DestinationType;
using nav::NavigationOptions;
using nav::FacingType;

enum class ClickType
{
	None,
	Once
};

enum class HeightType
{
	Explicit,
	Nearest
};

struct NavigationArguments
{
	std::string tag;
	bool avoidHazards = true;      // "noavoid" option
	int searchRadius = 0;          // "searchradius=" option
	glm::vec3 searchOrigin{ 0.f }; // "searchorigin=" option (navmesh coordinates)
};

struct DestinationInfo
{
	std::string command;
	glm::vec3 eqDestinationPos;

	DestinationType type = DestinationType::None;

	PlayerClient* pSpawn = nullptr;
	EQSwitch* pSwitch = nullptr;
	MQGroundSpawn groundItem;
	ClickType clickType = ClickType::None;
	HeightType heightType = HeightType::Explicit;
	NavigationOptions options;
	std::string waypoint;
	bool isTarget = false;
	std::string tag;

	// respect hazard rules (/nav avoid). Kept here rather than in NavigationOptions so the public
	// NavCommandState layout doesn't change.
	bool avoidHazards = true;

	// searchradius/searchorigin: the path may only use navmesh polygons within searchRadius (2D) of
	// searchOrigin (navmesh coordinates). Also kept out of the public NavigationOptions (see above).
	int searchRadius = 0;
	glm::vec3 searchOrigin{ 0.f };

	// room boundary (/nav room), set by hazard autonomy for its own moves: the path only uses navmesh
	// polygons overlapping this polygon of (EQ X, EQ Y) points. null = no boundary.
	std::shared_ptr<const std::vector<glm::vec2>> boundary;

	// hazard priority (set by hazard autonomy for its own moves): avoid hazards with a lower priority may be
	// crossed, at a cost, and the destination may be inside one. 0 = only the hazards you're standing in.
	float hazardCrossBelow = 0.f;

	bool valid = false;
};

// why a navigation command ended (MQ2NavigationPlugin::NavigationEnded)
enum class NavEndReason
{
	Reached,    // destination reached
	Canceled,   // /nav stop, zoning, unload
	Failed,     // a hazard blocked the path
	Replaced,   // a new navigation command started
};

glm::vec3 GetSpawnPosition(PSPAWNINFO pSpawn);
glm::vec3 GetMyPosition();
float GetMyVelocity();

//----------------------------------------------------------------------------

inline glm::vec3 toMesh(const glm::vec3& pos)
{
	return pos.yzx();
}

inline glm::vec3 toEQ(const glm::vec3& pos)
{
	return pos.xzy();
}

inline glm::vec3 EQtoLOC(const glm::vec3& pos)
{
	// swap x/y
	return pos.yxz();
}

inline glm::vec3 MeshtoLoc(const glm::vec3& pos)
{
	return EQtoLOC(toEQ(pos));
}

//----------------------------------------------------------------------------

class MQ2NavigationPlugin
{
	friend class UiController;

public:
	MQ2NavigationPlugin();
	~MQ2NavigationPlugin();

	using clock = std::chrono::system_clock;

	void Plugin_Initialize();
	void Plugin_Shutdown();

	// standard plugin interface functions
	void Plugin_OnPulse();
	void Plugin_OnBeginZone();
	void Plugin_OnEndZone();
	void Plugin_SetGameState(DWORD GameState);
	void Plugin_OnAddGroundItem(PGROUNDITEM pGroundItem);
	void Plugin_OnRemoveGroundItem(PGROUNDITEM pGroundItem);
	void Plugin_OnIncomingChat(const char* line);
	void Plugin_OnAddSpawn(PSPAWNINFO pSpawn);
	void Plugin_OnRemoveSpawn(PSPAWNINFO pSpawn);
	void Plugin_OnUpdateImGui();

	bool IsInitialized() const { return m_initialized; }

	// Handler for /navigate
	void Command_Navigate(std::string_view line);

	std::string GetDataDirectory() const;

	void SetLogLevel(spdlog::level::level_enum level);
	spdlog::level::level_enum GetLogLevel() const;

	//------------------------------------------------------------------------
	// modules

	template <typename T, typename... Args>
	T* AddModule(Args&&... args)
	{
		auto result = m_modules.emplace(std::move(std::make_pair(
			typeid(T).hash_code(),
			std::unique_ptr<NavModule>(new T(std::forward<Args>(args)...)))));
		return static_cast<T*>(result.first->second.get());
	}

	template <typename T>
	T* Get() const
	{
		return static_cast<T*>(m_modules.at(typeid(T).hash_code()).get());
	}

	//------------------------------------------------------------------------
	// constants

	static const int MAX_POLYS = 4028;

	// minimum distance to a waypoint for moving to the next waypoint
	static const int WAYPOINT_PROGRESSION_DISTANCE = 5;

	// stopping distance at the final waypoint
	static const int ENDPOINT_STOP_DISTANCE = 15;

	// how often to update the path (in milliseconds)
	static const int PATHFINDING_DELAY_MS = 200;

	//----------------------------------------------------------------------------

	bool IsActive() const { return m_isActive; }
	bool IsPaused() const { return m_isPaused; }
	bool IsMeshLoaded() const;

	// Check if a point is pathable (given a coordinate string)
	bool CanNavigateToPoint(std::string_view line);

	// Check how far away a point is (given a coordinate string)
	float GetNavigationPathLength(std::string_view line);
	// the same for a parsed destination (e.g. one with a boundary set); -1 if there's no path
	float GetNavigationPathLength(const std::shared_ptr<DestinationInfo>& pos);

	// Parse a destination command from string
	std::shared_ptr<DestinationInfo> ParseDestination(std::string_view line,
		spdlog::level::level_enum logLevel = spdlog::level::err);

	void ParseOptions(std::string_view line, int index, NavigationOptions& target, NavigationArguments* args);

	// Begin navigating to a point
	void BeginNavigation(const std::shared_ptr<DestinationInfo>& dest);

	// Get the map line object
	std::shared_ptr<NavigationMapLine> GetMapLine() const { return m_mapLine; }

	std::shared_ptr<NavigationPath> GetActivePath() const { return m_activePath; }

	std::shared_ptr<NavigationLine> GetGameLine() const { return m_gameLine; }

	nav::NavCommandState* GetCurrentCommandState() { return m_isActive ? m_currentCommandState.get() : nullptr; }

	// Fired after a navigation command has ended and the plugin state was reset. Starting a new
	// command from a handler is not supported (defer it to the next pulse).
	mq::Signal<const std::shared_ptr<DestinationInfo>&, NavEndReason> NavigationEnded;

	// send an observer event with the given command state (the caller keeps it, and the strings it
	// points to, alive for the call)
	void DispatchNavEvent(nav::NavObserverEvent event, const nav::NavCommandState& state);

private:
	void UpdateCurrentZone();
	void SetCurrentZone(int zoneId);

	void OnUpdateTab(TabPage tabId);

	void RenderPathList();

	std::shared_ptr<DestinationInfo> ParseDestinationInternal(std::string_view line, int& argIndex);

	//----------------------------------------------------------------------------

	void AttemptClick();

	void StuckCheck();

	void Look(const glm::vec3& pos, FacingType facing);

	void PressMovementKey(FacingType facing);
	void MovementFinished(const glm::vec3& dest, FacingType facing);
	void AttemptMovement();
	bool StopIfHazardBlocked();

	void Stop(bool reachedDestination);
	void SetPaused(bool paused);

	void ResetPath();

	void OnMovementKeyPressed();

	static void MQCallback_CreateDeviceObjects();
	static void MQCallback_InvalidateDeviceObjects();
	static void MQCallback_GraphicsSceneRender();
	static void MQCallback_NavSettingsPanel();
	void DrawNavSettingsPanel();

private:
	std::shared_ptr<NavigationPath> m_activePath;

	// todo: factor out the navpath rendering and map line into
	//       modules based on active path.
	std::shared_ptr<NavigationMapLine> m_mapLine;
	std::shared_ptr<NavigationLine> m_gameLine;

	mq::Signal<>::ScopedConnection m_uiConn;

	bool m_initialized = false;
	int m_zoneId = -1;

	// ending criteria (pick up item / click door)
	EQSwitch* m_pEndingSwitch = nullptr;
	MQGroundSpawn m_endingGround;

	// whether the current path is active or not
	bool m_isActive = false;
	glm::vec3 m_currentWaypoint;
	bool m_requestStop = false;

	// if paused, path will not be followed
	bool m_isPaused = false;

	// reason reported by NavigationEnded for the next ResetPath
	NavEndReason m_endReason = NavEndReason::Replaced;

	clock::time_point m_lastClick = clock::now();

	clock::time_point m_stuckTimer = clock::now();
	float m_stuckX = 0;
	float m_stuckY = 0;

	clock::time_point m_pathfindTimer = clock::now();

	mq::Signal<>::ScopedConnection m_keypressConn;
	mq::Signal<TabPage>::ScopedConnection m_updateTabConn;

	std::unordered_map<size_t, std::unique_ptr<NavModule>> m_modules;
	NavigationOptions m_defaultOptions;

	std::shared_ptr<spdlog::sinks::sink> m_chatSink;

	std::unique_ptr<nav::NavCommandState> m_currentCommandState;
	int m_renderCallbacks = -1;
};

extern MQ2NavigationPlugin* g_mq2Nav;

extern RenderHandler* g_renderHandler;

//----------------------------------------------------------------------------

class NavigationMapLine
{
public:
	NavigationMapLine();

	bool GetEnabled() const { return m_enabled; };
	void SetEnabled(bool enabled);

	void SetNavigationPath(NavigationPath* path);

	void Clear();

	uint32_t GetColor() const;
	void SetColor(uint32_t color);

	void SetLayer(int layer);
	int GetLayer() const;

private:
	void RebuildLine();

private:
	NavigationPath* m_path = nullptr;
	bool m_enabled = true;
	mq::Signal<>::ScopedConnection m_updateConn;

	nav::MapLine m_mapLine;
	nav::MapCircle m_mapCircle;
};

//----------------------------------------------------------------------------

void ClickDoor(EQSwitch* pSwitch);

struct ScopedLogLevel
{
	ScopedLogLevel(spdlog::sinks::sink& s, spdlog::level::level_enum l);
	~ScopedLogLevel();

	void Release();

private:
	spdlog::sinks::sink& sink;
	spdlog::level::level_enum prev_level;
	bool held = true;
};

//============================================================================
