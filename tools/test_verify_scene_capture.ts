import { deepEqual, equal, ok } from 'node:assert/strict';
import { mkdtempSync, rmdirSync, unlinkSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { findSlot86Producer, packSourceChecks, verify } from './verify_scene_capture.ts';

function sceneWordPath(stride: number, format: number, structureStride = 0) {
  const resource = '2000';
  const address = 0x1000 + stride * 2;
  const group = [
    { name: 'mesh-cb0', line: 1, fields: { words: Array.from({ length: 16 }, (_, n) => n === 13 ? '38000001' : '0').join(',') } },
    { name: 'mesh-native-srv', line: 2, fields: {
      table: '0', slot: '86', status: 'resolved', access: 'known', resource,
      'cb0-13': '0x38000001', 'read-offset': '4', 'range-offset': String(address - 4),
      'range-bytes': '64', 'gpu-va': '0x20000', lease: '12',
    } },
  ];
  const view = {
    slot: '1', class: 'typed', resource, begin: '4096', end: String(4096 + 4 * stride),
    stride: String(stride), format: String(format), flags: '0', 'structure-stride': String(structureStride),
    'first-element': String(4096 / stride), elements: '4',
  };
  const record = new Uint32Array(20);
  record[1] = 2;
  record[7] = (23 << 15) | 12;
  record[13] = record[7];
  record[17] = 4;
  // A lower fence on the same queue proves GPU execution order.
  const submit = { seq: 10n, kind: 52, words: [1n, 2n, 3n] };
  const target = { seq: 20n, kind: 52, words: [1n, 2n, 4n] };
  const consumer = { seq: 21n, kind: 68, words: [1n, 3n, 4n, 5n, 2n, 4n] };
  const producer = { identity: '0x2000/7/1', submit, views: [view], records: [record],
    edges: [] as Record<string, string>[] };
  const match = () => findSlot86Producer(group, new Set([23]), consumer, [producer], [submit, target, consumer]);
  return { group, producer, view, record, target, consumer, match, address };
}

test('matches a 4-byte integer view, a 16-byte float view and a structured view', () => {
  for (const p of [sceneWordPath(4, 42), sceneWordPath(16, 2), sceneWordPath(32, 0, 32)]) {
    deepEqual(p.match(), [p.producer.identity]);
  }
});

test('rejects mismatched dimensions, narrow formats, full-word changes and absent ordering', () => {
  const p = sceneWordPath(4, 42);
  p.view.stride = '16';
  deepEqual(p.match(), []);
  p.view.stride = '4';
  p.record[17] = 3;
  deepEqual(p.match(), []);
  p.record[17] = 4;
  p.view.format = '28'; // RGBA8 has four bytes, but its first component is not a DWORD.
  deepEqual(p.match(), []);
  p.view.format = '42';
  p.record[13] ^= 1; // The decoded high field alone still equals 23.
  deepEqual(p.match(), []);
  p.record[13] = p.record[7];
  p.target.seq = 9n;
  deepEqual(p.match(), []);
});

test('requires the exact four bytes to reach the consumer through a copy', () => {
  const p = sceneWordPath(4, 42);
  const srv = p.group[1].fields;
  srv.resource = '4000';
  p.producer.edges.push({ source: '2000', destination: '4000',
    'src-offset': String(p.address), 'dst-offset': String(p.address), bytes: '3' });
  deepEqual(p.match(), []);
  p.producer.edges[0].bytes = '4';
  deepEqual(p.match(), [p.producer.identity]);
  p.producer.edges[0]['dst-offset'] = String(p.address + 4);
  deepEqual(p.match(), []);
});

test('a unique unconfirmed PresentX preserves the real Mesh selection and fails acceptance', () => {
  const folder = mkdtempSync(join(tmpdir(), 'scene-capture-verifier-'));
  const sidecar = join(folder, 'capture_f0110.txt');
  try {
    writeFileSync(sidecar, 'mesh-gpu-select list=1234 recording=56 op=0 present=8630 status=selected\n');
    const result = verify(folder, 110, [[610, 450]], 2);
    equal(result.passed, false);
    equal(result.present, null);
    equal(result.candidates[0]?.status, 'selected');
    ok(result.issues.some(issue => issue.includes('PresentX 8630')));
    ok(result.issues.some(issue => issue.includes('Present does not confirm')));
    ok(!result.candidates[0]?.missing.some(issue => issue.includes('mesh-gpu-select')));
  } finally {
    unlinkSync(sidecar);
    rmdirSync(folder);
  }
});

test('Pack lists submitted after the confirmed Present cannot satisfy or invalidate its producer checks', () => {
  const folder = mkdtempSync(join(tmpdir(), 'scene-capture-verifier-'));
  const sidecar = join(folder, 'capture_f0095.txt');
  try {
    writeFileSync(sidecar, [
      'present present=9289 confirmed-present=9289 confirmed-scene=95 hr=0 queue=8000 tokens=18575/18576',
      'terrain-pack-gpu list=1234 recording=56 op=12 state=retired submitted-present=9290 token=18577',
      'terrain-pack-gpu list=1235 recording=56 op=12 state=retired submitted-present=9289 token=18575',
      'terrain-pack-gpu list=1236 recording=56 op=12 state=retired submitted-present=9290 token=18576',
    ].join('\n'));
    const result = verify(folder, 95, [[610, 450]], 2);
    equal(result.passed, false);
    ok(!result.issues.some(issue => issue.includes('0x1234/56/12')));
    ok(result.issues.some(issue => issue.includes('0x1235/56/12')));
    ok(result.issues.some(issue => issue.includes('0x1236/56/12')));
  } finally {
    unlinkSync(sidecar);
    rmdirSync(folder);
  }
});

test('Pack source comparison requires matching CPU provenance and a causally ordered upload slice', () => {
  const folder = mkdtempSync(join(tmpdir(), 'pack-source-verifier-'));
  const cpuFile = join(folder, 'cpu.bin');
  const uploadFile = join(folder, 'upload.bin');
  try {
    // The first GPU word differs from its CPU snapshot and matches staging.
    // The second GPU word has only a CPU snapshot.
    writeFileSync(cpuFile, Buffer.from([3, 0, 0, 0, 8, 0, 0, 0]));
    writeFileSync(uploadFile, Buffer.from([5, 0, 0, 0]));
    const cpu = { name: 'terrain-pack-cpu-source', line: 1, fields: {
      list: '1234', recording: '2', op: '6', 'recorded-present': '9289', resource: '8000',
      begin: '0x1000', end: '0x1008', format: '42', token: '0x1', bytes: '8', state: 'saved', file: 'cpu.bin',
    }};
    const staging = { name: 'terrain-pack-staging', line: 2, fields: {
      list: '2345', queue: '4000', 'fence-object': '5000', fence: '3',
      'copy-index': '4', dst: '8000', src: '9000', 'dst-offset': '0x1000', 'src-offset': '0x1100',
      binding: '0x1', bytes: '4', state: 'saved', file: 'upload.bin',
    }};
    const producer = { identity: '0x1234/2/6', recordedPresent: '9289',
      submit: { kind: 52, seq: 5n, words: [0x6000n, 0x7000n, 4n] },
      views: [{ slot: '0', format: '42', stride: '4', resource: '8000', begin: '0x1000', end: '0x1008' }],
      edges: [],
      records: [5, 8].map((value, lane) => {
        const record = new Uint32Array(20);
        record[0] = value;
        record[11] = lane;
        return record;
      }),
    };
    const upload = [
      { kind: 66, seq: 1n, words: [0x2345n, 0x8000n, 0x9000n, 0xffcn, 0x10fcn, 16n, 4n] },
      { kind: 52, seq: 2n, words: [0x4000n, 0x5000n, 3n] },
    ];
    const wait = { kind: 53, seq: 3n, words: [0x6000n, 0x7000n, 3n, 0x5000n, 3n] };
    const [unproven] = packSourceChecks(folder, [cpu, staging], upload, [producer]);
    equal(unproven.uploadCompared, 0);
    const [proven] = packSourceChecks(folder, [cpu, staging], [...upload, wait], [producer]);
    equal(proven.cpuCompared, 2);
    equal(proven.cpuDifferent, 1);
    deepEqual(proven.firstCpuDifference, { lane: 0, gpu: 5, captured: 3 });
    equal(proven.uploadCompared, 1);
    equal(proven.uploadDifferent, 0);
  } finally {
    unlinkSync(cpuFile);
    unlinkSync(uploadFile);
    rmdirSync(folder);
  }
});
