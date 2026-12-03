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
| `undo "<name>"` | Remove the last corner. |
| `use "<name>"` | Make this the active room. Only one room is active at a time. |
| `off` | No active room. |
| `remove "<name>"` | Delete the room. |
| `list` | This zone's rooms. |

While you're inside the active room (with at least 3 corners), autonomous moves only pick spots inside it, and their paths only use navmesh that overlaps it. Outside the room, it doesn't limit anything, so moves can still bring you in. Ordinary `/nav` commands are never limited.

The active room is drawn in cyan in the world and on the map (with `/nav hazard show` and `/nav hazard map` on), other rooms in a dimmer colour. Rooms are saved per zone in `MQ2Nav.ini`, and can also be switched or removed under **Rooms** in the Hazards panel.

!!! note
    Paths use navmesh polygons that overlap the room, so a large polygon crossing the edge can take a path slightly outside it. Spots that moves go to are always inside.

## Examples

```eqcommand
/nav room add "Arena"
/nav room corner "Arena"
/nav room corner "Arena" -1250 830
/nav room list
/nav room off
```
