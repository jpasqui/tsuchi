# Saved records

Tsuchi gives some of the things mods add their own numbers or names, and players' saves use them.
Giving one to something else would attach saved progress to the wrong thing.
[records.h](../../framework/game/records.h) explains how records are written and recovered.

## When something can be reused

| What | When it's saved | Can it be reused? |
| --- | --- | --- |
| Map numbers | Marked as used **before** Tsuchi uses or makes the area's story record | Not once marked. Before that, yes, if the map is no longer there |
| Treasures, series and creatures | Before Tsuchi makes their objects | Never, even if the mod is blocked afterward |
| Pikmin colors | After every type in the mod is accepted, before the story uses them | Never, once saved |

Keep this order. If Tsuchi used a number before saving it, a crash could leave progress under a
number that Tsuchi thinks is free. If it can't save the record, it must not go on.

## Don't change

- **The names Tsuchi generates,** such as `OTATSUCHI0001` and `TEKITSUCHI0001`. Saves and text keys
  use them.
- **The stock Pikmin a saved type is based on.** It takes that type's place when its mod is missing.
- **Pikmin colors 19 and 21.** The numbers around them aren't free: 20, 22 and 23 are used for
  other groups.

These records cover every save slot. Anyone moving slot files to another save also needs
`save:/tsuchi/tsuchi.content/`, or the numbers may no longer match the right things.

## Mod choices

Tsuchi saves the player's mod choices in `save:/tsuchi/mods.json` with its own save writer. The
engine's INI writer didn't keep them.
