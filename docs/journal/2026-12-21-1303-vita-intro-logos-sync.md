# 2026-12-21: Vita intro: both logos and audio/video sync hold

**Done:** the Vita movie graph (`port/vita/movie_vita.cpp`) is now a
small playlist for `movies/Logo.mpg`: orange logo, then the optional
`movies/LogoNorth.mpg` (blue Rockstar North logo, converted from the
user's full-HD pack to 640x480 MPEG-1 + MP2), then the existing
`GTAtitles.mpg` state. No new game state; skipping skips both logos
together, as when they were one file, and a missing LogoNorth is
skipped without hanging boot.

**Learned:** in the emulator the §56 log showed a full audio queue and
no underruns while the sound still stuttered and lagged the picture.
The movie clock was wall-clock only, so a lagging backend let the
decoded-but-unheard backlog grow without bound.

**Decided:** bound the lag instead of enlarging buffers. Normal
decoded-ahead is the 0.5 s audio lead; past 0.9 s the decoder/video
holds until the speakers catch up, with a 3 s timeout that disables
the hold (never hang the intro) and per-segment `sync pauses` /
`max audio lag` in the completion log so the next log proves whether
the backend really lagged.

**Next:** user test in the emulator, then on real hardware; rollback
stays §50.
