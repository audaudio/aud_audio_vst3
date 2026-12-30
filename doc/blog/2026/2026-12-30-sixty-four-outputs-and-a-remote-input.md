<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Sixty-four outputs and a remote input

## Motivation

- A DAW saw one MIDI output of the plugin. What an editor plays with many voices
  went into one track
- Notes and controllers of the DAW reached the graph and never the editor

## Strategy

- The outputs, their names, the room for timed messages and the second input come
  from `aud_audio_plugin`; the shell adds buses, parameters and what the DAW hears
- A plugin whose `plugin.json` asks for none of it is what it was

## The outputs

- `"midiPorts"` further event outputs behind "MIDI Out", auxiliary and active by
  default, from the start and whatever the state is: a DAW counts them once
- The editor names them. The DAW hears `kIoTitlesChanged` once per change, and
  never for the same names again. Names of a state are there when `setState`
  returns; the DAW hears of them behind the call
- Every event carries the bus it leaves at, notes and pressure as events,
  controllers, channel pressure and pitch bend as before

## The second input

- `"remoteInput"` adds it behind "MIDI In". Its notes and poly pressure come as
  events; for controllers it has up to 2,080 hidden parameters of its own, which
  `IMidiMapping` names for bus 1
- What arrives there goes to the editor with its sample position, past the UI
  thread of the DAW. With that thread busy for 10 ms at a time an answer took 17 ms
  in the middle; it takes 7 ms now

## A plugin that asks a DAW

- `node scripts/trial.js` builds "Aud Port Trial" with 64 outputs, two further
  inputs and up to 64 audio inputs, and writes down what a DAW asks and does
- `trial.js --check <bundle>` looks at the MIDI buses of any plugin

## Proof

- `node scripts/host.js --ports`: an editor names the outputs, plays them and
  answers the second input. 1,400 answers leave exactly 3,840 frames behind their
  cause, 6,400 timed controllers leave at 64 outputs, 8,192 of 8,768 find room and
  the rest is counted, and an editor that ends leaves no note open
- The way from the second input to the editor and back takes 2.6 ms in the middle
  with blocks of 128 frames, 5.5 ms with 512; single ones took up to 47 ms on a busy
  machine
- The validator passes 537 tests with the outputs and without

## Open Points

- The Windows parts are not compiled: the editor client lost code to a file both
  platforms share, and the test host has a small sibling for Windows
- No DAW has seen the shell with outputs. The trial plugin has six questions for
  one
- The way back, from the editor into the plugin, still passes the UI thread
