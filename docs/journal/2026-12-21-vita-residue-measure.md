# Vita section 69: residue measurement

Measurement only, no visual or gameplay change. The section 68 city
log held at a median 21.8 FPS / 31.1 ms draw, with the queue flush
down as expected, so the next step is naming the residue and the
scene sub-parts before attacking anything else.

A new `perf3` line after each beat reports raw main-thread segments
in ms/frame: sky, opaque, water, shadow, grass, transparent,
particle, HUD, residue head (audio service + lights), residue tail
(menu/fade/2d-after-fade/credits) and end-of-frame wait, plus
graphics-thread shader compile/link and texture-upload time with
per-beat counts. The segments overlap the section 66 splits by
design (scene/fx2d/residue), so they are read against perf2, not
summed with it.
