# Vita §64 safety package

First package from the 2026-12-21 audit, over §63 (city median
19.9 FPS, draw 32.8 ms; cap20 variant 18.5 FPS, draw 30.1 ms).
All invisible: render-queue end guard (grow after flush for a
command bigger than the queue, flush before starting a command
with <4 KB left at a boundary, writes clamped at queueEnd with
counters), thread stacks (graphics 512 KB; CdStream reader, audio
feeder and watch threads 256 KB, vs the ~32 KB SDK default), and
deferred-delete quarantine (dedupe pending deletes, cancel a
pending delete if gen returns its id, clear stale bound texture).
Built with the 2021 softfp toolchain; banner4 art and param.sfo
byte for byte from §63, only eboot.bin changed. §63 and §50
preserved. Checked by build, zip test and hash comparison; not yet
tested on hardware.
