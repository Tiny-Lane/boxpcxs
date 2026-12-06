import { closeSync, fstatSync, openSync, readFileSync, readSync, statSync } from 'node:fs';
import { basename, join } from 'node:path';
import { parseArgs } from 'node:util';

type Fields = Record<string, string>;
type Event = { name: string; fields: Fields; line: number };
type Point = [number, number];
type Candidate = {
  identity: string;
  status: string;
  roi: string[];
  missing: string[];
  argumentProducers?: string[];
  slot86Producers?: string[];
  geometry?: { sampledRecords: number; vertexRecords: number };
};
type ArchiveEntry = { seq: bigint; kind: number; words: bigint[] };
type Producer = {
  identity: string;
  recordedPresent?: string;
  submit: ArchiveEntry;
  views: Fields[];
  edges: Fields[];
  records: Uint32Array[];
};

function integer(raw: string | undefined): bigint | undefined {
  if (!raw || !/^(?:\d+|0x[0-9a-f]+)$/i.test(raw)) return undefined;
  return BigInt(raw);
}

function hex(raw: string | undefined): string {
  return /^([0-9a-f]+|0x[0-9a-f]+)$/i.test(raw ?? '')
    ? BigInt('0x' + raw!.replace(/^0x/i, '')).toString(16)
    : '';
}

function candidateIdentity(fields: Fields): string {
  const list = hex(fields.list);
  const recording = integer(fields.recording);
  const operation = integer(fields.op);
  return list && list !== '0' && recording && operation !== undefined
    ? `0x${list}/${recording}/${operation}`
    : '';
}

function fileSize(path: string): number | undefined {
  const info = statSync(path, { throwIfNoEntry: false });
  return info?.isFile() ? info.size : undefined;
}

function readHeader(path: string, size: number): { length: number; header: Buffer } | undefined {
  const length = fileSize(path);
  if (length === undefined || length < size) return undefined;
  const fd = openSync(path, 'r');
  try {
    const header = Buffer.alloc(size);
    return readSync(fd, header) === size ? { length: fstatSync(fd).size, header } : undefined;
  } finally {
    closeSync(fd);
  }
}

function checkBmp(path: string, sourceSize?: string, result?: Fields): string | undefined {
  const bmp = readHeader(path, 54);
  if (!bmp) return `absent or shorter than the 54-byte BMP header (actual ${fileSize(path) ?? 0})`;
  const { header, length } = bmp;
  const width = header.readInt32LE(18);
  const height = Math.abs(header.readInt32LE(22));
  const bits = header.readUInt16LE(28);
  const offset = header.readUInt32LE(10);
  const expected = offset + Math.ceil(width * bits / 32) * 4 * height;
  const source = sourceSize?.match(/^(\d+)x(\d+)$/);
  // Both writers may downscale, preserving the aspect ratio with integer division.
  const wrongSize = source && (width > Number(source[1]) ||
    height !== Math.max(1, Math.floor(Number(source[2]) * width / Number(source[1]))));
  if (header.toString('ascii', 0, 2) !== 'BM' || header.readUInt32LE(14) !== 40 ||
      header.readUInt16LE(26) !== 1 || bits !== 24 || header.readUInt32LE(30) !== 0 ||
      width <= 0 || height <= 0 || offset !== 54 || wrongSize) {
    return 'invalid BMP header or unexpected dimensions';
  }
  if (length !== expected || header.readUInt32LE(2) !== expected) {
    return `expected ${expected} bytes, found ${length}`;
  }
  if (result?.status !== undefined && (result.status !== 'ok' ||
      !['expectedBytes', 'writtenBytes', 'actualBytes'].every(key => integer(result[key]) === BigInt(expected)))) {
    return `artifact integrity report disagrees with the ${expected}-byte BMP`;
  }
}

function parseEvents(path: string): Event[] {
  const text = readFileSync(path, 'utf8');
  return text.split(/\r?\n/).flatMap((line, index) => {
    const name = line.trimStart().match(/^[a-z][a-z0-9-]*(?=\s|$)/)?.[0];
    if (!name) return [];
    const fields = Object.fromEntries([...line.matchAll(/(?:^|\s)([\w-]+)=([^\s]+)/g)]
      .map(match => [match[1], match[2]]));
    return [{ name, fields, line: index + 1 }];
  });
}

function one(events: Event[], name: string, missing: string[], predicate: (event: Event) => boolean = () => true) {
  const found = events.filter(event => event.name === name && predicate(event));
  if (found.length !== 1) missing.push(`${name}: expected one record, found ${found.length}`);
  return found.length === 1 ? found[0].fields : undefined;
}

function fieldsPresent(fields: Fields, keys: string[]) {
  return keys.every(key => fields[key] !== undefined && fields[key] !== '');
}

function hit(point: Point, raster: Fields): boolean {
  const viewport = raster.viewport0?.split(',').map(Number) ?? [];
  const scissor = raster.scissor0?.split(',').map(Number) ?? [];
  const [x, y] = point;
  return viewport.length === 6 && scissor.length === 4 &&
    x >= viewport[0] && x < viewport[0] + viewport[2] &&
    y >= viewport[1] && y < viewport[1] + viewport[3] &&
    x >= scissor[0] && x < scissor[2] && y >= scissor[1] && y < scissor[3];
}

