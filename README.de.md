# aud_audio_vst3

[English](README.md) | Deutsch

VST3-Shell der Audanika Audio Engine über ihrem Headless Host.

Die VST3-Shell der Engine (Ticket 37, Schritt S18; macOS auf Apple Silicon
und seit Ticket 38 Windows auf x86-64): ein Instrument-Plugin über dem
Headless Host von `aud_audio_graph`, das eine App mit drei Dateien
konfiguriert - `plugin.json`, ein Graph-Dokument und seine Presets - und
mit den Node-Paketen baut, die sie nennt. Teil der Audanika Audio Engine;
geplant in [aud_audio_pm](https://github.com/audaudio/aud_audio_pm).

## Motivation

Eine App, die ihren Klang über die Engine spielt, will diesen Klang auch
in einer DAW, ohne das Plugin selbst zu schreiben. Dieses Paket ist das
VST3-Format der Engine: Der formatneutrale Kern - die Engine über dem
Headless Host, die Konfiguration, Presets, Zustand, MIDI-Events,
Transport, die Suche nach dem Content und das Shell-Protokoll - kommt aus
`aud_audio_plugin`; dieses Paket behält das VST3-Format und seinen
Editor, die eigene Flutter-Oberfläche der App in einem eigenen Prozess
(Entscheidung plugin-003, Variante S).

## Installation

Das Paket ist nicht auf pub.dev veröffentlicht; es kommt als
Git-Abhängigkeit dazu:

```yaml
dependencies:
  aud_audio_vst3:
    git:
      url: git@github.com:audaudio/aud_audio_vst3.git
      tag_pattern: "{{version}}"
    version: ^0.4.0
```

## Verwendung

`aud_audio_vst3.dart` ist das Ende des Editors im Shell-Protokoll zwischen
dem Plugin und seinem Editor-Prozess: JSON-Nachrichten, von
`AudShellCodec` gerahmt, über das Socket, das das Plugin dem Editor als
File-Deskriptor 3 übergibt (`AudShellClient.fromFd`, gelesen und
geschrieben von `AudShellFd` über FFI, da `dart:io` kein geerbtes Socket
öffnet), oder über ein Unix-Domain-Socket, auf dem das Plugin lauscht
(`AudShellClient.connect`). `example/aud_audio_vst3_example.dart` spielt
beide Enden in einem Prozess durch: Ein Stellvertreter des Plugins lauscht
auf einem Unix-Domain-Socket, der Client des Editors verbindet sich,
stellt sich vor und sendet eine Parameteränderung als `AudCommand`:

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

- `AudShellClient.fromFd(fd, hello)` und `AudShellClient.connect(path,
  hello)` verbinden sich und senden das `AudShellHello` mit dem Token, mit
  dem das Plugin den Editor gestartet hat; `messages` liefert die
  Nachrichten des Plugins und endet, wenn das Plugin das Socket schließt,
  `send(message)` schickt eine Nachricht gerahmt an das Plugin, `close()`
  beendet beide Richtungen.
- Vom Plugin: `AudShellWelcome` (die `AudShellParam`s des Dokuments, Größe
  und Skalierung des Editors, die Presets als `AudShellPresetInfo`s und das
  aktuelle, dazu die `settings` des Editors), `AudShellPreset` (das Plugin
  spielt ein anderes Preset),
  `AudShellParamValue` (ein Parameter hat sich im Plugin geändert),
  `AudShellInput` (ein Eingabe-Ereignis der View des Plugins, von einer
  `AudShellInputKind`), `AudShellPlace` (wo die View des Plugins auf dem
  Bildschirm liegt), `AudShellShow`, `AudShellHide` und `AudShellRemove`.
- An den Editor: `AudShellClose` (beenden); das Plugin dieses Pakets
  sendet es nicht, es beendet stattdessen die Verbindung.
- An das Plugin: `AudShellHello`, `AudShellMidi` (MIDI-1.0-Bytes, die das
  Plugin spielt und an die DAW sendet), `AudShellSelectPreset`,
  `AudShellCommand` (ein `AudCommand` aus `aud_audio_core` mit dem
  Zeitstempel der Eingabe dahinter), `AudShellGesture`
  (`AudShellGesturePhase.begin` und `end` einer Automations-Bearbeitung),
  `AudShellCursor` und `AudShellSettings` (die Einstellungen des Editors für
  die Instanz als Text in seinem eigenen Format, die das Plugin mit dem
  Projekt der DAW speichert und in jedem Welcome zurückgibt;
  Protokollversion 3, Ticket 38).
- Jede Nachricht nennt die Plugin-Instanz (`instance`), zu der sie gehört;
  `AudShellMessage.fromJson` liest, was `toJson` schreibt.
- `AudShellCodec.encode(message)` rahmt eine Nachricht: eine 4-Byte-Länge
  in Little Endian, dann so viele Bytes UTF-8-JSON, höchstens
  `AudShellCodec.maxFrame` (16 MiB). `AudShellCodec.decoder()` zerlegt
  einen Byte-Strom in Nachrichten und beendet ihn mit einer
  `FormatException` bei einem größeren Rahmen oder bei Text, der keine
  Nachricht ist. Die Seite des Plugins (`src/aud_vst3_socket.cpp`) rahmt
  genauso.
- `audShellProtocolVersion` ist die Protokollversion, die Hello und
  Welcome tragen, `audAudioVst3Version` die Version des Pakets.

- In beide Richtungen `AudShellGraph`, der Graph der Instanz: Mit
  `AudRemoteGraph.open(AudShellGraph.link(client.messages, client.send,
  instance: instance))` ändert der Editor, was die DAW spielt, sobald die
  Begrüßung Version 4 nennt. Seine vorübergehenden Knoten (`isTemporary`) stehen in
  keinem Projekt und melden das der DAW nicht als geändert; sie gehen, wenn die
  Verbindung endet: unter Windows mit der Ansicht, unter macOS, wo der Editor ohne
  Ansicht weiterlebt, mit seinem Prozess oder der Instanz, ebenso auf beiden bei
  einem Editor, der bleibt. `AudShellTransport` nennt ihm Tempo, Beat und
  Sample-Position, solange seine Ansicht offen ist, und einem Editor, der bleibt, die
  ganze Zeit; `AudShellMidi` nimmt eine solche Position (`at`) und geht mit `hostOnly`
  nur an die DAW.
- Die MIDI-Ports, sobald die Begrüßung sie nennt (`midiPorts`, `hasRemoteInput`):
  `AudShellPortNames` benennt die weiteren Ausgänge, `AudShellMidi.port` spielt
  einen, `AudShellRemoteMidi` bringt den zweiten Eingang, `AudShellMidiStatus`
  zählt, was verloren ging.
- Spielen mehrere Quellen eines Editors einen dieser Ausgänge, nennt
  `AudShellMidi.source` sie (`mergesSources` der Begrüßung): Ein Ton, den zwei von
  ihnen spielen, ist dann auf der Spur eine Note.
- Ab Version 7 nennt die Begrüßung die Audio-Eingänge des Plugins und die, welche die
  DAW eingeschaltet hat (`audioInputs`, `audioInputsOn`); `AudShellAudioInputs` folgt,
  wenn sich das ändert, höchstens zehnmal in der Sekunde. Eine DAW schaltet oft alle
  auf einmal, „an“ sagt also nicht, dass etwas dorthin geleitet ist.

## Grenzen

- macOS auf Apple Silicon und Windows auf x86-64; keine andere Plattform
- Unter Windows, das einem Prozess kein Socket als Dateideskriptor
  übergibt, werfen `AudShellFd.open` und damit `AudShellClient.fromFd`
  einen `UnsupportedError`; `AudShellFd.open(fd, windows: true)`
  verweigert auf jeder Plattform, für Tests. Der Editor verbindet sich dort
  mit `AudShellClient.connect`.
- Ohne `editor` in `plugin.json` zeigt das Plugin die generische View der
  DAW
- Den Test-Host (`host.js`), den RealtimeSanitizer und `--editor` gibt es
  nur unter macOS; unter Windows kann `host.js` nur `--ports`, `--inputs` und
  `--stays`
- Was eine DAW an einen Audio-Eingang schickt, den sie nicht eingeschaltet hat, ist
  nicht zu hören: Ein Plugin verarbeitet nur eingeschaltete Busse, so sagt es das SDK.
  Versionen vor 1.6.0 nahmen es an
- Ein Projekt, das mit mehr Audio-Eingängen gespeichert wurde, als das Plugin hat, etwa
  von einer neueren Version, spielt den Graphen des Plugins und behält seinen eigenen
- Eine DAW fragt über `IMidiMapping` nach den Controllern des zweiten
  MIDI-Eingangs; `IMidiMapping2` wird nicht beantwortet

## Dokumentation

- [doc/plugin-bundle.md](doc/plugin-bundle.md): die drei Dateien, die eine
  App dem Paket übergibt - `plugin.json`, das Graph-Dokument und seine
  Presets
- `src/third_party/NOTICES.md`: die Notices der eingebundenen Teilmenge
  des VST3 SDK 3.8.1 (MIT) in `src/third_party/vst3sdk`
- Die Guides in [doc/guides](doc/guides) und die Blogbeiträge in
  [doc/de/blog](doc/de/blog)
- Die Änderungen je Version in [CHANGELOG.md](CHANGELOG.md)

## Funktionsweise

- Das Plugin (`src/`): ein Single-Component-Instrument, das das
  Graph-Dokument der App mit `aud_host_render` rendert.
  - Presets: die Programmliste und der gestufte Parameter "Preset"; ein
    Preset wendet seine Node-Presets auf einem Control-Thread an.
  - Parameter: die Graph-Parameter, die die Konfiguration aufführt, unter
    ihren stabilen Ids, und Regler, die beim Bewegen MIDI-Control-Changes
    senden.
  - MIDI: Noten und Poly Pressure der DAW und über `IMidiMapping` ihre
    Control Changes, Channel Pressure und Pitch Bend auf 16 Kanälen
    erreichen den Event-Eingang des Graphen zu ihren Sample-Offsets; der
    Referenz-Node `aud.graph.channel_split` schickt jeden Kanal zu seinem
    Node.
  - Transport: Tempo, Taktart und Position der DAW; steht die DAW, läuft
    der Transport in ihrem Tempo weiter, damit tempo-synchrone Modulation
    in Bewegung bleibt.
  - Zustand: das Preset, die Parameterwerte und die bewegten Regler als
    JSON, nie ein Pfad. Offline-Rendering wartet auf das Instrument eines
    Presets.
  - Assets: der Content der App, in der das Plugin liegt, gefunden über den
    Link, über den eine DAW es lädt, oder über die Bundle-Id der App.
  - Symbol-Hygiene (plugin-004): das Bundle exportiert nur die drei
    VST3-Einstiegspunkte; die Node-Pakete sind mit versteckten Symbolen
    hineinkompiliert.
- Der Build (`scripts/build-plugin.js`): das eingebundene SDK, der Graph,
  die Node-Pakete nach Rezepten gemäß ihren Build-Hooks (sfizz und
  QuickJS-ng aus ihren Manifesten), `Info.plist`, `moduleinfo.json`, die
  Notices, eine Signatur mit Hardened Runtime.
- Das Beispiel-Plugin (`example/plugin`): ein Oszillator durch ein Filter,
  die eigenen Nodes des Graphen, für die Tests.
- Der Test-Host (`test/host/aud_vst3_host.mm`): lädt ein Bundle wie eine
  DAW und prüft, dass jedes Preset offline klingt, die Programmliste, das
  MIDI-Mapping, den Zustand über zwei Instanzen und die Zeit von
  Echtzeit-Blöcken; auf Wunsch schreibt er den Klang jedes Presets als WAV.
  Mit `--editor` zeigt er den Editor in einem Fenster, das keinen Fokus
  nimmt, wartet auf seine Frames, klickt hinein und erwartet die Noten des
  Editors am Event-Ausgang des Plugins und für jeden Klick einen neuen
  Frame - auch wenn andere Prozesse die geteilten Surfaces in Benutzung
  halten, während eines Live-Resize, nach einer Größenänderung ohne
  `onSize`, unter einem verdeckenden Fenster und mit einer gehaltenen Note,
  wenn der Editor beendet wird.
- Der Editor (Entscheidung plugin-003, Variante S;
  `src/aud_vst3_editor.mm`): die Flutter-App, die die Konfiguration unter
  `editor` nennt, von `build-plugin.js --editor <app>` in
  `Contents/Helpers` des Bundles kopiert. Ein Editor-Prozess bedient jede
  Instanz eines Plugin-Builds in der DAW, eine Flutter-View je Instanz,
  gezeigt über geteilte IOSurfaces. Das Plugin startet ihn mit einem
  verbundenen Socket als File-Deskriptor 3 und findet seine Surfaces unter
  einem Mach-Namen mit dem `appGroup` der Konfiguration als Präfix, damit
  ein sandboxed Editor beide erreicht (Entscheidung plugin-007). Der Editor
  spielt MIDI über das Plugin, das es auch an seinem Event-Ausgang an die
  DAW sendet, und wählt das Preset des Plugins. Das Plugin pausiert den
  Editor nur, solange sein Fenster unsichtbar, minimiert oder auf einem
  anderen Space ist, sendet jede Änderung von Position, Größe oder Skalierung
  innerhalb von 0,1 s und beendet die Noten, die der Editor hält, wenn der
  Editor endet. Plugin und Editor schreiben Sichtbarkeitswechsel, verspätete
  Frames und Stockungen ins Unified Log; `AUD_VST3_LOG=<file>` sammelt ihre
  Zeilen in einem Test.
- Windows (Ticket 38, Entscheidungen plugin-008 und plugin-009): Das Bundle
  ist eine x86-64-DLL in `Contents\x86_64-win`, gebaut vom clang++ aus
  Visual Studio gegen die statische C++-Runtime; sie exportiert nur
  `GetPluginFactory`, `InitDll` und `ExitDll`, was der Build prüft. Eine App
  baut es in ihren eigenen Ordner und verlinkt es per Junction in einen
  VST3-Ordner; das Plugin findet Inhalte und Editor über
  `containing-folder:<path>` in `plugin.json`. Der Editor ist ein
  Programm (`editor`: `containing-folder:<exe>`), das das Plugin für jede
  offene View in einem Job-Objekt mit `--plugin-editor --socket <path>
  --token <hex> --instance <n> --parent <window>` startet: Es macht seine
  Flutter-View zum Kind des Plugin-Fensters und spricht über ein
  Unix-Domain-Socket in `%TEMP%` (`src/aud_vst3_editor_win.cpp`). Die Logs
  gehen an die Debug-Ausgabe (`OutputDebugString`).

- Der geänderte Graph: Die Transaktionen eines Editors laufen auf dem
  Kontroll-Thread, während die DAW spielt. Danach hält der Zustand das Dokument
  und trägt die Kopf-Version 3, die Plugins vor 1.1.0 ablehnen; jeder andere
  Zustand öffnet dort wie bisher.
- Die Eingänge: `inputs` in `plugin.json` gibt dem Plugin bis zu sechzehn
  Stereo-Hilfsbusse, „Input 01“ bis „Input 16“, oder „Input“, wenn es nur einer ist. Sie
  sind aus, bis die DAW sie einschaltet, und jeder ist der Eingangsbus des Graphen mit
  derselben Nummer; die meisten DAWs zeigen sie als Sidechains. Ein Eingang, der aus ist,
  keine Puffer hat oder den die DAW weglässt, ist Stille. Ein Projekt, das mit weniger
  Eingängen gespeichert wurde, lädt, und seine Eingänge sind die ersten.
- `host.js --inputs` startet das Plugin aus `test/host/inputs` mit sechzehn
  Audio-Eingängen und ebenso vielen MIDI-Ausgängen: Ein Ton an jedem Eingang kommt aus
  seinem Bus und aus keinem anderen, nur was an ist, ist zu hören, und der Editor
  erfährt, was die DAW geschaltet hat. Eine Note an Ausgang k kommt als Ton an Eingang k
  zurück, wo ihn zwei Rekorder aufnehmen; die Dateien werden wieder gelesen. Danach lädt
  das Plugin aus `test/host/graph` ein Projekt der Version 1.5.0, mit einem Eingang und
  mit sechzehn. `host.js --write-project` speichert ein solches Projekt.
- `host.js --graph` prüft den geänderten Graphen und den einen Eingang mit einem Editor, der den Graphen ändert, während
  Blöcke von 128 Frames in Echtzeit laufen.
- Die MIDI-Ports: Mit `midiPorts` in `plugin.json` gibt es so viele Event-Ausgänge
  hinter „MIDI Out“, die der Editor benennt und einzeln spielt; die DAW hört
  `kIoTitlesChanged` einmal je Änderung, und der Zustand behält die Namen. Mit
  `remoteInput` gibt es einen zweiten Event-Eingang unter diesem Namen, dessen
  Noten, Controller, Druck und Pitchbend mit ihrer Sample-Position an den Editor
  gehen und nicht in den Graphen; seine Controller sind bis zu 2.080 weitere
  versteckte Parameter. Mit beidem ist das Ausklingen unendlich, damit eine DAW eine
  stille Instanz weiter verarbeitet. Was in der Event-Liste der DAW keinen Platz
  hat, geht mit dem nächsten Block hinaus.
- `host.js --ports` startet das Plugin aus `test/host/ports`: Sein Editor benennt 64
  Ausgänge, spielt sie zu ihren Frames und beantwortet den zweiten Eingang; beide
  Plattformen prüfen dasselbe (`test/host/aud_vst3_port_checks.hpp`).
- Ein Editor, der bleibt (`"editorLifetime": "instance"`): Er gehört seiner Instanz
  und keiner Ansicht. Er startet mit der ersten Ansicht oder mit `setActive`, wenn der
  Zustand einen Graphen eines Editors enthält, und endet mit `terminate`. Unter Windows
  wartet eine Ansicht, die geht, höchstens 300 ms, bis der Editor ihr Fenster verlassen
  hat (`hide`, `hidden`). Ein Zustand, den die DAW zurückholt, bringt ihm eine neue
  Begrüßung. `host.js --stays` prüft es (`test/host/aud_vst3_stay_checks.hpp`),
  misst den Weg vom zweiten Eingang zum Editor und zurück, auch während der
  UI-Thread beschäftigt ist, und füllt die Event-Liste der DAW.
- Das Versuchs-Plugin (`test/trial`, `scripts/trial.js`): kein Teil der Shell,
  sondern ein Plugin, das in `AudPortTrial.log` im Home-Ordner aufschreibt, was
  eine DAW mit 64 MIDI-Ausgängen, zwei weiteren MIDI-Eingängen und bis zu 64
  Audio-Eingängen tut. Seine Schalter sind Parameter in der generischen View der
  DAW (`test/trial/README.md`).

## Status

Vor 1.0 - die API kann sich zwischen Minor-Versionen ändern. Das
Shell-Protokoll steht bei Version 7.

## Mitwirken

Tickets laufen über den `gg`-Workflow: siehe den
[Develop Guide](doc/guides/develop-guide.md) und den
[Review Guide](doc/guides/for-ai/ai-review-guide.md). Bauen und testen:

```bash
node scripts/build-plugin.js
node scripts/host.js
node scripts/validate.js
node scripts/test-native.js
```

`build-plugin.js` baut das Beispiel-Plugin nach `build/vst3`; eine App baut
ihr eigenes mit `--config <plugin.json> --package-config
<.dart_tool/package_config.json>`, kopiert ihre Editor-App mit
`--editor <app>` ins Bundle und signiert es mit `--sign <identity>`
(`--out`, `--install`, `--rtsan`, `--watchdog`). `host.js` baut das
Beispiel-Plugin und startet den Test-Host darauf oder auf dem Bundle, das
es bekommt (`--wav <dir>`, `--presets n`, `--realtime-seconds s`,
`--editor s` mit `--snapshot <png>`, `--click x,y`, `--clicks n`,
`--click-pause s`, `--cover`, `--hold-surfaces` und `--hold-seconds s`,
`--resize-steps n`, `--reframe`, `--occlude`, `--kill-editor` und
`--loopback`, ein Synthesizer hinter dem Plugin, dessen Töne an seinem
Eingang zurückkommen).
`validate.js` startet den Validator des SDK auf den Bundles in
`build/vst3` oder auf den angegebenen. `test-native.js` baut und startet
die Unit-Tests des nativen Codes in `test/native`. `reaper-test.js` testet
ein installiertes Plugin in REAPER: gefunden, offline mit Presets
gerendert (`--render 0,13,27 --presets 28`), live gespielt, sein Preset
mit dem Projekt wiederhergestellt, sein Editor gezeigt und aufgenommen
(`--plugin <name>`, `--show-editor s`). `trial.js` baut das Versuchs-Plugin,
prüft mit `--check` seine MIDI-Busse und kopiert es mit `--install` in den
VST3-Ordner. `vendor-vst3sdk.js` übernimmt die
Teilmenge des VST3 SDK nach `src/third_party/vst3sdk` und schreibt
`src/third_party/NOTICES.md`.

Unter Windows nehmen die Skripte clang++, lld-link und llvm-readobj aus dem
LLVM von Visual Studio (Komponente „C++-Clang-Compiler für Windows");
`build-plugin.js --install` kopiert das Bundle nach
`%LOCALAPPDATA%\Programs\Common\VST3`, das REAPER und Cubase durchsuchen.
`build-plugin.js`, `validate.js`, `test-native.js`, `reaper-test.js`,
`trial.js`, `host.js --ports`, `host.js --inputs`, `host.js --stays` und
`vendor-vst3sdk.js` laufen dort.

## Lizenz

MIT - siehe [LICENSE](LICENSE). Die eingebundene Teilmenge des VST3 SDK
ist ebenfalls MIT; siehe `src/third_party/NOTICES.md`.
