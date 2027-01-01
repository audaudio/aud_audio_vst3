<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# The trial of MIDI ports and audio inputs

A test instrument for a look in a DAW, and a host without a DAW that checks
it. Neither is part of the shell.

- `aud_vst3_port_trial.cpp` — the bundle `AudPortTrial.vst3` with four
  instruments: "Aud Port Trial" without an audio input, and "Aud Port Trial
  2 In", "16 In" and "64 In" with that many stereo side-chain inputs
- `aud_vst3_bus_check.cpp` — loads an instrument, lists its event buses,
  switches all on, processes blocks, sends a note to every event input and
  counts what leaves per output

```bash
node scripts/trial.js                         # builds both into build/trial
node scripts/trial.js --check --validate      # and checks every variant
node scripts/trial.js --install               # and installs the bundle
```

## What an instrument offers

- Event outputs: "MIDI Out" and "Port 01" to "Port 64", auxiliary buses that
  are active from the start
- Event inputs: "MIDI In", "Trial Remote A" (auxiliary) and "Trial Remote B"
  (main). Controllers, channel pressure and pitch bend of both remote inputs
  are mapped to hidden parameters through `IMidiMapping` and
  `IMidiMapping2`, 16 channels each
- Switches in the generic view of the host, kept in the state:
  - "Rename outputs" — "Port n" becomes "Track n"; the host is told once
  - "Note per beat" — a note per beat at every output
  - "Controllers per beat" — controller 1 and a pitch bend per beat at every
    output
  - "Infinite tail" — on by default; off, the instrument reports no tail
  - "Note every second at output" — one note a second at one output, for
    the audio inputs; 1 is "MIDI Out", 2 is "Port 01"
  - "Rename inputs" — "In n" becomes "Sample In n"
- Read-outs: "Level In n", the level of every audio input
- The log: `AudPortTrial.log` in the home folder of the user. Every question
  of the host for buses, names, mappings and the tail, every bus it switches,
  every announcement of new names and its answer; per second the calls of
  `process` and the events per bus in and out; the frames between the note
  every second and the first sound at an input

## The look in Cubase

A quarter of an hour, on Windows. Start with a new project and an instrument
track with "Aud Port Trial"; delete the log before.

| # | Question | How |
| --- | --- | --- |
| 1 | Does Cubase offer a second input of an instrument as the target of a track, "Trial Remote A" or "Trial Remote B"? | A MIDI track: is the instrument offered as its output, with which inputs? |
| 2 | Do controllers and pitch bend of that track arrive? | Move the mod wheel and the pitch bend on that track; the log says "in remote bus" |
| 3 | Do a controller and a pitch bend that leave at Port 02 and Port 40 arrive on a track? | "Controllers per beat" on; two MIDI tracks with Port 02 and Port 40 as input, record |
| 4 | Does a track find its output again after a project is saved, closed and loaded, also under a new name? | "Rename outputs" on, save, close, open |
| 5 | Does Cubase keep calling the instrument while it is silent, with the tail and without? | "Infinite tail" on and off; the log has a line a second while it is called |
| 6 | Does all of the trial of 2026-12-27 hold on Windows? | Notes at many outputs, the names in the inputs of tracks |

Then the log goes to the plan of `plugin_midi_ports` in `aud_audio_pm`.
