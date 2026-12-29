// Static arm64 GKI checks. Never executes module code or communicates with a device.
// Usage: node check-kmi.mjs module.ko Module.symvers kernel.release
// 0 = compared fields matched, 1 = mismatches/incomplete evidence, 2 = invalid inputs.
import { readFile } from 'node:fs/promises';
import { pathToFileURL } from 'node:url';

function requireField(value, message) {
  if (!value) throw new Error(message);
}

function cstring(buf, start) {
  const end = buf.indexOf(0, start);
  requireField(end >= start, 'Invalid or unterminated ELF string');
  return buf.toString('utf8', start, end);
}

function parseElf(buf) {
  requireField(buf.length >= 64 && buf.toString('hex', 0, 7) === '7f454c46020101'
    && buf.readUInt16LE(16) === 1 && buf.readUInt16LE(18) === 183,
    'Expected an uncompressed ELF64 little-endian AArch64 relocatable .ko');
  const start = Number(buf.readBigUInt64LE(40));
  const count = buf.readUInt16LE(60);
  const namesIndex = buf.readUInt16LE(62);
  requireField(buf.readUInt16LE(58) === 64 && count > 0 && namesIndex < count
    && start >= 64 && start + count * 64 <= buf.length, 'Invalid or unsupported ELF section table');
  const sections = Array.from({length: count}, (_, i) => {
    const h = start + i * 64;
    const offset = Number(buf.readBigUInt64LE(h + 24));
    const size = Number(buf.readBigUInt64LE(h + 32));
    const type = buf.readUInt32LE(h + 4);
    if (type !== 8) requireField(offset + size <= buf.length, 'Truncated ELF section');
    return {
      nameIndex: buf.readUInt32LE(h), type, link: buf.readUInt32LE(h + 40),
      step: Number(buf.readBigUInt64LE(h + 56)),
      data: type === 8 ? null : buf.subarray(offset, offset + size),
    };
  });
  requireField(sections[namesIndex].type === 3, 'Missing section names');
  const byName = new Map();
  for (const s of sections) {
    const name = cstring(sections[namesIndex].data, s.nameIndex);
    if (!['.modinfo', '__versions', '__version_ext_names', '__version_ext_crcs'].includes(name)) continue;
    requireField(!byName.has(name) && s.type === 1, 'Invalid or duplicate ELF section ' + name);
    byName.set(name, s.data);
  }
  const symtabs = sections.filter(s => s.type === 2);
  requireField(symtabs.length === 1 && symtabs[0].step === 24 && symtabs[0].data.length >= 24
    && symtabs[0].data.length % 24 === 0, 'Missing or malformed ELF symbol table');
  const {link, data} = symtabs[0];
  requireField(sections[link]?.type === 3, 'Missing symbol string table');
  const required = new Set(['module_layout']);
  const weak = new Set();
  for (let i = 24; i < data.length; i += 24) {
    if (data.readUInt16LE(i + 6) !== 0) continue; // SHN_UNDEF
    const name = cstring(sections[link].data, data.readUInt32LE(i));
    requireField(name, 'Unnamed import');
    (data[i + 4] >> 4 === 2 ? weak : required).add(name);
  }
  const info = byName.get('.modinfo');
  requireField(info?.at(-1) === 0, 'Missing or truncated .modinfo');
  const entries = info.toString().split('\0').filter(s => s.startsWith('vermagic='));
  requireField(entries.length === 1, 'Expected a single vermagic entry');
  return {byName, required, weak, vermagic: entries[0].slice(9).trim()};
}

