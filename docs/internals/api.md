# API design

`schema/` is the source for the headers, script bindings and reference pages. Change it or a
generator in `tools/gen/`, never a generated file.

## Compiled mods depend on order

Compiled mods call functions by their position, not their name. `schema/abi.lock` records those
positions, so a function that moves makes an existing mod **call the wrong one**.

> **Don't run `tools/lock.py` to add to the API while `abi.lock` says `released: false`.** The tool
> rebuilds the file with the services in name order. They're no longer in that order, so existing
> ones would move. Some generator errors still tell you to run it. Instead, add new services and
> members to the end of their lists by hand.

Compiled mods made for API version 0 still pass the version check, so it won't catch a moved
function. `tests/test_academy_abi.py` and `tests/test_proof_abi.py` do.

Structs and events never grow. To return more information, add a function or event with its own
struct.

## What to add

- **Use reflection or hooks when they're enough.** Add a typed call for native code they can't
  reach, for state checks or cleanup a mod shouldn't have to do, or when the game has no event for
  something. Where possible, extend something general instead of adding a special case.
- **Include both halves:** create and destroy, read and set, hold and release.
- **Choose a service's layer by what it offers mods,** not by how it works inside. Game services can
  depend on Engine services, but not the other way around. The generator doesn't check this.

## Names

- Name a service for what it acts on.
- Name a read with a noun, and its write `set_` plus the same noun. Don't start new reads with
  `get_`. A few older ones do.
- Name a hold `hold_x` and its release `release_x`. `x` reads the value.
- Use `override` and `restore` when a mod temporarily replaces something.
- Keep a service's brief description to 200 characters or fewer.

## IDs

A set is **open** when mods can add to it or the game can use values Tsuchi has no name for.
Otherwise, it's **closed**. Opening a set changes its values from numbers to text, and closing one
breaks mods that added to it. Choose carefully before release.

Never hide an unknown value from the game or group it with others. Mods need to tell unknown values
apart.

- A function that takes an open ID must be able to fail with `invalid` for text that isn't an ID,
  and `not_found` for an ID that names nothing.
- In an open set with numbers, an unknown value is returned as `#` and its number. A mod can pass it
  back.
- In a closed set, scripts get `#` and the number, and C gets the number. Neither can be passed
  back.
- Use `other` only for categories Tsuchi defines, never for the game's unknown values.

The [public guide](../../site/src/content/docs/develop/ids-and-kinds.md) explains IDs for mod
authors.
