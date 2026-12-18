---
tags:
  - feature
---

# Hazard avoidance

Raid encounters often spawn things you must not stand in or walk through: auras, untargetable emitters, mobs that rampage. Hazards tell MQ2Nav about them. Every path MQ2Nav calculates then routes around them, and with **autonomy** turned on, MQ2Nav will also walk you out of one on its own.

## Quick start

Try it in a safe zone with any NPC before you rely on it in a raid:

```eqcommand
/nav avoid add "Priest of Discord" hard=15 soft=25
/nav loc <a spot on the far side of him>
```

A red ring (hard radius) and a yellow ring (soft radius) appear around the NPC, in the world and on the map. The path bends around the yellow ring. `/nav spawn Priest of Discord` now fails with *Destination is inside hazard*; add `| noavoid` to either command to ignore hazards for that command.

Turn on autonomy and walk into the red ring:

```eqcommand
/nav hazard on
```

After a short, random reaction time you'll walk out to a spot between the red and yellow rings.

## How hazards work

### Rules and tracked spawns

A **rule** says what to avoid; every spawn in the zone that matches it is **tracked** as a hazard.

* **Name:** a case-insensitive part of the spawn's name. `"swirling void"` matches *a swirling void* and *a_swirling_void00*. Every matching spawn is tracked, not just the nearest one. You are never matched.
* **Type** (optional): only match spawns of that type, e.g. `type=untargetable` for emitters or `type=npc`. `type=ground` matches **ground items** instead (objects lying on the ground), by their actor name or the name shown for them.
* Rules are saved per zone and load automatically when you zone in.

Tracked spawns are updated five times a second (positions, facing) and the zone is rescanned every second for new matches. A spawn is dropped when it despawns. If its spawn ID is reused by a different spawn, the old entry is dropped and the new spawn is matched from scratch.

!!! tip "Renaming tricks"
    Some encounters rename or change the type of a spawn to break scripts. With `sticky=on` (the default), a spawn that was matched once stays tracked even after its name or type changes; the change is logged. Use `sticky=off` if a rename should end the hazard.

### Hard and soft radius

| | Meaning |
|---|---|
| **hard** | Never enter. If there's no way to the destination that stays outside every hard radius, navigation fails and you stand still. |
| **soft** | Preferred standoff. Paths stay outside it when they reasonably can; the closer to the hard radius, the more a path is penalized. It is never a reason to fail. |

Defaults are hard 15 and soft 25. If you only give `hard`, soft is hard plus the default gap (10).

`hard=rampage` (or `soft=rampage`) uses your melee range to that spawn plus a margin (5 by default), recalculated as you or it change. Useful for bosses with rampage or flurry ranges.

#### Finding an aura's real radius

The aura spawn doesn't say how big it is: the server decides who gets hit, and the glow you see is drawn separately. So measure it:

```eqcommand
/nav hazard measure "Swirling Aura"
```

