<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# An editor tries something, and the project stays

## Motivation

- An editor may need a node for itself, e.g. to record or to let the user hear a
  sample. The DAW took each of them for a change: it offered to save the
  project, although nothing in it had changed

## Strategy

- `aud_audio_plugin` 1.3 tells temporary nodes from others. The shell passes on
  to the DAW only what concerns the project

## Implementation

- After an edit of temporary nodes the shell looks for another latency and tells
  the DAW, which has to compensate for it as long as they are there. It does not
  call `setDirty`
- Both ways to the UI thread share one helper, which joins the edits until the
  thread gets to them
- The nodes go when `disconnectEditor` ends the session: on Windows with the
  view, on macOS with the editor process or the instance

## Result

- The editor of the test host adds a temporary node at the end. The DAW hears of
  no change, and the state has every node but this one

## Open Points

- The Windows shell uses the same code, but was not built
