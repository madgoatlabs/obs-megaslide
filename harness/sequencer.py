#!/usr/bin/env python3
"""
OBS Megaslide -- sequencer design/test harness.

This is NOT the shipping code. It's the offline oracle: it walks the overlay
directory tree and prints the exact slide order the real (C++) source will
produce, so we can lock the semantics before any C++ exists. The same expected
sequences this emits become the test fixtures the plugin is diffed against.

Directory conventions (the tree IS the config):
  <name>_cycle      march through entries in order, ONE per visit, advancing
                    a cursor that persists across passes. (also the DEFAULT
                    for any dir with no recognized mode suffix)
  <name>_pick       random bag: one per visit, no repeat until the bag is
                    exhausted, reshuffle (never repeating across the seam)
  <name>_slide      this entry's turn spends the WHOLE dir: one .next() from
  (_slides,         each direct child in order (a file -> itself; a _cycle/_pick
   _slideshow)      subdir -> its current one, advancing it; a _slide subdir ->
                    its full burst)
  ARCHIVE/_ARCHIVE  ignored entirely (case-insensitive)

Every directory owns its own cursor/bag; a parent wrapping never resets a child.
A subdir reached as an entry is resolved by ITS mode to contribute to the turn.

Usage:
  python3 sequencer.py <root_dir> [--ticks N] [--seed S]
"""
import argparse
import os
import random
import re
import sys

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tga", ".psd", ".jxr", ".webp"}
MODE_KEYWORDS = {"cycle", "pick", "slide", "slides", "slideshow"}

# OS metadata junk, silently skipped like dotfiles (compared case-insensitively).
# Dotfiles (anything starting with ".") are always skipped on top of this, which
# already covers .DS_Store, .Trashes, .Spotlight-V100, .fseventsd, .directory, etc.
JUNK_NAMES = {
    "thumbs.db", "ehthumbs.db", "ehthumbs_vista.db",   # Windows thumbnail caches
    "desktop.ini",                                      # Windows folder settings
    "$recycle.bin", "system volume information",        # Windows system dirs
    "icon\r",                                           # mac custom-folder icon
}


def is_junk(name):
    return name.startswith(".") or name.lower() in JUNK_NAMES


# When True, _pick is traversed as _cycle so the whole run is deterministic --
# used only to diff this oracle byte-for-byte against the C++ port.
DETERMINISTIC = False


def natkey(name):
    """Number-aware, case-insensitive sort key so 2 < 10."""
    parts = re.split(r"(\d+)", name.lower())
    return [int(p) if p.isdigit() else p for p in parts]


def mode_of(dirname):
    """The mode a directory name declares, defaulting to 'cycle'."""
    if "_" in dirname:
        suffix = dirname.rsplit("_", 1)[1].lower()
        if suffix in MODE_KEYWORDS:
            return "slide" if suffix in ("slides", "slideshow") else suffix
    return "cycle"


def is_archive(name):
    return name.lower() in ("archive", "_archive")


def is_image(name):
    return os.path.splitext(name)[1].lower() in IMAGE_EXTS


class Leaf:
    """A single image file. Tracks mtime+size so a rescan can tell when the
    bytes changed (same name, new content -> the plugin must reload the texture)."""

    def __init__(self, path, name):
        self.path = path
        self.name = name
        try:
            st = os.stat(path)
            self.mtime = st.st_mtime
            self.size = st.st_size
        except OSError:
            self.mtime = 0.0
            self.size = 0

    def changed_from(self, other):
        return self.mtime != other.mtime or self.size != other.size

    def next_slide(self):
        return [self.path]


class LinkRef:
    """A symlink insertion point: sorts by its OWN name but delegates to the
    shared target node, so the same content can appear at several positions in
    the pass while sharing one cursor/bag."""

    def __init__(self, name, target):
        self.name = name          # the symlink's own name -> controls sort position
        self.target = target      # the shared Directory node

    def next_slide(self):
        return self.target.next_slide()


