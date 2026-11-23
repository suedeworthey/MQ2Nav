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

## Generating drop links

Placing links by hand is fine for a few spots. For a whole zone, let MeshGenerator find them:

1. Build the navmesh, then open the **Connections** tool and expand **Generate drop links**.
2. Adjust the settings (below) and click **Find drop links**. Proposed links appear in the 3D view: orange for *Drop*, purple for *Drop (levitate)*. Hovering one in the list highlights it.
3. Untick any you don't want (*Only Drop* keeps just the ones usable without levitation), then click **Add N link(s)**. The affected tiles are rebuilt.
4. Check a few in the NavMesh Tester tool, then save the mesh.

How it finds them: it walks every open edge of the navmesh (an edge with no walkable polygon next to it), probes a little past it, and looks for lower navmesh straight below. A spot becomes a link when:

* the height difference is between the minimum and maximum drop height,
* nothing in the zone geometry is in the way: the character fits through going out, nothing is between there and the landing, and (unless sills are on) there's no railing or sill at the edge,
* walking down is at least *Minimum shortcut* longer than the drop, or there's no walking route at all,
* no other link (existing or proposed) starts and ends within *Minimum separation*.

| Setting | Default | Meaning |
|---|---|---|
| Drop height | 8 to 150 | Lower drops are steps and slopes; higher ones aren't considered |
| Safe drop height | 20 | Up to this: *Drop*; above: *Drop (levitate)*. Match it to `MaxSafeDropHeight` |
| Minimum shortcut | 30 | How much walking a link has to save |
| Sample spacing | 4 | Distance between probes along a ledge |
| Landing distance | 3 | How far past the ledge (plus the agent radius) to land |
| Minimum separation | 15 | Space between links |
| Drop over low walls / window sills | off | Also drop over a sill or low wall up to *Highest sill* tall, landing up to *Sill depth* further out |

Generated links are named `auto drop <height>`. **Remove generated links** deletes all of them (hand-placed links are kept), so you can re-run with different settings. Running it again skips spots that already have a link.

!!! warning "Review before saving"
    The generator only sees geometry and navmesh. It can't know about invisible walls, water, lava or anything else that makes a landing a bad idea. Delete those links (select one in the list at the top and click *Delete*).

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
