import { copyFileSync, existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { join, resolve } from 'node:path';
import { stageOrbisLinkerScript, inspectOrbisElf } from './orbis-format.mjs';
import { ps4BuildConfig } from './ps4-build-config.mjs';

const root = fileURLToPath(new URL('../', import.meta.url));
const sdk = process.env.OO_PS4_TOOLCHAIN?.replaceAll('\\', '/');
if (!sdk || !existsSync(join(sdk, 'lib', 'crt1.o')))
  throw new Error('Set OO_PS4_TOOLCHAIN to an extracted OpenOrbis release containing lib/crt1.o');
const compiler = process.env.CLANG ?? 'clang';
const linker = process.env.LLD ?? 'ld.lld';
const config = ps4BuildConfig(root);
const { output } = config;
let sourceRevision = 'Unknown';
if (existsSync(join(root, '.git'))) {
  const readGit = args => spawnSync('git', args, { cwd: root, encoding: 'utf8' });
  const revision = readGit(['rev-parse', '--short=12', 'HEAD']);
  const commit = revision.stdout?.trim();
  if (revision.status === 0 && /^[a-f0-9]{12,40}$/.test(commit)) {
    sourceRevision = commit;
    const worktree = readGit(['status', '--porcelain', '--untracked-files=normal']);
    if (worktree.status !== 0) sourceRevision += '-unverified';
    else if (worktree.stdout.trim()) sourceRevision += '-modified';
  }
}
mkdirSync(output, { recursive: true });
function run(command, args, cwd = root, environment = {}) {
  console.log(command, ...args);
  const result = spawnSync(command, args, { cwd, stdio: 'inherit', env: { ...process.env, ...environment } });
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error(`Command failed (${result.status}): ${command}`);
}
const common = ['--target=x86_64-pc-freebsd12-elf', '-fPIC',
  '-funwind-tables', '-O2', '-Wall', '-Wextra', '-D_POSIX_C_SOURCE=200809L',
  `-DSTEAMLINK_BUILD_VERSION="${config.version}"`,
  `-DSTEAMLINK_SOURCE_REVISION="${sourceRevision}"`,
  `-DSTEAMLINK_PS4_TITLE_ID="${config.titleId}"`,
  '-I', join(root, 'include'),
  '-isystem', join(sdk, 'include')];
const objects = [];
if(!config.boot) run(process.execPath,[join(root,'scripts','ui-assets.mjs'),join(output,'assets','images')]);
const sources = config.boot ? [['ps4/boot.c', 'main.o']] : [
  ['ps4/main.cpp', 'main.o'], ['ps4/ui_backend.cpp','ui_backend.o'],
  ['ps4/native_discovery.cpp','native_discovery.o'], ['ps4/native_pairing.cpp','native_pairing.o'],
  ['ps4/native_streaming.cpp','native_streaming.o'],
  ['src/ui.cpp','ui.o'], ['src/discovery.cpp', 'discovery.o'],
  ['src/crypto.cpp','crypto.o'], ['src/rsa.cpp','rsa.o'], ['src/x25519.cpp','x25519.o'],
  ['src/pairing.cpp','pairing.o'], ['src/stream_session.cpp','stream_session.o'],
];
for (const [source, name] of sources) {
  const object = join(output, name);
  const language = config.boot ? ['-std=c11'] : ['-x', 'c++', '-std=c++17', '-nostdinc++', '-isystem', join(sdk, 'include/c++/v1')];
  run(compiler, [...common, ...language, '-c', join(root, source), '-o', object]);
  objects.push(object);
}
const script = join(output, 'link.x');
writeFileSync(script, stageOrbisLinkerScript(readFileSync(join(sdk, 'link.x'), 'utf8')));
const libraries = config.boot ? ['-lc', '-lkernel'] : ['-lc++', '-lc++abi', '-lunwind', '-lc', '-lkernel', '-lSceNet', '-lSceSysmodule', '-lSceVideoOut', '-lScePad', '-lSceUserService', '-lSceVideodec2', '-lSceAudioOut', '-lSceImeDialog'];
run(linker, ['-m', 'elf_x86_64', '-pie',
  '--script=' + script, '--eh-frame-hdr', '-z', 'max-page-size=0x4000',
  '-o', join(output, 'probe.elf'), ...objects, join(sdk, 'lib', 'crt1.o'),
  '-L', join(sdk, 'lib'), ...libraries,
  join(sdk, 'lib', 'libclang_rt.builtins-x86_64.a')].map(value => value.replaceAll('\\', '/')), join(sdk, 'lib'));
const host = process.platform === 'win32' ? 'windows' : process.platform === 'darwin' ? 'macos' : 'linux';
const extension = process.platform === 'win32' ? '.exe' : '';
const tool = name => join(resolve(sdk), 'bin', host, name + extension);
run(tool('create-fself'), ['-in=probe.elf',
  '-out=probe.oelf', '--eboot', 'eboot.bin',
  '--paid', '0x3800000000000011'], output);
inspectOrbisElf(readFileSync(join(output, 'probe.oelf')));
console.log('PS4 eboot generated:', join(output, 'eboot.bin'));
if (process.argv.includes('--pkg')) {
  const system = join(output, 'sce_sys');
  mkdirSync(join(system, 'about'), { recursive: true });
  const right = join(sdk, 'samples', 'hello_world', 'sce_sys', 'about', 'right.sprx');
  if (!existsSync(right)) throw new Error('OpenOrbis hello_world/about/right.sprx is required');
  copyFileSync(right, join(system, 'about', 'right.sprx'));
  const moduleDirectory = join(output, 'sce_module');
  mkdirSync(moduleDirectory, { recursive: true });
  for (const name of ['libc.prx', 'libSceFios2.prx']) {
    const source = join(sdk, 'samples', 'hello_world', 'sce_module', name);
    if (!existsSync(source)) throw new Error(`Missing required OpenOrbis runtime module: ${source}`);
    copyFileSync(source, join(moduleDirectory, name));
  }
  run(process.execPath, [join(root, 'scripts', 'icon.mjs'), join(system, 'icon0.png')]);
  const pkgtool = tool('PkgTool.Core');
  const environment = { DOTNET_ROLL_FORWARD: 'Major' };
  const sfo = join(system, 'param.sfo');
  run(pkgtool, ['sfo_new', sfo], root, environment);
  const contentId = config.contentId;
  for (const [name, type, size, value] of [
    ['APP_TYPE', 'Integer', 4, 1], ['APP_VER', 'Utf8', 8, config.version],
    ['ATTRIBUTE', 'Integer', 4, 0], ['CATEGORY', 'Utf8', 4, 'gd'],
    ['CONTENT_ID', 'Utf8', 48, contentId], ['DOWNLOAD_DATA_SIZE', 'Integer', 4, 0],
    ['SYSTEM_VER', 'Integer', 4, 0], ['TITLE', 'Utf8', 128, config.title],
    ['TITLE_ID', 'Utf8', 12, config.titleId], ['VERSION', 'Utf8', 8, config.version],
  ]) run(pkgtool, ['sfo_setentry', sfo, name, '--type', type, '--maxsize', String(size), '--value', String(value)], root, environment);
  run(tool('create-gp4'), ['-out', 'probe.gp4', '--content-id=' + contentId,
    '--files', 'eboot.bin sce_sys/param.sfo sce_sys/icon0.png sce_sys/about/right.sprx sce_module/libc.prx sce_module/libSceFios2.prx' +
      (config.boot?'':' assets/images/ui-background.bgra assets/images/ui-font-alpha.bin')], output);
  run(pkgtool, ['pkg_build', 'probe.gp4', '.'], output, environment);
  const pkg = join(output, contentId + '.pkg');
  if (!existsSync(pkg)) throw new Error('Packaging did not produce the expected PKG');
  run(pkgtool, ['pkg_validate', pkg], root, environment);
  // The console validates the Sony Content ID inside the package, so the built
  // file keeps that name. The artifact published in a release is a byte copy
  // named after the project and the version.
  const releasePackage = join(output, config.releaseName);
  copyFileSync(pkg, releasePackage);
  const artifacts = ['probe.elf', 'probe.oelf', 'eboot.bin', 'sce_sys/icon0.png', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx',
    ...(config.boot?[]:['assets/images/ui-background.bgra','assets/images/ui-font-alpha.bin']), contentId + '.pkg', config.releaseName].map(name => {
    const bytes = readFileSync(join(output, name));
    return { name, bytes: bytes.length, sha256: createHash('sha256').update(bytes).digest('hex') };
  });
  writeFileSync(join(output, 'manifest.json'), JSON.stringify({
    application: config.title, version: config.version, source_revision: sourceRevision, release_package: config.releaseName,
    target: JSON.parse(readFileSync(join(root, 'ps4', 'target.json'), 'utf8')),
    validation: 'PkgTool.Core pkg_validate completed', artifacts,
  }, null, 2) + '\n');
  console.log('Diagnostic PKG generated:', pkg);
  console.log('Release package:', releasePackage);
}
