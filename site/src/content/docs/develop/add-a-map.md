---
title: Add a map
description: Add an area with its own progress and travel destination.
---

:::caution[WIP]
Check each new destination in the game version you target before you publish it.
:::

:::caution[Switch 2 Edition]
New areas aren't supported on Pikmin 4 Nintendo Switch 2 Edition or its demo yet. In our
emulator tests, one run with an added area ran out of memory, and two didn't show the area.
:::

Before you start, [create your mod](/develop/first-mod/), then make your area's files with
Kadan or your own tools. You'll need a scene asset, first base, ground, placement lists,
and navigation in the game's formats. Build lighting and navigation for your area before
exporting it, and include the rebuilt data in your mod.

Use Unreal's actor tools for scenery and gameplay objects. Kadan's editor export attaches
creator levels to an imported game map. For an independent destination, cook your world and
scene as separate assets and declare them in `add`. Put the cooked files in your
mod's [container](/develop/publish/#container), next to `mod.json`.

## Manifest

Add your area under `add`, using a short name of your own. Your area gets its own
progress and travel destination. For example:

```json
"add": {
  "course": {
    "kind": "map",
    "name": "Terrain Course",
    "world": "/Game/Mods/terrain_course/Area005_P",
    "scene": "/Game/Mods/terrain_course/SD_Area005.SD_Area005",
    "preview": "/Game/Mods/terrain_course/UI/T_Course.T_Course",
    "radar": {
      "texture": "/Game/Mods/terrain_course/UI/T_CourseRadar.T_CourseRadar",
      "size": 12000
    },
    "pikmin": [
      "red",
      "ice"
    ],
    "totals": {
      "treasures": 3,
      "castaways": 0,
      "flarlic": 1
    }
  }
}
```

