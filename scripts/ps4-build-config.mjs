import { join } from 'node:path';

// Build identity for the PS4 packages. `contentId` must keep the Sony format
// (2 letters, 4 digits, dash, 4 letters, 5 digits, underscore, 2 digits, dash,
// 16 characters) because the console validates it; `releaseName` is the file
// name published in the GitHub release (project name + version).
export function ps4BuildConfig(root, args = process.argv.slice(2)) {
  const boot = args.includes('--boot');
  return {
    boot,
    output: join(root, 'ps4', 'build', boot ? 'v004' : 'v1.0.40', boot ? 'boot-test' : 'video'),
    titleId: boot ? 'STLQ00002' : 'STLQ00001',
    contentId: boot ? 'IV0000-STLQ00002_00-STEAMLINKBOOT000' : 'IV0000-STLQ00001_00-STEAMLINKPROBE00',
    title: boot ? 'SteamLink Boot Test' : 'Steam Link PS4',
    version: boot ? '0.04' : '1.0.40',
    releaseName: boot ? 'SteamLinkBootTest_0.04.pkg' : 'SteamLinkPs4_1.0.40.pkg',
  };
}
