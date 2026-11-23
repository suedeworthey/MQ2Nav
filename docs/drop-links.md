---
tags:
  - feature
---

# Ledge drop links

A player jumps off a ledge or out of a window instead of walking down a spiral staircase. Drop links let MQ2Nav do the same, but only when the fall is safe.

## How it works

A drop link is a one-way **off-mesh connection** from a ledge to the spot where you land, with one of two area types:

| Area | Taken when |
|---|---|
| **Drop** | You're levitating, or the fall (ledge height minus landing height) is no more than **Max safe drop height** |
| **Drop (levitate)** | Only while levitating |

Drop links only work downward. To get back up, nav walks around as before, because the mesh has no connection going up. Paths recalculate when levitation starts or fades, so a route planned with levitation won't use a drop that has become unsafe. If no other way exists, navigation stops instead.

When nav takes a drop it logs `Dropping 37 ft (levitating)`.

## Adding drop links in MeshGenerator

1. Open the zone and select the **Connections** tool.
2. In *New Connection Properties*, set **Area** to *Drop* or *Drop (levitate)*. Direction is locked to one-way.
3. Click the **ledge** first, then the **landing spot** below. Connections can only span adjacent tiles.
4. Save the mesh. MQ2Nav reloads it automatically if auto-reload is on.

!!! tip "Windows and sills"
    If a window has a sill taller than a normal step, the walkable floor stops before the opening. Place the first point on the floor just inside the window and the second where you land outside.

!!! note "Older MQ2Nav builds"
    Drop links are marked so that MQ2Nav builds that don't know about them simply never take them, instead of taking every drop regardless of height.

## Settings

General tab of the MQ2Nav settings, or `/nav ini <Key> <value>`:

| Key | Default | Meaning |
|---|---|---|
| `UseDropLinks` | 1 | Use drop links at all |
| `MaxSafeDropHeight` | 20 | Highest fall taken on *Drop* links without levitation |
| `DropLinksRequireLevitate` | 0 | Only take any drop link while levitating |

Set `MaxSafeDropHeight` to what your characters survive comfortably; fall damage and safe-fall skills vary.
