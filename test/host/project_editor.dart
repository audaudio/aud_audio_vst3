// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the test plugin in test/host/graph for a project: without a
// window it adds half of the audio input and a voice to the graph of its
// instance, which the host then saves. scripts/host.js --write-project compiles
// it and puts it into the bundle.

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
    await _edit(client, instance);
  } on Object catch (error) {
    _report('failed', {'error': '$error'});
  }
}

void _report(String step, [Map<String, Object?> values = const {}]) =>
    print(jsonEncode({'editor': step, ...values}));

Future<void> _edit(AudShellClient client, int instance) async {
  final messages = client.messages;
  await messages.firstWhere((message) => message is AudShellWelcome);
  _report('welcome');
  final graph = await AudRemoteGraph.open(
    AudShellGraph.link(messages, client.send, instance: instance),
  );
  graph.errors.listen((error) => _report('failed', {'error': '$error'}));
  final out = graph.nodeNamed('out')!;
  final half = graph.createNode(
    'aud.graph.mixer',
    name: 'half',
    preset: const AudNodePreset(
      typeId: 'aud.graph.mixer',
      params: {'master': 0.5},
    ),
  );
  final voice = graph.createNode(
    'aud.graph.oscillator',
    name: 'voice',
    preset: const AudNodePreset(
      typeId: 'aud.graph.oscillator',
      params: {'frequency': 440, 'amplitude': 0.1},
    ),
  );
  await graph.adopted(
    graph.transaction((tx) {
      tx
        ..connect(graph.io, half)
        ..connect(half, out, toBus: 1)
        ..connect(voice, out, toBus: 2);
    }),
  );
  _report('edited');
}
