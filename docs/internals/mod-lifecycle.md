# Mod lifecycle

## Startup order

1. On the first frame when it can read the mods folder and saved choices, Tsuchi picks the mods and
   mounts their containers. It then prepares the parts of their manifests needed before a world
   loads.
2. Scripts and settings wait until a world is ready and the game isn't saving or changing scenes.

Reading the choices waits for other save activity, but **not for a scene to load**: that scene may
need the containers being chosen. After 300 tries, Tsuchi uses the default order so that mods still
start.

## Cleaning up

**Check again before every engine call or write.** When Tsuchi undoes a mod's changes, any engine
call can stop another mod, destroy the owner or move the table of holds. One check at the start
isn't enough. Don't keep a pointer into that table across a call
([holds.h](../../framework/game/holds.h)).

Don't delay or repeat the game's own destruction of an object. Tsuchi cleans up during it, after the
game's checks for whether it may go ahead.

Stopping a mod restores the values it changed, but **keeps any object the game may still point to**.
Creature catalog rows are different: they still count toward the game's totals, so Tsuchi removes
them once no loaded world uses them.

A class that a mod adds must stay loaded while the mod runs. Tsuchi writes the thing's ID to the
class's default object, so a new copy of that object wouldn't have it.

**Console variables.** Compare held values exactly. With even a small tolerance, a tiny value can
look as if it was already set, and Tsuchi can miss a later change by the game when it restores it.

## The script stack

Three values depend on each other, so change them together:

| Value | Size | Where |
| --- | --- | --- |
| The game thread's stack | 1 MiB | `kGameStackBytes` |
| The stack QuickJS can use | 256 KiB | `kStack` in `tsuchi_js.h` |
| The free stack a script hook needs | 320 KiB | `kHookStack` in `script_hooks.h` |

QuickJS's limit doesn't include the native or Blueprint code that a binding calls. That code needs
room on the same stack.

## The development folder

The folder on the SD card turns this feature on. A setting can't: `settings.json` is in RomFS, as
the installed mods are, and Eden wouldn't let it be changed while the game ran.