function readProducers(directory: string, events: Event[], archive: ArchiveEntry[], issues: string[],
  confirmedPresent?: bigint, confirmedToken?: bigint): Producer[] {
  const producers: Producer[] = [];
  for (const { fields } of events.filter(event => event.name === 'terrain-pack-gpu' && event.fields.state === 'retired')) {
    const submitPresent = integer(fields['submitted-present']);
    const submitToken = integer(fields.token);
    // A recorded list can retire or replay after this frame's archive is sealed.
    // Only a later Present and a later submit token together exclude it.
    if (confirmedPresent !== undefined && confirmedToken !== undefined && submitPresent !== undefined &&
        submitToken !== undefined && submitPresent > confirmedPresent && submitToken > confirmedToken) continue;
    const identity = candidateIdentity(fields);
    const captured = integer(fields.captured);
    const numberOfBytes = integer(fields.bytes);
    const siblingEvents = events.filter(event => candidateIdentity(event.fields) === identity);
    if (!identity || !captured || numberOfBytes !== captured * 80n ||
        captured > (integer(fields.active) ?? 0n) || fields['edge-gap'] !== '0' ||
        hex(fields.shader) !== 'da6bbde223cedb00' || !fields.file || fields.file !== basename(fields.file) ||
        !/^[a-z0-9_.-]+\.bin$/i.test(fields.file) || !integer(fields['recorded-scene']) ||
        !integer(fields['recorded-present']) || !integer(fields['submitted-present']) ||
        !fieldsPresent(fields, ['active', 'groups', 'cb0'])) {
      issues.push(`PackInstances ${identity || 'missing identity'}: invalid retirement record`);
      continue;
    }
    const path = join(directory, fields.file);
    if (BigInt(fileSize(path) ?? 0) !== numberOfBytes) {
      issues.push(`PackInstances ${identity}: expected ${numberOfBytes} bytes, found ${fileSize(path) ?? 'missing'}`);
      continue;
    }
    if (![fields.queue, fields['fence-object']].every(value => hex(value) && hex(value) !== '0') ||
        !integer(fields.fence) || !integer(fields.token)) {
      issues.push(`PackInstances ${identity}: missing ordered native queue/fence identity`);
      continue;
    }
    const [list, recording, op] = identity.split('/').map(BigInt);
    const draw = archive.find(entry => entry.kind === 58 && entry.words[0] === list &&
      entry.words[1] === recording && entry.words[2] === op && entry.words[3] === 0xda6bbde223cedb00n);
    const submit = archive.find(entry => entry.kind === 52 && entry.words[0].toString(16) === hex(fields.queue) &&
      entry.words[1].toString(16) === hex(fields['fence-object']) && entry.words[2] === integer(fields.fence) &&
      draw && entry.seq > draw.seq);
    const views = siblingEvents.filter(event => event.name === 'terrain-pack-view').map(event => event.fields);
    if (!submit || !views.length) {
      issues.push(`PackInstances ${identity}: operation, matching native retirement event or UAV view metadata absent`);
      continue;
    }
    const data = readFileSync(path);
    const records: Uint32Array[] = [];
    for (let offset = 0; offset < data.length; offset += 80) {
      if (data.readUInt32LE(offset + 56) !== 0x5041434b) continue;
      const record = Uint32Array.from({ length: 20 }, (_, index) => data.readUInt32LE(offset + index * 4));
      if (record[11] !== offset / 80 || record[15] !== 0x504f5354) continue;
      records.push(record);
    }
    if (BigInt(records.length) !== captured) {
      issues.push(`PackInstances ${identity}: verified ${records.length} store and post-read records, reported ${captured}`);
      continue;
    }
    producers.push({ identity, recordedPresent: fields['recorded-present'], submit, views, records,
      edges: siblingEvents.filter(event => event.name === 'terrain-pack-edge').map(event => event.fields) });
  }
  if (!producers.length) issues.push('no retired PackInstances producer with a verified GPU byte artifact');
  return producers;
}

function orderedBefore(producer: Producer, consumer: ArchiveEntry, archive: ArchiveEntry[]): boolean {
  const consumerSubmit = archive.find(entry => entry.kind === 52 &&
    entry.words[0] === consumer.words[0] && entry.words[1] === consumer.words[4] &&
    entry.words[2] === consumer.words[5]);
  return consumerSubmit !== undefined && submissionsOrdered(producer.submit, consumerSubmit, archive);
}

function submissionsOrdered(source: ArchiveEntry, consumerSubmit: ArchiveEntry, archive: ArchiveEntry[]): boolean {
  const [queue, fenceObject, fence] = source.words;
  if (source.seq >= consumerSubmit.seq) return false;
  if (queue === consumerSubmit.words[0] && fenceObject === consumerSubmit.words[1]) {
    return fence < consumerSubmit.words[2];
  }
  // Cross-queue recording order alone does not establish execution order.
  const waited = archive.some(entry => entry.kind === 53 && entry.words[0] === consumerSubmit.words[0] &&
    entry.words[1] === consumerSubmit.words[1] && entry.words[2] <= consumerSubmit.words[2] &&
    entry.words[3] === fenceObject && entry.words[4] >= fence && entry.seq < consumerSubmit.seq);
  if (waited) return true;
  // A successful deferred publication linked to the exact producer GPU
  // fence also proves its retirement preceded the consumer's native submit.
  return archive.some(commit => commit.kind === 51 && commit.words[3] === fenceObject &&
    commit.words[4] === fence && commit.seq < consumerSubmit.seq &&
    archive.some(end => end.kind === 50 && end.words[0] === commit.words[1] && end.words[1] === commit.words[2] &&
      end.words[2] === 0n && end.words[3] === fence && end.seq > source.seq && end.seq < consumerSubmit.seq));
}

