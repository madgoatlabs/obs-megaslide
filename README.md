# OBS Megaslide

A directory-driven slideshow source for [OBS Studio](https://obsproject.com/) that
gives you fine-grained control over playback order and remote management, instead of
one flat shuffled list.

> **Status: provided as-is, not actively maintained.** It was built for my own use
> and shared in case it is useful. It works, but I may not respond to issues or
> review pull requests. Forks are welcome, and anyone wanting to carry it further
> (including Windows/Linux testing) is encouraged to fork.

OBS's built-in slideshow source plays a single flat list of files, and in random
mode gives no control over ordering. It also doesn't re-read the folder while
running: when you add, remove, or change files on disk, nothing updates until the
source is manually refreshed (in practice, reopening its properties and re-adding
the folder). Megaslide takes a directory tree instead. Each folder's *name*
decides how its contents are played, and it re-scans that tree continuously while
running, so changes on disk show up on their own within a few seconds.

That makes it a good fit for long-running, remotely managed displays such as
digital signage, in-venue ad screens, and lobby loops, where you change what's
showing by dropping files into a synced folder with no one on site to touch OBS.

## Features

- **Manage it remotely.** It re-reads the folder while running, so you change what's
  on screen by dropping, removing, or replacing images in a synced folder (Dropbox,
  a file share, `scp`) — the display updates within seconds, with no blank frames,
  without losing its place, and with nobody on site touching OBS.
- Order comes from the folder layout, so there is no file list to maintain.
- Per-folder playback modes: step through in order, pick at random without
  repeats, or spend one turn showing a whole folder.
- Nested folders, each keeping its own independent position.
- Cut, fade, swipe, and slide transitions. Tick several and it rotates through
  them, one per slide.
- Preserves aspect. Images smaller than the frame are shown at native size by
  default, or optionally enlarged to fit.

## How the folder tree works

Point the source at a root folder. Megaslide walks it one entry at a time. Each
*directory* name may end in a mode suffix that sets how that directory is played.
Folders can nest arbitrarily deep, and every level follows the same rules, each
keeping its own position.

| Suffix | Behavior |
| --- | --- |
| `_cycle` (or no suffix) | Step through the entries in order, one per turn. The position is kept across passes, so each visit advances by one. |
| `_pick` | Pick a random entry each turn, never repeating until every entry has been shown, then reshuffle. |
| `_slide`, `_slides`, `_slideshow` | On its turn, play the whole directory in order (one entry after another) before control returns to the parent. |

Other rules:

- The default is `_cycle`. The root folder itself may carry a suffix too.
- A directory at any level named `ARCHIVE` or `_ARCHIVE` (any case) is skipped
  entirely. It is a good place to park images you want to keep but not show.
- Entries are sorted numerically and case-insensitively, so `2` sorts before
  `10`. Zero-padding (`000_`, `010_`) also works and reads well.
- Images are loaded by OBS's own image source, so the supported formats are
  exactly the ones it supports: `.png .jpg .jpeg .gif .bmp .tga .psd .jxr .webp`.
  Everything else is ignored: other file types, dotfiles, and OS clutter such as
  `.DS_Store` or `Thumbs.db`.
- When a directory's turn lands on a subdirectory, that subdirectory contributes
  according to its own mode. A `_cycle` or `_pick` child yields a single image
  (advancing its own position), and a `_slide` child plays in full.

### Links

A symbolic link to a directory is a second place the same content appears in the
show. The link and its target share one image sequencer, so the same bag or
cursor advances no matter which spot is playing. This is a simple way to weave a
folder in more often, and a change to the real folder shows up at every linked
spot. The link's own name sets where it falls in the order; its mode suffix is
cosmetic, since the target's mode is what runs. Make the link with a symlink
(`ln -s target link`) or, on macOS, a Finder alias (File > Make Alias). Both are
resolved.

### Example

```
ads/                          root: play its entries top to bottom, one per pass
  000_general_pick/           pick one at random each pass, no repeats
    foo.png
    bar.png
    zed.png
  010_events_cycle/           step through in order, one per pass
    event_a.png
    event_b.png
    weekly/                   a plain subfolder (_cycle): one of these per visit
      mon.png
      tue.png
  020_drinks_pick/            pick one drink each pass
    gin.png
    rye.png
    _ARCHIVE/                 kept on disk, never shown
      retired.png
  055_logo.png                images in the root are fine, shown on their turn
  070_drinks_pick -> 020_drinks_pick    same drinks, woven in at a second spot
  090_scores_slide/           on its turn, play ALL of these back to back
    page1.png
    page2.png
    page3.png
```

## Building

macOS, with CMake 3.28+ and Xcode 16 or newer:

```sh
cmake --preset macos
cmake --build --preset macos
```

The first configure downloads the OBS sources and prebuilt dependencies pinned in
`buildspec.json`. The default pins **OBS 31.1.1** on purpose: a plugin loads in the
OBS version it was built against and every later one, so building against 31.x keeps
it compatible with OBS 31, 32, and 33+. (OBS 32 added a Swift Metal renderer that is
awkward to build on hosted CI runners; 31.x avoids it with no loss to this plugin.)
To target a different release, copy the `obs-studio`, `prebuilt`, and `qt6` versions
and hashes from that release into this file. Note that newer OBS releases may
require a newer Xcode to build.

Seed a build number before the first local build by creating
`cmake/.CMakeBuildNumber` containing a single number (for example `0`). CMake
reads and increments it on each configure; CI builds set it automatically.

## Installing

```sh
./scripts/install-macos.sh
```

This copies the built `obs-megaslide.plugin` into
`~/Library/Application Support/obs-studio/plugins/`, then ad-hoc signs it in
place. The re-sign matters if your source tree lives in a cloud-synced folder such
as Dropbox or iCloud, which can strip the signature during the copy and leave OBS
refusing to load the plugin. Fully quit and relaunch OBS afterward, since plugins
load only at startup.

## Installing a released build

**The recommended way to install is to build it yourself** (see [Building](#building)).
It's a two-command CMake build, you get a binary matched to your own setup, and you
skip the hassle below.

Prebuilt packages are on the [Releases](https://github.com/madgoatlabs/obs-megaslide/releases)
page for convenience, but they are **unsigned** (no Apple Developer ID, no code-signing
certificate), so macOS and Windows will treat them as suspicious and make you jump
through a hoop to allow them. That is expected for an unsigned open-source plugin; the
source being public is what you verify instead of a signature. If you go this route:

- **macOS** (`.pkg`): double-clicking is blocked as "unidentified developer." Allow it
  with right-click (Control-click) → **Open** → confirm **Open**, or from a terminal:
  `xattr -dr com.apple.quarantine <file>.pkg && sudo installer -pkg <file>.pkg -target /`
- **Windows** (`.zip`): SmartScreen may warn; extract it into your OBS plugins folder.
- **Linux** (`.deb`): `sudo dpkg -i <file>.deb`.

Either way, fully quit and relaunch OBS afterward. Really, though: build it yourself.

## Using it in OBS

Add a source, choose Megaslide, and set:

- Image root folder: the top of your tree.
- Enlarge small images to fit: off by default. An image smaller than the frame is
  shown at native size and centered, and a larger one is scaled down to fit. Turn
  it on to scale small images up as well. Aspect is always preserved and the image
  is letterboxed with transparency. For stretching or cropping, use OBS's normal
  source transform (right-click the source, Transform).
- Visibility Behavior: what happens when the source is not on screen. Keep
  playing, pause and resume where it left off, or stop and restart from the top
  next time it is shown.
- Time per image and Transition speed, in milliseconds.
- Transition: tick Cut, Fade, Swipe, and/or Slide. With more than one ticked it
  rotates through them; with none ticked it falls back to Cut.

## Requirements

- OBS Studio 31 or newer (the released build targets OBS 31.x and loads in later
  versions).
- The build instructions above are for macOS. The code is cross-platform and
  Windows/Linux builds use the same CMake presets, but those are currently
  untested.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).
