'use strict';

const fs = require('fs');
const path = require('path');

const required = [
  ['prebuilds', 'windows', 'clijudge.exe'],
  ['prebuilds', 'linux', 'clijudge-linux.bin'],
  ['prebuilds', 'windows-arm64', 'clijudge-windows-arm64.exe'],
  ['prebuilds', 'linux-arm64', 'clijudge-linux-arm64.bin'],
  ['prebuilds', 'android-arm64', 'clijudge-android-arm64.bin'],
];

const missing = required.filter((p) => !fs.existsSync(path.join(__dirname, '..', ...p)));
if (missing.length > 0) {
  console.error('prepublish check failed, missing binaries:');
  for (const p of missing) console.error('  ' + p.join('/'));
  process.exit(1);
}

// macOS: 不同 runner 标签只提供一种架构，因此至少要有其中一个
const macVariants = [
  ['prebuilds', 'macos', 'clijudge-macos.bin'],
  ['prebuilds', 'macos-arm64', 'clijudge-macos-arm64.bin'],
];
const presentMac = macVariants.filter((p) => fs.existsSync(path.join(__dirname, '..', ...p)));
if (presentMac.length === 0) {
  console.error('prepublish check failed, missing binaries:');
  for (const p of macVariants) console.error('  ' + p.join('/'));
  process.exit(1);
}
if (presentMac.length === 1) {
  console.warn('prepublish check warning: only one macOS variant present (' +
    presentMac[0][1] + '); the other arch needs a matching macOS runner');
}
console.log('prepublish check ok: platform binaries present (' +
  presentMac.length + ' macOS variant(s))');
