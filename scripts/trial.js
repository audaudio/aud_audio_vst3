// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// Builds the test instrument of the trial of MIDI ports and audio inputs
// (test/trial/aud_vst3_port_trial.cpp), a bundle "AudPortTrial.vst3" with its
// four variants, and the bus check (test/trial/aud_vst3_bus_check.cpp), a
// host without a DAW that counts what leaves the event outputs. Both are built
// from the vendored SDK with the compilers of build-plugin.js, for macOS and
// Windows. Objects are cached under .dart_tool/vst3-build/trial.
//
//   node scripts/trial.js              builds both into build/trial
//   node scripts/trial.js --install    and copies the bundle into the VST3
//                                      folder of the user
//   node scripts/trial.js --check      and runs the bus check on every
//                                      variant
//   node scripts/trial.js --validate   and runs the validator of the SDK on
//                                      the bundle

'use strict';

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const {
  root,
  sdkDir,
  buildDir,
  windows,
  frameworks,
  targetFlags,
  sdkFlags,
  run,
  forPlatform,
  sdkSources,
  headersHash,
  compileAll,
} = require('./build-plugin.js');

const trialDir = path.join(root, 'test', 'trial');
const objDir = path.join(buildDir, 'trial');
const outDir = path.join(root, 'build', 'trial');
const bundleName = 'AudPortTrial.vst3';
const installDir = windows
  ? path.join(
      process.env.LOCALAPPDATA || path.join(os.homedir(), 'AppData', 'Local'),
      'Programs',
      'Common',
      'VST3',
    )
  : path.join(os.homedir(), 'Library', 'Audio', 'Plug-Ins', 'VST3');

// The variants and what the bus check expects of each: 65 event outputs; a
// note, a controller and a pitch bend per beat leave at every one of them.
const variants = ['Aud Port Trial', 'Aud Port Trial 2 In', 'Aud Port Trial 16 In', 'Aud Port Trial 64 In'];

const flags = [
  ...targetFlags,
  '-O2',
  '-DRELEASE=1',
  '-DSMTG_USE_STDATOMIC_H=1',
  ...sdkFlags,
  ...(windows ? ['-DNOMINMAX', '-D_CRT_SECURE_NO_WARNINGS'] : ['-fvisibility=hidden']),
  '-I',
  sdkDir,
];

// The hosting part of the validator's sources: what loads a module, without
// the test suite and the validator itself.
function hostSources() {
  return fs
    .readFileSync(path.join(sdkDir, 'VALIDATOR_SOURCES.txt'), 'utf8')
    .split('\n')
    .map((line) => line.trim())
    .filter(Boolean)
    .filter(forPlatform)
    .filter((file) => !/testsuite\/|hosting\/test\/|samples\/|utility\/testing\.cpp$|main\/moduleinit\.cpp$/.test(file))
    .map((file) => path.join(sdkDir, file));
}

