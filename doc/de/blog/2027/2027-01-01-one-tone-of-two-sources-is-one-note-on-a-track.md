<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Ein Ton aus zwei Quellen ist auf einer Spur eine Note

## Motivation

- Ein Editor darf einen MIDI-Ausgang seines Plugins von mehreren Stellen aus
  spielen. Spielten zwei von ihnen dieselbe Taste, nahm eine DAW zwei Noten
  übereinander auf, und das erste Note-off schnitt beide ab

## Strategie

- Weitergeben, was der Editor darüber sagt, wer spielt, und die Regeln
  `aud_audio_plugin` überlassen
- Es dort beweisen, wo es zählt: am Event-Bus, den ein Host liest

## Was sich geändert hat

- Die Begrüßung sagt `mergesSources`
- `source` einer Nachricht `midi` und die Nachricht `portRetrigger` gehen an den
  Kern. Eine Quelle oder eine Kanalmaske, die keine ist, wird abgelehnt
- `host.js --ports` hat die Prüfung `portMerge`: Der Test-Editor spielt einen
  Ton aus zwei Quellen an drei Ausgängen, eine halbe Sekunde voraus. Der erste lässt
  das zweite Note-on weg, der nächste schlägt den Ton neu an, der dritte bekommt
  die Nachrichten ohne Quelle

## Aktualisierte Abhängigkeiten

- `aud_audio_plugin` führt zusammen, was mehrere Quellen an einem MIDI-Ausgang
  spielen

## Ergebnis

- Auf dem Mac zählt der Host am Bus des ersten Ausgangs ein Note-on und ein
  Note-off, zu ihren Frames, und am zweiten das Note-off vor dem Note-on
  desselben Frames. Die Prüfung besteht auch unter Windows
- Das Lesen des MIDI eines Editors und die Prüfung liegen in den Teilen, die beide
  Plattformen teilen; nichts davon ist für Windows allein geschrieben

## Offene Punkte

- Wie eine DAW die Noten eines solchen Ausgangs zeichnet, hat noch niemand
  angesehen