export function packSourceChecks(directory: string, events: Event[], archive: ArchiveEntry[], producers: Producer[]) {
  const cpuEvents = events.filter(event => event.name === 'terrain-pack-cpu-source');
  if (!cpuEvents.length) return [];
  const copyEvents = archive.filter(event => event.kind === 66);
  const submitEvents = archive.filter(event => event.kind === 52);
  const fileBytes = (fields: Fields) => {
    const size = integer(fields.bytes);
    const file = fields.file;
    if (!size || size > 0x100000n || !file || file !== basename(file) ||
        !/^[a-z0-9_.-]+\.bin$/i.test(file)) return undefined;
    const path = join(directory, file);
    return BigInt(fileSize(path) ?? 0) === size ? readFileSync(path) : undefined;
  };
  const uploads = events.filter(({ name, fields }) => name === 'terrain-pack-staging' && fields.state === 'saved')
    .flatMap(({ fields }) => {
      const offset = integer(fields['dst-offset']);
      const source = integer(fields['src-offset']);
      const count = integer(fields.bytes);
      const list = hex(fields.list);
      const dst = hex(fields.dst);
      const src = hex(fields.src);
      const order = integer(fields['copy-index']);
      const submit = submitEvents.find(event => event.words[0].toString(16) === hex(fields.queue) &&
        event.words[1].toString(16) === hex(fields['fence-object']) && event.words[2] === integer(fields.fence));
      if (!dst || !src || !list || offset === undefined || source === undefined || !count ||
          order === undefined || !submit) return [];
      const copy = copyEvents.findLast(({ seq, words }) => seq < submit.seq && words[0].toString(16) === list &&
        words[1].toString(16) === dst && words[2].toString(16) === src && words[6] === order &&
        offset >= words[3] && offset + count <= words[3] + words[5] && source === words[4] + offset - words[3]);
      return copy ? [{ fields, submit, offset, count, order }] : [];
    });

  return producers.map(producer => {
    const cpu = cpuEvents.filter(({ fields }) => candidateIdentity(fields) === producer.identity &&
      fields['recorded-present'] === producer.recordedPresent);
    const cpuFields = cpu.length === 1 ? cpu[0].fields : undefined;
    const srv = producer.views.find(view => view.slot === '0' && view.format === '42' && view.stride === '4');
    const begin = integer(srv?.begin);
    const end = integer(srv?.end);
    const validCpu = cpuFields && srv && begin !== undefined && end !== undefined && end > begin &&
      ['saved', 'partial'].includes(cpuFields.state) && hex(cpuFields.resource) === hex(srv.resource) &&
      integer(cpuFields.begin) === begin && integer(cpuFields.end) === end && cpuFields.format === '42';
    const cpuFile = validCpu ? fileBytes(cpuFields) : undefined;
    const cpuBytes = cpuFile && begin !== undefined && end !== undefined && BigInt(cpuFile.length) <= end - begin
      ? cpuFile : undefined;
    const exactUploads = validCpu && cpuFields ? uploads.filter(upload =>
      hex(upload.fields.dst) === hex(srv.resource) && integer(upload.fields.binding) === integer(cpuFields.token) &&
      upload.offset < end && upload.offset + upload.count > begin && submissionsOrdered(upload.submit, producer.submit, archive)) : [];
    exactUploads.sort((a, b) => a.submit.seq === b.submit.seq
      ? (a.order > b.order ? -1 : a.order < b.order ? 1 : 0) : a.submit.seq > b.submit.seq ? -1 : 1);

    type Difference = { lane: number; gpu: number; captured: number };
    let firstCpuDifference: Difference | undefined;
    let firstUploadDifference: Difference | undefined;
    const result = { identity: producer.identity, gpuRecords: producer.records.length,
      cpuState: cpuFields?.state ?? (cpu.length > 1 ? 'ambiguous' : 'absent'),
      cpuCompared: 0, cpuDifferent: 0, orderedUploadRecords: exactUploads.length, uploadCompared: 0, uploadDifferent: 0 };
    const uploadBytes = new Map<object, Buffer | undefined>();
    for (const record of producer.records) {
      // Diagnostic DXIL records the slot0 DWORD and the exact lane index used
      // by its R32_UINT BufferLoad. Each word is compared without conversion.
      const offset = record[11] * 4;
      if (cpuBytes && offset + 4 <= cpuBytes.length) {
        ++result.cpuCompared;
        const word = cpuBytes.readUInt32LE(offset);
        if (word !== record[0]) {
          ++result.cpuDifferent;
          firstCpuDifference ??= { lane: record[11], gpu: record[0], captured: word };
        }
      }
      if (begin === undefined || end === undefined || begin + BigInt(offset) + 4n > end) continue;
      const address = begin + BigInt(offset);
      const upload = exactUploads.find(slice => slice.offset <= address && address + 4n <= slice.offset + slice.count);
      if (!upload) continue;
      if (!uploadBytes.has(upload)) uploadBytes.set(upload, fileBytes(upload.fields));
      const bytes = uploadBytes.get(upload);
      if (bytes) {
        ++result.uploadCompared;
        const word = bytes.readUInt32LE(Number(address - upload.offset));
        if (word !== record[0]) {
          ++result.uploadDifferent;
          firstUploadDifference ??= { lane: record[11], gpu: record[0], captured: word };
        }
      }
    }
    return { ...result, firstCpuDifference, firstUploadDifference };
  });
}

function matchesOutput(producer: Producer, resource: string, offset: bigint, view: Fields, address: bigint) {
  // A raw UAV twin can publish through several copy ranges. Edges are emitted
  // in recording order, so a later copy can read an earlier edge's destination.
  const values = new Map<string, Set<bigint>>([[hex(view.resource), new Set([address])]]);
  for (const edge of producer.edges) {
    const source = integer(edge['src-offset']);
    const destination = integer(edge['dst-offset']);
    const bytes = integer(edge.bytes);
    const from = values.get(hex(edge.source));
    const to = hex(edge.destination);
    if (!from || !to || to === '0' || source === undefined || destination === undefined || !bytes) continue;
    const carried = [...from].filter(value => value >= source && value + 4n <= source + bytes)
      .map(value => destination + (value - source));
    const existing = values.get(to) ?? new Set<bigint>();
    for (const value of carried) existing.add(value);
    values.set(to, existing);
  }
  return values.get(resource)?.has(offset) ?? false;
}

