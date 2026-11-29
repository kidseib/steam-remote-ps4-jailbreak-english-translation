import { existsSync, readFileSync } from 'node:fs';

// Audio evidence checker for one PS4 run. Point it at the console log
// (/data/steamlink-ui.log) and it reports, step by step, how far the Raw PCM
// audio path went and what each missing line means.
//
//   node tools/audio-log-check.mjs PATH_TO_STEAMLINK-UI.LOG
const path = process.argv[2];
if (!path || !existsSync(path)) {
  console.error('Usage: node tools/audio-log-check.mjs /path/to/steamlink-ui.log');
  process.exit(2);
}
const text = readFileSync(path, 'utf8');
const lines = text.split(/\r?\n/);
const find = (pattern) => lines.filter((line) => pattern.test(line));
const last = (pattern) => find(pattern).at(-1) ?? null;

const negotiation = last(/media NegotiationInit=.*SetConfig sent=1/);
const audioCodec = negotiation?.match(/audio=codec(\d+)/)?.[1] ??
  (negotiation && /audio=off/.test(negotiation) ? '0' : undefined);
const startAudio = last(/media StartAudioData/);
const unsupported = last(/media audio codec (\d+) unsupported/);
const outputOpen = last(/audio output attempt=/) ?? last(/audio output init=/);
const outputHandle = outputOpen?.match(/handle=(-?\d+)/)?.[1];
const outputOk = outputHandle !== undefined && Number(outputHandle) > 0;
const threadCreate = last(/audio thread create=/);
const threadResult = threadCreate?.match(/create=(-?\d+)/)?.[1];
const threadOk = threadResult !== undefined && Number(threadResult) === 0;
const threadCode = threadResult === undefined ? null : (Number(threadResult) >>> 0).toString(16).padStart(8, '0');
const primed = last(/audio primed/);
const firstPackets = find(/audio packet=\d+/).slice(0, 3);
const stats = find(/audio stats/);
const heartbeats = find(/UI heartbeat .*audio=/);
const closed = last(/audio output closed=/);
const overrun = find(/audio overrun/);
const unavailable = find(/audio output unavailable/);

const rows = [];
const add = (ok, label, detail) => rows.push({ ok, label, detail });

add(Boolean(negotiation), 'Media negotiation',
  negotiation ? negotiation.replace(/^.*media /, '') : 'No SetConfig line. The session did not reach negotiation.');
if (negotiation) {
  if (audioCodec === '1') add(true, 'Requested audio codec', 'Raw PCM (1), stereo, uncompressed');
  else if (audioCodec === '0') add(false, 'Requested audio codec',
    'Audio is off (field 2 = 0). Check Settings > Audio or /data/steamlink-options.txt (audio=0).');
  else add(false, 'Requested audio codec', `codec ${audioCodec} (expected 1 = Raw PCM)`);
}
add(Boolean(startAudio), 'Host StartAudioData',
  startAudio ? startAudio.replace(/^.*media /, '') : 'The host did not open the audio channel. Check whether audio negotiation completed.');
if (unsupported) add(false, 'Host-selected codec', `codec ${unsupported.match(/codec (\d+)/)[1]} is unsupported (the client decodes Raw PCM only)`);
add(Boolean(outputOpen) && outputOk, 'sceAudioOut output',
  outputOpen ? outputOpen.replace(/^.*audio /, 'audio ') : 'sceAudioOutOpen was never called because no audio packets arrived.');
add(Boolean(threadCreate) && threadOk, 'Output thread',
  threadCreate ? (threadOk ? threadCreate.replace(/^.*audio /, 'audio ')
    : `${threadCreate.replace(/^.*audio /, 'audio ')} — without the output thread, nothing drains the FIFO`) :
    'Output thread was not created');
if (threadCode && !threadOk) add(false, 'Output thread error',
  threadCode === '80020001' ? 'EPERM (0x80020001): CPU affinity is outside the CPU mask for the app' :
    `code 0x${threadCode}`);
add(Boolean(primed), 'Prebuffer (~20 ms)',
  primed ? primed.replace(/^.*audio /, 'audio ') :
    (threadOk ? 'The FIFO never filled the prebuffer. Audio may be muted or unstable.' :
      'The prebuffer cannot run without an output thread.'));
add(firstPackets.length > 0, 'PCM packets received',
  firstPackets.length ? firstPackets[0].replace(/^.*audio /, 'audio ') : 'No audio packets were reassembled.');
if (unavailable.length) add(false, 'Could not open audio output', unavailable[0].trim());

if (stats.length) {
  const s = stats.at(-1);
  const pick = (key) => s.match(new RegExp(key + '=(\\d+)'))?.[1] ?? '?';
  const underflows = Number(pick('underflows'));
  const overruns = Number(pick('overruns'));
  const gaps = Number(pick('gaps'));
  const packets = Number(pick('packets'));
  const fifo = Number(pick('fifo'));
  add(packets > 0 && fifo > 0, 'Continuous playback',
    `packets=${packets} fifo=${fifo}ms underflows=${underflows} overruns=${overruns} gaps=${gaps}`);
  const trims = Number(pick('trims'));
  const trimmed = Number(pick('trimmed_frames'));
  if (fifo > 45) add(false, 'Audio latency',
    `fifo=${fifo}ms: audio lags behind video (target ~21 ms)`);
  else add(true, 'Audio latency',
    `fifo=${fifo}ms${Number.isFinite(trims) && trims > 0 ? ` (${trims} trims, ${trimmed} old frames dropped)` : ''}`);
  if (underflows > 50) add(false, 'Stability', `${underflows} buffer underruns. Audio from the PC or network is arriving irregularly.`);
  if (overruns > 0) add(false, 'Buffer overruns',
    `${overruns} old frames dropped because the FIFO filled up (${threadOk ? 'CPU or output thread busy' : 'no output thread draining the FIFO'})`);
  if (gaps > 5) add(false, 'Packet loss', `${gaps} audio packets lost or out of alignment`);
} else if (startAudio) {
  add(false, 'Continuous playback', 'No "audio stats" lines. Output closed early or the thread did not run.');
}
if (heartbeats.length) add(true, 'Heartbeat', heartbeats.at(-1).trim());
if (closed) add(true, 'Clean shutdown', closed.replace(/^.*audio /, 'audio '));

const width = Math.max(...rows.map((r) => r.label.length));
console.log(`Log checked: ${path}`);
console.log(`Lines: ${lines.length}\n`);
for (const row of rows) console.log(`${row.ok ? '[ok]  ' : '[!!]  '}${row.label.padEnd(width)}  ${row.detail}`);
const failures = rows.filter((r) => !r.ok).length;
console.log(`\n${failures === 0 ? 'Audio appears healthy in this log.' : `${failures} issue(s) to investigate.`}`);
console.log('\nIf the audio sounded like noise, include the first "audio packet=" line when reporting the issue. It shows the offset, rate, and channel count.');
process.exit(failures === 0 ? 0 : 1);
