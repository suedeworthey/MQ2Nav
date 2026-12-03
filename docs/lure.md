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
3. stops once the mob is in the aura, and goes to the return point (here: the rest of the raid).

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

## When it ends

| | |
|---|---|
| The mob is within `trap` of the aura's centre (default: the aura's radius) | done |
| The mob has stood still for 2 seconds at the aura's edge | done (some traps stop the mob as soon as it touches them) |
| The mob despawns or dies | done |
| No mob or aura showed up within `wait` | stopped |
| The mob didn't reach the aura within `timeout` (60 seconds) | stopped |
| `/nav lure stop`, `/nav stop`, a movement key, pausing navigation, or another navigation command | stopped |
| Zoning | stopped |

When it's done and has `return=`, nav goes to the return point (`here`, `"y x [z]"`, `wp:<name>`, `group`, `raid`, `spawn:<name>`, as for [hazard return points](hazards.md#return-points)). In a trigger, `return=here` means where you stood when the emote fired.

While the lure moves you, it counts as an autonomous hazard move: MQ2AFNuke and MQ2Heals hold off, a running macro and the CWTN class plugin are paused (see [What gets paused while moving](hazards.md#what-gets-paused-while-moving)), and plugins see `HazardMoveStarted` / `HazardMoveFinished`. The lure works whether or not autonomy (`/nav hazard on`) is on. While it waits for the mob, it also gets you out of hazards you're standing in, as autonomy would.

## Rooms

Some rooms are a boundary you must not leave, even where the navmesh continues. A **room** is a polygon you record by standing in its corners:

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"
```

While you're inside the active room, every autonomous move stays in it: lure spots, hazard escapes, return points and seek zones, and the paths to them. Ordinary `/nav` commands aren't limited, and outside the room nothing is (so you can still walk in). See [/nav room](cmd-nav-room.md).

## Options

| Option | Default | |
|---|---|---|
| `keep=<n>` | 30 | Stay at least this far from the mob. |
| `avoid=<n>` | `HazardDefaultHard` | The aura's radius, used only when there's no avoid rule for it. |
| `trap=<n>` | the aura's radius | Done once the mob is this close to the aura's centre. Also how close the mob's line has to pass to the centre to count as a good spot (half of this). |
| `wait=<s>` | 15 | How long to wait for the mob and the aura to show up. |
| `timeout=<s>` | 60 | Give up if the mob hasn't reached the aura by then. |
| `return=<where>` | none | Where to go afterwards. |

## Tuning for a new encounter

The sizes aren't known in advance. Start generous and tighten:

* Begin with a large avoid radius on the aura (`hard=` on its avoid rule) and `keep=30`.
* If the mob reaches the aura's edge but nothing happens, lower `trap=` so the lure keeps backing off until the mob is deeper in.
* If the mob gets too close before turning, raise `keep=`.
* `/nav lure status` shows what it's doing. **Tools → Hazards** shows the spots it considered last ("Last escape candidates").

!!! note
    Hazard pathing must be on (`/nav hazard pathing on`). Otherwise paths could cross the aura, and the lure refuses to start.