function checkRawPlane(directory: string, stem: string, selectedEvents: Event[], kind: string, record: Fields,
  target: string, points: Point[], issues: string[]) {
  const plane = target === 'stencil' ? '1' : '0';
  const snapshot = `${kind} ${record.snap}`;
  const eventPrefix = kind === 'command-list-close' ? '' : kind + '-';
  const belongs = (event: Event) => event.fields.snap === record.snap &&
    (event.fields.snapshot === kind || (!event.fields.snapshot && !eventPrefix));
  const raw = one(selectedEvents, `gbuffer-${eventPrefix}${target}-raw`, issues, belongs);
  const path = join(directory, `${stem}_${target}.raw`);
  const length = fileSize(path);
  const expected = integer(raw?.expectedBytes);
  const shape = raw?.size?.match(/^(\d+)x(\d+)$/);
  const rowBytes = integer(raw?.rowBytes);
  if (!expected || !shape || !rowBytes || expected !== rowBytes * BigInt(shape[2]) ||
      raw?.status !== 'ok' || raw.plane !== plane || integer(raw.writtenBytes) !== expected ||
      length === undefined || BigInt(length) !== expected) {
    issues.push(`GBuffer snapshot ${snapshot} ${target} plane: status=${raw?.status ?? 'missing'}, expected=${expected ?? 'unknown'}, reported=${raw?.writtenBytes ?? 'missing'}, actual=${length ?? 'missing'}`);
    return;
  }
  const pixelBytes = integer(raw.pixelBytes);
  if (integer(raw.actualBytes) !== expected || raw.snapshot !== kind ||
      (target === 'depth' || target === 'stencil') && raw.subresource !== record[`${target}Subresource`] ||
      !pixelBytes || pixelBytes > 8n || pixelBytes * BigInt(shape[1]) !== rowBytes || (integer(raw.pitch) ?? 0n) < rowBytes) {
    issues.push(`GBuffer snapshot ${snapshot} ${target} plane: ${length} bytes verified, subresource/integrity metadata absent or inconsistent`);
    return;
  }
  const fd = openSync(path, 'r');
  try {
    const pixel = Buffer.alloc(8);
    for (const [x, y] of points) {
      const xy = `${x},${y}`;
      const point = one(selectedEvents, 'gbuffer-point', issues, event =>
        belongs(event) && event.fields.target === target && event.fields.xy === xy);
      const offset = BigInt(y) * rowBytes + BigInt(x) * pixelBytes;
      pixel.fill(0);
      if (BigInt(x) * pixelBytes >= rowBytes || offset + pixelBytes > expected ||
          !point || point.plane !== plane || point.size !== raw.size || integer(point.bytes) !== pixelBytes ||
          readSync(fd, pixel, 0, Number(pixelBytes), Number(offset)) !== Number(pixelBytes) ||
          pixel.readBigUInt64LE(0) !== integer(point.rawLE)) {
        issues.push(`GBuffer snapshot ${snapshot} ${target}: ROI ${xy} unavailable or differs from the raw bytes`);
      }
    }
  } finally {
    closeSync(fd);
  }
}

function findArgumentProducer(source: Fields, readback: Fields, consumer: ArchiveEntry,
  producers: Producer[], archive: ArchiveEntry[]): string[] {
  const address = integer(source['arg-offset']);
  const arg = hex(source.arg);
  const originalX = integer(readback['input-x']);
  if (address === undefined || originalX === undefined || !arg || arg === '0') return [];
  return producers.filter(producer => orderedBefore(producer, consumer, archive) &&
    producer.views.some(view => {
      const begin = integer(view.begin);
      const end = integer(view.end);
      if (view.slot !== '2' || !['raw-direct', 'raw-shadow'].includes(view.class) ||
          begin === undefined || end === undefined || end <= begin || !hex(view.resource) || hex(view.resource) === '0') return false;
      return producer.records.some(record => {
        const rawOffset = BigInt(record[3]);
        const writtenAt = begin + rawOffset;
        return rawOffset + 4n <= BigInt(record[18]) && writtenAt + 4n <= end &&
          BigInt(record[6]) === originalX && BigInt(record[12]) === originalX &&
          matchesOutput(producer, arg, address, view, writtenAt);
      });
    })).map(producer => producer.identity);
}

function typedStoreStride(view: Fields, elements: bigint, begin: bigint, end: bigint): bigint | undefined {
  if (!elements || elements !== integer(view.elements) || end <= begin) return undefined;
  const bytes = end - begin;
  if (bytes % elements) return undefined;
  const stride = bytes / elements;
  const first = integer(view['first-element']);
  if (first === undefined || begin !== first * stride || stride !== integer(view.stride)) return undefined;
  const format = integer(view.format);
  const flags = integer(view.flags);
  const structureStride = integer(view['structure-stride']);
  // Prove that the shader's first 32-bit value occupies one full DWORD in
  // the descriptor's actual layout. Narrow or packed formats cannot prove it.
  if (flags === 1n && format === 39n && structureStride === 0n && stride === 4n) return stride;
  if (flags !== 0n) return undefined;
  if (format === 0n && structureStride === stride && stride >= 4n && stride % 4n === 0n) return stride;
  if (structureStride !== 0n) return undefined;
  // The UINT/SINT/FLOAT variants of R32, R32G32, R32G32B32 and R32G32B32A32.
  const formatsByStride = [[], [41n, 42n, 43n], [16n, 17n, 18n], [6n, 7n, 8n], [2n, 3n, 4n]];
  if (stride % 4n === 0n && format !== undefined && formatsByStride[Number(stride / 4n)]?.includes(format)) {
    return stride;
  }
}