function versions(sections) {
  const legacy = sections.get('__versions');
  const names = sections.get('__version_ext_names');
  const crcs = sections.get('__version_ext_crcs');
  const records = new Map();
  function add(name, crc) {
    requireField(name && !records.has(name), 'Empty or duplicate version entry ' + name);
    records.set(name, crc);
  }
  // Linux 6.18 prefers the extended pair if both representations are present.
  if (names || crcs) {
    requireField(names && crcs && crcs.length > 0 && crcs.length % 4 === 0,
      'Incomplete extended modversions');
    let p = 0;
    for (let i = 0; i < crcs.length; i += 4) {
      const name = cstring(names, p);
      add(name, crcs.readUInt32LE(i));
      p += Buffer.byteLength(name) + 1;
    }
    requireField(names.subarray(p).every(n => n === 0), 'Extra extended symbol names');
    return {mode: 'extended', records};
  }
  requireField(legacy?.length && legacy.length % 64 === 0, 'Missing or malformed __versions');
  for (let i = 0; i < legacy.length; i += 64) {
    requireField(legacy.readUInt32LE(i + 4) === 0, 'Invalid 64-bit CRC field');
    add(cstring(legacy.subarray(i, i + 64), 8), legacy.readUInt32LE(i));
  }
  return {mode: 'basic', records};
}

function parseSymvers(text) {
  const symbols = new Map();
  for (const line of text.split(/\r?\n/)) {
    if (!line.trim()) continue;
    const [crc, name, provider, type] = line.trim().split(/\s+/);
    requireField(/^0x[\da-f]{1,8}$/i.test(crc) && name && provider && type?.startsWith('EXPORT_SYMBOL'),
      'Invalid Module.symvers row for ' + (name || '(unknown)'));
    requireField(!symbols.has(name), 'Ambiguous export ' + name);
    symbols.set(name, {crc: Number(crc), provider});
  }
  requireField(symbols.size, 'Empty Module.symvers');
  return symbols;
}

const kmi = r => r.match(/^6\.18\.\d+-android17-(\d+)(?:[-+][\w.+-]*)?$/)?.[1];
const hex = n => '0x' + n.toString(16).padStart(8, '0');

export function checkKmi(ko, symvers, release) {
  const {byName, required, weak, vermagic} = parseElf(ko);
  const target = release.trim();
  const [builtFor, ...flags] = vermagic.split(/\s+/);
  const {mode, records} = versions(byName);
  const exports = parseSymvers(symvers);
  const errors = [], warnings = [], dependencies = new Set();
  if (!kmi(target) || !kmi(builtFor) || kmi(target) !== kmi(builtFor)) {
    errors.push('Expected 6.18.x-android17-N with the same explicit KMI generation');
  } else if (target !== builtFor) warnings.push('Different full releases within the same KMI');
  if (!flags.includes('modversions')) errors.push('vermagic lacks modversions');
  for (const name of weak) {
    if (exports.has(name)) required.add(name);
    else if (!required.has(name)) warnings.push('Unresolved weak import ' + name);
  }
  let compared = 0;
  for (const name of new Set([...required, ...records.keys()])) {
    const sym = exports.get(name);
    const crc = records.get(name);
    if (!sym) errors.push('Missing target export ' + name);
    if (crc === undefined) errors.push('Missing module CRC for ' + name);
    if (!sym || crc === undefined) continue;
    if (sym.provider !== 'vmlinux') dependencies.add(sym.provider);
    compared++;
    if (sym.crc !== crc) errors.push('CRC mismatch ' + name + ' (module ' + hex(crc) + ', target ' + hex(sym.crc) + ')');
  }
  return {
    staticMatch: errors.length === 0, target, vermagic, mode, compared, dependencies: [...dependencies],
    errors, warnings,
    scope: 'KMI release, ELF imports and CRCs only. Does not verify full ABI, provider availability, signing, permissions, other vermagic flags or runtime behavior.',
  };
}

if (typeof process !== 'undefined' && process.argv?.[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  try {
    const [modulePath, symPath, releasePath] = process.argv.slice(2);
    requireField(process.argv.length === 5, 'Usage: node check-kmi.mjs module.ko Module.symvers kernel.release');
    const report = checkKmi(await readFile(modulePath), await readFile(symPath, 'utf8'), await readFile(releasePath, 'utf8'));
    console.log(JSON.stringify(report, null, 2));
    process.exitCode = report.staticMatch ? 0 : 1;
  } catch (e) {
    console.error(JSON.stringify({error: e.message}));
    process.exitCode = 2;
  }
}
