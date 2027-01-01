<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# One tone of two sources is one note on a track

## Motivation

- An editor may play one MIDI output of its plugin from several places. When two
  of them played the same key, a DAW recorded two notes over each other, and the
  first note off cut both

## Strategy

- Hand on what the editor says about who plays, and leave the rules to
  `aud_audio_plugin`
- Prove it where it counts: at the event bus a host reads

## What changed

- The welcome says `mergesSources`
- `source` of a message `midi` and the message `portRetrigger` go to the core. A
  source or a channel mask that is none is refused
- `host.js --ports` has the check `portMerge`: the test editor plays one tone
  from two sources at three outputs, half a second ahead. The first drops the second
  note on, the next strikes the tone again, the third gets the messages without
  a source

## Dependency updates

- `aud_audio_plugin` merges what several sources play at one MIDI output

## Result

- On the Mac the host counts one note on and one note off at the bus of the
  first output, at their frames, and at the second one the note off in front of
  the note on of the same frame. The check passes on Windows, too
- Reading the editor's MIDI and the check are in the parts both platforms share, so
  nothing of it is written for Windows alone

## Open Points

- How a DAW draws the notes of such an output was not looked at
