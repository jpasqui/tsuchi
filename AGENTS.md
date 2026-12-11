# Working on Tsuchi

Tsuchi is the modding framework and API for Pikmin 4 on Nintendo Switch. If `private/LOCAL.md`
exists, read it for this computer's setup. Start new branches from `origin/main`.

## Rules

- Mods belong in their own repositories. This one has only the mods used as examples and tests.
- Never commit game code, assets, saves, private research or local paths. Keep them in `private/`,
  which Git ignores.
- Change `schema/` or its generators, never a generated file. **Read
  [API design](docs/internals/api.md) before adding to the API: `tools/lock.py` isn't safe to use
  for that yet.**
- Put game addresses and offsets in `game/table.yaml`, and other builds' values in `game/builds/`.
- Save a number or name before the game can use it, and never give a used one to something else.
- Run `python tools/check.py` before a commit, and add new checks to it.
- A host test, an emulator run and a console run prove different things. Say which you ran.

## Read first

| Area | Read |
| --- | --- |
| Setup, checks and pull requests | [CONTRIBUTING](CONTRIBUTING.md), [CI](docs/CI.md) |
| API, schema, IDs and generators | [API design](docs/internals/api.md) |
| Game tables, ports and the patch | [Game builds](docs/internals/game-builds.md), [build files](game/builds/README.md) |
| Tsuchi updating itself, release signing | [Self-update](docs/internals/self-update.md) |
| Added areas, caves, stages and nights | [Added maps](docs/internals/added-maps.md), [Saved records](docs/internals/saved-records.md) |
| Added treasures, creatures and Pikmin | [Saved records](docs/internals/saved-records.md) |
| Starting, stopping and cleaning up mods; scripts | [Mod lifecycle](docs/internals/mod-lifecycle.md) |
| Frame rate and drawing between steps | [Frame pacing](docs/internals/frame-pacing.md) |

## Documentation

Most code changes don't need a change to the internal docs.

- `docs/internals/` is for decisions and their reasons, limits that affect several parts, and hidden
  traps. Before adding something, ask what a maintainer would get wrong without it. If the code
  answers that, leave it out.
- When something changes, rewrite or remove the old text. Don't add a dated update below it.
- Don't add lists of functions or fields, walkthroughs, test logs, status updates, plans or PR
  summaries. Track open work in GitHub issues.
- If a reason affects only one place, put it in a short comment there. Don't cite a document that
  isn't in this repository.
- `site/` is for people who make mods. Explain what they can do and what might surprise them, not
  how Tsuchi works inside.
