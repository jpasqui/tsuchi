---
title: Add a Dandori stage
description: Add a destination to a Dandori Battle or Dandori Challenge menu.
---

New Dandori stage entries are available on game version 1.1.1 or 2.0.0. They aren't supported on Pikmin 4
Nintendo Switch 2 Edition or its demo yet.

Cook a world with the game rule, start points, and placements for your stage. Include
the stage's parent scene, floor scene, and placement counts in your mod's
[container](/develop/publish/#container). Give the two scenes a unique key based on
the menu you want to use.

| Menu | `stage_kind` | Example key | Inherit from |
| --- | --- | --- | --- |
| Title screen Dandori Battle | `local_battle` | `CaveLVS_Riverbank` | `SD_CaveLVS` |
| Corgwin's Dandori Battle | `battle` | `CaveVS_Riverbank` | `SD_Cave` |
| Jin's Dandori Challenge | `challenge` | `CaveSP_Riverbank` | `SD_Cave` |

Name the parent object `SD_` followed by the key. Name the first floor the same way
with `_F00` at the end. Set the floor to inherit from your parent scene and use fixed
level selection to open your cooked world.

Each sublevel's name must contain the world's name without the `_P` suffix. For
`Riverbank_P`, name the sublevel with the captain's start point `Riverbank_Player`.
Kadan exports already follow this convention. If you copy and rename a world, rename
its sublevels too. The game hides sublevels whose names do not match.

This `stage` declaration in `mod.json` adds a title-screen battle.

```json
"add": {
  "riverbank": {
    "kind": "stage",
    "stage_kind": "local_battle",
    "name": "Riverbank",
    "scene": "/Game/Mods/riverbank/SD_CaveLVS_Riverbank.SD_CaveLVS_Riverbank",
    "floor": "/Game/Mods/riverbank/SD_CaveLVS_Riverbank_F00.SD_CaveLVS_Riverbank_F00",
    "world": "/Game/Mods/riverbank/Riverbank_P",
    "preset": {
      "table": "/Game/Mods/riverbank/DT_Riverbank.DT_Riverbank",
      "row": "StartingPikmin"
    }
  }
}
```

Give `preset` a cooked table with the `DT_PresetPikmin` row type. Include the ten stock
color keys in both starting Pikmin maps, with `NightStartCampId` set to `-1` and
`MaxNightPoint` set to `0`.

Title-screen stages join the end of the game's battle sequence. Finish the
previous stage in the sequence to unlock the next stage. Set `"unlocked": true` to
unlock the stage from the start.

For a hub stage, give it a `ui` object with `table`, the cooked UI table's object path,
and `row`, the row's name. Use the same row type as `DT_UICaveInfo` and give it a
`FixedNum` distinct from the other stages in that menu.

Tsuchi keeps a hub stage's record in the player's story under the Rescue Command Post,
`Area500_P`. The list of areas has room for only as many caves in an area as the game's own
areas have, so the record can't go in another area. You can leave `area` out, or set it to
`"Area500_P"`.

```json
"add": {
  "quarry": {
    "kind": "stage",
    "stage_kind": "battle",
    "name": "Quarry",
    "scene": "/Game/Mods/quarry/SD_CaveVS_Quarry.SD_CaveVS_Quarry",
    "floor": "/Game/Mods/quarry/SD_CaveVS_Quarry_F00.SD_CaveVS_Quarry_F00",
    "world": "/Game/Mods/quarry/Quarry_P",
    "preset": {
      "table": "/Game/Mods/quarry/DT_Quarry.DT_Quarry",
      "row": "StartingPikmin"
    },
    "ui": {
      "table": "/Game/Mods/quarry/DT_QuarryInfo.DT_QuarryInfo",
      "row": "CaveVS_Quarry"
    }
  }
}
```

Corgwin and Jin list a stage after the player wins it once, as they do for the game's
own stages. The game saves the win, the high score, and the medal in the stage's record.
Until then, start the stage with `story.play_stage` while the player is at the base. The
game saves and loads the stage the same way that pressing Start in the list does.

```lua
local ok, why = story.play_stage("example.quarry:quarry")
```

A Dandori Battle, on the title screen or from Corgwin, can set `description` to the text
under its name in the list, up to 600 characters. Jin's list shows no description. Any
stage can set `pictures` to one to three textures, by their object paths, that its panel
shows. With fewer than three, the list repeats them. Without `pictures`, the panel shows
the stock picture that `CaveImageId` and `TextureIndex` in your UI row pick.

Set `"unlocked": true` to list the stage in Corgwin's or Jin's menu from the start. The
stage's record then starts as won, with no score or medal.

Installing your mod doesn't unlock a stage. `unlocked` sets only the starting state: a
save that already has the stage's record keeps the progress saved in it, so changing
`unlocked` in a later release doesn't lock or unlock the stage for players who have it
already.

After your mod stops, the record and its progress stay in the save. The lists leave the
stage out until the mod runs again.

Call `story.play_stage` at the base, then play through the stage's result and return
journey. Open the menu again to check its name and any score or medal it shows.
