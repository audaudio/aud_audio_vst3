<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# The editor plays on when the window closes

## Motivation

- The editor of an instance ended with its view: at once on Windows, after ten
  seconds on a Mac. A plugin that makes its notes there was silent with a closed
  window, and in a project that was just opened

## Strategy

- What belonged to a view belongs to the instance: the process, the socket, the
  watch over both, and what the DAW changes. A view is a guest of it
- Only a plugin that asks for it changes: `"editorLifetime": "instance"` in
  `plugin.json`

## When it starts and ends

- With the first view, as before; from then on it stays
- With `setActive`, without a view, for an instance whose state holds a graph an
  editor made. Not with `initialize`, which a DAW calls for a scan as well. A new
  instance and a project of before start no process
- With `terminate` it ends. Switching an instance off and on leaves it alone. After a
  crash it is back within two seconds; one that ends five times in a row within ten
  seconds of its start, with no window open, waits for the next view
- A state the DAW restores meanwhile, e.g. with an undo, brings the editor a new
  welcome

## On Windows

- The window of the editor is a child of the one of the DAW and would die with it. A
  view that goes says `hide` and waits for `hidden`, 300 ms at most. Meanwhile it
  answers what Windows sends between the two windows
- An editor that does not leave is ended and started again without a view
- An editor of a protocol below 6 ends with its view, as before

## On a Mac

- One process serves all instances. The ten seconds count from the moment when no
  view is open and no instance keeps it

## Proof

- `node scripts/host.js --stays`: a project is loaded and set active, and the editor
  answers a note at the second input without a view. Ten views open and close while
  500 notes go: none is lost, none hangs, the editor is the same. It comes back
  after it ended, and nothing is left when the instance or the host ends
- `host.js`, `--graph`, `--ports` and the validator pass as before

## Open Points

- The Windows half ran on an imitation of the Windows calls on a Mac, with the same
  checks. It is not compiled for Windows
- A real editor has to leave the window itself when it hears `hide`, and to take its
  window from `place`
- An edit of a parameter still needs a view: gestures belong to it
