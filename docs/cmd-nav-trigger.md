---
tags:
  - command
---

# /nav trigger

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav trigger add "<chat text>" seek|avoid|enable|disable <id|"name"> [only=avoid|seek] [for=<seconds>]
/nav trigger add "<chat text>" lure "<mob>" into "<aura>" [lure options]
/nav trigger add "<chat text>" lure stop [after=<seconds>]
/nav trigger remove <id>
/nav trigger list
/nav trigger clear
/nav trigger test "<chat line>"
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Manages chat triggers for the current zone: when a chat line matching the text shows up, the target hazard rule is switched to seek or avoid, or enabled or disabled, or a [lure](lure.md) starts. See [Hazard avoidance](hazards.md#triggers).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `add "<chat text>"` | Text to look for, case-insensitive. `#*#` matches anything; without it, the text may appear anywhere in the line. `{me}` stands for your character's name, so `"#*#{me}#*#"` only fires for the character a line names. Can't contain `\|`. |
| `seek`, `avoid` | Switch the rule to that mode and enable it. |
| `enable`, `disable` | Turn the rule on or off without changing its mode. |
| `lure "<mob>" into "<aura>"` | Start a [lure](cmd-nav-lure.md); the rest of the line takes the same options as `/nav lure` (`keep=`, `avoid=`, `trap=`, `wait=`, `timeout=`, `hold`, `edge=`, `return=`). `return=here` means where you stand when the line shows up. |
| `lure stop [after=<seconds>]` | Stop the running lure, now or after a delay (a lure holding its mob counts as done). Does nothing on characters without a lure, so the whole raid can share it. |
| `<id\|"name">` | The rule to change: its name in quotes (every rule with exactly that name), or its id from `/nav avoid list` / `/nav seek list` (saved as that rule's name and mode). |
| `only=avoid\|seek` | With a name: only rules configured with that mode, when you have both for one spawn. |
| `for=<seconds>` | Undo the change after this long (up to 86400). A repeat restarts the timer. |
| `remove <id>` | Delete a trigger (ids from `/nav trigger list`). |
| `list` | Show this zone's triggers. |
| `clear` | Delete all triggers for this zone. |
| `test "<chat line>"` | Run a line through the triggers as if an NPC said it. |

Changes made by a trigger aren't saved; the rule loads with its configured mode next time. Lines spoken by players don't fire triggers unless `HazardTriggerFromPlayers` is on.

## Examples

```eqcommand
/nav avoid add "Ritual Circle" hard=12
/nav trigger add "#*#draws power from the circle#*#" seek "Ritual Circle" for=20
/nav trigger add "Vulak shouts#*#fire#*#" enable "fire pool"
/nav trigger test "Vulak shouts, 'Burn in fire!'"
/nav trigger add "#*#turns its gaze upon {me}#*#" lure "mob_spawn" into "trap aura" keep=30 return=raid
/nav trigger add "#*#begins to stir#*#" lure stop after=10
```
