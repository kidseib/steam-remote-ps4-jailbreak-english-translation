import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { join } from 'node:path';
import { inspectOrbisElf } from './orbis-format.mjs';
import { ps4BuildConfig } from './ps4-build-config.mjs';

const root = fileURLToPath(new URL('../', import.meta.url));
const sdk = process.env.OO_PS4_TOOLCHAIN;
if (!sdk) throw new Error('Set OO_PS4_TOOLCHAIN to the OpenOrbis release used for packaging');
const host = process.platform === 'win32' ? 'windows' : process.platform === 'darwin' ? 'macos' : 'linux';
const extension = process.platform === 'win32' ? '.exe' : '';
const tool = name => join(sdk, 'bin', host, name + extension);
const config = ps4BuildConfig(root);
const { output } = config;
const pkg = join(output, config.contentId + '.pkg');
function run(command, args) {
  const result = spawnSync(command, args, { encoding: 'utf8', env: { ...process.env, DOTNET_ROLL_FORWARD: 'Major' } });
  if (result.error) throw result.error;
  assert.equal(result.status, 0, result.stderr || result.stdout);
  return result.stdout;
}
const validation = run(tool('PkgTool.Core'), ['pkg_validate', pkg]);
assert.doesNotMatch(validation, /\[(?:FAIL|ERROR)\]/i);
assert.match(validation, /\[OK\].*PKG Header Signature/);
const elf = run(tool('readoelf'), ['-h', join(output, 'probe.oelf')]);
assert.match(elf, /SCE Executable/);
assert.match(elf, /EM_X86_64/);
const executable = readFileSync(join(output, 'probe.oelf'));
const layout = inspectOrbisElf(executable);
const manifest = JSON.parse(readFileSync(join(output, 'manifest.json'), 'utf8'));
if (!config.boot) {
  const buildInfo = `SteamLink PS4 UI ${config.version} initializing\n` +
    `Source revision: ${manifest.source_revision}\nPS4 title ID: ${config.titleId}\n`;
  assert.ok(executable.includes(buildInfo), 'Executable build identity does not match the package manifest');
}
const temporary = mkdtempSync(join(output, 'verify-'));
const files = ['eboot.bin', 'sce_sys/about/right.sprx', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx',
  ...(config.boot?[]:['assets/images/ui-background.bgra','assets/images/ui-font-alpha.bin'])];
try {
  run(tool('PkgTool.Core'), ['pkg_extract', pkg, temporary]);
  for (const name of files) assert.deepEqual(readFileSync(join(temporary, 'uroot', name)), readFileSync(join(output, name)), `Packaged bytes differ: ${name}`);
  const entries = run(tool('PkgTool.Core'),['pkg_listentries',pkg]);
  const iconEntry = entries.match(/^0x[0-9a-f]+\s+0x[0-9a-f]+\s+[0-9a-f]+\s+(\d+)\s+.*\bICON0_PNG\s*$/im);
  assert.ok(iconEntry,'Package does not contain ICON0_PNG');
  // This SDK CLI accepts the table index, despite naming the parameter entry_id.
  run(tool('PkgTool.Core'),['pkg_extractentry',pkg,iconEntry[1],join(temporary,'icon0.png')]);
  assert.deepEqual(readFileSync(join(temporary,'icon0.png')),readFileSync(join(root,'logoSteam.png')),'Packaged icon differs from logoSteam.png');
  const bytes = readFileSync(pkg);
  // The published artifact is a byte copy of the packaged Content ID file.
  assert.deepEqual(readFileSync(join(output, config.releaseName)), bytes,
    'Release package differs from the packaged Content ID file');
  writeFileSync(join(output, 'verification.json'), JSON.stringify({
    package: config.contentId + '.pkg',
    release_package: config.releaseName,
    source_revision: manifest.source_revision,
    sha256: createHash('sha256').update(bytes).digest('hex'),
    pkg_validation: 'pass', orbis_elf_header: 'pass', orbis_segment_layout: layout, extracted_files_match: files,
    user_icon_match: 'pass',
    console_installation: 'not-tested', console_execution: 'not-tested',
  }, null, 2) + '\n');
  console.log('PASS: PKG hashes/signatures, Orbis layout and exact extracted application/runtime module bytes');
} finally { rmSync(temporary, { recursive: true, force: true }); }
