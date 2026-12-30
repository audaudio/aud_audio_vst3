<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# The port checks run on a Mac

## Motivation

- Version 1.2.0 gave the plugin MIDI outputs and a second input, proven with a
  test editor on Windows only. The code of the editor on a Mac had never been
  compiled with it
- What a DAW user hears depends on both platforms doing the same

## Strategy

- The checks are written once; the Mac host adds its window and its run loop
- Where the platforms differ on purpose, the host says so to the checks
- What the round found is repaired in shared code, not once per platform

## The checks on a Mac

- `node scripts/host.js --ports` builds the plugin of `test/host/ports` with its
  editor as an app and runs the 26 checks in `aud_vst3_host.mm`
- An editor on a Mac lives on for ten seconds without a view, and so do the
  notes it holds; on Windows both end with the view.
  `PortPlatform::editorStaysMs` tells the check of the held notes. An editor
  that shall be silent at once ends its notes when it gets `hide`
- `--block n` takes the frames of a block, `--busy` keeps the UI thread at work
  four fifths of the time
- `host.js --graph` still expected exactly version 4 of the shell protocol; it
  takes every version from 4 on, which brought the graph

## The way of the second input

From a note at the second input to the answer of the editor at an output, 200
notes each:

| Block | UI thread | Middle | Longest |
| --- | --- | --- | --- |
| 128 | free | 65 frames | 128 frames (2.7 ms) |
| 512 | free | 256 frames | 512 frames (10.7 ms) |
| 128 | busy | 208 frames | 512 frames (10.7 ms) |
| 512 | busy | 257 frames | 608 frames (12.7 ms) |

- The messages pass the UI thread of the DAW, which costs what that thread is
  kept and no more

## The log

- An editor that sent more than there is room for filled the log with a line
  for every refused message, 11,810 in one run of the checks
- `Plugin::editorMidi` writes the line now, for both platforms and once a second
  at most; for an editor of version 5 the session writes it with the counts
- A check counts the lines

## Open Points

- The change of the log touches a call in `aud_vst3_editor_win.cpp`, which is not
  compiled on Windows yet
- What Cubase and REAPER show of the names and the second input is looked at by
  hand
