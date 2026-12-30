// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the test plugin in test/host/ports: without a window it names
// the MIDI outputs of its instance, plays them and answers what arrives at the
// second input. scripts/host.js --ports compiles it; the plugin starts it, the
// checks of aud_vst3_port_checks.cpp tell it what to do through the second
// input and read the lines it prints.
//
// It answers a message of the channels 1 to 15 with the same message at output
// 16 + its channel, a fixed time behind it, or at once. Controllers of channel
// 16 are orders, by their number:
//
// - 1: names all outputs, `Part <n>` for the value 1, `Voice <n>` for 2
// - 2: answers at once for 0, a frame behind the cause for 127, which is always
//   too late, else value * 256 frames behind it
// - 3: plays one of everything at the outputs 2 and 40, a second ahead
// - 4: plays value timed controllers at every output, a second ahead
// - 5: holds a note at the outputs 1, 30 and 64
// - 6: ends without a word
// - 7: prints what it heard and what got lost
// - 8: changes the graph, so that the state has one of an editor
// - 9: does not answer any more when a view goes

// ignore_for_file: avoid_print

import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:aud_audio_vst3/aud_audio_vst3.dart';

Future<void> main(List<String> args) async {
  String option(String name) => args[args.indexOf(name) + 1];
  final hello = AudShellHello(
    token: option('--token'),
    instance: int.parse(option('--instance')),
    pid: pid,
  );
  // A descriptor it inherits on macOS, a socket file on Windows.
  final client = args.contains('--fd')
      ? await AudShellClient.fromFd(int.parse(option('--fd')), hello)
      : await AudShellClient.connect(option('--socket'), hello);
  _Editor(client).run();
}

void _report(String step, [Map<String, Object?> values = const {}]) =>
    print(jsonEncode({'editor': step, ...values}));

class _Editor {
  _Editor(this._client);

  final AudShellClient _client;
  int _instance = 0;
  int _ports = 0;

  /// How far behind its cause an answer leaves, null for at once.
  int? _delay;

  /// The last sample position the plugin told, for what starts by itself.
  int _position = 0;
  int _heard = 0;
  AudShellMidiStatus? _status;
  bool _answersHide = true;

  void run() => _client.messages.listen(_receive, onDone: () => exit(0));

  void _receive(AudShellMessage message) {
    switch (message) {
      case AudShellWelcome():
        _instance = message.instance;
        _ports = message.midiPorts;
        _report('welcome', {
          'version': message.version,
          'ports': _ports,
          'remote': message.hasRemoteInput ? 1 : 0,
          'stays': message.editorStays ? 1 : 0,
          'pid': pid,
        });
        _name('Part');
      case AudShellTransport():
        _position = message.samplePosition;
      case AudShellRemoteMidi():
        message.events.forEach(_answer);
      case AudShellHide():
        if (_answersHide) _client.send(AudShellHidden(instance: _instance));
      case AudShellMidiStatus():
        _status = message;
      default:
        break;
    }
  }

  void _name(String what) => _client.send(
    AudShellPortNames([
      for (var i = 1; i <= _ports; i++) '$what $i',
    ], instance: _instance),
  );

  void _play(List<int> bytes, int port, {int? at}) => _client.send(
    AudShellMidi(bytes, at: at, port: port, instance: _instance),
  );

  void _answer(AudShellRemoteEvent event) {
    final channel = event.bytes.first & 0x0F;
    if (channel == 15) {
      if (event.bytes.first & 0xF0 == 0xB0) {
        _obey(event.bytes[1], event.bytes[2]);
      }
      return;
    }
    _heard += 1;
    final delay = _delay;
    _play(
      event.bytes,
      17 + channel,
      at: delay == null ? null : event.at + delay,
    );
  }

  void _obey(int order, int value) {
    // The transport is told some thirty times a second at most: a second ahead
    // is enough.
    final at = _position + 48000;
    switch (order) {
      case 1:
        _name(value == 1 ? 'Part' : 'Voice');
      case 2:
        _delay = switch (value) {
          0 => null,
          127 => 1,
          _ => value * 256,
        };
        _report('delay$value');
      case 3:
        for (final port in [2, 40]) {
          _play([0x91, 60, 100], port, at: at + port);
          _play([0xB1, 74, 11], port, at: at + port + 100);
          _play([0xA1, 60, 12], port, at: at + port + 200);
          _play([0xD1, 13], port, at: at + port + 300);
          _play([0xE1, 14, 15], port, at: at + port + 400);
          _play([0x81, 60, 0], port, at: at + port + 500);
        }
        _report('notes', {'at': at});
      case 4:
        for (var i = 0; i < value; i++) {
          for (var port = 1; port <= _ports; port++) {
            _play([0xB0, 1, i], port, at: at + i * 10);
          }
        }
        _report('controllers$value', {'at': at});
      case 5:
        for (final port in [1, 30, 64]) {
          _play([0x90, 50 + port ~/ 10, 100], port);
        }
        _report('holds');
      case 6:
        exit(3);
      case 7:
        // Behind the next word of the plugin about what got lost.
        Timer(const Duration(milliseconds: 250), () {
          _report('status$value', {
            'heard': _heard,
            'refused': _status?.refused ?? 0,
            'late': _status?.late ?? 0,
            'remoteLost': _status?.remoteLost ?? 0,
          });
        });
      case 8:
        _client.send(
          AudShellGraph(const {
            'kind': 'edit',
            'id': 1,
            'edits': [
              {
                'op': 'param',
                'node': 'filter',
                'param': 'cutoff',
                'value': 900,
              },
            ],
          }, instance: _instance),
        );
        _report('edited');
      case 9:
        _answersHide = false;
        _report('silent');
    }
  }
}
