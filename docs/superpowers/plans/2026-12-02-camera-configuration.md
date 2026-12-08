# Camera configuration implementation plan

**Goal:** Implement the camera configuration scope approved in this conversation: pre-start configuration, VGA/QVGA DVP, fixed 1024x600 MIPI, requested FPS and measured capture FPS.

**Architecture:** Board-owned per-interface configuration is immutable while any session owns resources. Apply dimensions before FPS after sensor initialization. Buffer allocation, capture dimensions and snapshots use the same dimensions. Preserve existing default start/snapshot behavior.

**Constraints:** RGB565 only. DVP 320x240 or 640x480. MIPI 1024x600. No software installation or e2studio command-line build. Leave changes uncommitted in the user workspace on ra-dev.

**Interfaces:** Python configure(width=..., height=..., fps=..., interface=Camera.DVP) stores settings while stopped; no supplied FPS preserves sensor defaults. Expose configured/theoretical FPS separately from measured capture FPS; document final signatures. Existing start/start_dual/snapshot remain compatible.

## Tasks

- [x] Add behavioral tests for configuration validation, busy ownership, independent paths, dimensions and FPS statistics using extracted production functions.
- [x] Implement board configuration and startup application, dynamic DVP allocation/copies, matching CEU setup, fixed MIPI dimension validation. Treat unsupported OV5640 MIPI target clocks as errors rather than falling back to maximum FPS.
- [x] Implement Python configuration, dimension-aware snapshot and FPS query methods, plus API examples and board validation instructions.
- [x] Run host tests and final Makefile build; independently review changes (no actionable findings).

## Review focus

- Preview startup/cleanup and snapshot concurrency must not allow configuration or resource races.
- Invalid arguments must not partially update saved settings; retained resources block configuration.
- Snapshot sizes and ring-buffer offsets must match actual dimensions and alignment.
- Measured FPS must use completed-frame counts and elapsed time; reset/restart must not produce spikes.
- Defaults, both sensor models, dual addresses, and failure cleanup must remain compatible.

## Decisions

- Prior conversation provides design and explicit implementation approval; continue without another approval round.
- Keep work in the clean existing ra-dev workspace so changes are directly reviewable by the user.
- Existing shared_iic0 runner references an obsolete camera_board.c location and does not model current HAL. Leave it unchanged; new focused harnesses compile production functions with fake hardware backends.
- Python configure is keyword-only; omitted arguments preserve settings and fps=0 requests sensor defaults. fps(interface=Camera.DVP, measured=True, interval_ms=1000) measures completed frames over 100..10000 ms; measured=False returns the cached configuration result without SCCB races. OV7725 default theoretical FPS is unsupported until an explicit FPS is applied.
- Reused existing CEU runtime resizing in both sensor drivers; no duplicate peripheral configuration layer needed.

## Verification

- `python tests/camera_config/run.py`: passed (validation, busy resources, frame bytes, FPS application/readiness and measurement/stop/restart).
- `python ports/renesas-ra8/tests/camera_fps/run.py`: passed; the same regression against baseline failed as expected for unsupported MIPI fallback.
- `git diff --check`: passed.
- `make BOARD=CPKCOR_RA8P1 -j8`: initial full build and final incremental build passed with local installed toolchain. No software installed; hardware behavior still needs board validation.
