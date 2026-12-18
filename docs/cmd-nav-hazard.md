---
tags:
  - command
---

# /nav hazard

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav hazard [on|off|status|rescan]
/nav hazard pathing on|off
/nav hazard cwtn on|off|pause|manual|vorpal|<mode>
/nav hazard despawnstop on|off
/nav hazard inspect "<name>"
/nav hazard measure ["<name>" [chat=<text>]|off]
/nav hazard show on|off
/nav hazard thickness <ft>
/nav hazard map on|off
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Hazard autonomy, status and display. See [Hazard avoidance](hazards.md).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `on` / `off` | Autonomy for this zone (saved): move out of hazards on your own, without a navigation command. Turns stick/moveto/follow off and pauses a running macro and the CWTN class plugin while moving; the macro, the CWTN plugin and any interrupted `/nav` command are resumed afterwards. A rule's [return point](hazards.md#return-points) sets where it goes. |
| `status` | (default) Whether pathing uses hazards, rule and tracked-spawn counts, the current snapshot, the autonomy state, whether autonomous moves pause the macro and the CWTN plugin, and whether you're inside a hazard. |
| `rescan` | Look for matching spawns now instead of waiting for the next rescan. |
| `pathing on|off` | Apply hazards to path calculations at all (saved setting `HazardsEnabled`). Off only changes routes: hazards are still tracked and drawn, and autonomy still gets you out of them (by paths that ignore other hazards). |
| `cwtn on|off|pause|manual|vorpal|<mode>` | Hold off your CWTN class plugin (MQ2War, MQ2Cleric, ...) during autonomous moves: `pause` it (default), or switch it to `manual` (mode 0), `vorpal` (mode 3) or another mode number (saved settings `HazardPauseCWTN`, `HazardCWTNAction`). Only when `${CWTN.Paused}` is FALSE, so a plugin you paused yourself stays paused. It's put back as it was once you've been clear of hazards for `HazardCWTNRestoreMs` (1000 ms), unless you changed it yourself meanwhile. `off` leaves the plugin alone. |
| `despawnstop on|off` | When the hazard an escape is fleeing despawns (or its rule is turned off) and you're in no other hazard: `on` (default) stops where you are, `off` walks on to the safe spot (saved setting `HazardEscapeStopOnDespawn`). Moves to a rule's return point always finish. A rule's `despawn=stop|walk` overrides this for its spawns. |
| `inspect "<name>"` | Compare every spawn with that name on about 45 `${Spawn}` properties and show the ones that differ, to find a `race=` or `where=` that tells look-alikes apart (a red and a green aura). |
| `measure "<name>" [chat=<text>]` | Find an aura's real radius: while on, every buff or debuff that lands on you or fades, and every chat line with the name (or `<text>`), is logged with your distance to the nearest spawn with that name. Walk slowly in and out a few times. Without a name it shows the results so far; `off` ends with a summary per spell. See [Finding an aura's real radius](hazards.md#finding-an-auras-real-radius). |
| `show on|off` | Red/yellow rings around hazards in the world (green for seek zones), with a shaded band inside each ring. |
| `thickness <ft>` | Width of that band in feet, 0 to 10 (saved setting `HazardOverlayThickness`, default 1.5). 0 draws thin lines only. |
| `map on|off` | The same rings on the map. |

## Navigation option

Any navigation command accepts `noavoid` to ignore hazards for that command:

```eqcommand
/nav spawn Vulak | dist=30 noavoid
```

## Examples

```eqcommand
/nav hazard on
/nav hazard status
/nav hazard cwtn off
/nav hazard map off
```
