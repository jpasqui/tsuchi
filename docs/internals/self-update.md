# Self-update

A copy of Tsuchi can download a newer release and use it from the next start. The player chooses it
on the Mods page. This page has the decisions behind [updater.cpp](../../framework/game/updater.cpp)
and [update_release.py](../../tools/update_release.py).

## Where an update goes

The game can write the SD card and its save, and nothing else. A mod folder is read-only from
inside the game. Emulators load `atmosphere/contents/<program ID>/exefs` on the SD card in place of
a mod folder's `exefs`, so an update writes `main.npdm` and the module there. On a Switch running
Atmosphere that folder is where Tsuchi is installed in the first place.

The installed copy stays where it was. In an emulator there are then two copies, and the SD card's
loads. This has consequences:

- A development build copied to the mod folder doesn't load while an updated copy is on the card.
  The log's first lines say which copy is running.
- Deleting the mod folder doesn't remove Tsuchi. The player guide says to delete both.
- A release installed by hand has to take over from an older copy on the card. Each emulator
  folder has `romfs/tsuchi/release.json` with its release. A copy from the card that reads a newer
  release there deletes its own files, and the folder's copy loads on the next start. It deletes
  only files whose SHA-256 it recorded when it installed them (`tsuchi/update/state.json`).

## Who installs

Only a copy that [wrote its own patch](game-builds.md#who-writes-the-patch) installs an update.
Any other copy has a patch file, which would stay behind and be applied under the new module, so
it only tells the player that a release is out. That covers a Switch running Atmosphere and an
emulator folder that still has an old release's patch file.

Nothing is checked without the SD card, which holds when the last check was. Under the game's own
`main.npdm` the card can't be mounted, so a Switch 2 running kaiHEN never asks.

`"update_check": false` stops the check Tsuchi makes by itself, and nothing else. The row on the
Mods page still checks when the player chooses it, because that press is the player asking.

The files are written beside their places, read back, and moved in with the metadata first: the
old module runs with new metadata, and a new module might not with old. If the move stops
part-way, the folder is missing a file and the emulator loads the mod folder's copy.

## What is believed

The list of releases is only a pointer. A release counts when it has a file that is signed with
the key in [update_channel.json](../../tools/update_channel.json), names the release's own
version, and that version is newer than the running copy. The signed file gives the size and
SHA-256 of the download and of each part, so neither GitHub nor the connection has to be trusted,
and an old signed file can't bring an older release back.

The signature is ECDSA P-256, because the repository's mbedTLS has no Ed25519.

The private key is in the release workflow's `TSUCHI_UPDATE_KEY` secret and nowhere in the
repository. `update_channel.json` with no key means no build looks for updates.

## What can't change later

Every installed copy keeps the feed address, the signed file's name, format 1 and the public key
it was built with. After the first release with a key:

- Keep that address answering and keep attaching a format 1 file under that name, or older copies
  stop seeing releases. A different format needs a different file name beside it.
- A lost or replaced key ends updates for every copy that has the old one. They need a release
  installed by hand.
- A release's download keeps its name, `Tsuchi-update-<version>.bin`, next to the signed file.

## Test builds

`build_module.py --update-feed --update-key --update-root` builds a copy that trusts a test's own
server and key. Its report says so, and [package_release.py](../../tools/package_release.py)
refuses it. Never copy one into a release by hand.
