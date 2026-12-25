# Live Guitar Host: finite-output validation
Base: f36ab96f3712bfef414289f5469f30eb8f53e3b9 (v0.6.1). Windows x64, MSVC 19.44, Release on x570. Local candidate, not a release.

Only sample classification after each active plug-in changed: four IEEE binary32 exponents per SSE2 operation, scalar bit test for tails/non-SSE2. No audio transforms, extra blocks, history or RT allocations. Invalid samples still reject the render. Invalid-heavy buffers may scan farther than the old early-out; meter and switch logic are unchanged.

## Offline callback benchmark
Run the built Live Guitar Host executable with --offline-render-benchmark and one absolute output CSV path. This diagnostic uses internal stereo passthrough processors, mono synthesized input, two output buffers, no real devices; it checks the complete output block. 48 kHz/128 frames. For baseline build the identical harness with the previous scalar isfinite loop in Engine.cpp. Six A/B pairs alternating order; each process runs a warmup and reports the median of nine 4096-callback timing windows, not individual callback P99. Rows below show median of six process medians in microseconds.

|Stages|Per-effect meters|Before|After|
|---:|:---|---:|---:|
|0|off|2.49|2.15|
|0|on|2.66|2.29|
|1|off|3.56|2.30|
|1|on|3.72|2.71|
|8|off|9.31|3.06|
|8|on|10.22|4.35|

Other development on the same PC, and unpinned process/core clocks, affect absolute timing (zero-stage control also varies). The 1-stage metered result initially varied in direction, but improved in all six paired reruns. This is not a real plug-in timing, device round trip, underrun test or new minimum buffer size. At eight stages the absolute difference is about 6 microseconds vs. a 2667 microsecond block budget. No physical devices opened.

CTest filter: ^(realtime_switch|capture_interleaved_stride|finite_equivalence|engine_smoke)$, 4/4 passed. Infinity/NaN on the last sample of each stereo output in an active 37-frame callback silences the full block; the following valid callback recovers. Classifier covers every position, four alignments, 0..511 sample edge lengths, subnormal, +/-max finite, signed zeros, NaN payloads and infinities. Run livehost_finite_bench --timing for isolated validation throughput. The user GUI and device-stream integration were not run.