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
//   node scripts/host.js --ports                the plugin of test/host/ports,
//     whose editor names and plays its MIDI outputs and answers its second MIDI
//     input; on macOS and Windows
//   node scripts/host.js <bundle.vst3> [--wav <dir>] [--presets n]
//     [--realtime-seconds s] [--editor s [--snapshot <png>] [--click x,y]]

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
  'public.sdk/source/common/threadchecker_win32.cpp',
  'public.sdk/source/vst/hosting/eventlist.cpp',
  'public.sdk/source/vst/hosting/hostclasses.cpp',
  'public.sdk/source/vst/hosting/module.cpp',
  'public.sdk/source/vst/hosting/module_mac.mm',
  'public.sdk/source/vst/hosting/module_win32.cpp',
  'public.sdk/source/vst/hosting/parameterchanges.cpp',
  'public.sdk/source/vst/hosting/pluginterfacesupport.cpp',
  'public.sdk/source/vst/hosting/processdata.cpp',
  'public.sdk/source/vst/utility/stringconvert.cpp',
  'public.sdk/source/vst/vstinitiids.cpp',
];

// Compiles `files` with the hosting classes of the SDK and links them into the
// program `name`, which finds `frameworks` on macOS; returns its path.
async function buildHostProgram(name, files, frameworks = []) {
  const flags = [
    ...targetFlags,
    '-O2',
    '-DRELEASE=1',
    '-DSMTG_USE_STDATOMIC_H=1',
    ...sdkFlags,
    ...(windows ? ['-DNOMINMAX', '-D_CRT_SECURE_NO_WARNINGS'] : []),
    '-I',
    sdkDir,
  ];
  const sources = [
    ...hostSdkSources.filter(forPlatform).map((file) => path.join(sdkDir, file)),
    ...files,
  ];
  const objDir = path.join(buildDir, 'host');
  const headers = headersHash([sdkDir, path.join(root, 'test', 'host')]);
  const objects = await compileAll('clang++', flags, sources, objDir, headers);
  const binary = path.join(objDir, `${name}-${hashOf(objects)}${windows ? '.exe' : ''}`);
  if (!fs.existsSync(binary)) {
    run('clang++', [
      ...targetFlags,
      '-o',
      binary,
      ...objects,
      ...(windows
        ? ['-fuse-ld=lld', '-lole32', '-lshell32', '-luser32', '-lwinmm']
        : ['Cocoa', ...frameworks].flatMap((framework) => ['-framework', framework])),
    ]);
  }
  return binary;
}

// The test host of the platform, with the checks both share.
function buildHost() {
  const files = ['aud_vst3_port_checks.cpp', windows ? 'aud_vst3_host_win.cpp' : 'aud_vst3_host.mm'];
  return buildHostProgram(
    'aud_vst3_host',
    files.map((file) => path.join(root, 'test', 'host', file)),
    ['IOSurface', 'QuartzCore', 'ImageIO'],
  );
}

// The plugin of test/host/<name> with its editor, which Dart compiles from
// `source` into a program without a window; returns the bundle. On macOS the
// editor is the app plugin.json names, inside the bundle; on Windows a program
// next to it, where plugin.json leads then.
async function editorPlugin(name, source) {
  const out = path.join(buildDir, name);
  let config = path.join(root, 'test', 'host', name, 'plugin.json');
  const settings = JSON.parse(fs.readFileSync(config, 'utf8'));
  const editor = path.basename(settings.editor, '.app');
  fs.mkdirSync(out, { recursive: true });
  if (windows) {
    const executable = path.join(out, `${editor}.exe`);
    run('dart', ['compile', 'exe', source, '-o', executable]);
    const folder = path.join(out, 'plugin');
    fs.cpSync(path.dirname(config), folder, { recursive: true });
    config = path.join(folder, 'plugin.json');
    const editorOf = { ...settings, editor: `containing-folder:${editor}.exe` };
    fs.writeFileSync(config, JSON.stringify(editorOf, null, 2));
    return build(parseArgs(['--config', config, '--out', out]));
  }
  const app = path.join(out, `${editor}.app`);
  const contents = path.join(app, 'Contents');
  fs.rmSync(app, { recursive: true, force: true });
  fs.mkdirSync(path.join(contents, 'MacOS'), { recursive: true });
  run('dart', ['compile', 'exe', source, '-o', path.join(contents, 'MacOS', editor)]);
  fs.writeFileSync(
    path.join(contents, 'Info.plist'),
    `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>${editor}</string>
<key>CFBundleIdentifier</key><string>com.example.audAudioVst3${editor}</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
`,
  );
  run('codesign', ['--force', '--sign', '-', app]);
  return build(parseArgs(['--config', config, '--out', out, '--editor', app]));
}

// The checks with an editor of their own: their plugin and its editor.
const editorChecks = {
  '--graph': { name: 'graph', source: 'graph_editor.dart' },
  '--ports': { name: 'ports', source: 'port_editor.dart' },
};

async function main() {
  let args = process.argv.slice(2);
  const checks = editorChecks[args[0]];
  if (checks) {
    if (windows && args[0] !== '--ports') {
      throw new Error(`${args[0]} runs on macOS only`);
    }
    const log = path.join(buildDir, checks.name, 'editor.log');
    const source = path.join(root, 'test', 'host', checks.source);
    const bundle = await editorPlugin(checks.name, source);
    fs.rmSync(log, { force: true });
    const result = spawnSync(await buildHost(), [bundle, args[0], log], {
      stdio: 'inherit',
      env: { ...process.env, AUD_VST3_LOG: log },
    });
    if (result.status !== 0 && fs.existsSync(log)) {
      // The end tells what went wrong; the checks print a lot.
      console.log(fs.readFileSync(log, 'utf8').split('\n').slice(-60).join('\n'));
    }
    process.exit(result.status ?? 1);
  }
  if (windows) throw new Error('On Windows the host runs --ports only');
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

module.exports = { buildHostProgram };

if (require.main === module) {
  main().catch((error) => {
    console.error(error.message);
    process.exit(1);
  });
}