class Directory:
    """A directory generator. next_slide() yields the images for one visit."""

    def __init__(self, path, name, mode, warnings):
        self.path = path
        self.name = name
        self.mode = mode
        self.entries = []        # built by the scanner
        self.cursor = 0          # _cycle position
        self.cursor_name = None  # what the cursor points at (for rescan re-anchoring)
        self.bag = []            # _pick remaining indices
        self.last_name = None    # _pick: last shown, to avoid repeat across the seam
        self._warnings = warnings

    # -- traversal -------------------------------------------------------
    def next_slide(self):
        if self.mode == "slide":
            return self._slide_all()
        if self.mode == "pick" and not DETERMINISTIC:
            return self._pick_one()
        return self._cycle_one()      # DETERMINISTIC degrades _pick -> _cycle for exact cross-impl diffing

    def _cycle_one(self):
        n = len(self.entries)
        if n == 0:
            return []
        tried = 0
        while tried < n:
            entry = self.entries[self.cursor]
            self.cursor_name = entry.name
            self.cursor = (self.cursor + 1) % n
            tried += 1
            out = entry.next_slide()
            if out:
                return out      # skip empty entries without burning a visit on a blank
        return []

    def _pick_one(self):
        n = len(self.entries)
        if n == 0:
            return []
        by_name = {e.name: e for e in self.entries}
        tried = 0
        while tried <= n:
            if not self.bag:
                self._refill()
            if not self.bag:
                return []
            name = self.bag.pop()
            tried += 1
            entry = by_name.get(name)       # a name can vanish between rescans
            if entry is None:
                continue
            out = entry.next_slide()
            if out:
                self.last_name = name
                return out
        return []

    def _refill(self):
        # bag holds NAMES (not indices) so it survives a rescan's re-sort
        order = [e.name for e in self.entries]
        random.shuffle(order)
        # pop() takes the last element, so keep the next draw off the last-shown
        if len(order) > 1 and order[-1] == self.last_name:
            order[-1], order[0] = order[0], order[-1]
        self.bag = order

    def _slide_all(self):
        out = []
        for entry in self.entries:
            out.extend(entry.next_slide())
        return out


def scan(path, name, registry, warnings, old_registry=None):
    """Build/return a Directory node, deduped by realpath so symlinks share state.

    A symlink to a dir resolves to the SAME node as its target -- shared cursor
    AND mode. The canonical node's mode always comes from the REAL directory's
    name, never from a symlink's, so scan order can't let a link's suffix win.

    old_registry (realpath -> old Directory) carries cursor/bag state across a
    rescan: unchanged dirs keep their cursor verbatim; a dir whose entry SET
    changed re-anchors by name (never resets the whole show).
    """
    real = os.path.realpath(path)
    is_link = os.path.islink(path)

    if real in registry:
        node = registry[real]
        if is_link and mode_of(name) != node.mode:
            warnings.append(
                f"symlink '{name}' ignores its _{mode_of(name)} suffix; shares target "
                f"'{node.name}' as _{node.mode} (same cursor)"
            )
        return node

    real_name = os.path.basename(real) or name
    node = Directory(real, real_name, mode_of(real_name), warnings)
    registry[real] = node
    if is_link and mode_of(name) != node.mode:
        warnings.append(
            f"symlink '{name}' ignores its _{mode_of(name)} suffix; shares target "
            f"'{node.name}' as _{node.mode} (same cursor)"
        )

    try:
        raw = os.listdir(real)
    except OSError as exc:
        warnings.append(f"cannot read {real}: {exc}")
        return node

    entries = []
    for child in raw:
        if is_junk(child):
            continue                                    # dotfiles + Windows/mac OS cruft
        full = os.path.join(real, child)
        if os.path.isdir(full):
            if is_archive(child):
                continue
            child_node = scan(full, child, registry, warnings, old_registry)
            if os.path.islink(full):
                entries.append(LinkRef(child, child_node))   # sort by the link's name, share the node
            else:
                entries.append(child_node)
        elif os.path.isfile(full):
            if is_image(child):
                entries.append(Leaf(full, child))
            else:
                # non-image files are skipped silently. The ONE exception: a macOS
                # alias (small regular file) -- warn, since it's an easy-to-miss
                # portability trap pretending to be a link.
                try:
                    head = open(full, "rb").read(8)
                except OSError:
                    head = b""
                if head[:4] == b"book" or b"alis" in head:
                    warnings.append(
                        f"macOS ALIAS (not a symlink, not portable) -- convert to a real symlink: {full}"
                    )
    entries.sort(key=lambda e: natkey(e.name))
    node.entries = entries
    if old_registry and real in old_registry:
        _transfer_state(old_registry[real], node, warnings)
    return node


