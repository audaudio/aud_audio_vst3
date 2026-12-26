<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Ein Synthesizer hinter dem Plugin

## Motivation

- Ein Editor kann aufnehmen, was der Host in ein Plugin schickt. Um das in echten
  Prozessen zu sehen, brauchte es eine DAW mit einem Synthesizer dahinter

## Umsetzung

- Der Test-Host hat die Option `--loopback`: Die Noten, die das Plugin sendet, kommen
  1.200 Frames später als Töne an seinem Eingang zurück, so lange wie `--editor` dauert
- Sie schaltet den Eingangsbus ein, den eine DAW von sich aus ausgeschaltet lässt

## Ergebnis

- Ein Editor, der drei Noten sandte und sie aufnahm, hatte drei vollständige FLAC-Dateien.
  Jeder Ton begann an dem Frame, an dem er musste

## Offene Punkte

- Der Test-Host des AUv3 hat keine solche Option
