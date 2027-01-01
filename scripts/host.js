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
//     names, plays and answers; the checks of test/host/aud_vst3_port_checks.cpp
//   node scripts/host.js --stays                the same plugin, whose editor
//     test/host/stay_editor.dart stays with its instance: it starts without a view,
//     views come and go, it comes back after a crash and ends with the instance and
//     with the host; the checks of test/host/aud_vst3_stay_checks.cpp
//
//   node scripts/host.js --inputs               the plugin of test/host/inputs with
//     sixteen audio inputs, whose editor test/host/input_editor.dart hears which are
//     on and records what comes back from the outputs; then the plugin of
//     test/host/graph with one input and with sixteen, which loads a project that was
//     saved with one; the checks of test/host/aud_vst3_input_checks.cpp
//   node scripts/host.js --write-project <file>  saves such a project: the state of the
//     plugin of test/host/graph after its editor test/host/project_editor.dart changed
//     the graph. test/host/fixtures/one_input.vststate is one of version 1.5.0
//
// --ports, --inputs, --write-project and --stays run on macOS and Windows, where the
// host is test/host/aud_vst3_host_win.cpp; the others on macOS.

'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawn, spawnSync } = require('node:child_process');

const {
  root,
  sdkDir,
  buildDir,
  windows,
  targetFlags,
  sdkFlags,
  hostSources,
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

// The checks both hosts run.
const checkSources = [
  'aud_vst3_input_checks.cpp',
  'aud_vst3_port_checks.cpp',
  'aud_vst3_stay_checks.cpp',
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
  const hostDir = path.join(root, 'test', 'host');
  const files = [
    ...hostSdkSources.map((file) => path.join(sdkDir, file)),
    ...[...checkSources, 'aud_vst3_host.mm'].map((file) => path.join(hostDir, file)),
  ];
  const objDir = path.join(buildDir, 'host');
  const headers = headersHash([sdkDir, hostDir]);
  const objects = await compileAll('clang++', flags, files, objDir, headers);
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

// Compiles the editor `source` of test/host with Dart into the app `name` without
// a window in `out`; returns the app.
function buildEditorApp(out, name, source) {
  const app = path.join(out, `${name}.app`);
  const contents = path.join(app, 'Contents');
  fs.rmSync(app, { recursive: true, force: true });
  fs.mkdirSync(path.join(contents, 'MacOS'), { recursive: true });
  run('dart', [
    'compile',
    'exe',
    path.join(root, 'test', 'host', source),
    '-o',
    path.join(contents, 'MacOS', name),
  ]);
  fs.writeFileSync(
    path.join(contents, 'Info.plist'),
    `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>${name}</string>
<key>CFBundleIdentifier</key><string>com.example.audAudioVst3${name}</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
`,
  );
  run('codesign', ['--force', '--sign', '-', app]);
  return app;
}

// The plugin of test/host/graph with its editor; returns the bundle.
async function graphPlugin() {
  const out = path.join(buildDir, 'graph');
  const app = buildEditorApp(out, 'GraphEditor', 'graph_editor.dart');
  const config = path.join(root, 'test', 'host', 'graph', 'plugin.json');
  return build(parseArgs(['--config', config, '--out', out, '--editor', app]));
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
    ...(await compileAll('clang++', flags, hostSources(), path.join(objDir, 'sdk'), headers)),
    ...(await compileAll(
      'clang++',
      flags,
      [...checkSources, 'aud_vst3_host_win.cpp'].map((file) => path.join(hostDir, file)),
      path.join(objDir, 'host'),
      headers,
    )),
  ];
  const binary = path.join(objDir, 'aud_vst3_host_win.exe');
  const libraries = ['ole32', 'shell32', 'user32', 'winmm'].map((library) => `-l${library}`);
  run('clang++', [...targetFlags, '-fuse-ld=lld', '-o', binary, ...objects, ...libraries]);
  return binary;
}

// The runs with the plugin of test/host/ports: its editor, and the keys of its
// plugin.json that are others.
const portRuns = {
  '--ports': { out: 'ports', editor: 'PortEditor', source: 'port_editor.dart', changes: {} },
  '--stays': {
    out: 'stays',
    editor: 'StayEditor',
    source: 'stay_editor.dart',
    changes: {
      name: 'Aud Stays',
      bundleId: 'com.example.audAudioVst3Stays',
      classId: '41554433504F52545300000000000002',
      editorLifetime: 'instance',
    },
  },
};

// The plugins of --inputs and --write-project.
const inputsPlugin = {
  directory: 'inputs',
  out: 'inputs',
  editor: 'InputEditor',
  source: 'input_editor.dart',
  changes: {},
};
const projectPlugin = {
  directory: 'graph',
  out: 'project',
  editor: 'ProjectEditor',
  source: 'project_editor.dart',
  changes: {},
};

// The plugin of test/host/<directory>, that of portRuns by default, with the keys
// `changes` of its plugin.json and its editor, which Dart compiles: into an app inside
// the bundle on macOS, into an executable next to the plugin's binary on Windows.
// Without `editor` it has none. Returns the bundle.
async function testPlugin({ directory = 'ports', out: outName, editor, source, changes }) {
  const out = path.join(buildDir, outName);
  fs.mkdirSync(out, { recursive: true });
  const original = path.join(root, 'test', 'host', directory);
  for (const file of ['document.json', 'presets.json']) {
    fs.copyFileSync(path.join(original, file), path.join(out, file));
  }
  const config = {
    ...JSON.parse(fs.readFileSync(path.join(original, 'plugin.json'), 'utf8')),
    ...changes,
    editor: !editor
      ? null
      : windows
        ? `bundle:Contents/x86_64-win/${editor}.exe`
        : `${editor}.app`,
  };
  const configFile = path.join(out, 'plugin.json');
  fs.writeFileSync(configFile, JSON.stringify(config, null, 2));
  const args = ['--config', configFile, '--out', out];
  if (!editor) return build(parseArgs(args));
  if (!windows) {
    return build(parseArgs([...args, '--editor', buildEditorApp(out, editor, source)]));
  }
  const bundle = await build(parseArgs(args));
  // dart is a batch file on Windows, which only a shell starts.
  const binary = path.join(bundle, 'Contents', 'x86_64-win', `${editor}.exe`);
  const compiled = spawnSync(
    'dart',
    ['compile', 'exe', path.join(root, 'test', 'host', source), '-o', binary]
      .map((arg) => `"${arg}"`),
    { stdio: 'inherit', shell: true },
  );
  if (compiled.status !== 0) throw new Error('The test editor does not compile');
  return bundle;
}

// Whether the process `pid` runs.
function isRunning(pid) {
  try {
    process.kill(pid, 0);
    return true;
  } catch {
    return false;
  }
}

// Ends a host by force whose plugin has an editor without a view: no process may be
// left. Returns whether that holds.
async function endsWithItsHost(binary, bundle, log) {
  fs.rmSync(log, { force: true });
  const child = spawn(binary, [bundle, '--stays-hang', log], {
    stdio: ['ignore', 'pipe', 'inherit'],
    env: { ...process.env, AUD_VST3_LOG: log },
  });
  let output = '';
  child.stdout.on('data', (data) => (output += data));
  const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
  for (let i = 0; i < 300 && !output.includes('staysHangs'); ++i) await wait(100);
  const pid = Number(/"staysHangs","ok":true,"pid":(\d+)/.exec(output)?.[1] ?? 0);
  const started = pid > 0 && isRunning(pid);
  child.kill('SIGKILL');
  for (let i = 0; i < 30 && pid > 0 && isRunning(pid); ++i) await wait(100);
  const ok = started && !isRunning(pid);
  console.log(JSON.stringify({ check: 'staysKilledHost', ok, started }));
  return ok;
}

// Runs the host `binary` with `args`; what the plugin and its editor print goes into
// `log`, whose end is shown when a check fails. Returns whether all passed.
function runHost(binary, args, log, env = {}) {
  fs.rmSync(log, { force: true });
  const result = spawnSync(binary, args, {
    stdio: 'inherit',
    env: { ...process.env, AUD_VST3_LOG: log, ...env },
  });
  if (result.status !== 0 && fs.existsSync(log)) {
    console.log(fs.readFileSync(log, 'utf8').split('\n').slice(-40).join('\n'));
  }
  return result.status === 0;
}

// Reads the files the editor of --inputs recorded, which its line `takes` in `log`
// names, and removes them. Returns whether each holds what it has to.
function readTakes(log) {
  const line = fs
    .readFileSync(log, 'utf8')
    .split(/\r?\n/)
    .find((entry) => entry.startsWith('{"editor":"takes"'));
  if (!line) return false;
  const { folder } = JSON.parse(line);
  const args = ['run', path.join(root, 'test', 'host', 'read_takes.dart'), folder];
  // dart is a batch file on Windows, which only a shell starts.
  const result = spawnSync('dart', windows ? args.map((arg) => `"${arg}"`) : args, {
    cwd: root,
    stdio: 'inherit',
    shell: windows,
  });
  fs.rmSync(folder, { recursive: true, force: true });
  return result.status === 0;
}

// The checks of the audio inputs; returns whether all passed.
async function runInputs() {
  const bundle = await testPlugin(inputsPlugin);
  const binary = await (windows ? buildWindowsHost() : buildHost());
  const log = path.join(buildDir, 'inputs', 'editor.log');
  const results = [
    runHost(binary, [bundle, '--inputs', log], log) && readTakes(log),
    runHost(binary, [bundle, '--older-editor', log], log, { AUD_TEST_PROTOCOL: '6' }),
  ];
  const project = path.join(root, 'test', 'host', 'fixtures', 'one_input.vststate');
  for (const inputs of [1, 16]) {
    const plugin = await testPlugin({
      directory: 'graph',
      out: `project-${inputs}`,
      changes: { inputs },
    });
    results.push(runHost(binary, [plugin, '--project', project], log));
  }
  return results.every(Boolean);
}

async function main() {
  let args = process.argv.slice(2);
  if (args[0] === '--inputs') process.exit((await runInputs()) ? 0 : 1);
  if (args[0] === '--write-project') {
    const bundle = await testPlugin(projectPlugin);
    const binary = await (windows ? buildWindowsHost() : buildHost());
    const log = path.join(buildDir, 'project', 'editor.log');
    const written = [bundle, '--write-project', log, path.resolve(args[1])];
    process.exit(runHost(binary, written, log) ? 0 : 1);
  }
  const portRun = portRuns[args[0]];
  if (portRun) {
    const bundle = await testPlugin(portRun);
    const log = path.join(buildDir, portRun.out, 'editor.log');
    const binary = await (windows ? buildWindowsHost() : buildHost());
    const passed =
      runHost(binary, [bundle, args[0], log], log) &&
      (args[0] !== '--stays' || (await endsWithItsHost(binary, bundle, log)));
    process.exit(passed ? 0 : 1);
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
