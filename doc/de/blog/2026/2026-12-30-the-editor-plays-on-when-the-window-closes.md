<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Der Editor spielt weiter, wenn das Fenster schließt

## Motivation

- Der Editor einer Instanz endete mit seiner Ansicht: unter Windows sofort, auf dem
  Mac nach zehn Sekunden. Ein Plugin, das dort seine Noten macht, schwieg bei
  geschlossenem Fenster und in einem gerade geöffneten Projekt

## Strategie

- Was einer Ansicht gehörte, gehört der Instanz: der Prozess, der Socket, die
  Aufsicht über beide und was die DAW ändert. Eine Ansicht ist dort zu Gast
- Es ändert sich nur ein Plugin, das es verlangt: `"editorLifetime": "instance"` in
  `plugin.json`

## Wann er startet und endet

- Mit der ersten Ansicht, wie bisher; von da an bleibt er
- Mit `setActive`, ohne Ansicht, bei einer Instanz, deren Zustand einen Graphen
  enthält, den ein Editor gemacht hat. Nicht mit `initialize`, das eine DAW auch für
  einen Scan aufruft. Eine neue Instanz und ein Projekt von früher starten keinen
  Prozess
- Mit `terminate` endet er. Eine Instanz aus- und einzuschalten lässt ihn in Ruhe.
  Nach einem Absturz ist er in zwei Sekunden zurück; einer, der ohne offenes Fenster
  fünfmal in Folge binnen zehn Sekunden nach dem Start endet, wartet auf die nächste
  Ansicht
- Ein Zustand, den die DAW inzwischen zurückholt, etwa mit einem Undo, bringt dem
  Editor eine neue Begrüßung

## Unter Windows

- Das Fenster des Editors ist ein Kind des Fensters der DAW und würde mit ihm
  sterben. Eine Ansicht, die geht, sagt `hide` und wartet auf `hidden`, höchstens
  300 ms. Dabei beantwortet sie, was Windows zwischen den beiden Fenstern sendet
- Ein Editor, der nicht geht, wird beendet und ohne Ansicht neu gestartet
- Ein Editor mit einem Protokoll unter 6 endet mit seiner Ansicht, wie bisher

## Auf dem Mac

- Ein Prozess bedient alle Instanzen. Die zehn Sekunden zählen ab dem Moment, in dem
  keine Ansicht offen ist und keine Instanz ihn behält

## Was er dann spielt

- Ein Editor, der ohne Fenster spielt, spielt auch, während die DAW beschäftigt ist.
  Das MIDI des zweiten Eingangs erreicht ihn am UI-Thread vorbei: War dieser Thread je
  10 ms beschäftigt, brauchte eine Antwort im Mittel 17 ms, jetzt sind es 7 ms
- Die Event-Liste einer DAW kann voll sein. Was sie nicht nimmt, geht mit dem nächsten
  Block hinaus, in seiner Reihenfolge; eine Note verliert nie ihr Ende. Eine DAW, die
  gar nichts nimmt, hält nichts auf
- Die DAW übergibt die Controller eines Blocks getrennt von seinen Noten. Der Editor
  bekommt sie zusammen, nach der Zeit

## Nachweis

- `node scripts/host.js --stays`: Ein Projekt wird geladen und aktiv gesetzt, und der
  Editor beantwortet ohne Ansicht eine Note am zweiten Eingang. Zehn Ansichten gehen
  auf und zu, während 500 Noten laufen: Keine geht verloren, keine hängt, der Editor
  ist derselbe. Er kommt zurück, nachdem er endete, und nichts bleibt übrig, wenn die
  Instanz oder der Host endet
- Derselbe Lauf misst den Weg vom zweiten Eingang zum Editor und zurück: im Mittel
  1,5 ms bei Blöcken von 128 Frames und 5,5 ms bei 512, einzelne bis 11 ms, mit
  beschäftigtem UI-Thread bis 28 ms
- `host.js`, `--graph`, der Validator und `--ports` bestehen, letzteres jetzt auch auf
  einem Mac

## Offene Punkte

- Die Windows-Hälfte lief mit denselben Prüfungen auf einer Nachbildung der
  Windows-Aufrufe auf einem Mac. Für Windows kompiliert ist sie nicht. Ihre Datei ist
  weitgehend neu, auch für einen Editor, der mit seiner Ansicht endet: Ein Plugin für
  Windows sollte auf `host.js --stays` und `--ports` auf einem PC warten
- Der Weg zurück, vom Editor in das Plugin, geht noch über den UI-Thread
- Einstellungen oder Namen, die der Editor schickt, während die DAW einen Zustand
  zurückholt, kommen dahinter an und gelten, bis der Editor neue schickt. Das Fenster
  ist so lang wie das Laden des Zustands
- Ein echter Editor muss das Fenster selbst verlassen, wenn er `hide` hört, und sein
  Fenster aus `place` nehmen
- Einen Parameter zu ändern braucht weiter eine Ansicht: Gesten gehören zu ihr
