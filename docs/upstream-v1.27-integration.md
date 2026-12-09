# Upstream v1.27 integration

This integration brings upstream Omasnap v1.27.0 (`b894dc8`) into `niri-native`. The
previous base was `c382a92` (v1.26.3); the range holds one upstream change, #261. As
with v1.26, upstream is merged into the fork (`git merge b894dc8`), so the merge
commit's first parent is the fork.

## Ported to the fork

- **Opt-in shortcuts card and recents shelf** (#261). Both start hidden. `?` opens the
  card, and the open state is remembered across captures. Upstream shows the shelf
  with `Space`, which the fork uses for the clean focused-window capture, so the fork
  keeps the toggle on `H`, also remembered. The state markers are now
  `shortcuts-shown` and `recents-shown`; the old `*-hidden` markers are ignored, with
  no migration.

## Fork fixes in this release

- Auto scroll starts after the Auto or Continue click is released. It used to park
  its virtual pointer while the button was still down; Niri's click grab then kept
  pointer focus on Omasnap's overlay, so every injected wheel landed there, nothing
  scrolled, and the capture ended after one frame. A quick click hid the race.
- Auto scroll capture on near-identical lines (fork #6). The matcher skips the outer
  twelfth of the frame on each side, where line numbers often sit, so on lines that
  differ only there a scroll looked like no motion or matched every line height
  equally well, and the capture ended after a frame or two. When the frames differ,
  it now also looks for the one shift that reproduces the middle and the start
  margin of each line exactly (on the gray view). A strip that changes in one or two
  runs of lines, such as a scrollbar thumb, a tooltip or a blinking cursor, can
  neither pick the shift nor stand in for the page's motion, and the end margin
  never decides. The search adds about a millisecond per frame pair, off the main
  thread.
- Auto scroll no longer splices pages silently. A live recheck on near-identical
  lines found two ways a seam dropped text without any sign:
  - A tick the page missed made the next frame jump twice as far, beyond the
    matcher's reach, and the recovery accepted a loose match. Auto steps now cover
    about 30% of the region instead of 45%, so a missed tick still leaves overlap.
    Recovery, the end-of-page check and the no-motion probe now accept only close
    matches. Anything looser pauses with "lost alignment".
  - The matcher skips the outer twelfth of the frame, which also shortens how far
    it can see. On near-identical lines it read a 600 px step as a confident
    550 px one. An exact translation of the frame now overrides the sampled read
    whenever the frames differ.
  - A step past the matcher's reach can still leave an alias that stands out
    within reach, even at exactly a tick's length. Every auto step now needs a
    close match; a loose one pauses.

  Continue after a pause now scrolls the page back the notches it moved past the
  last captured frame before it starts again, and Done stitches what was verified.
  Auto captures of long pages take about half again as many frames.
- Dragging a pin out after an edit (fork #11) hands over the edited image as
  `<saved name>-edited.png`, a link in the pin's private runtime folder, instead of the
  runtime preview file. The saved original is never touched, and the file goes with
  the pin's other private files when it closes.

## Skipped, and why

- Nothing from this range. Everything in the earlier integrations' skip lists still
  applies.

## Known limitations

The v1.26 integration's known limitations still hold, except fork #6 and fork #11,
which are fixed. In addition:

- The #6 check needs exact frames. With fractional scaling, near-identical lines keep
  the old behaviour, and a scrollbar thumb at the left edge of the region is read
  about half the time.
- A still page of identical or blank lines beside a narrow pane that scrolls at the
  left edge of the region can be read as motion: those frames are the same as the #6
  page scrolling. Keep other panes out of the selection on such pages.
- Auto scroll pauses where it used to guess. Animated content that scrolls with the
  page (a GIF, a video) makes a seam match too loosely to commit, so the capture
  stops there with "lost alignment" instead of stitching on, and Continue stops
  there again. Use Done, or capture past it with manual scrolling. Fractional
  scaling may do the same on any page; no recorded set covers it.
- The 30% step fit counts the whole region. A sticky header or footer over about a
  tenth of it, or a region shorter than about three notches, leaves a missed tick
  out of the matcher's reach, which pauses the capture.
- On a page of exactly repeated lines every alias matches perfectly, so once a step
  leaves the matcher's reach no error bar can tell them apart. A missed tick there
  can still commit a wrong seam.
- If a drop target moves an edited pin's drag file away, the next drag offers the
  runtime preview file until the pin is edited again.

## Niri boundary

Unchanged from the v1.25 integration.

## Live testing

Tested on Niri with one 3440x1440 output at scale 1, recorded end to end, in two
sessions. The first ran the integration before the auto scroll fixes; the second ran
the release candidate, whose changes since the first are confined to scroll capture.

- Auto scroll of the README in a native viewer to its end, with a quick and a held
  click: 5 notches per tick, every visible line once and in order, including the
  passages the recheck had spliced. The two stitches' text columns match pixel for
  pixel; only the scrollbar differs.
- Auto scroll of 400 near-identical numbered lines with the scrollbar in the region:
  lines 1 to 400 once each, in order (fork #6).
- An animated block scrolling with the page: the capture paused with "lost
  alignment", Continue scrolled back five notches and paused again, and Done
  stitched only the verified frames. Scrolling past the block by hand and pressing
  Continue stopped without appending.
- A fixed 150 px header above the page: the header appears once, and below it the
  text columns match the plain README stitch.
- A page already at its end, still and with a blinking caret: End reached after two
  probes with nothing appended.
- Cancel while stitching returned to region selection.
- The shortcuts card and the recents shelf start hidden; `?` and `H` toggle them, and
  the next capture remembers the choice (#261).
- An edited pin dragged out hands over `<saved name>-edited.png` with the edit, again
  after a second edit; the saved original is unchanged, and an unedited pin hands over
  the saved file (fork #11). The drop target was a native Qt receiver; a file
  manager's import was not exercised.
- The regression list: region, smart click, Space and fullscreen capture sizes, the
  preview's keyboard behaviour, 7-second fade and `t`, editor-first and the `W` round
  trip, floating Save As, and pin drag, reveal, drag-out and edit return.

Not tested: HiDPI, fractional scaling, multiple outputs, and Open With through an
installed desktop entry.
