# aud_audio_vst3

English | [Deutsch](README.de.md)

VST3 shell of the Audanika Audio Engine over its headless host.

The VST3 shell of the engine (ticket 37, step S18; macOS on Apple silicon
and, since ticket 38, Windows on x86-64): an instrument plugin over the
headless host of `aud_audio_graph` that an app configures with three files
- `plugin.json`, a graph document and its presets - and builds with the
node packages it names linked in. Part of the Audanika Audio Engine;
planned in [aud_audio_pm](https://github.com/audaudio/aud_audio_pm).

## Motivation

An app that plays its sound through the engine wants that sound in a DAW
too, without writing the plugin itself. This package is the VST3 format of
the engine: the format-agnostic core - the engine over the headless host,
the configuration, presets, state, MIDI events, transport, content lookup
and the shell protocol - comes from `aud_audio_plugin`; this package keeps
the VST3 format and its editor, which is the app's own Flutter UI in a
process of its own (decision plugin-003, variant S).

## Installation

The package is not published to pub.dev; add it as a git dependency:

```yaml
dependencies:
  aud_audio_vst3:
    git:
      url: git@github.com:audaudio/aud_audio_vst3.git
      tag_pattern: "{{version}}"
    version: ^0.4.0
```

## Usage

`aud_audio_vst3.dart` is the editor's end of the shell protocol between the
plugin and its editor process: JSON messages, framed by `AudShellCodec`,
over the socket the plugin hands the editor as file descriptor 3
(`AudShellClient.fromFd`, read and written by `AudShellFd` through FFI,
since `dart:io` opens no inherited socket), or over a Unix domain socket
the plugin listens on (`AudShellClient.connect`).
`example/aud_audio_vst3_example.dart` runs both ends in one process: a
stand-in for the plugin listens on a Unix domain socket, the editor's
client connects, introduces itself and sends a parameter edit as an
`AudCommand`:

```dart
import 'dart:io';

import 'package:aud_audio_core/aud_audio_core.dart';
import 'package:aud_audio_vst3/aud_audio_vst3.dart';

Future<void> main() async {
  final dir = Directory.systemTemp.createTempSync('aud_vst3_example_');
  final path = '${dir.path}/editor.sock';
  final plugin = await ServerSocket.bind(
    InternetAddress(path, type: InternetAddressType.unix),
    0,
  );
  final connections = <Socket>[];
  plugin.listen((socket) {
    connections.add(socket);
    socket.transform(AudShellCodec.decoder()).listen((message) {
      stdout.writeln('plugin received $message');
      if (message is AudShellHello) {
        socket.add(
          AudShellCodec.encode(
            const AudShellWelcome(
              instance: 1,
              name: 'example',
              params: [],
              width: 620,
              height: 220,
              scale: 2,
            ),
          ),
        );
      }
    });
  });

  final editor = await AudShellClient.connect(
    path,
    AudShellHello(token: 'example', instance: 1, pid: pid),
  );
  final welcome = await editor.messages.first;
  stdout.writeln('editor received $welcome');
  editor.send(
    const AudShellCommand(
      AudSetParamCommand(node: 1, paramIndex: 0, value: 440),
    ),
  );
  await Future<void>.delayed(const Duration(milliseconds: 100));
  await editor.close();
  for (final socket in connections) {
    socket.destroy();
  }
  await plugin.close();
  dir.deleteSync(recursive: true);
}
```

- `AudShellClient.fromFd(fd, hello)` and `AudShellClient.connect(path,
  hello)` connect and send the `AudShellHello` with the token the plugin
  started the editor with;
  `messages` carries the plugin's messages and ends when the plugin closes
  the socket, `send(message)` frames a message to the plugin, `close()`
  ends both directions.
- From the plugin: `AudShellWelcome` (the document's `AudShellParam`s, the
  editor's size and scale, the presets as `AudShellPresetInfo`s and the
  current one, and the editor's `settings`), `AudShellPreset` (the plugin
  plays another preset),
  `AudShellParamValue` (a parameter changed in the plugin),
  `AudShellInput` (an input event of the plugin's view, of an
  `AudShellInputKind`), `AudShellPlace` (where the plugin's view is on the
  screen), `AudShellShow`, `AudShellHide` and `AudShellRemove`.
- To the editor: `AudShellClose` (quit); the plugin of this package does
  not send it, it ends the connection instead.
- To the plugin: `AudShellHello`, `AudShellMidi` (MIDI 1.0 bytes the
  plugin plays and sends to the DAW), `AudShellSelectPreset`,
  `AudShellCommand` (an `AudCommand` of `aud_audio_core` with the time
  stamp of the input behind it),
  `AudShellGesture` (`AudShellGesturePhase.begin` and `end` of an
  automation edit), `AudShellCursor` and `AudShellSettings` (the editor's
  settings of the instance as a text of its own format, which the plugin
  keeps with the DAW's project and hands back in every welcome; protocol
  version 3, ticket 38).
- In both directions `AudShellGraph`, the graph of the instance: with
  `AudRemoteGraph.open(AudShellGraph.link(client.messages, client.send,
  instance: instance))` the editor changes what the DAW plays, once the welcome
  names version 4. Its temporary nodes (`isTemporary`) are in no project and do not
  mark the one of the DAW as changed; they go when the connection ends: with the
  view on Windows, with the editor process or the instance on macOS, where the
  editor lives on without a view, and for an editor that stays on both.
  `AudShellTransport` tells it tempo, beat and sample position while its view is
  open, and an editor that stays all the time; `AudShellMidi` takes such a position
  (`at`) and may go to the DAW only (`hostOnly`).
- From version 5, with `midiPorts` in `plugin.json`, the plugin has further
  event outputs behind "MIDI Out", from the start: `AudShellPortNames` names
  them, the DAW hears of a change once (`kIoTitlesChanged`), the state keeps the
  names, and `AudShellMidi.port` plays at one of them, for several players with
  `AudShellMidi.source` (`mergesSources` of the welcome), so that a tone two of them
  play is one note on the track. With `remoteInput` a
  second event input, auxiliary, and a second set of hidden controller
  parameters for it: its notes and controllers reach the editor as
  `AudShellRemoteMidi`, never the graph. `AudShellMidiStatus` tells what was
  refused, late or lost. Such an instance reports an infinite tail. What the
  event list of the DAW has no room for leaves with the next block.
- From version 6, with `"editorLifetime": "instance"` in `plugin.json`, the
  editor stays without a view: `editorStays` of the welcome says so, and it
  answers `AudShellHide` with `AudShellHidden` once it has left the window.
- From version 7 the welcome names the audio inputs of the plugin and those the DAW has
  switched on (`audioInputs`, `audioInputsOn`), and `AudShellAudioInputs` follows when
  that changes, ten times a second at most. A DAW may switch all of them at once, so
  "on" does not say that anything is routed there.
- Every message names the plugin `instance` it belongs to;
  `AudShellMessage.fromJson` reads what `toJson` writes.
- `AudShellCodec.encode(message)` frames a message: a 4-byte little-endian
  length, then that many bytes of UTF-8 JSON, at most
  `AudShellCodec.maxFrame` (16 MiB). `AudShellCodec.decoder()` splits a
  byte stream into messages and ends it with a `FormatException` on a
  larger frame or text that is no message. The plugin's side
  (`src/aud_vst3_socket.cpp`) frames the same way.
- `audShellProtocolVersion` is the protocol version hello and welcome
  carry, `audAudioVst3Version` the version of the package.

## Limitations

- macOS on Apple silicon and Windows on x86-64; no other platform
- On Windows, which hands a process no socket as a file descriptor,
  `AudShellFd.open` and with it `AudShellClient.fromFd` throw an
  `UnsupportedError`; `AudShellFd.open(fd, windows: true)` refuses on
  every platform, for tests. The editor connects with
  `AudShellClient.connect` there.
- Without `editor` in `plugin.json` the plugin shows the DAW's generic
  view
- The test host (`host.js`), the RealtimeSanitizer and `--editor` are
  macOS only; on Windows `host.js` runs `--ports`, `--inputs` and `--stays` alone
- What a DAW sends to an audio input it has not switched on is not heard: a plugin
  processes activated buses only, as the SDK says. Versions before 1.6.0 took it
- A project saved with more audio inputs than the plugin has, e.g. by a newer version,
  plays the graph of the plugin and keeps its own
- A DAW hears of controllers at the second MIDI input through `IMidiMapping`;
  `IMidiMapping2` is not answered

## Documentation

- [doc/plugin-bundle.md](doc/plugin-bundle.md): the three files an app
  hands the package - `plugin.json`, the graph document and its presets
- `src/third_party/NOTICES.md`: the notices of the vendored subset of
  the VST3 SDK 3.8.1 (MIT) in `src/third_party/vst3sdk`
- The guides in [doc/guides](doc/guides) and the blog posts in
  [doc/blog](doc/blog)
- The changes per version in [CHANGELOG.md](CHANGELOG.md)

## How it works

- The plugin (`src/`): a single-component instrument that renders the
  app's graph document through `aud_host_render`.
  - Presets: the program list and the stepped parameter "Preset"; a preset
    applies its node presets on a control thread.
  - Parameters: the graph parameters the configuration lists, under their
    stable ids, and controls that send MIDI control changes when they move.
  - MIDI: the DAW's notes and poly pressure, and through `IMidiMapping`
    its control changes, channel pressure and pitch bend on 16 channels,
    reach the graph's event input at their sample offsets; the reference
    node `aud.graph.channel_split` sends each channel to its node.
  - Transport: the DAW's tempo, time signature and position; while the DAW
    stands the transport runs on at its tempo, so that tempo-synced
    modulation keeps moving.
  - State: the preset, the parameter values and the moved controls as JSON,
    never a path. Offline rendering waits for the instrument of a preset.
    Once an editor changed the graph the state holds its document and has the
    header version 3, which plugins before 1.1.0 refuse; every other state
    opens in them as before.
  - Graph: an editor's transactions run on the control thread while the DAW
    plays; the DAW hears that its project and maybe the latency changed.
  - Inputs: `inputs` in `plugin.json` gives the plugin up to sixteen auxiliary stereo
    buses, "Input 01" to "Input 16", or "Input" for the only one. They are off until
    the DAW switches them on, and each is the input bus of the graph with the same
    number; most DAWs show them as side-chains. An input that is off, without buffers
    or left out by the DAW is silence. A project saved with fewer inputs loads, and
    its inputs are the first ones.
  - Assets: the content of the app the plugin ships in, found through the
    link a DAW loads it by, or through the app's bundle id.
  - Symbol hygiene (plugin-004): the bundle exports only the three VST3
    entry points; the node packages are compiled in with hidden symbols.
- The build (`scripts/build-plugin.js`): the vendored SDK, the graph, the
  node packages by recipes after their build hooks (sfizz and QuickJS-ng
  from their manifests), `Info.plist`, `moduleinfo.json`, the notices, a
  signature with the hardened runtime.
- The example plugin (`example/plugin`): an oscillator through a filter,
  the graph's own nodes, for the tests.
- The test host (`test/host/aud_vst3_host.mm`): loads a bundle as a DAW
  does and checks that every preset sounds offline, the program list,
  the MIDI mapping, the state across two instances and the time of
  realtime blocks; it writes each preset's sound as WAV on request. With
  `--editor` it shows the editor in a window that takes no focus, waits for
  its frames, clicks into it and expects the editor's notes on the plugin's
  event output and a new frame for every click - also while other
  processes keep the shared surfaces in use, during a live resize, after a
  resize without `onSize`, under a covering window, and with a held note
  when the editor is killed.
- `host.js --graph` runs the plugin of `test/host/graph`, whose editor changes
  the graph while blocks of 128 frames render in realtime: no late block, notes
  at their frames, the same sound from the saved state, the input. `host.js`
  also plays a state of version 1.0.0 (`test/host/fixtures`).
- `host.js --ports` runs the checks of `test/host/aud_vst3_port_checks.cpp`
  on the plugin of `test/host/ports`, 64 outputs and a second input, whose
  editor `test/host/port_editor.dart` names the outputs, plays at them and
  answers the second input: names, events at their output and frame, one tone from
  two sources at one output, the room, the counts, held notes, the state and the way
  of the second input.
- `host.js --inputs` runs those of `test/host/aud_vst3_input_checks.cpp` on the plugin of
  `test/host/inputs`, sixteen audio inputs and as many MIDI outputs: a tone at each
  input comes out of its bus and of no other, only what is on is heard, and the editor
  `test/host/input_editor.dart` hears what the DAW switched. A note it plays at output k
  comes back as a tone at input k, which its two recorders take; the files are read
  again. The plugin of `test/host/graph` then loads a project of version 1.5.0
  (`test/host/fixtures`), with one input and with sixteen. `host.js --write-project`
  saves such a project.
- `host.js --stays` runs those of `test/host/aud_vst3_stay_checks.cpp` on the same
  plugin with an editor that stays, `test/host/stay_editor.dart`: it starts
  without a view for a project that has its graph, plays on while views come and
  go, comes back after a crash and ends with the instance and with the host. They
  also measure the way of the second input while the UI thread is busy, and fill
  the event list of the DAW.
- `trial.js` builds the test instrument of `test/trial` with many outputs and
  inputs, and the bus check host; `--check` runs it, `--install` installs it
  for a look in a DAW (`test/trial/README.md`).
- The editor (decision plugin-003, variant S; `src/aud_vst3_editor.mm`):
  the Flutter app the configuration names under `editor`, copied into the
  bundle's `Contents/Helpers` by `build-plugin.js --editor <app>`. One
  editor process serves every instance of a plugin build in the DAW, one
  Flutter view per instance, shown through shared IOSurfaces. The plugin
  starts it with a connected socket on file descriptor 3 and finds its
  surfaces under a Mach name prefixed with the configuration's
  `appGroup`, so that a sandboxed editor reaches both (decision
  plugin-007). The editor plays MIDI through the plugin, which also sends
  it to the DAW on its event output, and chooses the plugin's preset. The
  plugin pauses the editor only while its window is invisible, minimized
  or on another Space, sends any change of position, size or scale within
  0.1 s, and ends the notes the editor holds when the editor ends. Plugin
  and editor log visibility changes, late frames and stalls to the unified
  log; `AUD_VST3_LOG=<file>` collects their lines in a test.
- An editor that stays belongs to its instance and not to a view. It starts with
  the first view, or with `setActive` when the state holds a graph an editor made,
  and ends with `terminate`. On Windows a view that goes waits 300 ms at most until
  the editor has left its window (`hide`, `hidden`). A state the DAW restores
  brings it a new welcome. What both platforms say and hear is in
  `src/aud_vst3_protocol.cpp`; the MIDI of the second input goes past the UI
  thread of the DAW.
- Windows (ticket 38, decisions plugin-008 and plugin-009): the bundle is
  an x86-64 DLL in `Contents\x86_64-win`, built by the clang++ of Visual
  Studio against the static C++ runtime; it exports only `GetPluginFactory`,
  `InitDll` and `ExitDll`, which the build checks. An app builds it into
  its own folder and links it into a VST3 folder by a junction; the plugin
  finds content and editor through `containing-folder:<path>` of
  `plugin.json`. The editor is an executable (`editor`:
  `containing-folder:<exe>`) the plugin starts with `--plugin-editor
  --socket <path> --token <hex> --instance <n> --parent <window>` for an
  instance with an open view, or with `--parent 0` for one that stays, in a job
  object: it makes its Flutter view a child of the plugin's window and talks over
  a Unix domain socket in `%TEMP%`
  (`src/aud_vst3_editor_win.cpp`). The logs go to the debugger's output
  (`OutputDebugString`).

## Status

Before 1.0 - the API may change between minor versions. The shell
protocol is at version 7.

## Contributing

Tickets run through the `gg` workflow: see the
[Develop Guide](doc/guides/develop-guide.md) and the
[Review Guide](doc/guides/for-ai/ai-review-guide.md). Build and test:

```bash
node scripts/build-plugin.js
node scripts/host.js
node scripts/validate.js
node scripts/test-native.js
```

`build-plugin.js` builds the example plugin into `build/vst3`; an app
builds its own with `--config <plugin.json> --package-config
<.dart_tool/package_config.json>`, copies its editor app into the bundle
with `--editor <app>` and signs it with `--sign <identity>` (`--out`,
`--install`, `--rtsan`, `--watchdog`). `host.js` builds the
example plugin and runs the test host on it, or on the bundle it is given
(`--wav <dir>`, `--presets n`, `--realtime-seconds s`, `--editor s`
with `--snapshot <png>`, `--click x,y`, `--clicks n`, `--click-pause s`,
`--cover`, `--hold-surfaces` and `--hold-seconds s`, `--resize-steps n`,
`--reframe`, `--occlude`, `--kill-editor` and `--loopback`, a synthesizer
behind the plugin, whose tones come back at its input). `validate.js` runs
the SDK's validator on the bundles of `build/vst3` or on the given ones.
`test-native.js` builds and runs the unit tests of the native code in
`test/native`. `reaper-test.js` tests an installed plugin in REAPER: found,
rendered offline with presets (`--render 0,13,27 --presets 28`), played
live, its preset restored with the project, its editor shown and captured
(`--plugin <name>`, `--show-editor s`).
`vendor-vst3sdk.js` vendors the subset of the VST3 SDK into
`src/third_party/vst3sdk` and writes `src/third_party/NOTICES.md`.

On Windows the scripts take clang++, lld-link and llvm-readobj from the LLVM
of Visual Studio (component "C++ Clang compiler for Windows");
`build-plugin.js --install` copies the bundle into
`%LOCALAPPDATA%\Programs\Common\VST3`, which REAPER and Cubase scan.
`build-plugin.js`, `validate.js`, `test-native.js`, `reaper-test.js`,
`trial.js`, `host.js --ports`, `host.js --inputs`, `host.js --stays` and
`vendor-vst3sdk.js` run there.

## License

MIT - see [LICENSE](LICENSE). The vendored subset of the VST3 SDK is MIT
too; see `src/third_party/NOTICES.md`.
