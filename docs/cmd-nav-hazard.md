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
/nav hazard show on|off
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
| `on` / `off` | Autonomy for this zone (saved): move out of hazards on your own, without a navigation command. Turns stick/moveto/follow off and pauses a running macro and the CWTN class plugin while moving; the macro, the CWTN plugin and any interrupted `/nav` command are resumed afterwards. |
| `status` | (default) Whether pathing uses hazards, rule and tracked-spawn counts, the current snapshot, the autonomy state, and whether you're inside a hazard. |
| `rescan` | Look for matching spawns now instead of waiting for the next rescan. |
| `pathing on|off` | Apply hazards to path calculations at all (saved setting `HazardsEnabled`). Off only changes routes: hazards are still tracked and drawn, and autonomy still gets you out of them (by paths that ignore other hazards). |
| `show on|off` | Red/yellow rings around hazards in the world. |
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
/nav hazard map off
```
