---
tags:
  - command
---

# /nav avoid

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav avoid add "<name>" [type=<type>] [hard=<n>|rampage] [soft=<n>|rampage] [arc=<arc>] [inside=flee|hold] [return=<where>] [sticky=on|off]
/nav avoid return <id|"name"> <where>|none
/nav avoid remove <id|"name">
/nav avoid enable|disable <id>
/nav avoid list
/nav avoid clear
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Manages hazard rules for the current zone: spawns that every MQ2Nav path must stay away from. See [Hazard avoidance](hazards.md).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `add "<name>"` | Avoid every spawn whose name contains `<name>` (case-insensitive). Quote names with spaces. |
| `type=<type>` | Only match this spawn type: `any` (default), `npc`, `pc`, `pet`, `mercenary`, `untargetable`, `aura`, `object`, `chest`, `trap`, `trigger`, `timer`, `banner`, `campfire`, `corpse`, `mount`, `flyer`, `item`. `type=ground` matches ground items instead of spawns. |
| `hard=<n>` | Never enter this radius. Default 15. `radius=` is the same. `rampage` = your melee range to the spawn + 5. |
| `soft=<n>` | Stay outside this radius when reasonable. Default: hard + 10. |
| `arc=<arc>` | Only part of the circle, relative to the spawn's facing: `front`, `back`, `left`, `right` (90° each), `full`, or `<center>,<width>` in degrees (`180` = behind). |
| `inside=flee` | (default) If you're inside, paths may leave by the shortest way. |
| `inside=hold` | If you're inside, stay put; nav won't move you. |
| `return=<where>` | With autonomy on, escaping this hazard goes to a [return point](hazards.md#return-points) instead of the nearest safe spot: `here` (where you stand now), `"<y> <x> [z]"` (same order as `/nav loc`), `wp:<waypoint>`, `group`, `raid`, or `spawn:<name>`. |
| `sticky=on` | (default) Keep tracking a matched spawn if its name or type changes. |
| `sticky=off` | Stop tracking it when it no longer matches. |
| `remove <id>` | Remove a rule by the id shown in `list`. `remove "<name>"` removes every rule with that exact name. |
| `enable` / `disable <id>` | Turn a rule on or off without deleting it. |
| `return <id\|"name"> <where>` | Set the return point of an existing rule (same values as `return=`), or remove it with `none`. With a name, every avoid rule with exactly that name changes. |
| `list` | Avoid rules for this zone and the spawns each one tracks, with distance, `[INSIDE]` and `[renamed]`. |
| `clear` | Remove every avoid rule for this zone (seek rules stay). |
| `help` | Shows the hazard commands. |

Rules are saved per zone in `MQ2Nav.ini`.

## Examples

```eqcommand
/nav avoid add "swirling void" type=untargetable hard=15 soft=25
/nav avoid add "Vulak" hard=rampage arc=front
/nav avoid add "a pool of acid" hard=12 inside=hold
/nav avoid add "Ritual Circle" hard=12 return=raid
/nav avoid return "swirling void" here
/nav avoid return 2 wp:camp
/nav avoid list
/nav avoid disable 2
/nav avoid remove "a pool of acid"
```