def _anchor_index(next_name, entries):
    """Index in the new (sorted) entries to resume a _cycle at: the old next
    entry if it survives, else where it WOULD sort (continue from there), else 0."""
    if not entries:
        return 0
    names = [e.name for e in entries]
    if next_name in names:
        return names.index(next_name)
    if next_name is None:
        return 0
    key = natkey(next_name)
    for i, nm in enumerate(names):
        if natkey(nm) >= key:
            return i
    return 0                                    # fell off the end -> wrap to the top


def _transfer_state(old, new, warnings):
    """Carry cursor/bag state from an old node to its rebuilt counterpart."""
    old_by_name = {e.name: e for e in old.entries}

    # content change (same filename, new bytes) -> reload signal, independent of
    # any re-anchoring; it must NOT move cursors (slide order is unaffected).
    for e in new.entries:
        if isinstance(e, Leaf):
            prev = old_by_name.get(e.name)
            if isinstance(prev, Leaf) and e.changed_from(prev):
                warnings.append(f"content changed, reload: {new.name}/{e.name}")

    old_names = [e.name for e in old.entries]
    new_names = [e.name for e in new.entries]
    new.last_name = old.last_name

    if old_names == new_names:
        # entry set unchanged -> keep position verbatim
        new.cursor = old.cursor % len(new.entries) if new.entries else 0
        new.cursor_name = old.cursor_name
        new.bag = [nm for nm in old.bag]
        return

    warnings.append(
        f"'{new.name}' contents changed ({len(old_names)} -> {len(new_names)}): re-anchoring in place"
    )
    if new.mode == "pick":
        oldset = set(old_names)
        fresh = [nm for nm in new_names if nm not in oldset]
        random.shuffle(fresh)
        # keep still-pending names in their order, drop the deleted, fold in the new
        new.bag = [nm for nm in old.bag if nm in set(new_names)] + fresh
    else:
        next_name = old_names[old.cursor] if old_names and old.cursor < len(old_names) else None
        new.cursor = _anchor_index(next_name, new.entries)


def build(root_path, warnings):
    """Fresh tree. Returns (root_node, registry)."""
    registry = {}
    root = scan(root_path, os.path.basename(os.path.realpath(root_path)), registry, warnings)
    return root, registry


def rescan(root_path, old_registry, warnings):
    """Rebuild the tree, carrying state from old_registry. Returns (root, registry)."""
    registry = {}
    root = scan(root_path, os.path.basename(os.path.realpath(root_path)),
                registry, warnings, old_registry=old_registry)
    return root, registry


def dry_run(root, ticks):
    slot = 0
    for tick in range(1, ticks + 1):
        images = root.next_slide()
        if not images:
            print(f"[tick {tick:>3}] (nothing to show)")
            continue
        burst = len(images) > 1
        for i, path in enumerate(images):
            slot += 1
            rel = os.path.relpath(path, root.path)
            tag = f"tick {tick:>3}"
            if burst:
                tag += f"  burst {i + 1}/{len(images)}"
            print(f"[{tag:<22}] slot {slot:>3}  {rel}")


def main():
    ap = argparse.ArgumentParser(description="OBS Megaslide sequencer dry-run.")
    ap.add_argument("root", help="overlay root directory")
    ap.add_argument("--ticks", type=int, default=30, help="how many visits to simulate")
    ap.add_argument("--seed", type=int, default=None, help="seed the _pick RNG for reproducible runs")
    ap.add_argument("--deterministic", action="store_true",
                    help="treat _pick as _cycle so the run is fully deterministic (for cross-impl diffing)")
    args = ap.parse_args()

    global DETERMINISTIC
    DETERMINISTIC = args.deterministic
    if args.seed is not None:
        random.seed(args.seed)

    root_path = os.path.abspath(os.path.expanduser(args.root))
    if not os.path.isdir(root_path):
        sys.exit(f"not a directory: {root_path}")

    warnings = []
    root, registry = build(root_path, warnings)

    print(f"root: {root_path}  (mode={root.mode})")
    print(f"top-level entries ({len(root.entries)}):")
    for e in root.entries:
        if isinstance(e, Directory):
            kind = f"dir:{e.mode}"
        elif isinstance(e, LinkRef):
            kind = f"link->{e.target.name} ({e.target.mode})"
        else:
            kind = "img"
        print(f"    {e.name:<28} [{kind}]")
    print()
    dry_run(root, args.ticks)

    if warnings:
        print("\n--- warnings ---")
        for w in warnings:
            print(f"  ! {w}")


if __name__ == "__main__":
    main()
