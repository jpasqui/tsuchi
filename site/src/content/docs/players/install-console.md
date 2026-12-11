---
title: Install on a console
description: Install, update, and remove Tsuchi on a Switch with Atmosphere or a Switch 2 with kaiHEN.
---

:::caution[WIP]
Tsuchi hasn't been tested on a console yet.
:::

The release archive's `console` folder has one folder for each kind of console:

- `console/atmosphere` for a Switch running Atmosphere, with Pikmin 4 version 1.1.1 or 2.0.0.
- `console/kaihen` for a Switch 2 running kaiHEN with LayeredFS (kaiHEN 20261128 or later), with
  Pikmin 4 Nintendo Switch 2 Edition, or Pikmin 4 version 1.1.1 or 2.0.0.

Close Pikmin 4 before changing its mod files.

## Install on a Switch

1. Extract the Tsuchi release archive.
2. Copy the contents of `console/atmosphere` to the SD card's `atmosphere` folder.
   Keep the module, `main.npdm`, and patches from the same archive.
   The included `main.npdm` supplies code access automatically; no Python or game dump is needed.
3. Start Pikmin 4 through Atmosphere, then close it. Export Pikmin 4's save
   with your console's save manager. Open `tsuchi/tsuchi.log` in the exported
   save folder. See [Troubleshooting](/players/troubleshooting/) if Tsuchi
   didn't load.

The SD card should contain:

```text
atmosphere/
  contents/
    0100B7C00933A000/
      exefs/
        subsdk9
        main.npdm
  exefs_patches/
    Tsuchi/
      060F827BD2B38703E9EA11E3210D89BC.ips
      1F66B8766B2E3B4B113EA2D2EF57FF26.ips
```

These paths follow [Atmosphere's loader documentation](https://github.com/Atmosphere-NX/Atmosphere/blob/master/docs/components/modules/loader.md).
Each IPS filename identifies one version of Pikmin 4. Don't rename them. Use the `.pchtxt` file in your emulator. Use the `.ips` file on your console.

If another mod supplies `main.npdm`, use a combined package provided by its author
instead of choosing one file arbitrarily.

## Install on a Switch 2

1. Extract the Tsuchi release archive.
2. Copy the contents of `console/kaihen` to the SD card's `kaihen` folder.
   Keep the module and patches from the same archive.
3. Start Pikmin 4 through kaiHEN, then close it. Export Pikmin 4's save
   with your console's save manager. Open `tsuchi/tsuchi.log` in the exported
   save folder. See [Troubleshooting](/players/troubleshooting/) if Tsuchi
   didn't load.

The SD card should contain:

```text
kaihen/
  contents/
    0400B7C00933A000/
      exefs/
        subsdk1
    0100B7C00933A000/
      exefs/
        subsdk1
  exefs_patches/
    Tsuchi/
      D3A417650133546A11EDFB4EF0FE70B9.ips
      060F827BD2B38703E9EA11E3210D89BC.ips
      1F66B8766B2E3B4B113EA2D2EF57FF26.ips
```

These paths follow kaiHEN's [LayeredFS documentation](https://github.com/ouncebrew/kaihen/blob/main/layeredfs/README.md).
The Switch 2 Edition uses the `0400B7C00933A000` folder. Version 1.1.1 or 2.0.0 without the Switch 2
Edition uses `0100B7C00933A000`. The archive also has a folder and a patch for the Switch 2 demo,
`0400D60027FE0000`. After a launch, the last line of `kaihen/layeredfs/status.txt` names
the folder kaiHEN used.

On a Switch 2, Tsuchi is `subsdk1`. The game ships `subsdk0` only, and a mod loader on a Switch 2 stopped
at the first missing `subsdk` number, so a `subsdk9` didn't load.

The Switch 2 folders have no `main.npdm`. The system checks the signature of `main.npdm`, so kaiHEN
always uses the game's own. The module in `console/kaihen` is built without code access,
which the game's `main.npdm` doesn't allow. Mods can't hook game functions or patch instructions
on a Switch 2. See [Hook game functions](/develop/hooks/).

## Mods

Extract a Tsuchi mod. Copy the contents of its `romfs` folder into the game's `romfs` folder on
the SD card:

- On a Switch: `atmosphere/contents/0100B7C00933A000/romfs`.
- On a Switch 2: `kaihen/contents/0400B7C00933A000/romfs`, or the `0100B7C00933A000` folder for
  version 1.1.1 or 2.0.0 without the Switch 2 Edition.

For example:

```text
atmosphere/contents/0100B7C00933A000/romfs/
  tsuchi/mods/olimar.clock/
    mod.json
    main.lua
```

Keep the ID folder and its contents as supplied by the author. Multiple mods
share `romfs/tsuchi/mods`, each in its own ID folder, and everything a mod has is
inside its ID folder, including its assets. See [Install a mod](/players/install-a-mod/)
for load failures and save-dependent content.

## Update

On a Switch, Tsuchi checks about once a day whether a newer version is out. The button beside
your version on the **Mods** page then reads **How to get** and the version. It doesn't install
the update on a console, so follow these steps.
A Switch 2 doesn't check. To stop the daily check, create `settings.json` in
`atmosphere/contents/0100B7C00933A000/romfs/tsuchi` with `{"update_check": false}` in it.

Close the game, then replace Tsuchi's module and IPS patches with the new archive's copies:
`subsdk9` on a Switch, `subsdk1` on a Switch 2. On a Switch, replace `main.npdm` too. This also upgrades older installations that
do not have `main.npdm` yet. Keep one Tsuchi patch set installed. If another mod uses
`subsdk9` or changes a Tsuchi hook site, use versions that the authors have
made compatible before installing them together.

## Remove

Follow each mod author's save instructions before removing Tsuchi or any
map or content mod. Leave an added area and finish the day before removing it.
Then close the game.

To remove one mod, delete its ID folder. Some older mods also put `.pak`, `.ucas`, and
`.utoc` files in `romfs/Carrot4/Content/Paks`. The game loads those by itself, so
delete them too when you remove the mod they came with.
To remove Tsuchi, delete its module (`subsdk9` on a Switch, `subsdk1` on a Switch 2), its supplied
`main.npdm` on a Switch, and the `exefs_patches/Tsuchi` folder. Leave other files in the game's `exefs` folder in place.

Saved content IDs and Piklopedia progress remain after removal and don't prevent
loading. Absent creature entries stay hidden, and added Pikmin use their saved donors.
A saved destination in an added map, or a saved placement that needs the mod's
class, still needs that mod. Reinstall Tsuchi and the mod to load that destination.
