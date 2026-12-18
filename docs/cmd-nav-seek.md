---
tags:
  - command
---

# /nav seek

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav seek add "<name>" [type=<type>] [race=<id>] [radius=<n>|rampage] [soft=<n>] [arc=<arc>] [priority=<n>] [sticky=on|off]
/nav seek priority <id|"name"> <n>|inf|default
/nav seek remove <id|"name">
/nav seek enable|disable <id>
/nav seek list
/nav seek clear
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Manages seek zones for the current zone: places near a spawn you must stand in. With autonomy on (`/nav hazard on`), MQ2Nav moves you into the zone whenever you're outside it. See [Hazard avoidance](hazards.md#seek-zones).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `add "<name>"` | Seek every spawn (or ground item) whose name contains `<name>`. Being inside any one of them satisfies the rule. |
| `type=<type>` | As for [/nav avoid](cmd-nav-avoid.md), including `type=ground` for ground items. |
| `radius=<n>` | Stay within this distance. Default 10. `rampage` = your melee range to the spawn + 5. |
| `soft=<n>` | Optional: but not closer than this (e.g. stay behind the boss, out of its melee). |
| `arc=<arc>` | Only part of the circle, relative to the spawn's facing: `back` for "behind the boss", etc. |
| `sticky=on|off` | Keep tracking a spawn that changes name or type (default on). |
| `race=<id>`, `where=<Member>=<value>` | As for [/nav avoid](cmd-nav-avoid.md): only spawns of this race, or with this property (e.g. the green one of two same-named auras). |
| `priority=<n>` | Default 1. A seek rule whose priority is higher than an avoid rule's may make you stand in, or cross, that hazard; see [Priorities](hazards.md#priorities). `priority <id\|"name"> <n>` changes it later. |
| `remove`, `enable`, `disable`, `list`, `clear` | As for `/nav avoid`, but only for seek rules: `/nav seek remove "Boss"` leaves an avoid rule for the same boss alone. |

Avoid rules win unless the seek rule has a higher [priority](hazards.md#priorities): by default nav never walks into an avoid hazard to reach a seek zone.

## Examples

```eqcommand
/nav seek add "Ritual Circle" radius=12
/nav seek add "Vulak" radius=25 soft=15 arc=back
/nav hazard on
```
