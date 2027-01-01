// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the test plugin in test/host/ports: without a window it names
// the MIDI outputs of its instance, plays at them and answers its second
// input. scripts/host.js --ports compiles it and puts it into the bundle; the
// plugin starts it, the checks of aud_vst3_port_checks.cpp listen to what
// leaves the outputs and read the lines it prints.
//
// It answers every message of the second input twice: at once at output 2,
// which tells how long the way took, and at output 1 kEchoFrames behind the
// frame the message arrived at, which has to leave at exactly that frame.

// ignore_for_file: avoid_print

import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:aud_audio_vst3/aud_audio_vst3.dart';

/// How far behind its message an answer at output 1 leaves.
const kEchoFrames = 9600;

/// The timed controllers each output gets in the check of the room.
const kRoomPerOutput = 100;

Future<void> main(List<String> args) async {
  String option(String name) => args[args.indexOf(name) + 1];
  final instance = int.parse(option('--instance'));
  final hello = AudShellHello(
    token: option('--token'),
    instance: instance,
    pid: pid,
  );
  final client = args.contains('--fd')
      ? await AudShellClient.fromFd(int.parse(option('--fd')), hello)
      : await AudShellClient.connect(option('--socket'), hello);
  // The plugin ends the connection: the editor quits.
  client.messages.listen((_) {}, onDone: () => exit(0));
  try {
    await _play(client, instance);
  } on Object catch (error) {
    _report('failed', {'error': '$error'});
  }
}

void _report(String step, [Map<String, Object?> values = const {}]) =>
    print(jsonEncode({'editor': step, ...values}));

Future<void> _play(AudShellClient client, int instance) async {
  final messages = client.messages;
  void send(AudShellMessage message) => client.send(message);
  final welcome = await messages.firstWhere(
    (message) => message is AudShellWelcome,
  ) as AudShellWelcome;
  final outputs = welcome.midiPorts;
  _report('welcome', {
    'version': welcome.version,
    'midiPorts': outputs,
    'mergesSources': welcome.mergesSources,
    'hasRemoteInput': welcome.hasRemoteInput,
    'audioInputs': welcome.audioInputs,
  });

  // The second input: each message back at once and at its frame.
  var refused = 0;
  messages.listen((message) {
    // The plugin has no audio input: the host looks that this never comes.
    if (message is AudShellAudioInputs) _report('inputs', {'on': message.on});
    if (message is AudShellMidiStatus) {
      refused = message.refused;
      _report('status', {
        'refused': message.refused,
        'late': message.late,
        'remoteLost': message.remoteLost,
      });
    }
    if (message is! AudShellRemoteMidi) return;
    for (final event in message.events) {
      send(AudShellMidi(event.bytes, port: 2, instance: instance));
      send(
        AudShellMidi(
          event.bytes,
          at: event.at + kEchoFrames,
          port: 1,
          instance: instance,
        ),
      );
      _report('remote', {'bytes': event.bytes, 'at': event.at});
    }
  });

  // The names, then the same once more, which the host must not hear of.
  final names = [for (var i = 1; i <= outputs; i++) 'Out $i'];
  send(AudShellPortNames(names, instance: instance));
  send(AudShellPortNames(names, instance: instance));
  _report('named');

  // A note, a controller, the pressure and a bend at each output, one frame
  // apart, and the end of each note half a second later.
  final transport = await messages.firstWhere(
    (message) => message is AudShellTransport,
  ) as AudShellTransport;
  final at = transport.samplePosition + 24000;
  for (var port = 1; port <= outputs; port++) {
    final channel = (port - 1) % 16;
    send(
      AudShellMidi(
        [
          0x90 | channel, 60, 100, //
          0xB0 | channel, 7, 100,
          0xD0 | channel, 50,
          0xE0 | channel, 0, 96,
        ],
        at: at + port,
        port: port,
        instance: instance,
      ),
    );
    send(
      AudShellMidi(
        [0x80 | channel, 60, 0],
        at: at + 24000 + port,
        port: port,
        instance: instance,
      ),
    );
  }
  _report('notes', {'at': at});

  await _waitFor(messages, 'merge');
  // One tone from two sources at the outputs 7, 8 and 9, half a second ahead: 7
  // drops a note on of a tone that sounds, 8 strikes it again, and at 9 the
  // sources are not named. Sent in the reverse order of their times.
  final start = await messages.firstWhere(
    (message) => message is AudShellTransport,
  ) as AudShellTransport;
  final merge = start.samplePosition + 24000;
  send(AudShellPortRetrigger(7, 0, instance: instance));
  for (final port in [7, 8, 9]) {
    for (final (bytes, frame, source) in [
      ([0x82, 60, 5], 300, 63),
      ([0x82, 60, 4], 200, 0),
      ([0x92, 60, 90], 100, 63),
      ([0x92, 60, 100], 0, 0),
    ]) {
      send(
        AudShellMidi(
          bytes,
          at: merge + port + frame,
          port: port,
          source: port == 9 ? null : source,
          instance: instance,
        ),
      );
    }
  }
  _report('merges', {'at': merge});

  await _waitFor(messages, 'room');
  // 100 timed controllers at each output, none refused, two seconds ahead:
  // sending them takes time.
  final now = await messages.firstWhere(
    (message) => message is AudShellTransport,
  ) as AudShellTransport;
  final room = now.samplePosition + 96000;
  for (var port = 1; port <= outputs; port++) {
    final channel = (port - 1) % 16;
    for (var i = 0; i < kRoomPerOutput; i++) {
      send(
        AudShellMidi(
          [0xB0 | channel, 1, i],
          at: room + i,
          port: port,
          instance: instance,
        ),
      );
    }
  }
  _report('room', {'at': room, 'refused': refused});

  await _waitFor(messages, 'overflow');
  // Far more than there is room for, nine seconds ahead.
  final far = room + 9 * 48000;
  for (var i = 0; i < 20000; i++) {
    send(
      AudShellMidi([0xB0, 2, i % 128], at: far, port: 1, instance: instance),
    );
  }
  _report('overflowed');

  await _waitFor(messages, 'hold');
  // Notes that nobody ends but the plugin, when the editor goes.
  for (final port in [1, 17, outputs]) {
    send(AudShellMidi([0x90, 70, 100], port: port, instance: instance));
  }
  _report('holding');
}

/// Waits until the host asks for [step]: it plays the note of the step's
/// number at "MIDI In" of the instance, which the editor cannot hear, so the
/// host sends a remote controller 3 with the step's number instead.
Future<void> _waitFor(Stream<AudShellMessage> messages, String step) {
  const steps = {'room': 1, 'overflow': 2, 'hold': 3, 'merge': 4};
  final number = steps[step]!;
  return messages.firstWhere(
    (message) =>
        message is AudShellRemoteMidi &&
        message.events.any(
          (event) =>
              event.bytes.length == 3 &&
              event.bytes[0] == 0xBF &&
              event.bytes[1] == 3 &&
              event.bytes[2] == number,
        ),
  );
}
