#!/usr/bin/env python3
"""
Rescan / hot-reload tests for the OBS Megaslide sequencer.

Each test builds a throwaway fixture tree, advances the sequencer, mutates the
tree (add/remove a file), rescans carrying state forward, and asserts the
cursor/bag behaved: unchanged dirs keep their place, a changed dir re-anchors by
NAME (never resets the whole show), new files slot into the rotation, and the
current entry vanishing continues gracefully from where it would sort.

Run:  python3 test_rescan.py
"""
import os
import random
import shutil
import tempfile

import sequencer as S


def touch(path):
    open(path, "w").close()


def make_fixture():
    root = tempfile.mkdtemp(prefix="megaslide_", dir=os.environ.get("SCRATCH", None))
    return root


def mkdir_with(root, dirname, files):
    d = os.path.join(root, dirname)
    os.makedirs(d, exist_ok=True)
    for f in files:
        touch(os.path.join(d, f))
    return d


def node_for(registry, path):
    return registry[os.path.realpath(path)]


def nexts(node, k):
    """k consecutive produced basenames from a node (advances it)."""
    out = []
    for _ in range(k):
        slide = node.next_slide()
        out.append(os.path.basename(slide[0]) if slide else None)
    return out


PASS, FAIL = 0, 0


def check(label, cond):
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  ok   {label}")
    else:
        FAIL += 1
        print(f"  FAIL {label}")


# --------------------------------------------------------------------------
def test_cycle_add_preserves_position():
    print("cycle: adding an earlier-sorting file keeps the cursor in place")
    root = make_fixture()
    d = mkdir_with(root, "10_events_cycle", ["a.png", "b.png", "c.png", "d.png"])
    w = []
    _, reg = S.build(root, w)
    ev = node_for(reg, d)
    shown = nexts(ev, 2)                         # a, b -> cursor now at c
    check("showed a, b", shown == ["a.png", "b.png"])

    touch(os.path.join(d, "a2.png"))            # inserts between a and b in sort order
    _, reg2 = S.rescan(root, reg, w)
    ev2 = node_for(reg2, d)
    check("next is still c (not reset, not re-showing a2 yet)", nexts(ev2, 1) == ["c.png"])
    check("a2 shows later in the same cycle", "a2.png" in nexts(ev2, 4))
    shutil.rmtree(root)


def test_cycle_delete_current_continues():
    print("cycle: deleting the next-up entry resumes from where it would sort")
    root = make_fixture()
    d = mkdir_with(root, "10_events_cycle", ["a.png", "b.png", "c.png", "d.png"])
    w = []
    _, reg = S.build(root, w)
    ev = node_for(reg, d)
    check("showed a, b", nexts(ev, 2) == ["a.png", "b.png"])      # cursor at c

    os.remove(os.path.join(d, "c.png"))         # delete the very next entry
    _, reg2 = S.rescan(root, reg, w)
    ev2 = node_for(reg2, d)
    check("next is d (continues past the hole, no reset to a)", nexts(ev2, 1) == ["d.png"])
    shutil.rmtree(root)


def test_pick_keeps_shown_and_folds_in_new():
    print("pick: already-shown stay shown; a new file joins the current round")
    root = make_fixture()
    d = mkdir_with(root, "20_drinks_pick", ["p.png", "q.png", "r.png"])
    w = []
    random.seed(0)
    _, reg = S.build(root, w)
    dr = node_for(reg, d)
    drawn = nexts(dr, 2)                         # 2 of the 3 drawn this round
    check("drew 2 distinct", len(set(drawn)) == 2)
    undrawn = ({"p.png", "q.png", "r.png"} - set(drawn)).pop()

    touch(os.path.join(d, "s.png"))             # brand-new drink
    _, reg2 = S.rescan(root, reg, w)
    dr2 = node_for(reg2, d)
    check("new 's.png' is pending this round", "s.png" in dr2.bag)
    check("the undrawn original is still pending", undrawn in dr2.bag)
    check("already-shown are NOT pending again", set(drawn).isdisjoint(set(dr2.bag)))
    rest = nexts(dr2, 2)                         # finish the round
    check("round completes with exactly {undrawn, s}", set(rest) == {undrawn, "s.png"})
    shutil.rmtree(root)


def test_sibling_untouched():
    print("a change in one dir leaves an untouched sibling's cursor alone")
    root = make_fixture()
    ev = mkdir_with(root, "10_events_cycle", ["a.png", "b.png", "c.png"])
    st = mkdir_with(root, "30_static_cycle", ["s1.png", "s2.png", "s3.png"])
    w = []
    _, reg = S.build(root, w)
    stn = node_for(reg, st)
    check("static shows s1, s2", nexts(stn, 2) == ["s1.png", "s2.png"])   # cursor at s3

    touch(os.path.join(ev, "z.png"))            # mutate the OTHER dir
    _, reg2 = S.rescan(root, reg, w)
    stn2 = node_for(reg2, st)
    check("static still resumes at s3 (untouched)", nexts(stn2, 1) == ["s3.png"])
    shutil.rmtree(root)


def test_content_change_signals_reload():
    print("content change (same name, new bytes) -> reload signal, cursor unmoved")
    root = make_fixture()
    d = mkdir_with(root, "10_events_cycle", ["a.png", "b.png", "c.png"])
    w = []
    _, reg = S.build(root, w)
    ev = node_for(reg, d)
    check("showed a", nexts(ev, 1) == ["a.png"])          # cursor at b

    with open(os.path.join(d, "b.png"), "w") as f:        # rewrite b with new (bigger) content
        f.write("NEW CONTENT, different size")
    w2 = []
    _, reg2 = S.rescan(root, reg, w2)
    check("reload signalled for b", any("reload" in m and "b.png" in m for m in w2))
    check("no false reload for a or c", not any(("a.png" in m or "c.png" in m) and "reload" in m for m in w2))
    ev2 = node_for(reg2, d)
    check("cursor unmoved: next is still b", nexts(ev2, 1) == ["b.png"])
    shutil.rmtree(root)


if __name__ == "__main__":
    for t in (
        test_cycle_add_preserves_position,
        test_cycle_delete_current_continues,
        test_pick_keeps_shown_and_folds_in_new,
        test_sibling_untouched,
        test_content_change_signals_reload,
    ):
        t()
    print(f"\n{PASS} passed, {FAIL} failed")
    raise SystemExit(1 if FAIL else 0)
