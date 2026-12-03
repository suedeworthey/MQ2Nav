---
tags:
  - command
---

# /nav lure

## Syntax

<!--cmd-syntax-start-->
```eqcommand
/nav lure "<mob>" into "<aura>" [keep=<n>] [avoid=<n>] [trap=<n>] [wait=<s>] [timeout=<s>] [return=<where>]
/nav lure stop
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
| `timeout=<s>` | Give up if the mob hasn't reached the aura by then. Default 60. |
| `return=<where>` | Where to go afterwards: `here`, `"<y> <x> [z]"`, `wp:<name>`, `group`, `raid`, `spawn:<name>`. |
| `stop` | Stop the running lure. |
| `status` | What the lure is doing. |

A new lure replaces a running one. Pressing a movement key, `/nav stop` or another navigation command stops it too.

## Examples

```eqcommand
/nav lure "mob_spawn" into "trap aura" keep=30 return=raid
/nav lure "Lord Boss" into "binding circle" keep=25 trap=6
/nav trigger add "#*#{me}#*#" lure "mob_spawn" into "trap aura" keep=30 return=raid
/nav lure stop
```
