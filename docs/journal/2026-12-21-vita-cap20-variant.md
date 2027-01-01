# Vita §63 cap20 test variant

Separate test variant over §63 (vertex-description no-payload, no intro):
`GTASA_VITA_CAP20` (off by default) forces gameplay's frame limit to
20 FPS in `FrameLimitInUse`, regardless of the saved menu limit. Menu and
loading are untouched because `WaitForFrameLimit` only runs in
`GS_PLAYING_GAME`. The log summary names the variant. Built with the 2021
softfp toolchain; banner4 art and param.sfo copied byte for byte from §63,
only eboot.bin changed. §63 and §50 preserved. Checked by build, zip test
and hash comparison; not yet tested on hardware.

No visible change beyond the requested 20 FPS cap itself: same §63 visuals.
