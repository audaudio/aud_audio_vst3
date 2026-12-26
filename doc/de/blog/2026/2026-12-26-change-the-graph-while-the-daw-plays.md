<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Den Graphen ändern, während die DAW spielt

## Motivation

- Der Editor einer Instanz konnte ihren Graphen nicht ändern, nur Parameter und
  Presets
- Das Plugin hatte keinen Audioeingang
- Was der Editor spielte, klang am Anfang des nächsten Blocks, wann immer der kam

## Strategie

- Graph-Sitzung, MIDI mit Zeit und Zustand kommen aus `aud_audio_plugin`; hinzu
  kommt, was VST3 eigen ist: Threads, Busse, der Kopf des Zustands
- Jedes Projekt der Version 1.0.0 bleibt, wie es war, wo möglich in beide
  Richtungen

## Was neu ist

- Der Editor öffnet den Graphen seiner Instanz mit `AudShellGraph.link`, sobald die
  Begrüßung Version 4 nennt
- Die DAW erfährt, dass sich ihr Projekt geändert hat, ob sich die Latenz geändert
  hat, und von jedem Parameter, den sie zeigt
- `inputs` 1 ergänzt den Stereo-Hilfsbus „Input", aus, bis die DAW ihn einschaltet.
  Seine Samples werden kopiert: Eine DAW darf einen Puffer für beides geben
- Noten mit einer Zeit verlassen den Event-Ausgang an ihrem Frame

## Der Zustand

- Ein geänderter Graph wird mit der Kopf-Version 3 geschrieben, bis 64 MB. Ebenso
  ein Zustand über 1 MB
- Alles andere behält Version 2 und öffnet in Version 1.0.0
- Ein Zustand ohne Dokument bringt den Graphen des Bundles zurück

## Nachweis

- `node scripts/host.js --graph`: Ein Editor-Prozess baut eine Stimme und ändert den
  Graphen 200-mal, während Blöcke von 128 Frames in Echtzeit laufen. Von rund 1.000
  Blöcken ist keiner zu spät, der längste braucht 0,05 von 2,67 ms, die erste
  Änderung ist nach 8 ms übernommen
- Eine andere Instanz rendert den gespeicherten Zustand ohne Editor Sample für
  Sample gleich
- Vier Noten mit Zeit kommen an ihren Frames an; die nur für die DAW lassen das Audio
  still
- Ein mit dem Code der Version 1.0.0 aufgenommener Zustand klingt noch wie damals
- Steinbergs Validator besteht 537 Tests, mit und ohne Eingang, und der Graph-Lauf
  besteht in einem Build mit dem RealtimeSanitizer

## Offene Punkte

- Der Windows-Editor bekam dieselben wenigen Zeilen und ist noch nicht übersetzt
- Was eine DAW tut, ist nicht erprobt: Cubase, das Speichern, der Sidechain, das
  Aufnehmen der Noten
