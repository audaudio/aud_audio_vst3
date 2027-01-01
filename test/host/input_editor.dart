// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// The editor of the test plugin in test/host/inputs: without a window it prints
// which audio inputs of its instance the host has switched on, and once all of
// them are, records what comes back from the outputs of the plugin with two
// recorders, eight inputs each. scripts/host.js --inputs compiles it and puts
// it into the bundle; the plugin starts it, the checks of
// aud_vst3_input_checks.cpp read the lines it prints, and read_takes.dart the
// files.
//
// With AUD_TEST_PROTOCOL=6 in its environment it says hello as an editor of
// that version and only counts what it hears.

// ignore_for_file: avoid_print

import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:aud_audio_core/aud_audio_core.dart';
import 'package:aud_audio_graph/aud_audio_graph.dart';
import 'package:aud_audio_vst3/aud_audio_vst3.dart';

import 'take_plan.dart';

/// The recorder of aud_audio_file, whose Dart driver needs the graph in its own
/// process.
const kRecorder = 'aud.file.recorder';

Future<void> main(List<String> args) async {
  String option(String name) => args[args.indexOf(name) + 1];
  final instance = int.parse(option('--instance'));
  final version = int.parse(
    Platform.environment['AUD_TEST_PROTOCOL'] ?? '$audShellProtocolVersion',
  );
  final hello = AudShellHello(
    token: option('--token'),
    instance: instance,
    pid: pid,
    version: version,
  );
  final client = args.contains('--fd')
      ? await AudShellClient.fromFd(int.parse(option('--fd')), hello)
      : await AudShellClient.connect(option('--socket'), hello);
  // The plugin ends the connection: the editor quits.
  client.messages.listen((_) {}, onDone: () => exit(0));
  try {
    await _play(client, instance, version);
  } on Object catch (error) {
    _report('failed', {'error': '$error'});
  }
}

void _report(String step, [Map<String, Object?> values = const {}]) =>
    print(jsonEncode({'editor': step, ...values}));

Future<void> _play(AudShellClient client, int instance, int version) async {
  final messages = client.messages;
  var transports = 0;
  final allOn = Completer<void>();
  messages.listen((message) {
    if (message is AudShellTransport) transports++;
    if (message is! AudShellAudioInputs) return;
    _report('inputs', {'on': message.on});
    if (message.on.length == kInputs && !allOn.isCompleted) allOn.complete();
  });
  final welcome = await messages.firstWhere(
    (message) => message is AudShellWelcome,
  ) as AudShellWelcome;
  _report('welcome', {
    'version': welcome.version,
    'audioInputs': welcome.audioInputs,
    'audioInputsOn': welcome.audioInputsOn,
  });
  if (version < 7) {
    await Future<void>.delayed(const Duration(milliseconds: 500));
    transports = 0;
    await Future<void>.delayed(const Duration(seconds: 1));
    _report('heard', {'transports': transports});
    return;
  }
  await allOn.future;

  final graph = await AudRemoteGraph.open(
    AudShellGraph.link(messages, client.send, instance: instance),
  );
  graph.errors.listen((error) => _report('failed', {'error': '$error'}));
  final recorders = [
    for (var r = 0; r < kInputs ~/ kPerRecorder; r++)
      graph.createNode(
        kRecorder,
        name: 'take$r',
        inputChannels: List.filled(kPerRecorder, 2),
        isTemporary: true,
      ),
  ];
  await graph.adopted(
    graph.transaction((tx) {
      for (var bus = 0; bus < kInputs; bus++) {
        tx.connect(
          graph.io,
          recorders[bus ~/ kPerRecorder],
          fromBus: bus,
          toBus: bus % kPerRecorder,
        );
      }
    }),
  );
  final folder = await Directory.systemTemp.createTemp('aud_vst3_inputs');
  for (final (r, recorder) in recorders.indexed) {
    graph.setString(
      recorder,
      'files',
      [
        for (var bus = 0; bus < kPerRecorder; bus++)
          '${folder.path}/${fileOf(r * kPerRecorder + bus + 1)}',
      ].join('\n'),
    );
  }

  // The take begins half a second ahead, in both recorders at the same frame.
  final transport = await messages.firstWhere(
    (message) => message is AudShellTransport,
  ) as AudShellTransport;
  final start = transport.samplePosition + 24000;
  final finished = <int, Completer<AudNodeMessage>>{
    for (final recorder in recorders) recorder.handle: Completer(),
  };
  graph.messages.listen((message) {
    if (message.path == '/error') {
      _report('failed', {'error': '${message.arguments}'});
    }
    if (message.path == '/finished') {
      finished[message.node]?.complete(message);
    }
  });
  for (final recorder in recorders) {
    graph.sendMessage(
      recorder,
      AudOscMessage('/record', [start, kTakeFrames, 0]),
    );
  }
  // At an output of the plugin, or at its "MIDI Out" without one.
  void note(int? output, int pitch, int slot) {
    final at = start + slot * kSlotFrames;
    for (final (status, offset) in [(0x90, 0), (0x80, kNoteFrames)]) {
      client.send(
        AudShellMidi(
          [status, pitch, 100],
          at: at + offset,
          port: output,
          hostOnly: output == null,
          instance: instance,
        ),
      );
    }
  }

  for (var output = 1; output <= kInputs; output++) {
    note(output, 48 + output, output);
    note(output, 72, kInputs + 1);
  }
  note(null, 60, kInputs + 2);
  // The first frame, the frames, 0 for a whole take and what was dropped.
  final reports = [
    for (final recorder in recorders)
      [
        for (final argument
            in (await finished[recorder.handle]!.future).arguments)
          argument is AudOscInt64 ? argument.value : argument,
      ],
  ];
  final whole = [start, kTakeFrames, 0, 0];
  _report('takes', {
    'finished': reports.where((report) => '$report' == '$whole').length,
    'folder': folder.path,
    'reports': reports,
  });
}
