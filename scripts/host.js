// @license
// Copyright (c) Audanika. All Rights Reserved.
//
// Use of this source code is governed by terms that can be
// found in the LICENSE file in the root of this package.

// Builds the test host test/host/aud_vst3_host.mm with the hosting classes
// of the vendored SDK and runs it on a plugin bundle (ticket 37): every
// preset sounds, program list, MIDI mapping, state and realtime blocks, and
// with --editor the editor's frames and notes.
// Objects and the binary are cached under .dart_tool/vst3-build/host.
//
//   node scripts/host.js                       the example plugin, built first
//   node scripts/host.js --graph                the plugin of test/host/graph,
//     whose editor changes the graph while blocks render
//   node scripts/host.js <bundle.vst3> [--wav <dir>] [--presets n]
//     [--realtime-seconds s] [--editor s [--snapshot <png>] [--click x,y]]
//   node scripts/host.js --ports                the plugin of test/host/ports
//     with 64 outputs and a second input, whose editor test/host/port_editor.dart
//     names, plays and answers; the checks of test/host/aud_vst3_port_checks.cpp.
//     On Windows the host is test/host/aud_vst3_host_win.cpp; its message pump
//     and its window are all it adds to the checks.

'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const {
  root,
  sdkDir,
  buildDir,
  windows,
  targetFlags,
  sdkFlags,
  forPlatform,
  run,
  hashOf,
  compileAll,
  headersHash,
  build,
  parseArgs,
} = require('./build-plugin.js');

// The SDK sources the host needs: base, common, the hosting classes.
const hostSdkSources = [
  'base/source/baseiids.cpp',
  'base/source/fbuffer.cpp',
  'base/source/fdebug.cpp',
  'base/source/fdynlib.cpp',
  'base/source/fobject.cpp',
  'base/source/fstreamer.cpp',
  'base/source/fstring.cpp',
  'base/source/timer.cpp',
  'base/source/updatehandler.cpp',
  'base/thread/source/fcondition.cpp',
  'base/thread/source/flock.cpp',
  'pluginterfaces/base/conststringtable.cpp',
  'pluginterfaces/base/coreiids.cpp',
  'pluginterfaces/base/funknown.cpp',
  'pluginterfaces/base/ustring.cpp',
  'public.sdk/source/common/commoniids.cpp',
  'public.sdk/source/common/commonstringconvert.cpp',
  'public.sdk/source/common/memorystream.cpp',
  'public.sdk/source/common/threadchecker_mac.mm',
  'public.sdk/source/vst/hosting/eventlist.cpp',
  'public.sdk/source/vst/hosting/hostclasses.cpp',
  'public.sdk/source/vst/hosting/module.cpp',
  'public.sdk/source/vst/hosting/module_mac.mm',
  'public.sdk/source/vst/hosting/parameterchanges.cpp',
  'public.sdk/source/vst/hosting/pluginterfacesupport.cpp',
  'public.sdk/source/vst/hosting/processdata.cpp',
  'public.sdk/source/vst/utility/stringconvert.cpp',
  'public.sdk/source/vst/vstinitiids.cpp',
];

async function buildHost() {
  const flags = [
    ...targetFlags,
    '-O2',
    '-DRELEASE=1',
    '-DSMTG_USE_STDATOMIC_H=1',
    '-I',
    sdkDir,
  ];
  const files = [
    ...hostSdkSources.map((file) => path.join(sdkDir, file)),
    path.join(root, 'test', 'host', 'aud_vst3_host.mm'),
  ];
  const objDir = path.join(buildDir, 'host');
  const objects = await compileAll('clang++', flags, files, objDir, headersHash([sdkDir]));
  const binary = path.join(objDir, `aud_vst3_host-${hashOf(objects)}`);
  if (!fs.existsSync(binary)) {
    run('clang++', [
      ...targetFlags,
      '-o',
      binary,
      ...objects,
      '-framework',
      'Cocoa',
      '-framework',
      'IOSurface',
      '-framework',
      'QuartzCore',
      '-framework',
      'ImageIO',
    ]);
  }
  return binary;
}

// The plugin of test/host/graph with its editor, which Dart compiles into an app
// without a window; returns the bundle.
async function graphPlugin() {
  const out = path.join(buildDir, 'graph');
  const app = path.join(out, 'GraphEditor.app');
  const contents = path.join(app, 'Contents');
  fs.rmSync(app, { recursive: true, force: true });
  fs.mkdirSync(path.join(contents, 'MacOS'), { recursive: true });
  run('dart', [
    'compile',
    'exe',
    path.join(root, 'test', 'host', 'graph_editor.dart'),
    '-o',
    path.join(contents, 'MacOS', 'GraphEditor'),
  ]);
  fs.writeFileSync(
    path.join(contents, 'Info.plist'),
    `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>GraphEditor</string>
<key>CFBundleIdentifier</key><string>com.example.audAudioVst3GraphEditor</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
`,
  );
  run('codesign', ['--force', '--sign', '-', app]);
  const config = path.join(root, 'test', 'host', 'graph', 'plugin.json');
  return build(parseArgs(['--config', config, '--out', out, '--editor', app]));
}

