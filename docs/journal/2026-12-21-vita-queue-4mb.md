# Vita section 68: 4 MB render queue

No visible change: queue capacity only; command order, visuals, draw
distance and lighting are unchanged.

The section 67 real-hardware city log (500 MHz) reached a median
21.6 FPS with draw 30.8 ms after GPU skinning. Its fine measurement
still showed the 1 MB command queue forcing a drain/reset Flush about
0.42 times per frame, costing a median about 1.1 ms/frame of
main-thread wait, while publishing a median about 427 KB of commands
per frame and leaving the graphics thread only about 27% busy.
Finish does not reset the queue, so it accumulates across frames
until it fills.

Section 68 raises the Vita queue allocation from 1 MB to 4 MB. The
section 64 end guard, grow and clamp logic is unchanged. The extra
3 MB is plain heap. The log summary names build 68 and the existing
`rqbatch` line reports `queueCap=4194304`; success on the same city
route is a lower `rqflush n` and wait in `perf2`, with FPS/draw equal
or better and no visual change.

Lighting was checked separately and deliberately not changed in this
build: the player's saved Brightness is already 384, the maximum,
but the PC gamma ramp is not applied by the Vita direct swap (no
blit pass), and the PostFX colour-filter consumers remain off on
Vita. Dark areas are therefore not a low brightness setting; fixing
gamma/colour filtering is a separate visual change, not mixed into
this performance step.
