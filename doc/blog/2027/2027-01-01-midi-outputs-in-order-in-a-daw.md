<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->
# MIDI outputs in order in a DAW

## Motivation

- A DAW lists the MIDI outputs of a VST3 as inputs of its tracks. As long as no
  editor names them, they carry default names, and a list sorted by name put
  "Port 10" in front of "Port 2"

## Strategy

- Take the names from `aud_audio_plugin`, as before, and add nothing of its own
- Check at the event buses what a host reads, for the first and the last output
- Let the trial plugin use the same names, so that a look in a DAW shows what a
  real plugin shows

## The check of the names

- `host.js --ports` expects "MIDI Out", then "Port 01" to "Port 64". Until now
  it looked at the first default name only
- The check prints the names it found

## The trial plugin

- Its outputs are "Port 01" to "Port 64", and "Track 01" to "Track 64" after
  "Rename outputs"
- The line per second in its log and the README use the new names

## Dependency updates

- `aud_audio_plugin` gives the number in a default name as many digits as the
  number of outputs has, at least two
- It writes an output with its default name as an empty text into the state. A
  project then shows the default of the plugin that loads it

## Result

- On Windows all 79 native tests and the 29 checks of `host.js --ports` pass
- The bus check passes on the four variants of the trial plugin

## Open Points

- Nobody has looked at the new names in a DAW yet
- The checks have not run on a Mac
