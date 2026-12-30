<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Vierundsechzig Ausgänge und eine Fernsteuerung

## Motivation

- Eine DAW sah einen MIDI-Ausgang des Plugins. Was ein Editor mit vielen Stimmen
  spielt, landete auf einer Spur
- Noten und Controller der DAW erreichten den Graphen und nie den Editor

## Strategie

- Die Ausgänge, ihre Namen, der Platz für Nachrichten mit einer Zeit und der
  zweite Eingang kommen aus `aud_audio_plugin`; die Shell gibt Busse, Parameter
  und das dazu, was die DAW erfährt
- Ein Plugin, dessen `plugin.json` nichts davon verlangt, ist, was es war

## Die Ausgänge

- `"midiPorts"` weitere Event-Ausgänge hinter „MIDI Out“, als Hilfsbusse und von
  selbst aktiv, von Anfang an und gleich, in welchem Zustand: Eine DAW zählt sie
  einmal
- Der Editor benennt sie. Die DAW hört `kIoTitlesChanged` einmal je Änderung und
  nie für dieselben Namen. Die Namen eines Zustands sind da, wenn `setState`
  zurückkehrt; die DAW hört davon nach dem Aufruf
- Jedes Event trägt den Bus, an dem es hinausgeht, Noten und Druck als Events,
  Controller, Kanaldruck und Pitchbend wie bisher

## Der zweite Eingang

- `"remoteInput"` legt ihn hinter „MIDI In“. Seine Noten und sein polyphoner Druck
  kommen als Events; für Controller hat er bis zu 2.080 eigene versteckte
  Parameter, die `IMidiMapping` für Bus 1 nennt
- Was dort ankommt, geht mit seiner Sample-Position an den Editor, am UI-Thread
  der DAW vorbei. War dieser Thread je 10 ms beschäftigt, brauchte eine Antwort im
  Mittel 17 ms; jetzt sind es 7 ms

## Ein Plugin, das eine DAW befragt

- `node scripts/trial.js` baut „Aud Port Trial“ mit 64 Ausgängen, zwei weiteren
  Eingängen und bis zu 64 Audio-Eingängen und schreibt auf, was eine DAW fragt und
  tut
- `trial.js --check <bundle>` sieht sich die MIDI-Busse eines beliebigen Plugins an

## Nachweis

- `node scripts/host.js --ports`: Ein Editor benennt die Ausgänge, spielt sie und
  beantwortet den zweiten Eingang. 1.400 Antworten gehen genau 3.840 Frames hinter
  ihrer Ursache hinaus, 6.400 Controller mit einer Zeit verlassen 64 Ausgänge,
  8.192 von 8.768 finden Platz und der Rest wird gezählt, und ein Editor, der
  endet, lässt keine Note offen
- Der Weg vom zweiten Eingang zum Editor und zurück dauert im Mittel 2,6 ms bei
  Blöcken von 128 Frames und 5,5 ms bei 512; einzelne brauchten auf einem
  ausgelasteten Rechner bis zu 47 ms
- Der Validator besteht 537 Tests, mit den Ausgängen und ohne

## Offene Punkte

- Die Teile für Windows sind nicht kompiliert: Der Editor-Client hat Code an eine
  Datei abgegeben, die beide Plattformen teilen, und der Test-Host hat einen
  kleinen Bruder für Windows
- Keine DAW hat die Shell mit Ausgängen gesehen. Das Versuchs-Plugin hat sechs
  Fragen an eine
- Der Weg zurück, vom Editor in das Plugin, geht noch über den UI-Thread
