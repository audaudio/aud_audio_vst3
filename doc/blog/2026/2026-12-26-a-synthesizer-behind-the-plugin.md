<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# A synthesizer behind the plugin

## Motivation

- An editor can record what the host sends into a plugin. To see that in real processes
  took a DAW with a synthesizer behind it

## Implementation

- The test host has the option `--loopback`: the notes the plugin sends come back as
  tones at its input, 1,200 frames later, for the time of `--editor`
- It activates the input bus, which a DAW leaves off by default

## Result

- An editor that sent three notes and recorded them had three complete FLAC files. Each
  tone began at the frame it had to

## Open Points

- The test host of the AUv3 has no such option
