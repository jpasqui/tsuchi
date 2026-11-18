---
title: Add a Dandori stage
description: Add a destination to a Dandori Battle or Dandori Challenge menu.
---

New Dandori stage entries are available on game version 1.1.1.

Cook a world with the game rule, start points, and placements for your stage. Include
the stage's parent scene, floor scene, and placement counts in your mod's
[container](/develop/publish/#container). Give the two scenes a unique key based on
the menu you want to use.

| Menu | `kind` | Example key | Inherit from |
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

This `new_stages` declaration in `mod.json` adds a title-screen battle.

```json
"new_stages": {
  "riverbank": {
    "kind": "local_battle",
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

For a hub stage, give it a `ui` object with `table`, the cooked UI table's object path,
and `row`, the row's name. Use the same row type as `DT_UICaveInfo` and give it a
`FixedNum` distinct from the other stages in that menu. The game keeps hub stage
results for the current game process.

Open the intended menu, select your stage, and play through its result and return
journey. Open the menu again to check its name and any score or medal it shows.