export function findSlot86Producer(group: Event[], decodedValues: Set<number>, consumer: ArchiveEntry,
  producers: Producer[], archive: ArchiveEntry[]): string[] {
  const cb0 = group.find(event => event.name === 'mesh-cb0')?.fields.words?.split(',');
  const slot = group.find(event => event.name === 'mesh-native-srv' &&
    event.fields.table === '0' && event.fields.slot === '86')?.fields;
  if (!slot || slot.status !== 'resolved' || slot.access !== 'known' || cb0?.length !== 16 ||
      decodedValues.size !== 1) return [];
  const control = Number.parseInt(cb0[13], 16) >>> 0;
  if ((control >>> 29) === 0 || (control & 0x08000000) === 0 ||
      BigInt(control) !== integer(slot['cb0-13'])) return [];
  const relative = BigInt(control & 0x07ffffff) * 4n;
  const start = integer(slot['range-offset']);
  const length = integer(slot['range-bytes']);
  const resource = hex(slot.resource);
  if (start === undefined || !length || !resource || resource === '0' || !integer(slot['gpu-va']) ||
      !hex(slot.lease) || hex(slot.lease) === '0' || relative !== integer(slot['read-offset']) ||
      relative + 4n > length) return [];
  const address = start + relative;
  return producers.filter(producer => orderedBefore(producer, consumer, archive) &&
    producer.views.some(view => {
      const begin = integer(view.begin);
      const end = integer(view.end);
      if (view.slot !== '1' || view.class !== 'typed' ||
          begin === undefined || end === undefined || end <= begin || !hex(view.resource) || hex(view.resource) === '0') return false;
      return producer.records.some(record => {
        const stride = typedStoreStride(view, BigInt(record[17]), begin, end);
        if (stride === undefined || record[1] >= record[17]) return false;
        const writtenAt = begin + BigInt(record[1]) * stride;
        // The Mesh readback records just the consumed 17-bit field. The full
        // producer word must independently agree with its GPU post-read.
        return writtenAt + stride <= end && record[7] === record[13] &&
          decodedValues.has(record[13] >>> 15) && matchesOutput(producer, resource, address, view, writtenAt);
      });
    })).map(producer => producer.identity);
}

function checkArchive(directory: string, prefix: string, events: Event[], frame: number, present: string | undefined,
  issues: string[]): ArchiveEntry[] {
  // The start can be recorded several frames before the target Present.
  const start = one(events, 'sync-archive-start', issues, event => event.fields.targetScene
    ? integer(event.fields.targetScene) === BigInt(frame) : event.fields.present === present);
  const end = one(events, 'sync-archive-present', issues, event => event.fields.present === present);
  const path = join(directory, prefix + '.sync.bin');
  const archive = readHeader(path, 32);
  const entries: ArchiveEntry[] = [];
  if (!archive) {
    issues.push(`sync archive absent or has a truncated header (actual ${fileSize(path) ?? 0} bytes)`);
  } else {
    const tail = archive.header.readBigInt64LE(0);
    const capacity = archive.header.readBigUInt64LE(8);
    const version = archive.header.readBigUInt64LE(16);
    const expected = 32n + capacity * 80n;
    if (version !== 3n || !capacity || tail <= 0 || BigInt(archive.length) !== expected) {
      issues.push(`invalid or truncated sync archive: version=${version}, capacity=${capacity}, tail=${tail}, bytes=${archive.length}, expected=${expected}`);
    }
    if (end && (tail < (integer(end['archived-tail']) ?? tail + 1n) ||
        tail > (integer(end.limit) ?? -1n))) {
      issues.push('sync archive binary tail is outside the recorded window');
    }
    const first = integer(start?.first);
    if (first && version === 3n && capacity && BigInt(archive.length) === expected &&
        tail >= first && tail - first < capacity) {
      // The version-3 archive uses absolute sequence numbers in a sparse ring.
      // A slot is committed only when its sequence matches the requested row.
      const data = readFileSync(path);
      const kinds = new Set([50, 51, 52, 53, 58, 66, 68, 71]);
      let presentTailSeen = false;
      for (let seq = first; seq <= tail; seq++) {
        const offset = 32 + 80 * Number((seq - 1n) % capacity);
        if (data.readBigInt64LE(offset) !== seq) continue;
        if (seq === integer(end?.['live-tail'])) presentTailSeen = true;
        const kind = data.readUInt32LE(offset + 20);
        if (kinds.has(kind)) {
          const words = Array.from({ length: 7 }, (_, index) => data.readBigUInt64LE(offset + 24 + index * 8));
          entries.push({ seq, kind, words });
        }
      }
      if (end && !presentTailSeen) issues.push('sync archive is missing the committed Present-tail record');
    } else if (start && end) {
      issues.push('sync archive binary window is not fully addressable');
    }
  }
  if (start && (integer(start.hr) !== 0n || !integer(start.first) || !integer(start.limit))) {
    issues.push(`sync archive failed to start: hr=${start.hr ?? 'missing'}`);
  }
  if (end && (end.capped !== '0' || !integer(end['live-tail']) ||
      integer(end['archived-tail']) !== integer(end['live-tail']) ||
      integer(end.limit) !== integer(start?.limit))) {
    issues.push('sync archive capped or missing records before Present');
  }
  return entries;
}

