import sharp from 'sharp';
import { mkdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../', import.meta.url));
const output = process.argv[2];
if (!output) throw new Error('Usage: node scripts/ui-assets.mjs OUTPUT_DIRECTORY');
mkdirSync(output, { recursive: true });
// Abstract background only: the menu draws every card, icon and label at run
// time (states change constantly), so nothing here may bake UI content. The
// gradient, glows and blurred strokes carry the Steam Link blue identity and
// match the reference recording's depth without any per-frame GPU cost.
// Rendered at 1920x1080 from the same 1280x720 design viewBox, so the layout
// scales 1.5x exactly like the UI renderer's design-space scaling.
const svg = `<svg xmlns="http://www.w3.org/2000/svg" width="1920" height="1080" viewBox="0 0 1280 720">
<defs>
 <linearGradient id="bg" x2="0.9" y2="1"><stop stop-color="#04182e"/><stop offset=".45" stop-color="#07436e"/><stop offset="1" stop-color="#116d9d"/></linearGradient>
 <radialGradient id="glow"><stop stop-color="#1498e9" stop-opacity=".30"/><stop offset="1" stop-color="#1498e9" stop-opacity="0"/></radialGradient>
 <radialGradient id="glow2"><stop stop-color="#2fb8ff" stop-opacity=".18"/><stop offset="1" stop-color="#2fb8ff" stop-opacity="0"/></radialGradient>
 <filter id="blur"><feGaussianBlur stdDeviation="26"/></filter>
 <filter id="blur2"><feGaussianBlur stdDeviation="60"/></filter>
</defs>
<rect width="1280" height="720" fill="url(#bg)"/>
<ellipse cx="560" cy="70" rx="520" ry="260" fill="url(#glow)"/>
<ellipse cx="1150" cy="660" rx="420" ry="220" fill="url(#glow2)"/>
<path d="M-90 555 Q220 605 120 370 Q-40 185 120 280 T480 390 Q700 450 1220 330" stroke="#259cd1" stroke-width="12" fill="none" opacity=".14" filter="url(#blur)"/>
<path d="M160 800 Q175 340 585 525 T1430 450" stroke="#43b9e7" stroke-width="45" fill="none" opacity=".09" filter="url(#blur)"/>
<path d="M-60 120 Q420 40 700 190 T1340 120" stroke="#0d5f96" stroke-width="70" fill="none" opacity=".18" filter="url(#blur2)"/>
</svg>`;
writeFileSync(join(output,'ui-layout.svg'),svg);
await sharp(Buffer.from(svg)).png().toFile(join(output,'ui-layout.png'));
const background = await sharp(Buffer.from(svg)).ensureAlpha().raw().toBuffer();
for (let i=0;i<background.length;i+=4) [background[i],background[i+2]] = [background[i+2],background[i]];
writeFileSync(join(output,'ui-background.bgra'),background);
let characters = '';
// 16x6 cells of 96x96 (ASCII 32..126) at 1.5x the original 64x64/26px atlas,
// matching the 1080p render target (ui_font_cell in include/steamlink/ui.hpp).
for (let i=32;i<127;++i) {
  const value = String.fromCharCode(i).replaceAll('&','&amp;').replaceAll('<','&lt;').replaceAll('>','&gt;');
  const cell = i-32;
  characters += `<text x="${(cell%16)*96+3}" y="${Math.floor(cell/16)*96+63}">${value}</text>`;
}
const font = `<svg xmlns="http://www.w3.org/2000/svg" width="1536" height="576"><g font-family="DejaVu Sans Mono,Consolas,monospace" font-size="39" fill="white">${characters}</g></svg>`;
const alpha = await sharp(Buffer.from(font)).ensureAlpha().extractChannel(3).raw().toBuffer();
writeFileSync(join(output,'ui-font-alpha.bin'),alpha);
console.log('UI assets:', output, 'abstract 1920x1080 BGRA background + 1536x576 ASCII alpha atlas');
