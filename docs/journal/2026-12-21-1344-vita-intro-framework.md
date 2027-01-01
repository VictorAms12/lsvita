# Vita intro: cut per-frame work (section 60)

No visible change intended beyond intro presentation at ~15 fps:
the §59 log (full queue, no underrun, lag within the cushion) ruled
out buffer and resampler filter for the intro buzz/stutter, leaving
per-frame main-thread work starving the emulator mixer. Present
every second decoded frame, convert BGRA straight into the locked
raster (no 1.2 MB copy), compact resampler history lazily, and cut
synced log writes during the intro (NPOT texture log cap 64 -> 4,
audio fill log every 200 -> 2000). Audio path, lead, ring, sync and
logo sequence unchanged from §59.