export function verify(directory: string, frame: number, points: Point[], minCandidates: number) {
  const tag = String(frame).padStart(4, '0');
  const prefix = `capture_f${tag}`;
  const path = join(directory, prefix + '.txt');
  const issues: string[] = [];
  const events = fileSize(path) ? parseEvents(path) : [];
  if (!events.length) issues.push('frame sidecar absent or empty');
  const present = one(events, 'present', issues);
  const presentID = present?.present;
  const frameToken = present?.tokens?.split('/');
  if (!present || !integer(presentID) || present['confirmed-present'] !== presentID ||
      integer(present['confirmed-scene']) !== BigInt(frame) || integer(present.hr) !== 0n ||
      !hex(present.queue) || hex(present.queue) === '0' || frameToken?.length !== 2 ||
      frameToken.some(token => !integer(token))) {
    issues.push('Present does not confirm the requested scene, queue and both submission tokens');
  }
  const selectedEvents = presentID ? events.filter(event => event.fields.present === presentID) : [];
  const archive = checkArchive(directory, prefix, events, frame, presentID, issues);

  const color = one(selectedEvents, 'present-readback', issues, event => event.fields.plane === '2');
  if (color) {
    const err = checkBmp(join(directory, `scene_f${tag}_p${presentID}_color2.bmp`), color.size, color);
    if (color.saved !== '1' || !color.size || err) {
      issues.push(`Present color: saved=${color.saved ?? 'missing'}${err ? ', ' + err : ''}`);
    }
  }

  const snapshots = selectedEvents.filter(event =>
    event.name === 'gbuffer-record' || event.name === 'gbuffer-draw-before-record');
  const closeSnapshots = snapshots.filter(event => event.name === 'gbuffer-record').length;
  if (!closeSnapshots) issues.push('no command-list-close GBuffer snapshots');
  const seenSnapshots = new Set<string>();
  for (const { name, fields: record } of snapshots) {
    const snap = record.snap;
    const beforeDraw = name === 'gbuffer-draw-before-record';
    const kind = beforeDraw ? 'draw-before' : 'command-list-close';
    const snapshot = `${kind} ${snap}`;
    if (integer(snap) === undefined || seenSnapshots.has(snapshot)) {
      issues.push(`invalid or duplicate GBuffer snapshot ${snapshot}`);
      continue;
    }
    seenSnapshots.add(snapshot);
    const belongs = (event: Event) => event.fields.snap === snap &&
      (event.fields.snapshot === kind || (!beforeDraw && !event.fields.snapshot));
    const submit = one(selectedEvents, 'gbuffer-submit', issues, belongs);
    const match = one(selectedEvents, 'gbuffer-present-match', issues, belongs);
    const retire = one(selectedEvents, 'gbuffer-retire', issues, belongs);
    if (submit && (submit.matched !== '1' || submit['submit-present'] !== presentID ||
        integer(submit['submit-scene']) !== BigInt(frame) || !frameToken?.includes(submit.token) ||
        hex(submit.queue) !== hex(present?.queue))) {
      issues.push(`GBuffer snapshot ${snapshot}: submitted outside the confirmed Present identity`);
    }
    if (match && (match['token-match'] !== '1' || match['token-known'] !== '1' ||
        match['frame-match'] !== '1' || match['queue-match'] !== '1' || match['submit-token'] !== submit?.token ||
        hex(match['submit-queue']) !== hex(submit?.queue))) {
      issues.push(`GBuffer snapshot ${snapshot}: GPU Present match disagrees with submission`);
    }
    if (retire && (retire.status !== 'ok' || !integer(retire.expected) ||
        (integer(retire.completed) ?? 0n) < integer(retire.expected)! ||
        retire.token !== submit?.token || hex(retire.queue) !== hex(submit?.queue) ||
        !hex(retire.fence) || hex(retire.fence) === '0' || hex(retire.fence) !== hex(submit?.fence) ||
        integer(retire.expected) !== integer(submit?.value))) {
      issues.push(`GBuffer snapshot ${snapshot}: GPU retirement incomplete`);
    }
    if (record.snapshot !== kind || integer(record.depth) !== 0n ||
        integer(record.stencil) !== 0n || !hex(record['depth-resource']) ||
        hex(record['depth-resource']) === '0' || !fieldsPresent(record,
          ['dsvMip', 'dsvFirstArray', 'dsvArraySize', 'dsvFlags', 'dsvResourceFmt', 'dsvViewFmt', 'depthSubresource', 'stencilSubresource'])) {
      issues.push(`GBuffer snapshot ${snapshot}: missing successful depth/stencil recording and DSV subresource identity`);
    }

    const stem = `gbuffer_f${tag}_p${presentID}_${beforeDraw ? 'b' : 's'}${snap}`;
    for (const target of beforeDraw ? [] : ['rt0', 'rt1', 'depth']) {
      const result = one(selectedEvents, 'gbuffer-readback', issues,
        event => belongs(event) && event.fields.target === target);
      const dimensions = selectedEvents.find(event =>
        event.name === 'gbuffer-point' && belongs(event) && event.fields.target === target)?.fields.size;
      const err = checkBmp(join(directory, `${stem}_${target}.bmp`), dimensions, result);
      if (result?.saved !== '1' || err) {
        issues.push(`GBuffer snapshot ${snapshot} ${target} BMP: saved=${result?.saved ?? 'missing'}${err ? ', ' + err : ''}`);
      }
    }
    for (const target of beforeDraw ? ['depth', 'stencil'] : ['rt0', 'rt1', 'depth', 'stencil']) {
      checkRawPlane(directory, stem, selectedEvents, kind, record, target, points, issues);
    }
    if (beforeDraw) {
      const after = one(selectedEvents, 'gbuffer-draw-after-record', issues, event =>
        event.fields.snap === snap && event.fields.snapshot === 'draw-after');
      if (after && (['native-list', 'list-id', 'recording', 'op', 'depth-resource', 'depthSubresource', 'stencilSubresource']
        .some(field => after[field] !== record[field]) || integer(after.depth) !== 0n || integer(after.stencil) !== 0n)) {
        issues.push(`GBuffer snapshot ${snapshot}: post-draw attachment is from a different operation or subresource`);
      }
      if (after) {
        for (const target of ['depth', 'stencil']) {
          checkRawPlane(directory, `gbuffer_f${tag}_p${presentID}_a${snap}`, selectedEvents, 'draw-after', after,
            target, points, issues);
        }
      }
    }
  }

  const titleToken = integer(frameToken?.[0]);
  const nativeToken = integer(frameToken?.[1]);
  const lastToken = titleToken !== undefined && nativeToken !== undefined
    ? (titleToken > nativeToken ? titleToken : nativeToken) : undefined;
  const producers = readProducers(directory, events, archive, issues, integer(presentID), lastToken);
  // A timeout after native retirement can leave useful candidate records
  // without the confirmed Present artifact required for acceptance.
  const candidatePresents = [...new Set(events.filter(event =>
    event.name === 'mesh-gpu-select' && integer(event.fields.present)).map(event => event.fields.present))];
  const diagnosticPresent = presentID ?? (candidatePresents.length === 1 ? candidatePresents[0] : undefined);
  if (!presentID && diagnosticPresent) {
    issues.push(`Mesh candidate diagnostics use PresentX ${diagnosticPresent} from GPU selection records without a confirmed Present`);
  } else if (!presentID && candidatePresents.length > 1) {
    issues.push('Mesh candidate records span several PresentX values without a confirmed Present');
  }
  const candidates = diagnosticPresent
    ? verifyCandidates(directory, tag, events, diagnosticPresent, frameToken ?? [], points, archive, producers, issues)
    : [];
  const complete = candidates.filter(candidate => candidate.status === 'selected' && !candidate.missing.length);
  if (complete.length < minCandidates) {
    issues.push(`complete distinct Mesh candidates: ${complete.length}, required ${minCandidates}`);
  }
  for (const point of points) {
    if (!complete.some(candidate => candidate.roi.includes(point.toString()))) {
      issues.push(`ROI ${point}: no complete Mesh candidate covers this point`);
    }
  }
  const packSources = packSourceChecks(directory, events, archive, producers);
  return { passed: issues.length === 0, directory, frame, present: presentID ?? null,
    tokens: frameToken ?? [], snapshots: closeSnapshots, drawBeforeSnapshots: seenSnapshots.size - closeSnapshots,
    completeCandidates: complete.length, issues, candidates, packSources };
}

