# Vita: vertex description without repeated payload (build 63)

No visible change: same draws, same GL state, same order. When the
vertex description is unchanged and only the buffer changed, the main
thread queues a bare mode-3 command instead of the ~170 B description
payload; the render thread re-points attributes from its activeDesc
mirror, which queue order guarantees is current. Real description
transitions still send the full payload.
