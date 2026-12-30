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
        ? ['-fuse-ld=lld', '-lole32', '-lshell32', '-luser32']
        : ['Cocoa', ...frameworks].flatMap((framework) => ['-framework', framework])),
    ]);
  }
  return binary;
}

function buildHost() {
  return buildHostProgram(
    'aud_vst3_host',
    [path.join(root, 'test', 'host', 'aud_vst3_host.mm')],
    ['IOSurface', 'QuartzCore', 'ImageIO'],
  );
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

async function main() {
  let args = process.argv.slice(2);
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

module.exports = { buildHostProgram };

if (require.main === module) {
  main().catch((error) => {
    console.error(error.message);
    process.exit(1);
  });
}
