// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// What the take of test/host/input_editor.dart holds, which
// test/host/read_takes.dart reads: one after the other a note at each output of
// the plugin, then one at all of them at once, and one at its "MIDI Out". Each
// comes back as a tone at the input of the same number, the last one at the
// first input.

/// The audio inputs of the plugin, and its further MIDI outputs.
const kInputs = 16;

/// The inputs one recorder takes.
const kPerRecorder = 8;

/// The frames from the note at one output to that at the next one. The note at
/// output k begins k of them behind the first frame of the take.
const kSlotFrames = 4800;

/// How long a note is, in frames.
const kNoteFrames = 2400;

/// How long it is on its way from the output to the input, in frames: what the
/// synthesizer of aud_vst3_input_checks.cpp takes.
const kLoopFrames = 1200;

/// The frames of the take.
const kTakeFrames = (kInputs + 3) * kSlotFrames;

/// The name of the file of [input], from 1.
String fileOf(int input) => 'input_${'$input'.padLeft(2, '0')}.flac';

/// The first frame of each tone in the file of [input], from 1.
List<int> tonesOf(int input) => [
  input * kSlotFrames + kLoopFrames,
  (kInputs + 1) * kSlotFrames + kLoopFrames,
  if (input == 1) (kInputs + 2) * kSlotFrames + kLoopFrames,
];
