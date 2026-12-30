# Changelog

All notable user-facing changes are documented here. Releases follow Semantic
Versioning and are tagged as `vMAJOR.MINOR.PATCH`.

## [Unreleased]

- Fixed the source-build launcher failing to start on macOS when run without
  arguments.
- Fixed a freeze on macOS when switching audio devices while running.
- Fixed Rubber Band Live blocks that came up a sample short after pitch changes,
  and a dropped first block when a voice started near four times the sung pitch.
- Added a Clock control that sends MIDI clock to connected MIDI devices
  (120 BPM by default).
- Added a MIDI pitch source that turns a monophonic synth into a polyphonic one:
  the pitch comes from its notes instead of detection, and its own note passes
  straight through.
- Added Quantize, which holds notes played just before a clock grid line until it.
- Added an input channel choice for devices with more than one input: a single
  input, or a pair mixed together. The choice is remembered per device.
- Added a compact control layout (toggle with Right Shift+C) and
  typing values directly into any numeric control.
- Added an expandable device list to the Clock control for choosing which MIDI
  outputs receive the clock, with Start/Stop for each device.
- Added live reload to the development server: saved interface changes appear in
  the open page without a rebuild.

## [0.1.0] - 2026-07-26

- Added the native C++ harmonizer with Rubber Band Live 512.
- Added MIDI and computer-keyboard harmony control.
- Added persistent browser controls, pitch diagnostics, freeze layers, glide,
  chorus, and reverb.
- Added the static browser edition.
- Added automated native tests and cross-platform release packaging.