function verifyCandidates(directory: string, tag: string, events: Event[], present: string | undefined,
  tokens: string[], points: Point[], archive: ArchiveEntry[], producers: Producer[], issues: string[]): Candidate[] {
  const grouped = new Map<string, Event[]>();
  for (const event of events) {
    if (!event.name.startsWith('mesh-') || (event.fields.present && event.fields.present !== present)) continue;
    const id = candidateIdentity(event.fields);
    if (!id) continue;
    const group = grouped.get(id) ?? [];
    group.push(event);
    grouped.set(id, group);
  }
  return [...grouped].map(([identity, group]) => {
    const missing: string[] = [];
    const selector = one(group, 'mesh-gpu-select', missing);
    const raster = group.find(event => event.name === 'mesh-raster')?.fields;
    const roi = raster ? points.filter(point => hit(point, raster)).map(String) : [];
    const result: Candidate = { identity, status: selector?.status ?? 'unclassified', roi, missing };
    if (result.status !== 'selected') {
      if (missing.length || !['outside-roi', 'raster-unavailable', 'quota', 'unsupported-signature', 'filtered'].includes(result.status)) {
        issues.push(`${identity}: candidate selection disposition missing or unknown`);
      }
      return result;
    }
    const source = one(group, 'mesh-source', missing, event => event.fields.present === present);
    one(group, 'mesh-raster', missing);
    const record = one(group, 'mesh-gpu-record', missing);
    const retire = one(group, 'mesh-gpu-retire', missing, event => event.fields.status === 'attached');
    const readback = one(group, 'mesh-gpu-readback', missing);
    const [listKey, recordKey, opKey] = identity.split('/').map(BigInt);
    const draw = archive.find(entry => entry.kind === 58 && entry.words[0] === listKey &&
      entry.words[1] === recordKey && entry.words[2] === opKey && entry.words[3].toString(16) === hex(selector?.ms) &&
      ((entry.words[5] >> 32n) & 0xffn) === 5n);
    const submissions = archive.filter(entry => entry.kind === 68 && entry.words[1] === integer(retire?.['submit-token']) &&
      entry.words[2] === listKey && entry.words[3] === recordKey && entry.words[4] !== 0n &&
      entry.words[5] === integer(retire?.fence));
    if (!draw || submissions.length !== 1) {
      missing.push('same-Present native draw operation and unique list/generation submission missing in the sync archive');
    }
    const bindings = archive.find(entry => entry.kind === 71 && entry.words[0] === listKey &&
      entry.words[1] === recordKey && entry.words[2] === opKey);
    if (!bindings || bindings.words[3].toString(16) !== hex(source?.ps) ||
        bindings.words[4].toString(16) !== hex(source?.pso) ||
        bindings.words[6].toString(16) !== hex(raster?.dsv)) {
      missing.push('native archive draw does not confirm the pixel shader, PSO and DSV binding');
    }
    if (group.some(event => event.name === 'mesh-gpu-retire' && event.fields.status !== 'attached')) {
      missing.push('GPU readback retirement reported a failure');
    }
    if (!source || !fieldsPresent(source, ['arg-offset', 'arg-title', 'arg-token', 'max-count', 'stride', 'pso-fingerprint', 'gpr-sha']) ||
        !hex(source.arg) || hex(source.arg) === '0' || !hex(source.pso) || hex(source.pso) === '0' ||
        !/^[a-f0-9]{64}$/i.test(source['gpr-sha']) || !hex(source['gpr-sha']) || hex(source['gpr-sha']) === '0') {
      missing.push('missing indirect argument source, original PSO or warmed graphics record identity');
    }
    if (!raster || raster.state !== 'native-cache' || !integer(raster['viewport-count']) ||
        !integer(raster['scissor-count']) || !hex(raster.dsv) || hex(raster.dsv) === '0' ||
        !fieldsPresent(raster, ['viewport0', 'scissor0', 'stencil-ref', 'dsv-flags', 'dsv-handle', 'dsv-format', 'dsv-range'])) {
      missing.push('missing native raster state, viewport, scissor or DSV identity');
    }
    if (!roi.length) missing.push('native viewport/scissor misses all requested ROI points');
    const dsvBefore = one(events, 'gbuffer-draw-before-record', missing, ({ fields }) =>
      fields.present === present && candidateIdentity({ ...fields, list: fields['native-list'] }) === identity);
    if (dsvBefore && (hex(dsvBefore.shader) !== hex(selector?.ms) ||
        hex(dsvBefore['depth-resource']) !== hex(raster?.dsv))) {
      missing.push('pre-draw DSV snapshot does not match the recorded draw shader or raster DSV');
    }
    if (record && (record.recorded !== '1' || record.copied !== '1' || record['args-copied'] !== '1' ||
        ['sibling-hr', 'arm-hr', 'track-hr', 'dsv-before-hr', 'dsv-after-hr'].some(key => integer(record[key]) !== 0n) ||
        hex(record['pso-fingerprint']) !== hex(source?.['pso-fingerprint']))) {
      missing.push('GPU probe did not track the geometry, argument, and paired draw-time DSV copies under its original PSO');
    }
    if (retire && (!integer(retire.fence) || !tokens.includes(retire['submit-token']) || integer(retire.hr) !== 0n)) {
      missing.push('GPU geometry probe retirement lacks a valid fence and same-Present token');
    }
    if (readback && (readback.fence !== retire?.fence || readback['submit-token'] !== retire?.['submit-token'] ||
        hex(readback['pso-fingerprint']) !== hex(source?.['pso-fingerprint']) ||
        !['input-x', 'native-x', 'native-y', 'native-z', 'ms-invocations', 'ms-primitives',
          'as-invocations', 'c-invocations', 'c-primitives', 'ps-invocations'].every(key => integer(readback[key]) !== undefined) ||
        !integer(readback['native-x']) || readback.groups !== readback['native-x'] ||
        !integer(readback['valid-records']) || integer(readback['save-hr']) !== 0n ||
        readback['sample-state'] !== 'complete' || integer(readback['expected-records']) !== integer(readback['valid-records']))) {
      missing.push('GPU readback is missing live argument/geometry/statistics data or disagrees with the recorded identity');
    }
    const decodedSlot86 = new Set<number>();
    if (readback) {
      const list = hex(readback.list).padStart(16, '0');
      const stem = `mesh_f${tag}_p${present}_l${list}_g${readback.recording}_op${readback.op}`;
      const geometry = join(directory, stem + '.bin');
      const length = fileSize(geometry);
      if (length !== 65536 || integer(readback['written-bytes']) !== 65536n) {
        missing.push(`geometry sidecar: expected 65536 bytes, found ${length ?? 'missing'}`);
      } else {
        const bytes = readFileSync(geometry);
        let records = 0;
        let vertexRecords = 0;
        let invalidRecords = 0;
        for (let offset = 60; offset < bytes.length; offset += 64) {
          if (bytes.readUInt32LE(offset) !== 1413829202) continue;
          records++;
          decodedSlot86.add(bytes.readUInt32LE(offset - 8));
          if (bytes.readUInt32LE(offset - 4) !== Math.floor((offset - 60) / (64 * 128))) invalidRecords++;
          if (bytes.readUInt32LE(offset - 48) >>> 31) vertexRecords++;
        }
        result.geometry = { sampledRecords: records, vertexRecords };
        if (!records || invalidRecords || BigInt(records) !== integer(readback['valid-records'])) {
          missing.push(`geometry sidecar: verified ${records} tagged records, reported ${readback['valid-records'] ?? 'missing'}`);
        }
      }
    }
    if (group.some(event => event.fields.ms && hex(event.fields.ms) !== hex(selector?.ms))) {
      missing.push('Mesh shader identity differs between records for the same operation');
    }
    result.argumentProducers = source && readback && submissions[0]
      ? findArgumentProducer(source, readback, submissions[0], producers, archive) : [];
    result.slot86Producers = submissions[0]
      ? findSlot86Producer(group, decodedSlot86, submissions[0], producers, archive) : [];
    if (!result.argumentProducers.length && !result.slot86Producers.length) {
      missing.push('no ordered PackInstances GPU store matched the indirect X word or the native slot 86 field');
    } else if (result.argumentProducers.length !== 1 && result.slot86Producers.length !== 1) {
      missing.push('ambiguous PackInstances provenance: several ordered stores match, with no unique byte path');
    }
    if (missing.length) issues.push(`${identity}: ${missing.length} incomplete candidate check(s)`);
    return result;
  });
}

