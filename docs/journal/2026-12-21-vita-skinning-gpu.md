# Vita section 67: GPU skinning for 32-bone characters

No visible change: same rendering, characters deform on the GPU
instead of the CPU.

Section 66 fine measurement on real hardware showed skin cpblend
at 4-11 ms/frame on the main thread with the gfx thread 12-23%
busy. Characters have 32 bones but RQMaxBones was 26
((128-48)/3 uniform reserve), so every ped fell back to CPU
blending. On Vita the reserve is now 32 vectors (Android's
budget), RQMaxBones=32. The worst common skin shader fits exactly
in the remaining 32 vectors; BuildVertexSource caps directional
lights in skin shaders only if extra flags would exceed the
128-vector budget, avoiding link failure.
