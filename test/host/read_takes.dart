// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// Reads the files test/host/input_editor.dart recorded: the tone of each output
// of the plugin is in the file of the input with the same number, at its frame,
// and in no other. Another one is in all files at the same frame, and that of
// "MIDI Out" in the file of the first input.
//
//   dart run test/host/read_takes.dart <folder>

// ignore_for_file: avoid_print

import 'dart:io';
import 'dart:typed_data';

import 'package:aud_audio_file/aud_audio_file.dart';

import 'take_plan.dart';

Future<void> main(List<String> args) async {
  var wrong = 0;
  for (var input = 1; input <= kInputs; input++) {
    final data = await AudAudioFile.read('${args.single}/${fileOf(input)}');
    final expected = [
      for (final start in tonesOf(input)) (start, start + kNoteFrames),
    ];
    final isRight =
        data.frames == kTakeFrames &&
        data.sampleRate == 48000 &&
        data.channels.length == 2 &&
        data.channels.every(
          (channel) => tonesIn(channel).toString() == '$expected',
        );
    if (isRight) continue;
    wrong++;
    print(
      '     input $input: ${data.frames} frames, '
      '${data.channels.map(tonesIn).toList()} instead of $expected',
    );
  }
  print(
    '${wrong == 0 ? 'ok  ' : 'FAIL'} inputTakes: the tone of the output k is '
    'at the input k, from its first frame on, for k from 1 to $kInputs',
  );
  exitCode = wrong == 0 ? 0 : 1;
}

/// The tones in [samples]: the first frame of each and the one behind its
/// last. A tone crosses zero between two frames; a tenth of its length without
/// a sound ends it.
List<(int, int)> tonesIn(Float32List samples) {
  final tones = <(int, int)>[];
  for (var i = 0; i < samples.length; i++) {
    if (samples[i].abs() < 1e-4) continue;
    if (tones.isNotEmpty && i - tones.last.$2 < kNoteFrames ~/ 10) {
      tones.last = (tones.last.$1, i + 1);
    } else {
      tones.add((i, i + 1));
    }
  }
  return tones;
}
