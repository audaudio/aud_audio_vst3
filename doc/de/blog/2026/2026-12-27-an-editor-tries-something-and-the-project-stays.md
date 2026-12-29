<!--
@license
Copyright (c) Audanika. All Rights Reserved.

Use of this source code is governed by terms that can be
found in the LICENSE file in the root of this package.
-->

# Ein Editor probiert etwas aus, und das Projekt bleibt

## Motivation

- Ein Editor braucht manchmal einen Knoten nur für sich, etwa um aufzunehmen
  oder um dem Nutzer ein Sample vorzuspielen. Die DAW hielt jeden davon für eine
  Änderung: Sie bot an, das Projekt zu speichern, obwohl sich darin nichts
  geändert hatte

## Strategie

- `aud_audio_plugin` 1.3 unterscheidet vorübergehende Knoten von anderen. Die
  Shell gibt an die DAW nur weiter, was das Projekt betrifft

## Umsetzung

- Nach einer Änderung an vorübergehenden Knoten sieht die Shell nach, ob die
  Latenz eine andere ist, und sagt es der DAW, die sie ausgleichen muss, solange
  die Knoten da sind. `setDirty` ruft sie nicht auf
- Beide Wege zum UI-Thread teilen sich eine Hilfsfunktion, die die Änderungen
  zusammenfasst, bis der Thread dazu kommt
- Die Knoten gehen, wenn `disconnectEditor` die Sitzung beendet: unter Windows
  mit der Ansicht, unter macOS mit dem Prozess des Editors oder der Instanz

## Ergebnis

- Der Editor des Test-Hosts legt am Ende einen vorübergehenden Knoten an. Die
  DAW hört von keiner Änderung, und der Zustand enthält jeden Knoten außer
  diesem

## Offene Punkte

- Die Shell für Windows nutzt denselben Code, wurde aber nicht gebaut
