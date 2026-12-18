# Free Studio Technologies headers

The three compatibility headers come from [FST 0.177.0](https://git.iem.at/zmoelnig/FST), copyright IOhannes m zmölnig, IEM, distributed under [GPL-3.0-or-later](LICENSE). [Debian upstream source archive](https://deb.debian.org/debian/pool/main/f/fst/fst_0.177.0.orig.tar.bz2), SHA-256 `580fdfb93789a3842c913ab6ec63b0539271758e1b05470a116ba36fdfd5a300`. No Steinberg VST2 SDK is included.

**Local modifications, 2026-12-18:** supply fixed writable storage where JUCE creates key/pin/speaker records on the stack or assumes base array lengths; align effect, MIDI event and time-info layouts and selected host opcode values with the Windows x64 ABI. Sources for cross-checking: [vst-rs API records](https://github.com/RustAudio/vst-rs/blob/master/src/api.rs) and [vst-rs host](https://github.com/RustAudio/vst-rs/blob/master/src/host.rs). The test DLL checks the ABI sizes and offsets used by this host.

These headers are used when building on Windows. The application uses the pre-existing JUCE VST format for processing and state; FST does not scan or load files itself.

This project uses FST in every Windows build. The combined distribution uses GPL version 3 for this component without removing the original GPL-3.0-or-later grant. See [the host's third-party notices](../../NOTICE.md) for the other components.
