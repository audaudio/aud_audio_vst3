// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// Builds the plugin of test/trial, which shows what a DAW does with MIDI
// outputs, further MIDI inputs and several audio inputs, and looks at its MIDI
// buses without a DAW (test/trial/aud_vst3_bus_check.cpp). It runs on macOS and
// Windows; objects are cached under .dart_tool/vst3-build/trial.
//
//   node scripts/trial.js              builds build/trial/AudPortTrial.vst3 and
//                                      checks its four variants
//   node scripts/trial.js --install    the same, and copies it into the user's
//                                      VST3 folder
//   node scripts/trial.js --check <bundle.vst3> [options]
//                                      only looks at another plugin; the options
//                                      are those of the check

'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const {
  root,
  sdkDir,
  buildDir,
  windows,
  binaryFolder,
  frameworks,
  systemLibraries,
  targetFlags,
  sdkFlags,
  run,
  sdkSources,
  headersHash,
  compileAll,
  infoPlist,
  linkWindows,
  installBundle,
  removePath,
} = require('./build-plugin.js');
const { buildHostProgram } = require('./host.js');

const name = 'AudPortTrial';
const outputs = 65;
const inputs = 3;

// The classes of the plugin.
const variants = ['Aud Port Trial', 'Aud Port Trial 2 In', 'Aud Port Trial 16 In', 'Aud Port Trial 64 In'];

async function buildTrial() {
  const flags = [
    ...targetFlags,
    '-O2',
    '-DRELEASE=1',
    '-DSMTG_USE_STDATOMIC_H=1',
    '-fvisibility=hidden',
    '-fvisibility-inlines-hidden',
    ...sdkFlags,
    ...(windows ? ['-DNOMINMAX', '-D_CRT_SECURE_NO_WARNINGS'] : []),
    '-I',
    sdkDir,
  ];
  const objDir = path.join(buildDir, 'trial');
  const objects = await compileAll(
    'clang++',
    flags,
    [...sdkSources(), path.join(root, 'test', 'trial', 'aud_vst3_port_trial.cpp')],
    objDir,
    headersHash([sdkDir]),
  );
  const bundle = path.join(root, 'build', 'trial', `${name}.vst3`);
  removePath(bundle);
  const contents = path.join(bundle, 'Contents');
  const binaryDir = path.join(contents, binaryFolder);
  fs.mkdirSync(binaryDir, { recursive: true });
  if (windows) {
    linkWindows('clang++', objects, [], path.join(binaryDir, `${name}.vst3`), objDir);
    return bundle;
  }
  run('clang++', [
    ...targetFlags,
    '-bundle',
    '-o',
    path.join(binaryDir, name),
    ...objects,
    ...frameworks.flatMap((framework) => ['-framework', framework]),
    '-Wl,-dead_strip',
    '-exported_symbols_list',
    path.join(root, 'src', 'aud_vst3_exports.exp'),
  ]);
  fs.writeFileSync(
    path.join(contents, 'Info.plist'),
    infoPlist({ bundleId: 'com.example.audPortTrial', name, version: '1.0.0' }, name),
  );
  fs.writeFileSync(path.join(contents, 'PkgInfo'), 'BNDL????');
  run('codesign', ['--force', '--timestamp=none', '--sign', '-', bundle]);
  return bundle;
}

// Runs the bus check with `args`; whether it passed.
async function check(args, log) {
  const binary = await buildHostProgram('aud_vst3_bus_check', [
    path.join(root, 'test', 'trial', 'aud_vst3_bus_check.cpp'),
  ]);
  const env = log ? { ...process.env, AUD_PORT_TRIAL_LOG: log } : process.env;
  return spawnSync(binary, args, { stdio: 'inherit', env }).status === 0;
}

async function main() {
  const args = process.argv.slice(2);
  if (args[0] === '--check') {
    process.exit((await check(args.slice(1))) ? 0 : 1);
  }
  const unknown = args.find((arg) => arg !== '--install');
  if (unknown) throw new Error(`Unknown option ${unknown}`);
  const bundle = await buildTrial();
  // The log of the check stays out of the one a DAW writes.
  const log = path.join(buildDir, 'trial', 'check.log');
  fs.rmSync(log, { force: true });
  let passed = true;
  for (const variant of variants) {
    const ok = await check(
      [
        bundle,
        '--class', variant,
        '--quiet',
        '--expect-inputs', String(inputs),
        '--expect-outputs', String(outputs),
        '--rename', 'Names=0.5',
        '--set', 'Notes=1',
        '--set', 'Controllers=1',
        '--set', 'Ping Output=0.03125',
        '--expect-events',
      ],
      log,
    );
    passed = passed && ok;
  }
  if (!passed) throw new Error(`The check failed; ${log} has what the plugin saw`);
  if (args.includes('--install')) installBundle(bundle);
  console.log(`Built ${bundle}${args.includes('--install') ? ' (installed)' : ''}`);
}

main().catch((error) => {
  console.error(error.message);
  process.exit(1);
});
