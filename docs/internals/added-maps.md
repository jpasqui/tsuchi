# Added maps

The limits behind added areas, story caves and Dandori stages. The public guides
([areas](../../site/src/content/docs/develop/add-a-map.md),
[caves](../../site/src/content/docs/develop/add-a-cave.md),
[stages](../../site/src/content/docs/develop/add-a-dandori-stage.md)) explain how to make one.

## Renaming

A map is built once, for one unused area number. If Tsuchi gives it another number, it changes the
names in the map's packages as they load ([package_names.h](../../framework/game/package_names.h)).
Only names change, not the package and import hashes set when the map was cooked.

- **Every lookup must agree.** Loading a package, checking that it exists and reading its names must
  all translate the same way. A feature that loads something from a renamed package must translate
  its path too.
- **Placement save marks keep the manifest's path.** Don't translate these: players' saves use them.
- A night preset table can be outside the renamed packages, so if the renamed path has no asset,
  Tsuchi tries the manifest's path.

## Area numbers

The numbers from 13 to 31 need three things to work together: the patch's changed comparisons, a
longer array of bases in the story, and a totals row for every number from 11 up. Number 12 isn't
available, because it's the entry for area 500. The compare instructions aren't the same in every
build, so don't copy 1.1.1's replacements to a port.

The list's messages use one bit for each area in a 32-bit value, so going above 31 takes more than
new comparisons.

[Saved records](saved-records.md) explains why a number may have to stay with its map for good.

## Nights use only 5, 7, 8 and 9

One night expedition at area 15 never started on 1.1.1. **The cause is unknown.** The map's captain
was faulty too, so the fault may be in the map, Tsuchi or the game. No other number from 13 to 31 has
been tried.

Until that's understood, maps with `night` get only 5, 7, 8 or 9. Other maps use those numbers last.
A map can also have progress saved under a higher number. **If an update adds nights to it, Tsuchi
blocks the map for those players**, because moving it would lose their progress.

## Caves and stages

- **Parent scenes.** Caves and hub stages use `SD_Cave` as their parent, not an area's cave group.
  The story would treat anything in that group as one of the game's own caves. They also use cave
  number -1, because other numbers select stock stages.
- **Only seven caves fit** in an area's list, and the game writes past the end if there are more. Hub
  stages keep their records in `Area500_P`, which that list never shows.
- **Progress stays in the game's own records.** Tsuchi makes any missing record, then updates its
  scene without clearing progress. Make every record before filling any in, because adding one can
  move the others.
- **`play_stage` needs the floor's key**, not the cave's key or the world's name.
- **The scene list can arrive late.** On the Switch 2 Edition, mods start before the game makes it.
  Keep the scene loaded and wait for the list. Don't block the mod.
- **Starting unlocked affects only new records.** `unlocked` never changes a record that already
  exists.

## Levels that load with a map

Tsuchi adds a map's early levels at `LoadMap`'s own flush (`map_initial_flush`), not at every flush,
and sets whether they block loading. They load later only if that point never saw their world. If
Tsuchi refuses one there, that's a failure. Don't try it again later.
