---
tags:
  - command
---

# /nav room

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav room add "<name>"
/nav room corner "<name>" [<y> <x> [<z>]]
/nav room circle "<name>" <radius> [<y> <x> [<z>]]
/nav room undo "<name>"
/nav room use "<name>"
/nav room off
/nav room remove "<name>"
/nav room [list]
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Rooms for the current zone: an area that autonomous moves (hazard escapes, return points, seek zones, [lures](lure.md)) never leave while you're inside it.
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `add "<name>"` | Create a room. The first room of a zone becomes the active one. |
| `corner "<name>"` | Add your position as the room's next corner. Walk around the room and add each corner in order (at least 3). Or give the corner as `<y> <x> [<z>]`, in the same order as `/loc`. |
| `circle "<name>" <radius>` | Make the room a circle of this radius around you (or around `<y> <x> [<z>]`), stored as 24 corners. Creates the room if needed and replaces its corners. |
| `undo "<name>"` | Remove the last corner. |
| `use "<name>"` | Make this the active room. Only one room is active at a time. |
| `off` | No active room. |
| `remove "<name>"` | Delete the room. |
| `list` | This zone's rooms. |

Rooms can be any shape: squares, circles, or odd shapes with inward corners (an L, a T, a cross). While you're inside the active room (with at least 3 corners), autonomous moves only pick spots inside it, and their paths stay inside it. Outside the room, it doesn't limit anything, so moves can still bring you in. Ordinary `/nav` commands are never limited.

The active room is drawn in cyan in the world and on the map (with `/nav hazard show` and `/nav hazard map` on), other rooms in a dimmer colour. Rooms are saved per zone in `MQ2Nav.ini`, and can also be switched or removed under **Rooms** in the Hazards panel.

### How paths stay inside

Navmesh polygons can be large (up to a mesh tile, about 77 units across with the default mesh settings), so many of them cross the room's line. Using only the polygons fully inside the room would cut away strips along the walls, and sometimes a doorway. Instead:

1. The search uses every polygon that overlaps the room.
2. Where the path crosses from one polygon to the next, only the part of the shared edge inside the room (kept about a unit off the line) is allowed. The path is straightened through those openings, so it can only turn at points inside the room. In a room without inward corners, the whole path stays inside.
3. If a leg still leaves the room, it cut across an inward corner: it is bent around that corner.

No mesh rebuild is needed. One exception: a path that uses a ledge drop or other off-mesh link inside the room skips step 2.

## Examples

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"
/nav room corner "Arena" -1250 830
/nav room circle "Round Room" 120
/nav room list
/nav room off
```
