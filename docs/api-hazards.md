---
tags:
  - plugin-api
---

# Hazard API for plugin authors

Plugins reach MQ2Nav through `nav::NavAPI` (`PluginAPI.h`):

```cpp
#include "../MQ2Nav/PluginAPI.h"

nav::NavAPI* navapi = static_cast<nav::NavAPI*>(GetPluginInterface("MQ2Nav"));
```

Path queries such as `GetPathLength` and `IsDestinationReachable` already respect hazards, so pull and reachability checks need no changes.

## Check the version first

The hazard methods were added after the original interface. Calling one on an MQ2Nav build that doesn't have it would crash, so check once:

```cpp
bool hazardsSupported = nav::NavSupportsAPIVersion(2);  // rules, autonomy, IsHazardMoveActive
bool anchorsSupported = nav::NavSupportsAPIVersion(3);  // RequestHazardAnchor / ClearHazardAnchor
bool luresSupported = nav::NavSupportsAPIVersion(4);    // StartLure / StopLure / IsLureActive
```

`NavSupportsAPIVersion` calls the `GetNavAPIVersion` export. The interface pointer dies with MQ2Nav, so clear it when MQ2Nav unloads and re-check after it loads again:

```cpp
PLUGIN_API void OnUnloadPlugin(const char* name)
{
    if (ci_equals(name, "MQ2Nav"))
        navapi = nullptr;
}
```

## Methods

| Method | Description |
|---|---|
| `int AddHazardRule(std::string_view spec, bool persist)` | Adds a rule. `spec` takes the same arguments as `/nav avoid add`, e.g. `"\"a swirling void\" type=untargetable hard=15 soft=25"`; start it with `seek ` for a seek rule (`"seek \"Ritual Circle\" radius=12"`). Avoid rules can carry a return point, e.g. `"\"Ritual Circle\" hard=12 return=raid"`. `persist=false` keeps it out of the INI (gone on zone change or unload). Returns the rule id, or -1 if the spec is invalid. |
| `bool RemoveHazardRule(int ruleId)` | Removes a rule. |
| `void ClearHazardRules()` | Removes the non-persisted rules added through the API. The user's own rules and a running lure's rules stay. |
| `int GetHazardRuleCount()` | Rules in the current zone. |
| `int GetHazardRuleSpec(int index, char* buffer, size_t size)` | Describes rule `index`; returns its id or -1. |
| `bool IsPlayerInsideHazard()` | Inside any hard radius right now. |
| `float GetHazardDistance(const glm::vec3& eqPos)` | 2D distance from an EQ `(x, y, z)` to the nearest hard radius: `< 0` inside, `FLT_MAX` if none nearby. |
| `void SetHazardAutonomy(bool)`, `bool IsHazardAutonomyEnabled()` | Autonomy for the current zone (saved). |
| `bool IsHazardMoveActive()` | MQ2Nav is moving the character out of a hazard (or into a seek zone) right now. |
| `int RequestHazardAnchor(uint32_t spawnId, float radius, uint32_t ttlMs)` | *(v3)* Prefer autonomous escape spots within `radius` of a spawn for `ttlMs`. Hazards still win. Calling again for the same spawn refreshes it. Returns an anchor id. MQ2Heals uses this to stay in range of an emergency heal target. |
| `void ClearHazardAnchor(int anchorId)` | *(v3)* Remove an anchor before it expires. |
| `bool StartLure(std::string_view spec)` | *(v4)* Start a [lure](lure.md): `spec` takes the same arguments as `/nav lure`, e.g. `"\"mob_spawn\" into \"trap aura\" keep=30 return=raid"`. Replaces a running lure. Returns false if the spec is invalid or hazard pathing is off. |
| `void StopLure()`, `bool IsLureActive()` | *(v4)* Stop the running lure, like `/nav lure stop` (a lure holding its mob counts as done and goes to its return point); is one running (waiting for the mob, leading it, or holding it)? |

## Staying out of the way during autonomous moves

While an autonomous move runs, don't steer the character (stick, moveto, follow, `/nav`) and don't start casts with a cast bar: moving would interrupt them. The simplest way is to poll once per pulse:

```cpp
if (hazardsSupported && navapi->IsHazardMoveActive())
    return; // MQ2Nav resumes any nav command it interrupted when it's done
```

Or register an observer (`RegisterNavObserver`) and handle the events:

| Event | When |
|---|---|
| `NavObserverEvent::HazardMoveStarted` | MQ2Nav started moving out of a hazard. The command state's `tag` is `"hazard"`. |
| `NavObserverEvent::HazardMoveFinished` | The move ended for any reason: arrived, canceled, failed, timed out, replaced by another command, or zoning. Exactly one follows each Started (a replan mid-move doesn't send another Started). Its command state describes the hazard move (`tag` is `"hazard"`), not whatever command runs now. Sent from MQ2Nav's pulse, so you may issue nav commands in the handler (except for the one sent as you zone). |

Around these you'll also see the usual `NavCanceled` for an interrupted command, `NavStarted` / `NavDestinationReached` with `tag == "hazard"`, and `NavStarted` again when the interrupted command resumes.

A [lure](lure.md) is one long hazard move: `HazardMoveStarted` when it starts leading the mob, `HazardMoveFinished` when it's over (including any hold and the walk to its return point). During a hold the character stands at the aura's edge taking hits; don't attack-stick or move it. In between it issues many short `tag == "hazard"` navigation commands as it repositions, and stands still at times.

## NavFailed mid-path

`NavFailed` used to mean "failed to start". It is now also sent when a hazard moves into the way of an active path and no route around it exists; navigation stops and the character stands still.

In that case the command first ends like any stopped command, with `NavCanceled`, and `NavFailed` follows once MQ2Nav has finished tearing it down. So:

* Code that waits for `NavCanceled` or `NavDestinationReached` after `NavStarted` sees the command end.
* A `NavFailed` handler may start a new command (for example retry with `noavoid`); nothing cancels it afterwards.
* The command state passed with `NavFailed` describes the failed command, even if a `NavCanceled` handler already started another one.

## Data layout note

`NavigationOptions` and `NavCommandState` are unchanged: new options (`noavoid`, `searchradius`, `searchorigin`) are kept internally, so observers built against an older `PluginAPI.h` keep working.
