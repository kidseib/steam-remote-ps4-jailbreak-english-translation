import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

for(const name of ['protocol_tests','ui_tests','crypto_tests','x25519_tests','rsa_tests','stream_tests','nv12_convert_tests','audio_fifo_tests','pairing_tests']) {
  const executable = fileURLToPath(new URL(`../build/${name}${process.platform === 'win32' ? '.exe' : ''}`, import.meta.url));
  const result = spawnSync(executable, [], { stdio: 'inherit' });
  if (result.error) throw result.error;
  if(result.status!==0) process.exit(result.status ?? 1);
}