// The hosting part of the validator's sources for Windows: what loads a
// module, without the test suite and the validator itself.
function windowsHostSources() {
  return fs
    .readFileSync(path.join(sdkDir, 'VALIDATOR_SOURCES.txt'), 'utf8')
    .split('\n')
    .map((line) => line.trim())
    .filter(Boolean)
    .filter(forPlatform)
    .filter(
      (file) =>
        !/testsuite\/|hosting\/test\/|samples\/|utility\/testing\.cpp$|main\/moduleinit\.cpp$/.test(file),
    )
    .map((file) => path.join(sdkDir, file));
}

async function buildWindowsHost() {
  const flags = [
    ...targetFlags,
    '-O2',
    '-DRELEASE=1',
    '-DSMTG_USE_STDATOMIC_H=1',
    '-DNOMINMAX',
    '-D_CRT_SECURE_NO_WARNINGS',
    ...sdkFlags,
    '-I',
    sdkDir,
  ];
  const hostDir = path.join(root, 'test', 'host');
  const headers = headersHash([sdkDir, hostDir]);
  const objDir = path.join(buildDir, 'host-win');
  const objects = [
    ...(await compileAll('clang++', flags, windowsHostSources(), path.join(objDir, 'sdk'), headers)),
    ...(await compileAll(
      'clang++',
      flags,
      ['aud_vst3_port_checks.cpp', 'aud_vst3_host_win.cpp'].map((file) => path.join(hostDir, file)),
      path.join(objDir, 'host'),
      headers,
    )),
  ];
  const binary = path.join(objDir, 'aud_vst3_host_win.exe');
  run('clang++', [...targetFlags, '-fuse-ld=lld', '-o', binary, ...objects, '-lole32', '-lshell32', '-luser32']);
  return binary;
}

// The plugin of test/host/ports with its editor, which Dart compiles into an
// executable next to the plugin's binary; returns the bundle.
async function portsPlugin() {
  if (!windows) {
    throw new Error('--ports runs on Windows; the Mac host gets the checks with part 2');
  }
  const out = path.join(buildDir, 'ports');
  fs.mkdirSync(out, { recursive: true });
  const source = path.join(root, 'test', 'host', 'ports');
  for (const file of ['document.json', 'presets.json']) {
    fs.copyFileSync(path.join(source, file), path.join(out, file));
  }
  const config = JSON.parse(fs.readFileSync(path.join(source, 'plugin.json'), 'utf8'));
  config.editor = 'bundle:Contents/x86_64-win/PortEditor.exe';
  const configFile = path.join(out, 'plugin.json');
  fs.writeFileSync(configFile, JSON.stringify(config, null, 2));
  const bundle = await build(parseArgs(['--config', configFile, '--out', out]));
  // dart is a batch file on Windows, which only a shell starts.
  const editor = path.join(bundle, 'Contents', 'x86_64-win', 'PortEditor.exe');
  const compiled = spawnSync(
    'dart',
    ['compile', 'exe', path.join(root, 'test', 'host', 'port_editor.dart'), '-o', editor]
      .map((arg) => `"${arg}"`),
    { stdio: 'inherit', shell: true },
  );
  if (compiled.status !== 0) throw new Error('The test editor does not compile');
  return bundle;
}

async function main() {
  let args = process.argv.slice(2);
  if (args[0] === '--ports') {
    const bundle = await portsPlugin();
    const log = path.join(buildDir, 'ports', 'editor.log');
    fs.rmSync(log, { force: true });
    const result = spawnSync(await buildWindowsHost(), [bundle, '--ports', log], {
      stdio: 'inherit',
      env: { ...process.env, AUD_VST3_LOG: log },
    });
    if (result.status !== 0 && fs.existsSync(log)) {
      console.log(fs.readFileSync(log, 'utf8').split('\n').slice(-40).join('\n'));
    }
    process.exit(result.status ?? 1);
  }
  if (args[0] === '--graph') {
    const log = path.join(buildDir, 'graph', 'editor.log');
    const bundle = await graphPlugin();
    fs.rmSync(log, { force: true });
    const result = spawnSync(await buildHost(), [bundle, '--graph', log], {
      stdio: 'inherit',
      env: { ...process.env, AUD_VST3_LOG: log },
    });
    if (result.status !== 0 && fs.existsSync(log)) console.log(fs.readFileSync(log, 'utf8'));
    process.exit(result.status ?? 1);
  }
  if (args.length === 0 || args[0].startsWith('--')) {
    const bundle = await build(parseArgs([]));
    args = [bundle, '--fixtures', path.join(root, 'test', 'host', 'fixtures'), ...args];
  }
  if (!fs.existsSync(path.join(sdkDir, 'public.sdk', 'source', 'common', 'memorystream.cpp'))) {
    throw new Error('The vendored SDK lacks memorystream.cpp');
  }
  const binary = await buildHost();
  const result = spawnSync(binary, args, { stdio: 'inherit' });
  process.exit(result.status ?? 1);
}

main().catch((error) => {
  console.error(error.message);
  process.exit(1);
});
