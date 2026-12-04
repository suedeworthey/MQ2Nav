---
tags:
  - command
---

# /nav lure

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav lure "<mob>" into "<aura>" [keep=<n>] [avoid=<n>] [trap=<n>] [wait=<s>] [timeout=<s>] [hold[=<s>]] [edge=<n>] [return=<where>]
/nav lure stop [after=<s>]
/nav lure [status]
```
<!--cmd-syntax-end-->

## Description

<!--cmd-desc-start-->
Lets a mob that chases you run into an aura without you entering the aura. See [Luring a mob into an aura](lure.md).
<!--cmd-desc-end-->

## Options

| Option | Description |
|---|---|
| `"<mob>"` | Name (part of it) of the mob that chases you, e.g. `"mob_spawn"` for `mob_spawn00` to `mob_spawn22`. A spawn that appears after the lure starts, or one that was already up once it comes toward you. |
| `into "<aura>"` | Name (part of it) of the aura to lead it into. The one that appeared around the time the lure started is yours. `into` is optional. |
| `keep=<n>` | Stay at least this far from the mob. Default 30. |
| `avoid=<n>` | Radius of the aura you must stay out of, if there's no avoid rule for it yet. Default `HazardDefaultHard` (15). With an avoid rule for exactly this name, its radius is used. |
| `trap=<n>` | Done once the mob is this close to the aura's centre. Default: the aura's radius. |
| `wait=<s>` | How long to wait for the mob and the aura to show up. Default 15. |
| `timeout=<s>` | Give up if the mob hasn't reached the aura by then. Default 60. Doesn't limit a hold. |
| `hold`, `hold=<s>` | Once the mob is in the aura, stand just outside it (a tank) and let the mob hit you there so it stays in. Ends when the mob or the aura is gone, the mob has been out of the aura for 3 seconds, the lure is stopped, or after `<s>` seconds. See [Holding the mob in the aura](lure.md#holding-the-mob-in-the-aura). |
| `edge=<n>` | While holding, stand this far outside the aura's radius. Default 2; keep it less than the mob's reach. |
| `return=<where>` | Where to go afterwards: `here`, `"<y> <x> [z]"`, `wp:<name>`, `group`, `raid`, `spawn:<name>`. |
| `stop [after=<s>]` | Stop the running lure, now or after `<s>` seconds. A lure that is holding the mob counts as done and goes to its return point; one still waiting or leading the mob is canceled. |
| `status` | What the lure is doing. |

A new lure replaces a running one. Once it leads (or holds) the mob, pressing a movement key, `/nav stop`, `/nav pause` or another navigation command cancels it, even while you stand still. While it waits for the mob, only a movement key or `/nav lure stop` does: macros send `/nav stop` freely.

## Examples

```eqcommand
/nav lure "mob_spawn" into "trap aura" keep=30 return=raid
/nav lure "Lord Boss" into "binding circle" keep=25 trap=6
/nav lure "mob_spawn" into "trap aura" hold edge=3 return=raid
/nav trigger add "#*#{me}#*#" lure "mob_spawn" into "trap aura" keep=30 return=raid
/nav trigger add "#*#breaks free#*#" lure stop after=5
/nav lure stop
```
