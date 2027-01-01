<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->
# MIDI-Ausgänge in der richtigen Reihenfolge in einer DAW

## Motivation

- Eine DAW bietet die MIDI-Ausgänge eines VST3 als Eingänge ihrer Spuren an.
  Solange kein Editor sie benennt, tragen sie Standardnamen, und eine nach Namen
  sortierte Liste stellte „Port 10“ vor „Port 2“

## Strategie

- Die Namen kommen wie bisher aus `aud_audio_plugin`, hier kommt nichts Eigenes
  dazu
- An den Event-Bussen prüfen, was ein Host liest, für den ersten und den letzten
  Ausgang
- Das Test-Plugin bekommt dieselben Namen, damit ein Blick in eine DAW zeigt,
  was ein echtes Plugin zeigt

## Die Prüfung der Namen

- `host.js --ports` erwartet „MIDI Out“ und dann „Port 01“ bis „Port 64“. Bisher
  sah die Prüfung nur den ersten Standardnamen an
- Sie gibt die gefundenen Namen aus

## Das Test-Plugin

- Seine Ausgänge heißen „Port 01“ bis „Port 64“ und nach „Rename outputs“
  „Track 01“ bis „Track 64“
- Die Zeile pro Sekunde in seinem Protokoll und die README nennen die neuen
  Namen

## Aktualisierte Abhängigkeiten

- `aud_audio_plugin` gibt der Nummer in einem Standardnamen so viele Stellen,
  wie die Anzahl der Ausgänge hat, mindestens zwei
- Es schreibt einen Ausgang mit Standardnamen als leeren Text in den Zustand.
  Ein Projekt zeigt dann den Standardnamen des Plugins, das es lädt

## Ergebnis

- Unter Windows bestehen alle 79 nativen Tests und die 29 Prüfungen von
  `host.js --ports`
- Die Bus-Prüfung besteht bei allen vier Varianten des Test-Plugins

## Offene Punkte

- In einer DAW hat sich die neuen Namen noch niemand angesehen
- Auf einem Mac sind die Prüfungen nicht gelaufen