async function buildBundle(headers) {
  const objects = [
    ...(await compileAll('clang++', flags, sdkSources(), path.join(objDir, 'sdk'), headers)),
    ...(await compileAll(
      'clang++',
      flags,
      [path.join(trialDir, 'aud_vst3_port_trial.cpp')],
      path.join(objDir, 'plugin'),
      headers,
    )),
  ];
  const bundle = path.join(outDir, bundleName);
  fs.rmSync(bundle, { recursive: true, force: true });
  const contents = path.join(bundle, 'Contents');
  if (windows) {
    const binaryDir = path.join(contents, 'x86_64-win');
    fs.mkdirSync(binaryDir, { recursive: true });
    const response = path.join(objDir, 'plugin.rsp');
    const args = [
      ...targetFlags,
      '-fuse-ld=lld',
      '-shared',
      '-o',
      path.join(binaryDir, bundleName),
      ...objects,
      '-luser32',
      '-lole32',
      '-lshell32',
      `-Wl,/IMPLIB:${path.join(objDir, 'AudPortTrial.lib')}`,
    ];
    fs.writeFileSync(response, args.map((arg) => `"${arg.replace(/\\/g, '/')}"`).join('\n'));
    run('clang++', [`@${response}`]);
  } else {
    const binaryDir = path.join(contents, 'MacOS');
    fs.mkdirSync(binaryDir, { recursive: true });
    run('clang++', [
      ...targetFlags,
      '-bundle',
      '-o',
      path.join(binaryDir, 'AudPortTrial'),
      ...objects,
      ...frameworks.flatMap((framework) => ['-framework', framework]),
      '-exported_symbols_list',
      path.join(root, 'src', 'aud_vst3_exports.exp'),
    ]);
    fs.writeFileSync(
      path.join(contents, 'Info.plist'),
      `<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key>
  <string>AudPortTrial</string>
  <key>CFBundleIdentifier</key>
  <string>com.audanika.aud-port-trial</string>
  <key>CFBundlePackageType</key>
  <string>BNDL</string>
  <key>CFBundleShortVersionString</key>
  <string>1.0.0</string>
  <key>CFBundleVersion</key>
  <string>1.0.0</string>
</dict>
</plist>
`,
    );
    fs.writeFileSync(path.join(contents, 'PkgInfo'), 'BNDL????');
    run('codesign', ['--force', '--sign', '-', bundle]);
  }
  return bundle;
}

async function buildCheck(headers) {
  const objects = [
    ...(await compileAll('clang++', flags, hostSources(), path.join(objDir, 'host'), headers)),
    ...(await compileAll(
      'clang++',
      flags,
      [path.join(trialDir, 'aud_vst3_bus_check.cpp')],
      path.join(objDir, 'check'),
      headers,
    )),
  ];
  const binary = path.join(outDir, `aud_vst3_bus_check${windows ? '.exe' : ''}`);
  fs.mkdirSync(outDir, { recursive: true });
  const link = windows
    ? ['-fuse-ld=lld', '-lole32', '-lshell32', '-luser32']
    : ['-framework', 'Cocoa'];
  run('clang++', [...targetFlags, '-o', binary, ...objects, ...link]);
  return binary;
}

// The bus check on every variant: the outputs, a note and controllers at all
// of them, the names after the switch, the names of a state.
function check(binary, bundle) {
  let failed = 0;
  for (const name of variants) {
    const result = spawnSync(
      binary,
      [
        bundle,
        '--class',
        name,
        '--param',
        '1=1',
        '--param',
        '2=1',
        '--expect-outputs',
        '65',
        '--expect-busy',
        '65',
        '--rename',
        '0',
        '--expect-titles',
        '1',
        '--state',
      ],
      { encoding: 'utf8' },
    );
    process.stdout.write(`${result.stdout}${result.stderr}`);
    if (result.status !== 0) ++failed;
  }
  return failed;
}

async function main() {
  const args = process.argv.slice(2);
  for (const arg of args) {
    if (!['--install', '--check', '--validate'].includes(arg)) {
      throw new Error(`Unknown option ${arg}`);
    }
  }
  const headers = headersHash([sdkDir, trialDir]);
  const bundle = await buildBundle(headers);
  const binary = await buildCheck(headers);
  console.log(`Built ${bundle} and ${binary}`);
  let failed = 0;
  if (args.includes('--check')) failed += check(binary, bundle);
  if (args.includes('--validate')) {
    const result = spawnSync(process.execPath, [path.join(__dirname, 'validate.js'), bundle], {
      stdio: 'inherit',
    });
    if (result.status !== 0) ++failed;
  }
  if (args.includes('--install')) {
    fs.mkdirSync(installDir, { recursive: true });
    const target = path.join(installDir, bundleName);
    fs.rmSync(target, { recursive: true, force: true });
    fs.cpSync(bundle, target, { recursive: true });
    console.log(`Installed ${target}`);
  }
  if (failed > 0) {
    console.error(`${failed} checks failed`);
    process.exit(1);
  }
}

main().catch((error) => {
  console.error(error.message);
  process.exit(1);
});
