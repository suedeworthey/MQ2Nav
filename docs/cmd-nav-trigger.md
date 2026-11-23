---
tags:
  - command
---

# /nav trigger

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav trigger add "<chat text>" seek|avoid|enable|disable <id|"name"> [for=<seconds>]
/nav trigger remove <id>
/nav trigger list
/nav trigger clear
/nav trigger test "<chat line>"
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Manages chat triggers for the current zone: when a chat line matching the text shows up, the target hazard rule is switched to seek or avoid, or enabled or disabled. See [Hazard avoidance](hazards.md#triggers).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `add "<chat text>"` | Text to look for, case-insensitive. `#*#` matches anything; without it, the text may appear anywhere in the line. Can't contain `\|`. |
| `seek`, `avoid` | Switch the rule to that mode and enable it. |
| `enable`, `disable` | Turn the rule on or off without changing its mode. |
| `<id\|"name">` | The rule to change: its id from `/nav avoid list` / `/nav seek list`, or its name in quotes (every rule with exactly that name). |
| `for=<seconds>` | Undo the change after this long. A repeat restarts the timer. |
| `remove <id>` | Delete a trigger (ids from `/nav trigger list`). |
| `list` | Show this zone's triggers. |
| `clear` | Delete all triggers for this zone. |
| `test "<chat line>"` | Run a line through the triggers as if it came from chat. |

Changes made by a trigger aren't saved; the rule loads with its configured mode next time.

## Examples

```eqcommand
/nav avoid add "Ritual Circle" hard=12
/nav trigger add "#*#draws power from the circle#*#" seek "Ritual Circle" for=20
/nav trigger add "Vulak shouts#*#fire#*#" enable "fire pool"
/nav trigger test "Vulak shouts, 'Burn in fire!'"
```
