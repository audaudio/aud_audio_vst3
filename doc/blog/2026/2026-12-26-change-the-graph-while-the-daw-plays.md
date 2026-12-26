<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Change the graph while the DAW plays

## Motivation

- The editor of an instance could not change its graph, only parameters and presets
- The plugin had no audio input
- What the editor played sounded at the start of the next block, whenever that was

## Strategy

- Take the graph session, the timed MIDI and the state from `aud_audio_plugin` and
  add what is particular to VST3: threads, buses, the header of the state
- Keep every project of version 1.0.0 as it was, in both directions as far as
  possible

## What is new

- The editor opens the graph of its instance with `AudShellGraph.link` once the
  welcome names version 4
- The DAW hears that its project changed, that the latency changed, and of every
  parameter it shows
- `inputs` 1 adds the auxiliary stereo bus "Input", off until the DAW switches it
  on. Its samples are copied: a DAW may hand one buffer for input and output
- Notes with a time leave the event output at their frame

## The state

- A graph that was edited is written with the header version 3, up to 64 MB. So is
  a state above 1 MB
- Everything else keeps version 2 and opens in version 1.0.0
- A state without a document brings the graph of the bundle back

## Proof

- `node scripts/host.js --graph`: an editor process builds a voice, then changes the
  graph 200 times while blocks of 128 frames render in realtime. No block of about
  1,000 is late, the longest takes 0.05 of 2.67 ms, the first change is adopted
  after 8 ms
- Another instance renders the saved state sample for sample the same, without an
  editor
- Four timed notes arrive at their frames, those for the DAW only leave the audio
  silent
- A state and its sound, recorded with the shell code of version 1.0.0, still agree
- Steinberg's validator passes 537 tests, with and without the input, and the graph
  run passes in a RealtimeSanitizer build

## Open Points

- The Windows editor client got the same few lines and is not compiled yet
- What a DAW does is not tried: Cubase, saving, the side-chain, recording the notes
