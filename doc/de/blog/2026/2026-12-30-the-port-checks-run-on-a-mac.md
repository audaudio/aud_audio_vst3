<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Die Prüfungen der Ports laufen auf einem Mac

## Motivation

- Version 1.2.0 gab dem Plugin MIDI-Ausgänge und einen zweiten Eingang, gezeigt
  mit einem Test-Editor und nur unter Windows. Der Code des Editors für den Mac
  war damit noch nie übersetzt worden
- Was der Nutzer einer DAW hört, hängt davon ab, dass beide Plattformen dasselbe
  tun

## Strategie

- Die Prüfungen gibt es einmal; der Mac-Host steuert sein Fenster und seine Run
  Loop bei
- Wo sich die Plattformen mit Absicht unterscheiden, sagt der Host es den
  Prüfungen
- Was die Runde gefunden hat, ist im gemeinsamen Code behoben, nicht einmal je
  Plattform

## Die Prüfungen auf einem Mac

- `node scripts/host.js --ports` baut das Plugin von `test/host/ports` mit seinem
  Editor als App und startet die 26 Prüfungen in `aud_vst3_host.mm`
- Auf einem Mac lebt ein Editor ohne Ansicht noch zehn Sekunden weiter, und so
  lange klingen die Noten, die er hält; unter Windows endet beides mit der
  Ansicht. `PortPlatform::editorStaysMs` sagt es der Prüfung der gehaltenen Noten.
  Ein Editor, der sofort still sein soll, beendet seine Noten bei `hide`
- `--block n` nimmt die Frames eines Blocks, `--busy` hält den UI-Thread vier
  Fünftel der Zeit beschäftigt
- `host.js --graph` erwartete noch genau Version 4 des Shell-Protokolls; jetzt
  nimmt es jede ab 4, mit der der Graph kam

## Der Weg des zweiten Eingangs

Von einer Note am zweiten Eingang bis zur Antwort des Editors an einem Ausgang,
je 200 Noten:

| Block | UI-Thread | Mitte | Längster |
| --- | --- | --- | --- |
| 128 | frei | 65 Frames | 128 Frames (2,7 ms) |
| 512 | frei | 256 Frames | 512 Frames (10,7 ms) |
| 128 | beschäftigt | 208 Frames | 512 Frames (10,7 ms) |
| 512 | beschäftigt | 257 Frames | 608 Frames (12,7 ms) |

- Die Nachrichten gehen durch den UI-Thread der DAW. Das kostet so viel, wie der
  Thread aufgehalten wird, und nicht mehr

## Das Log

- Ein Editor, der mehr schickte, als Platz war, füllte das Log mit einer Zeile je
  abgelehnter Nachricht, 11.810 in einem Lauf der Prüfungen
- Jetzt schreibt `Plugin::editorMidi` die Zeile, für beide Plattformen und
  höchstens einmal in der Sekunde; bei einem Editor der Version 5 schreibt sie
  die Sitzung mit den Zählern
- Eine Prüfung zählt die Zeilen

## Offene Punkte

- Die Änderung am Log betrifft einen Aufruf in `aud_vst3_editor_win.cpp`, der
  unter Windows noch nicht übersetzt ist
- Was Cubase und REAPER von den Namen und dem zweiten Eingang zeigen, wird von
  Hand angesehen
