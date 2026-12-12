---
title: Add a cave
description: Add a story cave with its own floors, entrance, and progress.
---

:::caution[WIP]
New caves are available on game version 1.1.1 or 2.0.0. They have been checked in the game on both with a
two-floor test cave. Check yours the same way before you publish it. They aren't supported on Pikmin 4 Nintendo
Switch 2 Edition or its demo yet.
:::

A cave is a parent scene and one floor scene for each floor, like the game's own caves. Cook a world for
each floor with its placements and start point. Include the scenes, the worlds, and each floor's placement
counts in your mod's [container](/develop/publish/#container).

## Scenes

Name the parent scene `SD_Cave_` followed by your cave's name, using letters, digits, and `_`, such as
`SD_Cave_Hollow`. The cave's key is that name without `SD_`: `Cave_Hollow`. Set the parent scene's
`ParentScene` to `/Game/Carrot4/GameScene/Game/SD_Cave`.

Name each floor's scene after the key with `_F` and a two-digit number, starting at `_F00`:
`SD_Cave_Hollow_F00`, `SD_Cave_Hollow_F01`, and so on, up to 16 floors. Set each floor's `ParentScene` to
your cave's scene, use fixed level selection to open the floor's world, and give it an
`ActorPlacedNumAsset`.

## Entrance and holes

Place the entrance in an area's level the way the game does: a `GMadoriRuins_C` actor whose
`PortalTrigger.ToLevelName` is your first floor's key, such as `Cave_Hollow_F00`. On each floor but the
last, place a `GDownPortal` whose `ToLevelName` is the next floor's key, such as `Cave_Hollow_F01`. To put
the entrance in one of the game's areas, add it with a [`placements`](/develop/add-placements/) entry. An
entrance added that way hasn't been checked in the game yet.

## Manifest

```json
"add": {
  "hollow": {
    "kind": "cave",
    "name": "Riverbank Hollow",
    "scene": "/Game/Mods/riverbank/SD_Cave_Hollow.SD_Cave_Hollow",
    "floors": [
      {
        "scene": "/Game/Mods/riverbank/SD_Cave_Hollow_F00.SD_Cave_Hollow_F00",
        "world": "/Game/Mods/riverbank/Hollow_F00_P"
      },
      {
        "scene": "/Game/Mods/riverbank/SD_Cave_Hollow_F01.SD_Cave_Hollow_F01",
        "world": "/Game/Mods/riverbank/Hollow_F01_P"
      }
    ],
    "ui": {
      "table": "/Game/Mods/riverbank/DT_HollowInfo.DT_HollowInfo",
      "row": "Cave_Hollow"
    },
    "pictures": [
      "/Game/Mods/riverbank/T_Hollow_0.T_Hollow_0",
      "/Game/Mods/riverbank/T_Hollow_1.T_Hollow_1"
    ]
  }
}
```

- **`name`:** the name the cave screen and the results show, up to 160 characters.
- **`ui`:** your cave's row of a cooked table with the same row type as `DT_UICaveInfo`. The cave screen
  needs it: without it, the screen before the entrance is empty and the player goes in without picking
  Pikmin. The row's suggested Pikmin are the ones the pick offers.
- **`pictures`:** one to three textures the cave screen shows. With fewer than three, the screen repeats
  them.
- **`area`:** where the game keeps your cave's progress. Leave it out to keep it under the Rescue Command
  Post. To count the cave toward one of your areas, set it to that area's map ID, such as
  `"riverbank.mod:course"`. An area has room for seven caves. The game's own areas have no room left, so you
  can't set `area` to one of them.

## Progress

The first time a story world loads with your mod, Tsuchi adds your cave's record to the player's save,
unlocked, with its first floor reached. From then on the game keeps the cave's progress there: the floors
reached, treasures, and clears. When your mod stops, the record stays in the save, and the progress comes
back when the mod runs again.

## Check

Go in through the entrance, check the cave screen's name, picture, and floors, pick Pikmin, go down each
hole, and leave from the pause menu. The results should show your cave's name, and you should come out at
the entrance you used.
