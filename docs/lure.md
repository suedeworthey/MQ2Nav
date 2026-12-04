---
tags:
  - feature
---

# Luring a mob into an aura

Some encounters call out a player, spawn an aura somewhere in the room, and send a mob (or the boss, after it drops aggro) chasing that player. The player has to make the mob walk into the aura without stepping into it. `/nav lure` does the running.

## Quick start

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"                 (stand in each corner of the room, in order, and repeat)
/nav avoid add "trap aura" type=aura hard=20
/nav trigger add "#*#{me}#*#" lure "mob_spawn" into "trap aura" keep=30 return=raid
```

When an emote names your character, the lure starts and:

1. waits for the aura and the mob to show up (up to `wait=`, 15 seconds by default),
2. leads the mob into the aura, always staying at least `keep` away from it and outside the aura,
3. stops once the mob is in the aura (or at least partly in it), and goes to the return point (here: the rest of the raid).

If the mob has to be *held* in the aura, have a tank do it with `hold`: see [Holding the mob in the aura](#holding-the-mob-in-the-aura).

Replace `trap aura`, `mob_spawn` and the emote text with the real names once you know them. `{me}` stands for your character's name, so only the character the emote calls out reacts, and the whole raid can use the same setup.

You can also start it by hand, from a macro or Lua, or from a plugin ([API](api-hazards.md)):

```eqcommand
/nav lure "mob_spawn" into "trap aura" keep=30
/nav lure stop
```

## How it works

The mob is assumed to walk straight at you, as most mobs do. If you stand on the far side of the aura, so that the line from the mob to you runs through the aura, it walks through the aura on its way to you.

```
   mob  ─────────►  ( aura )  ─────────►  you
                                          stand past the aura on that line,
                                          and back off as the mob gets closer
```

Several times a second, nav:

1. **Looks for spots around the aura**: along the line from the mob through the aura first, then fanned out all the way around it.
2. **Drops the ones it can't use**: inside the aura (plus a margin) or any other avoid hazard, outside the [room](#rooms), on another floor, off the navmesh, or closer to the mob than `keep`.
3. **Scores the rest**: how close the mob's straight line to that spot passes to the aura's centre counts most. A wall between the mob and the spot (the mob would walk around it) costs a lot, and the walk there counts a little.
4. **Walks to the best one** by a path that stays out of the aura and away from the mob. While the lure runs, the mob has a temporary avoid ring around it (hard: half of `keep`, soft: `keep`) on your client only.
5. **Moves the spot further out as the mob closes in**: when it reaches the aura's centre it is still at least `keep` away from you.

Some situations this handles:

* **You start on the wrong side** (between the mob and the aura, or with the aura behind the mob): the best spots are across the aura, so nav walks around it, keeping away from the mob. Walking around the aura is also what brings the mob onto the right side.
* **The aura is against a wall, or obscured**: "straight behind it" is in the wall, so those spots are dropped. A spot along the wall, with the mob coming along the wall from the other side, still puts the aura in its path.
* **The aura is in a corner**: you stand along one wall and the mob comes along the other. Its line cuts across the corner, through the aura.
* **The aura spawns on you or next to you**: you get out first (as with autonomy), then set up from the side with room.
* **The mob is already close**: spots closer than `keep` are never used. If it catches up, paths move you away from it first.

Nav plans again from where the mob actually is, so a mob that drifts or paths a little oddly is corrected for. One whose own pathing is badly broken can't be.

## Which aura, which mob

* **The aura:** the one matching the name that appeared closest to the time the lure started. If you set off two emotes, each character goes for its own aura. If none appeared around then (you started the lure by hand later), the newest one is used after 3 seconds.
* **The mob:** a matching spawn (not a player or corpse) that appeared after the lure started, the nearest if there are several. If none did, a matching spawn that was already up once it moves toward you (4 units closer within 1.5 seconds), e.g. a boss that drops aggro and chases you. Names like `mob_spawn00` to `mob_spawn22` all match `"mob_spawn"`.

You must stay out of the aura, so it needs an avoid rule. If there isn't one with exactly that name, the lure adds one for the rest of the zone (`avoid=` sets its hard radius, default `HazardDefaultHard`). It isn't saved. Other characters need the aura as an avoid rule too, so their own navigation never walks them into it.

### The aura's size

The client doesn't tell us how far an aura's effect reaches, so its size is configured: the `hard=` radius of its avoid rule (or `avoid=` on the lure when there's no rule). That radius is both what you stay out of and what counts as "in the aura" for the mob. If you're unsure, start a little larger than the visible effect: you then stand a bit further out, and the mob counts as in a bit earlier. `trap=` separates the two when they differ (see [Tuning](#tuning-for-a-new-encounter)).

## When it ends

| | |
|---|---|
| The mob is within `trap` of the aura's centre (default: the aura's radius) | done (or, with `hold`, the hold starts) |
| The mob has stood still for 2 seconds at the aura's edge (partly in it) | done (or the hold starts): some traps stop the mob as soon as it touches them |
| The mob despawns or dies | done |
| No mob or aura showed up within `wait` | stopped |
| The mob didn't reach the aura within `timeout` (60 seconds) | stopped |
| `/nav lure stop [after=<s>]` (by hand, from a macro, or from a [trigger](#ending-it-from-an-emote)) | stopped, or done while holding |
| `/nav stop`, a movement key, pausing navigation, or another navigation command, once it leads the mob (while it waits, only `/nav lure stop` and a movement key stop it, since macros send `/nav stop` freely) | stopped |
| Zoning | stopped |

## Holding the mob in the aura

Some events want the mob kept in the aura for a while, by someone standing just outside it and taking its hits. Give that character (a tank) `hold`:

```eqcommand
/nav trigger add "#*#{me}#*#" lure "mob_spawn" into "trap aura" hold return=raid
```

Once the mob is in the aura (or stopped at its edge), the lure switches from leading to holding:

* The temporary avoid ring around the mob is dropped: it's meant to reach you now.
* You stand `edge` units outside the aura's radius (default 2), at the point of the edge nearest the mob. Whether the mob is stuck in the aura, slowed, or still coming for you, it ends up between you and the centre, inside the aura, as long as its melee reach is longer than `edge`.
* As the mob shifts, you move around the edge with it, by paths outside the aura, inside the [room](#rooms), and out of other hazards.
* While standing, you turn to face the mob, so its hits land in front where they can be blocked and parried.

Like the rest of the lure, the hold counts as an autonomous hazard move: your macro, CWTN plugin and MQ2AFNuke stay paused, so they don't stick to the mob and walk you into the aura. You stand and take the hits.

The hold ends, as done (going to `return=` if set), when:

| | |
|---|---|
| `hold=<s>` seconds have passed | `hold` alone holds with no time limit |
| The mob despawns or dies | |
| The aura despawns | |
| The mob has been outside the aura for 3 seconds | the event freed it ("it goes active"); nav doesn't chase it back in |
| `/nav lure stop [after=<s>]` | e.g. from a trigger on the next emote |

A new lure (the emote names you again) replaces it. A movement key, `/nav stop`, `/nav pause` or another navigation command cancel it, also while you stand still (no return point).

### Ending it from an emote

Events end holds in different ways: a timer, an emote, the mob or aura despawning, or a mix ("emote, then 10 seconds, then the mob despawns"). Despawns are handled on their own. For the rest, a trigger can stop the lure, right away or after a delay:

```eqcommand
/nav trigger add "#*#breaks free#*#" lure stop
/nav trigger add "#*#begins to stir#*#" lure stop after=10
```

A stop trigger does nothing on characters without a running lure, so the whole raid can share it. If the mob or aura despawns before the delay runs out, the hold ends then.

When it's done and has `return=`, nav goes to the return point (`here`, `"y x [z]"`, `wp:<name>`, `group`, `raid`, `spawn:<name>`, as for [hazard return points](hazards.md#return-points)). In a trigger, `return=here` means where you stood when the emote fired.

While the lure moves you, it counts as an autonomous hazard move: MQ2AFNuke and MQ2Heals hold off, a running macro and the CWTN class plugin are paused (see [What gets paused while moving](hazards.md#what-gets-paused-while-moving)), and plugins see `HazardMoveStarted` / `HazardMoveFinished`. The lure works whether or not autonomy (`/nav hazard on`) is on. While it waits for the mob, it also gets you out of hazards you're standing in, as autonomy would.

## Rooms

Some rooms are a boundary you must not leave, even where the navmesh continues. A **room** is a polygon you record by standing in its corners, or a circle:

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"                 (in each corner, in order around the room)
/nav room circle "Round Room" 120        (a circle of radius 120 around you)
```

