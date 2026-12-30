<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# MIDI outputs that the editor names

## Motivation

- A DAW records what an editor plays on a MIDI track. With one event output
  every part lands on the same track
- An editor that answers a controller surface or another track needs MIDI
  that reaches it and not the graph
- A DAW counts the buses of a plugin once, when it loads it, so they cannot
  come and go with what an editor shows

## Strategy

- A test instrument first: what DAWs do with many outputs, names and a second
  input was measured before the shell changed
- The outputs come from `midiPorts` of `plugin.json` and are there from the
  start; the editor only names them
- The second input is an auxiliary event input named by `remoteInput`
- Shell protocol version 5 of `aud_audio_plugin`
- One set of checks against the SDK's interfaces, a thin host per platform

## The test instrument

- `test/trial`: four classes in one bundle with 64 outputs and 0, 2, 16 or 64
  inputs, built by `node scripts/trial.js`
- The bus check host lists the buses, processes blocks, counts what leaves
  each output and compares the names a state brings back
- `validate.js` takes the output of 4,160 parameters

## Outputs and names

- `initialize` adds "Port 1" to "Port 64" behind "MIDI Out", auxiliary and
  active by default
- A message `portNames` of the editor sets the names; the DAW hears of a change
  once, with `kIoTitlesChanged`, and the project counts as changed
- `setState` gives the outputs the names of the state and announces them behind
  the call
- `busIndex` of an event is the output the editor named

## The second input

- Notes and pressure of its bus go to `Engine::pushRemote` with the sample
  position of their frame, not into the graph
- A second set of hidden controller parameters, which `IMidiMapping` names for
  bus 1, brings controllers, pressure and bend the same way
- An instance with outputs or a second input reports an infinite tail: the
  DAW keeps processing while its track is silent

## The checks

- `node scripts/host.js --ports` builds the plugin of `test/host/ports`, puts
  `port_editor.dart` into it and runs `aud_vst3_port_checks.cpp` in
  `aud_vst3_host_win.cpp`
- 25 checks: the buses and names, one announcement, each event at its output
  and frame, silence, the room of 64 outputs, the counts, held notes that end,
  the state, and the second input to the editor and back
- On a PC the way there and back takes 369 frames in the middle and 993 at
  most at blocks of 512, an answer 9,600 frames behind leaves at its frame

## Open Points

- The Mac host does not run the checks yet
- What Cubase and REAPER show of the names and the second input is looked at by
  hand
