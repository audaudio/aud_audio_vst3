<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Sixteen audio inputs in a DAW

## Motivation

- The shell offered a DAW one auxiliary stereo input. A plugin that records could
  take one track of the DAW at a time
- To record the microphones of an instrument, or several instruments at once, each
  of them needs an input of its own, and all of them have to begin at the same
  frame
- An editor that waits for audio has to know whether the DAW has switched its
  input on

## Strategy

- The number comes from `inputs` in `plugin.json`, 0 to 16, and the buses exist
  from the start: a DAW counts them once
- "Input 01" to "Input 16" with two digits, as a DAW may sort buses by name. The
  only input of a plugin stays "Input", so that existing projects find it
- All are auxiliary and off, as the one was. Nothing changes for a plugin that asks
  for one input or none
- What `aud_audio_plugin` offers does the work: input n is an input bus of the graph,
  and silence stands in for what is missing
- Prove it with a loop: what the plugin plays at an output comes back at an input

## The buses

- `setBusArrangements` takes up to that many inputs, each stereo
- `activateBus` keeps a bit per input, which `process` and the session of the editor
  read. It refuses a negative number itself, as the class of the SDK would read its
  list there
- `process` copies every input that is on and has two buffers. The copy is needed: a
  DAW may hand the same buffers for an input and the output
- An input is silent when it is off, when it has no buffers, or when the DAW brings
  fewer buses than there are. No block is refused for it
- The silence flags of a DAW are not read. A wrong flag would be a hole in a
  recording, and a copy costs little

## Off is silence now

- Until now the shell took the audio of its input also when the DAW had not
  switched it on. Now it does not, as the SDK says that a plugin processes activated
  buses only
- A DAW that sends audio without switching the bus on is no longer heard. The editor
  shows it: no input is on

## The checks

- `host.js --inputs` runs on macOS and Windows with the same checks. A tone of its
  own frequency goes into each input, and the graph gives each a level of its own,
  so the levels at the output tell which input came out of which bus
- An editor plays a note at each of sixteen MIDI outputs. The host sends it back as a
  tone into the input of the same number, where two recorders take all sixteen inputs
  in one take. The files are read again: each tone is in its file, from its first
  frame on, and in no other
- A project saved by version 1.5.0 with one input loads into the same plugin with
  sixteen. Restored a second time while it plays, it changes no sample

## Dependency updates

- `aud_audio_plugin` with sixteen inputs and version 7 of the shell protocol
- `aud_audio_file` is a new dev dependency: its recorder is in the test plugin, and
  its reader opens what was recorded

## Result

- All runs of the test host pass on a Mac, and the validator of the SDK with no
  input, with one and with sixteen

## Open Points

- None of it has run on Windows yet
- No DAW has shown a plugin with this version yet. A test plugin with the same buses
  was listed by Cubase with all sixteen inputs
- A DAW that offers mono inputs only is refused, as before
- A project saved with sixteen inputs plays the graph of the plugin in an older
  version with one input, and keeps its own
