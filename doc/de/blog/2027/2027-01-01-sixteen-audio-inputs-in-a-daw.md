<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Sechzehn Audio-Eingänge in einer DAW

## Motivation

- Die Shell bot einer DAW einen Stereo-Hilfseingang. Ein Plugin, das aufnimmt, konnte
  eine Spur der DAW nach der anderen nehmen
- Um die Mikrofone eines Instruments oder mehrere Instrumente zugleich aufzunehmen,
  braucht jedes einen eigenen Eingang, und alle müssen am selben Frame beginnen
- Ein Editor, der auf Ton wartet, muss wissen, ob die DAW seinen Eingang
  eingeschaltet hat

## Strategie

- Die Zahl kommt aus `inputs` in `plugin.json`, 0 bis 16, und die Busse sind von
  Anfang an da: Eine DAW zählt sie einmal
- „Input 01“ bis „Input 16“ mit zwei Ziffern, denn eine DAW sortiert Busse vielleicht
  nach Namen. Der einzige Eingang eines Plugins bleibt „Input“, damit bestehende
  Projekte ihn finden
- Alle sind Hilfsbusse und aus, wie es der eine war. Für ein Plugin, das einen
  Eingang oder keinen verlangt, ändert sich nichts
- Die Arbeit tut, was `aud_audio_plugin` bietet: Eingang n ist ein Eingangsbus des
  Graphen, und Stille steht für das, was fehlt
- Der Beweis ist eine Schleife: Was das Plugin an einem Ausgang spielt, kommt an einem
  Eingang zurück

## Die Busse

- `setBusArrangements` nimmt bis zu so viele Eingänge, jeden in Stereo
- `activateBus` merkt sich ein Bit je Eingang, das `process` und die Sitzung des
  Editors lesen. Eine negative Nummer lehnt es selbst ab, denn die Klasse des SDK
  läse dort ihre Liste
- `process` kopiert jeden Eingang, der an ist und zwei Puffer hat. Die Kopie ist
  nötig: Eine DAW gibt für einen Eingang und den Ausgang vielleicht dieselben Puffer
- Ein Eingang ist still, wenn er aus ist, wenn er keine Puffer hat oder wenn die DAW
  weniger Busse bringt, als es gibt. Kein Block wird deswegen abgelehnt
- Die Stille-Merker einer DAW werden nicht gelesen. Ein falscher wäre ein Loch in
  einer Aufnahme, und eine Kopie kostet wenig

## Aus heißt jetzt still

- Bisher nahm die Shell den Ton ihres Eingangs auch, wenn die DAW ihn nicht
  eingeschaltet hatte. Jetzt nicht mehr, denn das SDK sagt, dass ein Plugin nur
  eingeschaltete Busse verarbeitet
- Eine DAW, die Ton schickt, ohne den Bus einzuschalten, ist nicht mehr zu hören. Der
  Editor zeigt es: Kein Eingang ist an

## Die Prüfungen

- `host.js --inputs` läuft unter macOS und Windows mit denselben Prüfungen. In jeden
  Eingang geht ein Ton eigener Frequenz, und der Graph gibt jedem einen eigenen
  Pegel; die Pegel am Ausgang sagen also, welcher Eingang aus welchem Bus kam
- Ein Editor spielt an jedem von sechzehn MIDI-Ausgängen eine Note. Der Host schickt
  sie als Ton in den Eingang derselben Nummer zurück, wo zwei Rekorder alle sechzehn
  Eingänge in einer Aufnahme nehmen. Die Dateien werden wieder gelesen: Jeder Ton ist
  in seiner Datei, vom ersten Frame an, und in keiner anderen
- Ein Projekt, das Version 1.5.0 mit einem Eingang gespeichert hat, lädt in dasselbe
  Plugin mit sechzehn. Ein zweites Mal wiederhergestellt, während es spielt, ändert es
  kein Sample

## Aktualisierte Abhängigkeiten

- `aud_audio_plugin` mit sechzehn Eingängen und Version 7 des Shell-Protokolls
- `aud_audio_file` ist eine neue Entwicklungsabhängigkeit: Sein Rekorder steckt im
  Testplugin, und sein Leser öffnet, was aufgenommen wurde

## Ergebnis

- Alle Läufe des Test-Hosts bestehen auf einem Mac, ebenso der Validator des SDK ohne
  Eingang, mit einem und mit sechzehn

## Offene Punkte

- Unter Windows ist davon noch nichts gelaufen
- Noch keine DAW hat ein Plugin mit dieser Version gezeigt. Ein Testplugin mit
  denselben Bussen zeigte Cubase mit allen sechzehn Eingängen
- Eine DAW, die nur Mono-Eingänge bietet, wird abgelehnt wie bisher
- Ein Projekt, das mit sechzehn Eingängen gespeichert wurde, spielt in einer älteren
  Version mit einem Eingang den Graphen des Plugins und behält seinen eigenen
