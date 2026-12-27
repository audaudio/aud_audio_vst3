// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the test plugin in test/host/graph: without a window it does
// what an app does whose pages show in a plugin. scripts/host.js --graph
// compiles it and puts it into the bundle; the plugin starts it, the test host
// listens to what comes out and reads the lines it prints.

// ignore_for_file: avoid_print

import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:aud_audio_core/aud_audio_core.dart';
import 'package:aud_audio_graph/aud_audio_graph.dart';
import 'package:aud_audio_vst3/aud_audio_vst3.dart';

Future<void> main(List<String> args) async {
  String option(String name) => args[args.indexOf(name) + 1];
  final instance = int.parse(option('--instance'));
  final client = await AudShellClient.fromFd(
    int.parse(option('--fd')),
    AudShellHello(token: option('--token'), instance: instance, pid: pid),
  );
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
  final transports = messages
      .where((message) => message is AudShellTransport)
      .cast<AudShellTransport>();
  // An editor starts with the welcome; the graph is there from version 4 on.
  final welcome = await messages.firstWhere(
    (message) => message is AudShellWelcome,
  ) as AudShellWelcome;
  _report('welcome', {'version': welcome.version});
  final graph = await AudRemoteGraph.open(
    AudShellGraph.link(messages, client.send, instance: instance),
  );
  graph.errors.listen((error) => _report('error', {'message': '$error'}));
  final transport = await transports.first;
  _report('transport', {'tempo': transport.tempo, 'plays': transport.plays});

  // A voice that plays the notes of the host an octave higher, built with the
  // calls an app uses on its own graph.
  final out = graph.nodeNamed('out')!;
  final map = graph.createNode(
    AudNoteMap.typeId,
    name: 'map',
    preset: const AudNodePreset(
      typeId: AudNoteMap.typeId,
      params: {AudNoteMap.shift: 12},
    ),
  );
  final voice = graph.createNode(
    'aud.graph.oscillator',
    name: 'voice',
    preset: const AudNodePreset(
      typeId: 'aud.graph.oscillator',
      params: {'amplitude': 0.25},
    ),
  );
  final filter = graph.createNode('aud.graph.filter', name: 'filter');
  final watch = Stopwatch()..start();
  final built = graph.transaction((tx) {
    tx
      ..connect(voice, filter)
      ..connect(filter, out, toBus: 1)
      ..connectEvents(graph.io, map)
      ..connectEvents(map, voice);
  });
  await graph.adopted(built);
  _report('adopted', {'ms': watch.elapsedMicroseconds / 1000});

  // Many changes while the host renders.
  for (var i = 0; i < 100; i++) {
    final extra = graph.createNode(AudPan.typeId, name: 'extra');
    final revision = graph.transaction((tx) {
      tx
        ..connect(voice, extra)
        ..connect(extra, out, toBus: 2);
    });
    graph.setParam(filter, 'cutoff', 2000.0 + 50 * i);
    await graph.adopted(revision);
    await graph.adopted(graph.transaction((tx) => tx.remove(extra)));
  }
  // A parameter the host shows: the host hears of it.
  graph.setParam(out, 'master', 0.5);
  _report('edited');

  // Notes with a time: one for the graph and the host, one for the host only.
  final now = await transports.first;
  final at = now.samplePosition + 24000;
  void midi(List<int> bytes, int offset, {bool hostOnly = false}) =>
      client.send(
        AudShellMidi(
          bytes,
          at: at + offset,
          hostOnly: hostOnly,
          instance: instance,
        ),
      );
  midi([0x80, 64, 0], 4800);
  midi([0x90, 64, 100], 0);
  midi([0x90, 65, 100], 9600, hostOnly: true);
  midi([0x80, 65, 0], 14400, hostOnly: true);
  _report('notes', {'at': at});

  // Longer settings than the versions before could keep.
  client.send(AudShellSettings('"' * (1 << 20), instance: instance));
  // The answer to this one comes behind everything that was sent.
  await graph.adopted(
    graph.transaction((tx) => tx.connect(filter, out, toBus: 1)),
  );

  // A node the editor needs for itself. The host counts from here on what it
  // hears of changes.
  _report('settled');
  await Future<void>.delayed(const Duration(milliseconds: 300));
  final tap = graph.createNode(
    AudTap.typeId,
    name: 'only-tried',
    isTemporary: true,
  );
  await graph.adopted(graph.transaction((tx) => tx.connect(voice, tap)));
  graph.setParam(tap, AudTap.interval, 0.05);
  await graph.messages.firstWhere((message) => message.node == tap.handle);
  _report('done', {'temporary': graph.isTemporary(tap) ? 1 : 0});
}
