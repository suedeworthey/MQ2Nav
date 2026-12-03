# MQ2Nav

Navmesh-based navigation and pathfinding for MacroQuest. General usage (`/nav` commands, options, MeshGenerator) is documented on the [MQ2Nav wiki](https://github.com/brainiac/MQ2Nav/wiki). These pages cover the newer features:

* [Hazard avoidance](hazards.md): avoid raid hazards (auras, emitters, rampaging mobs) in every path, and optionally walk out of them automatically.
    * [/nav avoid](cmd-nav-avoid.md), [/nav seek](cmd-nav-seek.md), [/nav trigger](cmd-nav-trigger.md), [/nav hazard](cmd-nav-hazard.md) and [/nav room](cmd-nav-room.md) command reference
* [Luring a mob into an aura](lure.md): when a mob chases you, lead it into an aura (a trap) without stepping into it yourself. [/nav lure](cmd-nav-lure.md)
* [Ledge drop links](drop-links.md): take one-way shortcuts off ledges and out of windows when the fall is safe.
* [Hazard API for plugin authors](api-hazards.md)

New navigation options:

| Option | Description |
|---|---|
| `searchradius=<n>` | Only use navmesh within this 2D radius of `searchorigin` (default: your position). Useful for keeping pull paths inside a camp radius. |
| `searchorigin="y x [z]"` | Centre of `searchradius`, in the same order as `/nav loc` and `/loc`. |
| `noavoid` | Ignore hazards for this command. |

```eqcommand
/nav id 1234 | searchradius=200 searchorigin="-150 320 12"
```
