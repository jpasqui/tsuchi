# Game builds

One module runs on every build of the game it has a profile for. `game/table.yaml` holds the names
and 1.1.1's values, and each file in `game/builds/` holds another build's values.
[game/builds/README.md](../../game/builds/README.md) describes the format.

## Why a build states everything

An address carried over from another build unnoticed is the most dangerous mistake here, because
it can look right and still corrupt memory. So a build file gives a value or `absent` for every
entry, and the generator refuses one that leaves anything out.

Only entries under `fixed` carry over. They are generic engine containers and numbers the
framework owns. Never put a gameplay layout there: any game update can move one.

Lists keep their length and order in every build. Named hooks are part of the API, and the
generated tables share their indices. A site or class a build lacks keeps its place as a gap.

## What family detection can't see

`game/families.yaml` turns off the API families whose files use an `absent` entry. The check is
per file and doesn't follow calls, since following them would turn off almost everything. A
working file can therefore still call a helper whose family is off.

`mod_start` covers the worst case, where the status says `running` but no mod ever starts. Add to
it when the start of mods comes to depend on a helper in a family's file.

## Porting takes more than new numbers

Some code depends on how the compiler built a function, which a new address doesn't show. For each
new build, check:

- which registers hold the particle values ([presenter_effects.cpp](../../framework/game/presenter_effects.cpp));
- that the flags `cursor_unchanged` reads come from the comparison it expects, and whether the
  saved return address can be compared
  ([presenter_markers.cpp](../../framework/game/presenter_markers.cpp));
- that `kSameFunction` still pairs each marker's projection with its placement. It is one C++
  constant for every build;
- what each call site passes to a hooked function, not only that the function starts the same way.
  The placement builder starts alike in 1.1.1 and 2.0.0, but 2.0.0's callers drop the world and
  pass the lists in its place, as do the Switch 2 builds' (seen in each build's code).
  `placement_build_lists` says which argument holds them. Read wrongly, every map's
  `placement_changes` came to nothing on 2.0.0;
- the registers at the `package_store_entry` route, described next.

**Replaced packages.** Mount order alone doesn't replace a package. The engine reads its bytes from
the highest container but keeps the first metadata it registered. The `package_store_entry` route
updates the metadata during Tsuchi's own mounts, under the engine's lock. If a port gets this
wrong, new bytes can be read with old metadata.

## The patch and the module

The patch reads the module's status block before it jumps into the module. It relies on more than
the fields that the static asserts cover: native routes also read `size`, `state` and
`native_jump`, and expect `state` to be 1. See [stubs.py](../../tools/gen/stubs.py) and
[scatter.py](../../tools/gen/scatter.py).

If one of those fields changes incompatibly, change the status magic. `Status.version` doesn't
help, because the patch never reads it. Neither does the patch hash: an old patch jumps before
anything compares hashes.

Build identity is hashed with the patch already applied, so an identity span can't overlap a
patched word.

## The patch's space

The patch is one block in the spare space after the code when it fits and every site can reach it.
Otherwise it goes in pieces, using the space after the code first and then the build's
`patch_space`.

A piece between functions must be zero or `nop` padding that nothing refers to. It must follow an
instruction that ends control flow, end on a 16-byte boundary and lie outside every unwind range.
[patch_space.py](../../tools/patch_space.py) checks all of this.

`check --write` approves one exact combination of patch, build ID, identity spans and code size.
Run it again when any of them changes. A pass can't rule out computed jumps or a game that checks
its own code, so the patch still has to run in the game.

Don't move the patch into the module's memory. The patched game has to run without Tsuchi.

## Who writes the patch

A patch file is one way the block gets into the game's code. The module is the other: with code
access, a module that finds the game's code unpatched writes the same words itself as it starts
(`apply_own_patch`, from the table by [own_patch.py](../../tools/own_patch.py)). It writes only
when every word it would replace is the unpatched game's, and logs the first that is not.

It exists for [self-update](self-update.md): an emulator applies `.pchtxt` and `.ips` files from a
mod folder only, so a module loaded from the SD card's folder gets none.

A patch file still wins. The module sees its own patch and writes nothing. If the file is another
release's, the module finds a patch it doesn't know and keeps its code sites off, with a line in
the log. That is why an emulator's folder in a release holds each patch file's name with no
records in it: unpacked over an older release, it replaces the file the emulator would apply.

Consoles keep their `.ips` files. The module without code access can't write code, and the
module's own patch has only run in emulators.