Then walk slowly into the aura and out again, a few times. Every buff or debuff that lands on you or fades is logged with your distance to the nearest spawn with that name, and so is every chat line that contains the name (`chat=<text>` to look for other text, e.g. `"chat=burns you"`). `/nav hazard measure` shows the results so far, and `/nav hazard measure off` ends with a summary per spell. The radius is about the farthest distance its debuff landed at. The client hears of a hit a moment after it happens, so the summary also gives the farthest you were in the second before, and the radius lies between the two numbers. The slower you walk in, the closer they are. Distances are measured the same way as `hard=` (flat, from the spawn's center), so set `hard=` a little above what you measured. Buffs from other sources are logged too: look for the one that comes and goes with the aura.

If the aura casts a known spell, `${Spell[<name>].AERange}` may give the radius directly (the `Casting` line of `/nav hazard inspect` can show which spell).

### Arcs

`arc=` limits a hazard to a slice of the circle, relative to the direction the spawn is facing. It turns with the spawn.

| Value | Slice |
|---|---|
| `front` | 90° in front of the spawn (frontal cone / breath) |
| `back` | 90° behind it (tail swipe) |
| `left`, `right` | 90° to that side |
| `full` | the whole circle (default) |
| `<center>,<width>` | any slice: center in degrees from the spawn's front (`180` = behind), width in degrees. `arc=0,120` is a 120° frontal cone. |

```eqcommand
/nav avoid add "Vulak" hard=40 arc=front
```

!!! note
    The left/right presets still need confirming in game. If `left` turns out to be on the spawn's right, use `<center>,<width>` with the opposite sign. On the map, arcs are drawn as full circles.

### When you're already inside

What happens if a hazard spawns on you, or moves onto you:

* `inside=flee` (default): paths may cross this hazard to get out of it, by the shortest way. They still never enter any *other* hazard.
* `inside=hold`: this hazard stays a hard wall even while you stand in it, so nav refuses to move. Use it for mechanics where moving is what triggers the damage.

### Seek zones

Some mechanics are the opposite: stand *in* something (a safe circle, behind the boss). A **seek** rule describes that place:

```eqcommand
/nav seek add "Ritual Circle" radius=12
/nav seek add "Vulak" radius=25 soft=15 arc=back
```

* `radius` (default 10): stay within this distance of the spawn. `rampage` works here too.
* `soft` (optional): but not closer than this. With `radius=25 soft=15 arc=back` you stand 15 to 25 behind Vulak, out of his melee.
* `arc` turns with the spawn, so "behind" stays behind as he turns.
* Being inside any one matching spawn's zone satisfies the rule.

Seek zones are shown in green (pale green for the inner `soft` limit). They don't change paths at all; they only matter with **autonomy** on. When you've been outside a seek zone for the usual reaction time, nav moves you to a varied spot inside it. The reaction time counts from the moment you left (a knockback, the zone moving away), and you're never moved sooner than half a second (`HazardSeekGraceMs`) after leaving, so brushing the edge doesn't make you twitch. If the zone moves or turns on the way, it picks a new spot. If it disappears on the way (the aura despawns, a trigger turns the rule off), nav stops where it is, or heads for another seek zone that still needs you, and resumes any `/nav` command the move interrupted.

* Seeking waits while any other navigation command is running. Your own `/nav`, or a plugin's, always wins, so you can still walk away from a seek zone.
* With several seek rules whose zones don't overlap, nav stays in the one you're in. It only moves for another if a spot satisfies both.

Avoid rules take priority unless you [say otherwise](#priorities):

* Nav never walks into an avoid hazard to reach a seek zone, and leaves the seek move if one lands on you.
* When nav escapes an avoid hazard, spots that are also inside a seek zone come first, so "stay in the aura, dodge the add" works.

### Priorities

Sometimes rules can't all be kept: the only way to stay next to your enchanter is to stand in a small aura, or the way out of a deadly aura crosses a harmless one. `priority=` says which rule wins:

```eqcommand
/nav seek add "Enchantername" type=pc radius=40 priority=100
/nav avoid add "a minor aura" hard=10 priority=50
/nav avoid add "a deadly aura" hard=25 priority=500
```

* A priority is any number from 1 up, or `inf`: never give way. **Higher wins.**
* Avoid rules default to `inf`, so a hazard is never entered until you give it a number. Seek rules default to 1.
* Autonomy only moves you to a spot that is *better* than where you stand: one that breaks no rule, or else only rules of lower priority. Here it stands in the minor aura (50) if that's the only way to stay within 40 of the enchanter (100), but leaves the enchanter to get out of the deadly aura (500). With several choices, the one breaking the least important rules wins; clear spots always come first.
* On the way, an autonomous move may cross hazards of lower priority than what it's fixing, as briefly as the path allows. Hazards with `inf` are never crossed, and your own `/nav` commands never cross any.
* If every way out of a hazard breaks a rule of the same or higher priority, you stay in it (*staying in '…': every way out breaks a rule of the same or higher priority*) and nav looks again every second or so.
* With several seek rules, the one with the highest priority is gone to first, and you only leave one seek zone for another if the other has a higher priority (or a spot satisfies both).

Change a rule's priority with `/nav avoid priority <id|"name"> <n|inf|default>` (`/nav seek priority` for seek rules).

### One rule per spawn, and look-alike spawns

A spawn is tracked by at most **one avoid rule and one seek rule**: the newest rule that matches it. If you add a second avoid rule that also matches a PC, the new one replaces the old one for that PC; the rings don't stack. (An avoid rule on a boss's front and a seek rule behind it still work together.) Adding a rule with the same name, type and race as an existing one replaces that rule, keeping its id.

Some encounters use spawns with the same name that must be treated differently, e.g. a red aura to avoid and a green one to stand in. First find out what tells them apart: with both up, run

```eqcommand
/nav hazard inspect "Swirling Aura"
```

It lists every spawn with that name (id and distance, so you can tell which is which) and compares them on about 45 `${Spawn}` properties (race, body, height, light, actor definition, equipment textures, surname, ...), showing only the ones that differ. Then match on one of them:

* `race=<id>`: only spawns of that race.
* `where=<Member>=<value>`: any `${Spawn}` member, compared case-insensitively. `!=` for "not", `~` for "contains". Quote it if the value has spaces.

```eqcommand
/nav avoid add "Swirling Aura" where=ActorDef~RED hard=15
/nav seek add "Swirling Aura" where=ActorDef~GREEN radius=10
```

These conditions are checked all the time while a spawn is tracked (not only when it's first matched), so an aura that turns from green to red is dropped by the seek rule and picked up by the avoid rule within about a second. `/nav avoid list` also shows each tracked spawn's race.

### Overlapping hazards

When you're inside several hazards at once (a big aura around a small one, or two spawns standing together), escape spots are looked for around each of them, so the way out of the inner one can be beyond the outer one.

### What respects hazards

Everything that calculates a path: `/nav` commands from you, macros or Lua, navigation started by other plugins, and the path length / reachability checks other plugins use (`${Navigation.PathLength}`, `${Navigation.PathExists}`, and the plugin API). For example, MQ2AFNuke's puller won't pick a mob that can only be reached by walking through a hazard.

`/nav hazard pathing off` turns this off for everything at once: routes ignore hazards, while the rings, the inside/distance checks and autonomy keep working.

Add `noavoid` to a single command to ignore hazards for it:

```eqcommand
/nav spawn Vulak | dist=30 noavoid
```

### Destinations inside a hazard

Navigating to a spot inside a hazard (including the hazard spawn itself) fails, unless you use `distance=`. In that case nav aims for the nearest point just outside the hard radius, as long as that point is within the distance you asked for:

```eqcommand
/nav spawn Vulak | dist=50
```

works with `hard=40`; `dist=10` does not.

The line-of-sight check that goes with `distance=` ignores hazards: a ring between you and the target doesn't block sight, so nav stops as soon as you're in range and can see it.

### When a hazard blocks an active path

Nav repaths whenever a hazard is added, moves or disappears. If a moving hazard cuts off the only way while you're walking, navigation stops and reports *Navigation stopped: …*. Other plugins see `NavCanceled` (as for any stopped command) followed by `NavFailed`. You stand still rather than walk through it.

## Autonomy

With autonomy on (`/nav hazard on`, saved per zone), MQ2Nav reacts to hazards even when no navigation command is running.

1. You end up inside a hazard's hard radius (rules with `inside=flee` only).
2. Nav waits a random reaction time, like a player noticing: 250 to 1000 ms by default, usually about half a second (three quarters of reactions fall between 0.4 and 0.7 s) and only now and then close to a full second.
3. It picks an escape point. It samples spots around the hazard between the hard and soft radius, keeps the ones that are on the mesh, on your floor and outside every hazard, and scores them by path length, distance from other hazards and a random term. The spot is different nearly every time. If the rule has a [return point](#return-points), it samples around that point instead.
4. While it moves you, anything else that steers you is paused (below), then resumed when you arrive.
5. If you were navigating somewhere, that command is re-issued from where you are. If its target despawned in the meantime, it isn't.

If the escape point becomes unsafe on the way (the hazard follows you, a new one appears), it picks another. If the hazard despawns on the way (or a trigger turns its rule off) and you're in no other hazard, you stop where you are, as a player would once the danger is gone, and the interrupted command resumes. `/nav hazard despawnstop off` walks on to the spot instead. To choose per rule, add `despawn=walk` (e.g. an aura that despawns and respawns in the same place) or `despawn=stop` to it, or change it later with `/nav avoid despawn <rule> stop|walk|default`. Moves to a [return point](#return-points) always finish. If no safe spot exists, it logs a warning, holds position and tries again a little later. A move that hasn't arrived after 15 seconds plus time for the length of the walk (rooted, stuck) is abandoned. A command interrupted more than 30 seconds ago isn't resumed.

With *Also move when only inside the soft radius* on, the escape spot is outside the soft radius too.

### Return points

By default an escape goes to the nearest safe spot around the hazard. Often there's a better place: the camp spot, or the rest of the raid by the boss. Give the rule a **return point** and autonomy goes there instead:

```eqcommand
/nav avoid add "Ritual Circle" hard=12 return=raid
/nav avoid return "swirling void" here
```

| `return=` | Goes to |
|---|---|
| `here` | Where you are standing when you set it (saved as a location) |
| `"<y> <x> [z]"` | A location, in the same order as `/nav loc` and `/loc`. Quote it, or use commas: `return=120,-340`. Without z, the floor nearest your own height is used. |
| `wp:<name>` | A waypoint recorded with `/nav rwp <name>` (looked up when needed, so re-recording it moves the return point) |
| `group` | The middle of your group members who aren't standing in a hazard |
| `raid` | The same for your raid; your group when you're not in one |
| `spawn:<name>` | The nearest spawn whose name contains the text, e.g. `spawn:Tankname` |
| `none` | No return point (the default) |

* Nav picks a safe spot within `HazardReturnRadius` (10) of the point, varied each time like any escape, and preferring spots close to the point.
* The usual rules still apply: the path never enters another hazard, the spot is outside every hazard, and anchors (heal range) and seek zones still count.
* If the point can't be used (the waypoint or spawn doesn't exist, everyone else is in a hazard, or nothing near it is safe and reachable), nav says so once and escapes to the nearest safe spot instead.
* Only autonomy uses return points. If your macro or plugin moves you itself, it doesn't need one.

Set, change or clear the return point of an existing rule with `/nav avoid return <id|"name"> <where>|none`. Return points are saved with the rule.

It never fights you:

* `/nav stop` during an autonomous move cancels it, forgets the interrupted command, and backs off for 3 seconds.
* Pressing a movement key backs off for 2 seconds. If that pauses the move (MQ2Nav's auto-pause setting), the move counts as canceled.
* A new `/nav` command from you or another plugin always wins.

### Rooms

If the encounter area is a boundary you mustn't leave, record it as a **room** by standing in each corner, or as a circle:

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"
/nav room circle "Round Room" 120
```

While you're inside the active room, autonomous moves (escapes, return points, seek zones and [lures](lure.md)) only go to spots inside it, by paths that stay in it. Ordinary `/nav` commands aren't limited. See [/nav room](cmd-nav-room.md).

### What gets paused while moving

| Setting | Default | What it does |
|---|---|---|
| Extra start commands | `/squelch /stick off;/squelch /moveto off;/squelch /afollow off` | Run when the move starts |
| Pause the running macro | on | `/mqpause on`, then `/mqpause off` (only if a macro is running and wasn't already paused) |
| Hold off the CWTN class plugin | pause | Only if your class's CWTN plugin (MQ2War, MQ2Cleric, MQ2Bard, MQ2Eskay, ...) is loaded and `${CWTN.Paused}` is FALSE. `/nav hazard cwtn pause` pauses it (`/{class} pause on`); `manual` or `vorpal` (or any mode number) switches it to that mode instead (`/{class} mode 0`, `/{class} mode 3`). It's put back as it was (resumed, or back to the mode `${CWTN.ModeID}` showed) once no hazard move is running or about to start and you've been clear of hazards for `HazardCWTNRestoreMs` (1000 ms), so a string of moves doesn't switch it back and forth. `/nav hazard cwtn off` leaves it alone. |
| Extra end commands | (none) | Run when the move ends |

`{class}` is your three-letter class code in lower case (`war`, `enc`, ...). Commands are `;`-separated. Edit them in the Tools tab or with `/nav ini`.

!!! note "Stick and follow are not turned back on"
    Nav can't know who you were sticking to or following, so it only turns them off. Plugins like MQ2AFNuke re-stick on their own. For plain follow setups, put the command in *Extra end commands*, e.g. `/afollow spawn Leadername`.

!!! note "CWTN plugins"
    The CWTN class plugins provide the `CWTN` TLO, and nav reads `${CWTN.Paused}` (and `${CWTN.ModeID}` when switching modes) before the move. If you paused the plugin yourself, nav leaves it alone. If you unpause it or pick another mode while nav has it, your choice stands: nav doesn't put it "back". It's also put back right away when you zone, turn autonomy off, or unload MQ2Nav. Mode numbers are the CWTN ones (0 Manual, 1 Assist, 2 Chase, 3 Vorpal, ...); the command is `HazardCWTNModeCommand` (`/{class} mode {mode}`). If `${CWTN.Paused}` isn't TRUE or FALSE (for example, the TLO isn't there yet), nav can't tell, so it leaves the plugin alone and warns once. The pause commands (`/brd`, `/clr`, `/enc ... pause on|off`) match the CWTN command references on RedGuides; change `HazardCWTNPauseCommand` / `HazardCWTNResumeCommand` if yours differ, or turn the whole thing off with `/nav hazard cwtn off`.

**MQ2AFNuke** and **MQ2Heals** recognise autonomous moves directly. While one is in progress they don't pull, stick, chase, navigate or start casts. They pick up where they left off afterwards.

**Staying in heal range.** When someone is below 30% health and MQ2Heals is trying to heal them, it asks nav to keep escape spots within 80 of that player (an *anchor*). If such a spot is safe, nav picks it. If not, you get out anyway and they take the hit. Other plugins can request anchors through the [API](api-hazards.md).

!!! danger "Instant-death mechanics"
    The reaction delay also applies to auras that kill instantly. For those, lower the delay: `/nav ini HazardReactionMinMs 0` and `/nav ini HazardReactionMaxMs 200`.

## Triggers

Many mechanics are announced in chat: an emote says the aura is safe now, a shout says get out. A **trigger** watches chat for a line and changes a rule when it appears:

```eqcommand
/nav avoid add "Ritual Circle" hard=12
/nav trigger add "#*#draws power from the circle#*#" seek "Ritual Circle" for=20
/nav trigger add "#*#the circle erupts#*#" avoid "Ritual Circle"
/nav hazard on
```

Here the circle is normally avoided. When the first emote shows up it becomes a seek zone for 20 seconds, so autonomy walks you into it; afterwards (or when the eruption emote shows up first) it's an avoid hazard again and autonomy walks you out.

| Action | Effect on the rule |
|---|---|
| `seek` | Becomes a seek rule (and is enabled) |
| `avoid` | Becomes an avoid rule (and is enabled) |
| `enable` | Turned on, mode unchanged |
| `disable` | Turned off: not tracked, doesn't affect paths |
| `lure "<mob>" into "<aura>" ...` | Not a rule change: starts a [lure](lure.md) |
| `lure stop [after=<seconds>]` | Stops the running lure, now or after a delay (e.g. ends a [hold](lure.md#holding-the-mob-in-the-aura)) |

* **Matching** is case-insensitive. Without wildcards, the text only has to appear somewhere in the line. `#*#` matches anything: `"Vulak shouts#*#"` must start the line, `"#*#run!"` must end it, `"#*#the circle#*#erupts#*#"` needs both parts in that order.
* **`{me}`** in the text stands for your character's name: `"#*#{me}#*#"` only fires on the character an emote names.
* **Target:** a rule's name in quotes: every rule with exactly that name. If you keep both an avoid and a seek rule for the same spawn, add `only=avoid` or `only=seek` to pick one. You can also give a rule id; it's saved as that rule's name and mode, since ids change when rules are removed.
* **`for=<seconds>`:** undo the change after that long (at most a day). Firing again while it's active restarts the timer; when two timed triggers overlap, the later end time counts. Without `for=`, the change lasts until another trigger changes it back or you zone.
* A trigger's change is **not saved**: the rule keeps its configured mode and enabled state in the INI, so it starts out that way the next time you zone in. `/nav avoid list` lists it under its configured mode and shows the trigger's change. Enabling or disabling the rule yourself makes your choice the configured state.
* An avoid rule switched to seek uses its hard radius as the seek radius (`HazardDefaultHard` if it has none), with no inner limit.
* **Lines from players are ignored** (says, tells, shouts, group/raid/guild chat, emotes by a player), so nobody can fire your triggers by typing the text. Turn on `HazardTriggerFromPlayers` (or *Also react to lines from players* in the panel) if an encounter needs it.
* The change applies within one pulse: paths recalculate and autonomy reacts (after its usual reaction time).

Triggers only see real chat, not `/echo` output. To test in a safe zone, use `/nav trigger test "<line>"`, which runs a line through the triggers as if an NPC had said it. (`/say` works too, but only with `HazardTriggerFromPlayers` on.)

Triggers are saved per zone with the rules (see [Saved rules](#saved-rules)). Manage them with [/nav trigger](cmd-nav-trigger.md) or under **Triggers** in the Hazards panel.

## The Hazards panel

**Tools tab → Hazards** in the MQ2Nav window (`/nav ui`):

* Apply hazards to pathing, overlay and map toggles, and the ring thickness.
* Snapshot stats (hazards, navmesh polygons affected, rebuild time) and whether you're inside a hazard right now.
* Autonomy on/off, mover state, tuning, the pause commands, and the escape points considered last time with their scores.
* **Avoid current target**: adds a rule for your target's name with default radii.
* A running lure, with a button to stop it.
* The rule table (enable, remove), triggers (with any timed changes still running), rooms (switch, remove), tracked spawns with distances, and pathing tuning.

## Settings

Set in the panel or with `/nav ini <Key> <value>`; stored in `MQ2Nav.ini` under `[Settings]`.

=== "Pathing"
    | Key | Default | Meaning |
    |---|---|---|
    | `HazardsEnabled` | 1 | Apply hazards to path calculations at all. Off only changes routes; tracking, autonomy and the inside/distance checks keep working. |
    | `HazardDefaultHard` | 15 | Hard radius when a rule doesn't give one |
    | `HazardDefaultSoft` | 25 | Soft radius when a rule doesn't give one |
    | `HazardRampageMargin` | 5 | Added to melee range for `rampage` radii |
    | `HazardSeekDefaultRadius` | 10 | Seek radius when a rule doesn't give one |
    | `HazardSoftCostMult` | 6 | Strongest penalty in the soft ring (near the hard radius) |
    | `HazardBoundaryCostMult` | 3 | Penalty for navmesh polygons touching a hard radius |
    | `HazardInsideCostMult` | 20 | Penalty for crossing the hazard you're leaving |
    | `HazardHeightExtent` | 15 | Hazards only affect floors within this height (bridges, multiple levels) |
    | `HazardPostCheckIterations` | 4 | Reroute attempts when a straightened path still clips a hard radius |

=== "Tracking"
    | Key | Default | Meaning |
    |---|---|---|
    | `HazardRefreshMs` | 200 | How often tracked hazards are updated |
    | `HazardRescanMs` | 1000 | How often the zone is rescanned for new matches |
    | `HazardMoveEpsilon` | 1.0 | A hazard must move this far before paths are recalculated |
    | `HazardHeadingEpsilonDeg` | 5 | A spawn with an arc must turn this much before paths are recalculated |

=== "Autonomy"
    | Key | Default | Meaning |
    |---|---|---|
    | `HazardReactionMinMs` / `HazardReactionMaxMs` | 250 / 1000 | Random reaction time before moving. Most reactions land about a third of the way from min to max; a few take nearly the max. An INI still holding the old default pair 250 / 1200 is moved to 250 / 1000 |
    | `HazardRetargetMinMs` | 1500 | Minimum time between autonomous moves (being inside a hard radius overrides it) |
    | `HazardEvadeSoft` | 0 | Also move when only inside the soft radius |
    | `HazardEscapeStopOnDespawn` | 1 | Stop an escape where it is once the hazard it flees despawns and you're in no other hazard (`/nav hazard despawnstop on|off`). Moves to a return point always finish. A rule's `despawn=` overrides it |
    | `HazardCandidateCount` | 12 | Escape points considered |
    | `HazardCandidateRandomWeight` | 0.15 | How much randomness goes into the choice |
    | `HazardOtherHazardWeight` | 0.5 | Preference for spots away from other hazards |
    | `HazardAnchorWeight` | 1000 | How strongly spots near an anchor (heal target) are preferred |
    | `HazardReturnRadius` | 10 | How far from a rule's [return point](#return-points) the escape spot may be |
    | `HazardSeekGraceMs` | 500 | Least time outside a seek zone before nav moves you back (it's part of the reaction time, not added to it) |
    | `HazardTriggerFromPlayers` | 0 | Let lines spoken by players fire [triggers](#triggers) |
    | `HazardMoveTimeoutMs` | 15000 | Give up on a move that hasn't arrived by then (plus 100 ms per unit of path, for long walks) |
    | `HazardStopSuppressMs` | 3000 | Back-off after `/nav stop` of an autonomous move |
    | `HazardManualInputSuppressMs` | 2000 | Back-off after manual movement |
    | `HazardPauseMacro` | 1 | `/mqpause` a running macro during the move |
    | `HazardPauseCWTN` | 1 | Hold off the CWTN class plugin during the move (`/nav hazard cwtn on|off`) |
    | `HazardCWTNAction` | pause | What holding off means: `pause`, `manual`, `vorpal` or a mode number |
    | `HazardCWTNRestoreMs` | 1000 | How long you must be clear of hazards before the CWTN plugin is put back as it was |
    | `HazardCWTNModeCommand` | `/{class} mode {mode}` | Command that switches the CWTN mode; `{class}` is your class code (e.g. `war`), `{mode}` the number |
    | `HazardCWTNPauseCommand` | `/{class} pause on` | |
    | `HazardCWTNResumeCommand` | `/{class} pause off` | |
    | `HazardMoveStartCommands` | stick/moveto/afollow off | `;`-separated |
    | `HazardMoveEndCommands` | *(none)* | `;`-separated; `<none>` in the INI means empty |

=== "Display"
    | Key | Default | Meaning |
    |---|---|---|
    | `HazardShowOverlay` | 1 | Rings in the world |
    | `HazardOverlayThickness` | 1.5 | Width in feet of the shaded band inside each ring (0 to 10; 0 draws thin lines only). `/nav hazard thickness <ft>` |
    | `HazardShowMap` | 1 | Rings on the map |
    | `HazardMapLayer` | 3 | MQ2Map layer for the rings |

### Saved rules

Rules, triggers, rooms and the autonomy switch are stored per zone in `MQ2Nav.ini`:

```ini
[Hazards:sseru]
Autonomy=1
Rule1=avoid|swirling void|untargetable|15|25|0|360|flee|1|1|loc:120.00 -340.00 12.50
Rule2=avoid|Vulak|any|rampage|default|0|90|flee|1|1|raid
Trigger1=seek|Ritual Circle|20|any|#*#draws power from the circle#*#
Trigger2=lure|"mob_spawn" into "trap aura" keep=30 return=raid|0|any|#*#{me}#*#
Room1=Arena|-1250.00 830.00 12.00,-1250.00 1010.00 12.00,-1080.00 1010.00 12.00,-1080.00 830.00 12.00
ActiveRoom=Arena
```

Rule fields: mode (`avoid` or `seek`), name, type (`ground` for ground items), hard (seek: radius), soft, arc center, arc width, inside, sticky, enabled, return point (optional; empty = none), priority (optional; `default`, `inf` or a number), race (optional), where (optional), despawn (optional; `stop`, `walk` or `default`). Trigger fields: action, target rule name (for `lure`: the lure), seconds (0 = permanent), only (`any`, `avoid` or `seek`), chat text. Room: name, then corners as `y x z`, comma-separated. Prefer the commands or the panel over hand-editing. Rules added by other plugins without persistence, and the temporary rules a lure adds, never appear here.

## Limits and troubleshooting

* **"No path around hazard …" while standing right next to one.** Hazards work on navmesh polygons, and open areas can have very large ones. Nav first tries to bend the path around the hazard with an extra waypoint; if no walkable detour exists, it gives up. Building the zone's mesh with a smaller cell/tile size helps.
* **A hazard on the floor above or below affects you.** Lower `HazardHeightExtent`.
* **Nothing is tracked.** `/nav avoid list` shows tracked spawns per rule. Check the name (it's a substring, not a spawn search) and the type; `/nav hazard rescan` forces a rescan.
* **Navigation fails to a mob that is itself a hazard.** That's intended: use `distance=` (see above), an arc, or `noavoid`.
* More than 63 hazards at once: the ones past 63 can't be "fled" through when you're inside them.

## See also

* [/nav avoid](cmd-nav-avoid.md), [/nav seek](cmd-nav-seek.md), [/nav trigger](cmd-nav-trigger.md), [/nav hazard](cmd-nav-hazard.md), [/nav room](cmd-nav-room.md), [/nav lure](cmd-nav-lure.md)
* [Luring a mob into an aura](lure.md)
* [Ledge drop links](drop-links.md)
* [Hazard API for plugin authors](api-hazards.md)