Any shape works: squares, L-shapes and other odd shapes with inward corners, or circles (stored as 24 corners).

While you're inside the active room, every autonomous move stays in it: lure spots, hazard escapes, return points and seek zones, and the paths to them. Ordinary `/nav` commands aren't limited, and outside the room nothing is (so you can still walk in). See [/nav room](cmd-nav-room.md).

## Options

| Option | Default | |
|---|---|---|
| `keep=<n>` | 30 | Stay at least this far from the mob. |
| `avoid=<n>` | `HazardDefaultHard` | The aura's radius, used only when there's no avoid rule for it. |
| `trap=<n>` | the aura's radius | Done once the mob is this close to the aura's centre. Also how close the mob's line has to pass to the centre to count as a good spot (half of this). |
| `wait=<s>` | 15 | How long to wait for the mob and the aura to show up. |
| `timeout=<s>` | 60 | Give up if the mob hasn't reached the aura by then. Doesn't limit a hold. |
| `hold` or `hold=<s>` | off | Once the mob is in, [hold it there](#holding-the-mob-in-the-aura) from the edge: until it or the aura is gone, it leaves, or the lure is stopped; with a number, for at most that many seconds. |
| `edge=<n>` | 2 | While holding, stand this far outside the aura's radius. Must be less than the mob's reach. |
| `return=<where>` | none | Where to go afterwards. |

## Tuning for a new encounter

The sizes aren't known in advance. Start generous and tighten:

* Begin with a large avoid radius on the aura (`hard=` on its avoid rule) and `keep=30`.
* If the mob reaches the aura's edge but nothing happens, lower `trap=` so the lure keeps backing off until the mob is deeper in.
* If the mob gets too close before turning, raise `keep=`.
* If the event wants the mob only partly in, the defaults already count it at the edge. If it wants the mob deep in, lower `trap=`.
* Holding: if the mob stays out of reach of the tank, lower `edge=` (or the aura's radius if it's set too large). If the tank gets hit by the aura, raise them.
* `/nav lure status` shows what it's doing. **Tools → Hazards** shows the spots it considered last ("Last escape candidates").

!!! note
    Hazard pathing must be on (`/nav hazard pathing on`). Otherwise paths could cross the aura, and the lure refuses to start.
