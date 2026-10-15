// Static loader-format checks. These checks do not establish console compatibility.
export function stageOrbisLinkerScript(source) {
  // OpenOrbis 0.5.4 matches .tbss/.tdata but misses function-section suffixes.
  // create-fself declares PT_TLS alignment 0x20, so align the source TLS as well.
  for (const marker of ['.tls : {', '*(.tdata);', '*(.tbss);', '*(.data)']) {
    if (!source.includes(marker)) throw new Error(`Unsupported SDK linker script: missing ${marker}`);
  }
  return source.replace('.tls : {', '.tls : ALIGN(0x20) {')
    .replace('*(.tdata);', '*(.tdata .tdata.*);')
    .replace('*(.tbss);', '*(.tbss .tbss.*);')
    .replace('*(.data)', '*(.data .data.*)');
}

export function inspectOrbisElf(bytes) {
  if (bytes.length < 64 || bytes.subarray(0,4).toString('hex') !== '7f454c46' || bytes[4] !== 2 || bytes[5] !== 1)
    throw new Error('Expected little-endian ELF64');
  if (bytes.readUInt16LE(16) !== 0xfe10 || bytes.readUInt16LE(18) !== 62)
    throw new Error('Expected Orbis x86-64 executable');
  const integer = (offset) => {
    const value = bytes.readBigUInt64LE(offset);
    if (value > BigInt(Number.MAX_SAFE_INTEGER)) throw new Error('ELF coordinate too large');
    return Number(value);
  };
  const entry = integer(24), start = integer(32);
  const stride = bytes.readUInt16LE(54), count = bytes.readUInt16LE(56);
  if (stride !== 56 || count === 0 || count > 128 || start > bytes.length || count * stride > bytes.length - start)
    throw new Error('Invalid ELF program-header table');
  const headers = [];
  for (let i = 0; i < count; ++i) {
    const p = start + i * stride;
    const h = { type: bytes.readUInt32LE(p), flags: bytes.readUInt32LE(p+4),
      offset: integer(p+8), vaddr: integer(p+16), filesz: integer(p+32), memsz: integer(p+40), align: integer(p+48) };
    if (h.offset > bytes.length || h.filesz > bytes.length - h.offset)
      throw new Error(`Program header ${i} exceeds file bounds`);
    if (h.type === 1 || h.type === 0x61000010 || h.type === 7) {
      if (h.filesz > h.memsz) throw new Error(`Segment ${i}: filesz > memsz`);
      if (h.align > 1 && (BigInt(h.align) & (BigInt(h.align)-1n)) !== 0n)
        throw new Error(`Segment ${i}: alignment is not a power of two`);
      if (h.align > 1 && h.offset % h.align !== h.vaddr % h.align)
        throw new Error(`Segment ${i}: file/virtual alignment mismatch`);
      if (h.type === 7 && h.align > 1 && h.vaddr % h.align !== 0)
        throw new Error(`TLS alignment violation: vaddr=0x${h.vaddr.toString(16)}, align=0x${h.align.toString(16)}`);
    }
    headers.push(h);
  }
  if (!headers.some(h => h.type === 1 && (h.flags & 1) && entry >= h.vaddr && entry < h.vaddr + h.memsz))
    throw new Error('Entry point is outside executable load memory');
  return { entry, program_headers: headers };
}