function main() {
  const { values } = parseArgs({ options: {
    capture: { type: 'string' }, frame: { type: 'string' }, roi: { type: 'string', multiple: true },
    'min-candidates': { type: 'string', default: '2' }, json: { type: 'boolean' }, help: { type: 'boolean' },
  } });
  if (values.help) {
    console.log('node verify_scene_capture.ts --capture DIR --frame N --roi X,Y [--roi X,Y] [--min-candidates N] [--json]');
    return;
  }
  const frame = Number(values.frame);
  const min = Number(values['min-candidates']);
  if (!values.capture || !Number.isSafeInteger(frame) || frame < 1 || !Number.isSafeInteger(min) || min < 2 ||
      !values.roi?.length || values.roi.some(value => !/^\d+,\d+$/.test(value) ||
        !value.split(',').every(part => Number.isSafeInteger(Number(part))))) {
    throw new Error('--capture, positive --frame, and at least one --roi X,Y are required. --min-candidates must be at least 2.');
  }
  if (!statSync(values.capture).isDirectory()) throw new Error('--capture must identify a directory.');
  const points = values.roi.map(value => value.split(',').map(Number) as Point);
  const result = verify(values.capture, frame, points, min);
  if (values.json) {
    console.log(JSON.stringify(result, null, 2));
  } else {
    console.log(`${result.passed ? 'PASS' : 'INCOMPLETE'} scene=${result.frame} present=${result.present ?? 'missing'} close-snapshots=${result.snapshots} draw-pairs=${result.drawBeforeSnapshots} complete-candidates=${result.completeCandidates}`);
    for (const issue of result.issues) console.log(`  - ${issue}`);
    for (const candidate of result.candidates) {
      const provenance = [candidate.argumentProducers?.length && `indirect-X-producers=${candidate.argumentProducers.join(',')}`,
        candidate.slot86Producers?.length && `slot86-field-producers=${candidate.slot86Producers.join(',')}`].filter(Boolean);
      console.log(`  ${candidate.identity} ${candidate.status} ROI=${candidate.roi.join(' ') || 'none'} ${provenance.join(' ')}`.trimEnd());
      for (const issue of candidate.missing) console.log(`    - ${issue}`);
    }
  }
  process.exitCode = result.passed ? 0 : 1;
}

if (import.meta.main) {
  try {
    main();
  } catch (error) {
    console.error(error instanceof Error ? error.message : String(error));
    process.exitCode = 2;
  }
}
