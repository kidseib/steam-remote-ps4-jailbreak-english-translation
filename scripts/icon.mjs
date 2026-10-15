import { readFileSync, writeFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

if (!process.argv[2]) throw new Error('Usage: node scripts/icon.mjs OUTPUT.png');
const source = fileURLToPath(new URL('../logoSteam.png', import.meta.url));
const bytes = readFileSync(source);
if (bytes.length < 33 || bytes.subarray(0,8).toString('hex') !== '89504e470d0a1a0a' ||
    bytes.subarray(12,16).toString() !== 'IHDR') throw new Error('logoSteam.png is not a PNG');
const width = bytes.readUInt32BE(16), height = bytes.readUInt32BE(20);
if (width !== 512 || height !== 512) throw new Error(`PS4 icon must be 512x512; got ${width}x${height}`);
writeFileSync(process.argv[2], bytes);
console.log(`Using logoSteam.png (${width}x${height}, ${bytes.length} bytes) as PS4 icon`);
