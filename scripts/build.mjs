import { mkdirSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { join } from 'node:path';

const root = fileURLToPath(new URL('../', import.meta.url));
const output = join(root, 'build');
mkdirSync(output, { recursive: true });
const windows = process.platform === 'win32';
const compiler = process.env.ZIG ?? 'zig';
for (const [name, files] of [
  ['steamlink_probe', ['src/main.cpp', 'src/udp.cpp', 'src/discovery.cpp']],
  ['protocol_tests', ['tests/protocol_tests.cpp', 'src/discovery.cpp']],
  ['ui_tests', ['tests/ui_tests.cpp', 'src/ui.cpp']],
  ['crypto_tests', ['tests/crypto_tests.cpp', 'src/crypto.cpp']],
  ['x25519_tests', ['tests/x25519_tests.cpp', 'src/x25519.cpp', 'src/crypto.cpp']],
  ['rsa_tests', ['tests/rsa_tests.cpp', 'src/rsa.cpp', 'src/crypto.cpp']],
  ['stream_tests', ['tests/stream_tests.cpp', 'src/stream_session.cpp', 'src/crypto.cpp']],
  ['nv12_convert_tests', ['tests/nv12_convert_tests.cpp']],
  ['audio_fifo_tests', ['tests/audio_fifo_tests.cpp']],
  ['pairing_tests', ['tests/pairing_tests.cpp', 'src/pairing.cpp', 'src/rsa.cpp', 'src/x25519.cpp', 'src/discovery.cpp', 'src/crypto.cpp']],
  ['ui_preview', ['tools/ui-preview.cpp', 'src/ui.cpp']],
]) {
  const args = ['c++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Iinclude', '-Ips4',
    ...files, '-o', join(output, name + (windows ? '.exe' : ''))];
  if (windows && name === 'steamlink_probe') args.push('-lws2_32');
  const result = spawnSync(compiler, args, { cwd: root, stdio: 'inherit' });
  if (result.error) throw result.error;
  if (result.status !== 0) process.exit(result.status ?? 1);
}
console.log('Build completed:', output);