Combine your mod's ID and the short name to get the destination's ID. For example, if
your mod's ID is `terrain.course`, give `terrain.course:course` to
[`story.travel`](/reference/story/#travel). The player should arrive at your level's
first base, and the area list and travel screens should show your area's name. Set the
first base in your level, as the manifest has no spawn point.

## Progression

The area becomes available in Explore and in `story.travel` after the game's story
opens its first base. Add a quest that runs the `UnlockArea` end action. Copy the stock
`DT_QuestEtc` table's `UnlockArea002` row, which waits for another quest to finish,
and give it your own entries. Where the action wants the area's number, write your
map's ID instead, such as `"UnlockArea": "terrain.course:course"`. Tsuchi puts in the
number your area was given. See [Quests](/develop/change-tables/#quests) for how the
manifest adds the row and sets its maps.

Installing your mod doesn't unlock the area. Set `"unlocked": true` to make the area
available from the start without a quest:

```json
"course": {
  "name": "Terrain Course",
  "world": "/Game/Mods/terrain_course/Area005_P",
  "scene": "/Game/Mods/terrain_course/SD_Area005.SD_Area005",
  "unlocked": true
}
```

Tsuchi then opens the area's first base when it adds the area to a story, for each mode the
area is in. `unlocked` sets only the starting state. A story that already has the area keeps
the progress saved in it, so changing `unlocked` in a later release doesn't lock or unlock
the area for players who have it already.

## Area number

The game finds everything of an area by names with the area's number in them. Build your
area once, for one number the game has no area of: 5, 7, 8, 9, or 13 to 31. Use that
number in the world and scene names, such as `Area005_P` and `SD_Area005`, and in the
sublevels, placements, and scene references too. Don't rename a cooked file to change its
number.

When mods start, Tsuchi gives your area a number and saves it in the player's save. Your
area gets the number it's built for when no other area has it. Otherwise Tsuchi gives it
another number and renames your files as the game loads them, so `Area005_P` loads as
`Area013_P`. If you have more than one area in your mod, build each for a different number.

Tsuchi can give out 23 numbers on version 1.1.1 of the game, so 23 added areas can run at
once. Without Tsuchi's patch installed, or on a game version that doesn't support it yet,
only 5, 7, 8, and 9 are given out.

An area with Night Expeditions only gets 5, 7, 8, or 9. A night at number 15 got stuck
loading in our test, and we haven't tried the other numbers from 13 to 31. Other areas take
those numbers first, so up to four areas with Night Expeditions can run at once.

## Pictures

Give object paths for `preview` and the radar's `texture`. Set the radar's `size` to the
world's width in centimeters, or omit it to use `12000`. You can also set `offset` as
`[x, y]`, `angle` in degrees, `scale` for the initial zoom, and `limits` as
`[left, top, right, bottom]`. If you omit them, you'll get `[0, 0]`, `-90`, `3.75`, and
half the size in each direction.

Use `pikmin` to choose the area's icons: `red`, `blue`, `yellow`, `rock`, `wing`,
`purple`, `white`, or `ice`. Set `totals` to the area's treasure, castaway, and Flarlic
counts, each from 0 to 10000. If you include `totals`, any count you omit becomes 0.

Set `message` to the line Collin says beside your area in the Explore list before the
player's first visit, up to 600 characters. The game's own areas each have such a line.
The panel doesn't wrap the text, so break it into lines with `\n` the way the game's lines
are, about 45 characters each.
Your area also gets the lines the game shares between its areas, such as the one for a
fully explored area. With `night`, your area gets the night lines the game shares, which
Yonny says beside it in the Night Expedition list.

:::caution[WIP]
`night_message` is accepted, but the game didn't pick it over the shared night lines in
testing on version 1.1.1.
:::

Make sure your scene's `ActorPlacedNumAsset` counts match its placements, as the game
uses that asset for placement totals and completion. The manifest's `totals` can fill a
missing total shown as `???` in the area list, but won't change placement counts,
collected records, or completion percentages.

## Other expedition menus

The Night Expedition entries are available on game version 1.1.1 or 2.0.0. The Olimar entries have only been
checked in the game on version 1.1.1.

Set `"explore": false` for a world meant only for Night Expeditions or Olimar. It
keeps the area out of daytime Explore and `story.travel`.

Set `"olimar": true` to include the area in Olimar's Shipwreck Tale once his story
opens its first base. The stock `DT_QuestHeroStory` table's
`Hero_UnlockArea002_Child_01` row shows how a ship-part goal runs `UnlockArea` in
Olimar's story. Supply a first base and Hero placements in the cooked world or through a `placements`
entry with `"mode": "olimar"`. Use Hero placement counts for the scene the game loads.
Check that the player can take off, land, and deliver a ship part while the native
Olimar campaign is running.

Add `night` to offer one to three Night Expeditions. Tsuchi reads them in list order.
Each starts at the area's first base. This declaration adds one expedition.

```json
"night": [{
  "preset": "/Game/Mods/terrain_course/DT_CourseNights.DT_CourseNights",
  "row": "FirstNight",
  "difficulty": 1
}]
```

Cook `DT_CourseNights` with the same row type as `DT_PresetPikmin`. Set
`NightStartCampId` to `0`, give the expedition a point maximum in `MaxNightPoint`,
and include all ten stock color keys in both starting Pikmin maps. Set `difficulty`
from 0 to 5 for the menu. Supply Lumiknolls and the rest of the night's placements in
the world or through a `placements` entry with `"mode": "night"`. Check the correct camp,
starting Pikmin, timer, objective, and result for each night.
Set `camp_name` to name the first camp in the picker. The default is the area's name.
The game unlocks the expeditions through its normal night progression after the
player visits the area by day and opens the starting camp. An area with
`"explore": false` has no daytime visit, so Tsuchi unlocks its expeditions once the
area's first base is open. Open it with an `UnlockArea` quest, or set `"unlocked": true`
to unlock the expeditions from the start.
The game includes unlocked mod expeditions in its night-point total for story quests.

## Removal

Once Tsuchi reserves an area's number for the story, the number stays with your map even
if you remove your mod. Tsuchi can reserve it while preparing the area list, before the
player visits. Removing an unvisited area won't necessarily free its number. Keep a
build for the assigned number in later releases so players can reinstall your mod and
return to their progress.

End the day before removing a new-map mod. If a player loads a save made inside your
area without the mod, the game returns to the title screen and leaves the save
untouched. Reinstalling the mod lets the player load that destination again. A save
made at the base after ending the day loads without the map mod.

When your mod stops, its area disappears from the travel list. A loaded world stays
until the player leaves it, and its radar keeps the picture it began with. Tsuchi
keeps the map's saved number and progress, so reinstalling the mod restores them.

## Check

Travel to your area from the game's list, save, reload, leave, and return. You should see
your preview, radar, and first base, and keep your progress after the reload. Check the
lighting and Pikmin paths around your ground, then compare the object counts with your
placement lists and try your mod alongside another added
area. Check the log if Tsuchi can't assign an area number.
