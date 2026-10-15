import assert from 'node:assert/strict';
import { test } from 'node:test';
import { existsSync, readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { inspectOrbisElf, stageOrbisLinkerScript } from '../scripts/orbis-format.mjs';
import { ps4BuildConfig } from '../scripts/ps4-build-config.mjs';

function elf(tlsAddress = 0x2020, tlsOffset = 0x120) {
  const bytes = Buffer.alloc(0x140);
  bytes.write('7f454c460201', 0, 'hex');
  bytes.writeUInt16LE(0xfe10,16); bytes.writeUInt16LE(62,18);
  bytes.writeBigUInt64LE(0x1000n,24); bytes.writeBigUInt64LE(64n,32);
  bytes.writeUInt16LE(56,54); bytes.writeUInt16LE(2,56);
  const segment = (p, type, flags, offset, vaddr, filesz, memsz, align) => {
    bytes.writeUInt32LE(type,p); bytes.writeUInt32LE(flags,p+4);
    for (const [relative,value] of [[8,offset],[16,vaddr],[32,filesz],[40,memsz],[48,align]])
      bytes.writeBigUInt64LE(BigInt(value),p+relative);
  };
  segment(64,1,5,0x100,0x1000,16,16,16);
  segment(120,7,4,tlsOffset,tlsAddress,0,8,32);
  return bytes;
}
test('reject TLS misalignment even when offset/vaddr are congruent', () => {
  assert.throws(() => inspectOrbisElf(elf(0x2008,0x108)), /TLS alignment violation/);
  assert.equal(inspectOrbisElf(elf()).entry, 0x1000);
});
test('reject out-of-bounds tables, invalid load and entry point', () => {
  assert.throws(() => inspectOrbisElf(elf().subarray(0,100)), /table/);
  const bounds = elf(); bounds.writeBigUInt64LE(0x1000n,64+32);
  assert.throws(() => inspectOrbisElf(bounds), /bounds/);
  const entry = elf(); entry.writeBigUInt64LE(0x9999n,24);
  assert.throws(() => inspectOrbisElf(entry), /Entry point/);
});
test('linker staging captures suffixed TLS/data sections without mutating SDK', () => {
  const source = '.tls : {\n*(.tdata);\n*(.tbss);\n}\n.data : { *(.data) }';
  const output = stageOrbisLinkerScript(source);
  assert.match(output, /\.tls : ALIGN\(0x20\)/);
  assert.match(output, /\.tbss \.tbss\.\*/);
  assert.match(output, /\.tdata \.tdata\.\*/);
  assert.match(output, /\.data \.data\.\*/);
  assert.throws(() => stageOrbisLinkerScript('unknown'), /Unsupported SDK/);
});
test('package identities have valid lengths and separate boot/discovery titles', () => {
  const boot = ps4BuildConfig('.', ['--boot']), discovery = ps4BuildConfig('.', []);
  for (const config of [boot,discovery]) {
    assert.equal(config.contentId.length,36);
    assert.match(config.contentId,/^[A-Z]{2}\d{4}-[A-Z]{4}\d{5}_00-[A-Z0-9]{16}$/);
  }
  assert.notEqual(boot.titleId,discovery.titleId);
});
const oldElf = fileURLToPath(new URL('../ps4/build/probe.oelf', import.meta.url));
test('regression: original user-rejected executable fails TLS check', { skip: !existsSync(oldElf) }, () => {
  assert.throws(() => inspectOrbisElf(readFileSync(oldElf)), /TLS alignment violation/);
});
