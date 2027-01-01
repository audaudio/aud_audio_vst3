<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# MIDI-Ausgänge, die der Editor benennt

## Motivation

- Eine DAW nimmt auf einer MIDI-Spur auf, was ein Editor spielt. Mit einem
  Event-Ausgang landet jede Stimme auf derselben Spur
- Ein Editor, der einem Controller oder einer anderen Spur antwortet, braucht
  MIDI, das ihn erreicht und nicht den Graphen
- Eine DAW zählt die Busse eines Plugins einmal, wenn sie es lädt. Sie können
  also nicht mit dem kommen und gehen, was ein Editor zeigt

## Strategie

- Zuerst ein Testinstrument: Was DAWs mit vielen Ausgängen, Namen und einem
  zweiten Eingang tun, wurde gemessen, bevor sich die Shell änderte
- Die Ausgänge kommen aus `midiPorts` in `plugin.json` und sind von Anfang an da;
  der Editor benennt sie nur
- Der zweite Eingang ist ein Hilfsbus für Events mit dem Namen aus `remoteInput`
- Version 5 des Shell-Protokolls von `aud_audio_plugin`
- Ein Satz Prüfungen gegen die Schnittstellen des SDK, ein dünner Host je
  Plattform

## Das Testinstrument

- `test/trial`: vier Klassen in einem Bundle mit 64 Ausgängen und 0, 2, 16 oder
  64 Eingängen, gebaut von `node scripts/trial.js`
- Der Host der Busprüfung listet die Busse, verarbeitet Blöcke, zählt, was jeden
  Ausgang verlässt, und vergleicht die Namen, die ein Zustand zurückbringt
- `validate.js` nimmt die Ausgabe von 4.160 Parametern auf

## Ausgänge und Namen

- `initialize` legt "Port 1" bis "Port 64" hinter "MIDI Out" an, als Hilfsbusse
  und von Anfang an aktiv
- Die Nachricht `portNames` des Editors setzt die Namen; die DAW erfährt eine
  Änderung einmal, mit `kIoTitlesChanged`, und das Projekt gilt als geändert
- `setState` gibt den Ausgängen die Namen des Zustands und meldet sie nach dem
  Aufruf
- `busIndex` eines Events ist der Ausgang, den der Editor genannt hat

## Der zweite Eingang

- Noten und Druck seines Busses gehen mit der Sample-Position ihres Frames an
  `Engine::pushRemote`, nicht in den Graphen
- Ein zweiter Satz versteckter Controller-Parameter, den `IMidiMapping` für Bus 1
  nennt, bringt Controller, Druck und Pitch Bend auf demselben Weg
- Eine Instanz mit Ausgängen oder einem zweiten Eingang meldet einen Ausklang ohne
  Ende: Die DAW verarbeitet sie weiter, während ihre Spur still ist

## Die Prüfungen

- `node scripts/host.js --ports` baut das Plugin von `test/host/ports`, legt
  `port_editor.dart` hinein und startet `aud_vst3_port_checks.cpp` in
  `aud_vst3_host_win.cpp`
- 25 Prüfungen: die Busse und Namen, eine Meldung, jedes Event an seinem Ausgang
  und Frame, Stille, der Platz von 64 Ausgängen, die Zähler, gehaltene Noten, die
  enden, der Zustand und der zweite Eingang zum Editor und zurück
- Auf einem PC dauert der Weg hin und zurück bei Blöcken von 512 in der Mitte 369
  und höchstens 993 Frames; eine Antwort 9.600 Frames später verlässt den Ausgang
  an ihrem Frame

## Offene Punkte

- Der Mac-Host führt die Prüfungen noch nicht aus
- Was Cubase und REAPER von den Namen und dem zweiten Eingang zeigen, wird von
  Hand angesehen
