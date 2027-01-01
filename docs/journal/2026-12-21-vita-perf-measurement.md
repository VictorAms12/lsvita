# Vita perf measurement build (section 61)

No visible change: measurement only, on the section 60 sem-intro
variant (intro disabled at boot). The log gains a summary line at
the top with the clocks as found (ARM/bus/GPU/GPU-xbar, read via
scePowerGet*ClockFrequency, never set) and every heartbeat gains
the main thread's per-frame split in ms: logic (CGame::Process
minus streaming), stream (CStreaming::Update), draw (Idle's render
portion minus render-queue wait) and wait (render-queue wait +
frame-limiter wait, reported separately too), plus the clocks
again so a clock change mid-session shows. Atomic microsecond
accumulators only; gameplay and visuals unchanged.
