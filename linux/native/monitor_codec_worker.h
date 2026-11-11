#ifndef NONET_LINUX_MONITOR_CODEC_WORKER_H_
#define NONET_LINUX_MONITOR_CODEC_WORKER_H_

namespace nonet {
// Dedicated executable only, never call in the Flutter process. It owns the
// verified codec libraries, not a microphone, camera, WebRTC source or network.
// Parent ABI: Hello(1,seq1,PIDFD), Ownership(2,seq2,flock), then Data(3,seqN):
// start=1 + five bounded strings + container(0/1) + reserved budget;
// audio=2 + first epoch(u64) + rate/channels/frames(u32) + BE PCM16;
// video=3 + width/height/rotation(u32) + local epoch(u64) + canonical I420.
// Admission reply is a Data with a single 0/1 word. After a refusal only Finish
// is allowed; no previously accepted bytes are silently discarded or restarted.
// Finish(4,seqN) replies Data: failure/released/valid/normal-stop-flags(u32),
// input/audio/video frames, bytes, end_ns(u64). This reply alone never proves
// process death, inspection or playable media. The parent must also await PIDFD.
// Read-only operations: inspect=4; audio-only open/pull/seek=5/6/7,
// audio-close=8. Original AAC/VP8 pair: open=9 (same input loan), audio
// credit=10, RGBA credit=11, common seek=12, paired close=13. The helper
// inspects before opening either paired reader. Open/seek return no bytes;
// credits carry immutable file clocks and one common revision. Both original
// close results remain distinct from the parent's PIDFD drain proof.
// All integers use big endian; strings have a u32 UTF-8 byte count, never NUL.
int RunMonitorCodecWorker(int control) noexcept;
}  // namespace nonet
#endif
