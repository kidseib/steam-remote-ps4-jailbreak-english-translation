import { existsSync, readFileSync } from 'node:fs';

// Audio evidence checker for one PS4 run. Point it at the console log
// (/data/steamlink-ui.log) and it reports, step by step, how far the Raw PCM
// audio path went and what each missing line means.
//
//   node tools/audio-log-check.mjs CAMINHO_DO_STEAMLINK-UI.LOG
const path = process.argv[2];
if (!path || !existsSync(path)) {
  console.error('Uso: node tools/audio-log-check.mjs /caminho/steamlink-ui.log');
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

add(Boolean(negotiation), 'Negociação de mídia',
  negotiation ? negotiation.replace(/^.*media /, '') : 'nenhuma linha SetConfig; a sessão não chegou à negociação');
if (negotiation) {
  if (audioCodec === '1') add(true, 'Codec de áudio pedido', 'Raw PCM (1), estéreo, sem compressão');
  else if (audioCodec === '0') add(false, 'Codec de áudio pedido',
    'audio desligado (campo 2 = 0): veja Configurações > Áudio ou /data/steamlink-options.txt (audio=0)');
  else add(false, 'Codec de áudio pedido', `codec ${audioCodec} (esperado 1 = Raw PCM)`);
}
add(Boolean(startAudio), 'StartAudioData do host',
  startAudio ? startAudio.replace(/^.*media /, '') : 'o host não abriu o canal de áudio (chegou a negociar áudio?)');
if (unsupported) add(false, 'Codec escolhido pelo host', `codec ${unsupported.match(/codec (\d+)/)[1]} não suportado (só Raw PCM é decodificado)`);
add(Boolean(outputOpen) && outputOk, 'Saída sceAudioOut',
  outputOpen ? outputOpen.replace(/^.*audio /, 'audio ') : 'sceAudioOutOpen não foi chamado (nenhum pacote de áudio chegou)');
add(Boolean(threadCreate) && threadOk, 'Thread de saída',
  threadCreate ? (threadOk ? threadCreate.replace(/^.*audio /, 'audio ')
    : `${threadCreate.replace(/^.*audio /, 'audio ')} — sem thread ninguém consome a FIFO`) :
    'thread não criada');
if (threadCode && !threadOk) add(false, 'Motivo da thread',
  threadCode === '80020001' ? 'EPERM (0x80020001): afinidade fora da máscara de CPUs do app' :
    `código 0x${threadCode}`);
add(Boolean(primed), 'Pré-buffer (~20 ms)',
  primed ? primed.replace(/^.*audio /, 'audio ') :
    (threadOk ? 'a FIFO nunca encheu o pré-buffer; o som fica mudo/instável' :
      'sem thread de saída: o pré-buffer nunca roda'));
add(firstPackets.length > 0, 'Pacotes PCM recebidos',
  firstPackets.length ? firstPackets[0].replace(/^.*audio /, 'audio ') : 'nenhum pacote de áudio foi remontado');
if (unavailable.length) add(false, 'Falha ao abrir a saída', unavailable[0].trim());

if (stats.length) {
  const s = stats.at(-1);
  const pick = (key) => s.match(new RegExp(key + '=(\\d+)'))?.[1] ?? '?';
  const underflows = Number(pick('underflows'));
  const overruns = Number(pick('overruns'));
  const gaps = Number(pick('gaps'));
  const packets = Number(pick('packets'));
  const fifo = Number(pick('fifo'));
  add(packets > 0 && fifo > 0, 'Fluxo contínuo',
    `pacotes=${packets} fifo=${fifo}ms underflows=${underflows} overruns=${overruns} gaps=${gaps}`);
  const trims = Number(pick('trims'));
  const trimmed = Number(pick('trimmed_frames'));
  if (fifo > 45) add(false, 'Latência de áudio',
    `fifo=${fifo}ms: o áudio fica atrasado em relação ao vídeo (alvo ~21 ms)`);
  else add(true, 'Latência de áudio',
    `fifo=${fifo}ms${Number.isFinite(trims) && trims > 0 ? ` (${trims} ajustes, ${trimmed} quadros antigos descartados)` : ''}`);
  if (underflows > 50) add(false, 'Estabilidade', `${underflows} falhas de buffer: a rede/PC está enviando áudio irregular`);
  if (overruns > 0) add(false, 'Excesso de dados',
    `${overruns} quadros antigos descartados: a FIFO encheu (${threadOk ? 'CPU/thread ocupada' : 'sem thread consumindo'})`);
  if (gaps > 5) add(false, 'Perdas', `${gaps} pacotes de áudio perdidos/desalinhados`);
} else if (startAudio) {
  add(false, 'Fluxo contínuo', 'sem linhas "audio stats": a saída fechou antes ou a thread não rodou');
}
if (heartbeats.length) add(true, 'Heartbeat', heartbeats.at(-1).trim());
if (closed) add(true, 'Encerramento limpo', closed.replace(/^.*audio /, 'audio '));

const width = Math.max(...rows.map((r) => r.label.length));
console.log(`Log analisado: ${path}`);
console.log(`Linhas: ${lines.length}\n`);
for (const row of rows) console.log(`${row.ok ? '[ok]  ' : '[!!]  '}${row.label.padEnd(width)}  ${row.detail}`);
const failures = rows.filter((r) => !r.ok).length;
console.log(`\n${failures === 0 ? 'Áudio aparentemente saudável neste log.' : `${failures} ponto(s) a investigar.`}`);
console.log('\nDica: se o som saiu como ruído, procure a primeira linha "audio packet=" (mostra offset/rate/channels usados) e envie-a junto.');
process.exit(failures === 0 ? 0 : 1);
