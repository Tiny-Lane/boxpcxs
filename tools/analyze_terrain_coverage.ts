import { readFileSync } from "node:fs";
import { parseArgs } from "node:util";

type Rect = [number, number, number, number];
type Viewport = [number, number, number, number, number, number];
type Vertex = [number, number, number, number, number];
type ScreenVertex = [number, number, number];

const lanes = 128;
const recordBytes = 64;
const magic = 1413829202;

function numbers(value: string | undefined, count: number, name: string): number[] {
    const parts = value?.split(",");
    if (!parts || parts.length !== count || parts.some((part) => !part.trim())) {
        throw new Error(`Expected ${count} numbers for --${name}`);
    }
    const result = parts.map(Number);
    if (!result.every(Number.isFinite)) throw new Error(`Invalid --${name}`);
    return result;
}

function integer(value: string | undefined, lower: number, upper: number, name: string): number {
    const parsed = value?.trim() ? Number(value) : NaN;
    if (!Number.isInteger(parsed) || parsed < lower || parsed > upper) {
        throw new Error(`Invalid --${name}`);
    }
    return parsed;
}

function clipTriangle(vertices: Vertex[]): Vertex[] {
    const planes = [
        ([x, , , w]: Vertex) => w + x,
        ([x, , , w]: Vertex) => w - x,
        ([, y, , w]: Vertex) => w + y,
        ([, y, , w]: Vertex) => w - y,
        ([, , z]: Vertex) => z,
        ([, , z, w]: Vertex) => w - z,
        ([, , , , clip]: Vertex) => clip,
    ];
    for (const distance of planes) {
        if (!vertices.length) break;
        const clipped: Vertex[] = [];
        let previous = vertices[vertices.length - 1];
        let previousDistance = distance(previous);
        for (const current of vertices) {
            const currentDistance = distance(current);
            if ((currentDistance >= 0) !== (previousDistance >= 0)) {
                const fraction = previousDistance / (previousDistance - currentDistance);
                clipped.push(previous.map((component, index) =>
                    component + fraction * (current[index] - component)) as Vertex);
            }
            if (currentDistance >= 0) clipped.push(current);
            previous = current;
            previousDistance = currentDistance;
        }
        vertices = clipped;
    }
    return vertices;
}

function project(vertex: Vertex, viewport: Viewport): ScreenVertex {
    const [x, y, z, w] = vertex;
    const [left, top, width, height, minDepth, maxDepth] = viewport;
    return [
        left + (1 + x / w) * width * 0.5,
        top + (1 - y / w) * height * 0.5,
        minDepth + (z / w) * (maxDepth - minDepth),
    ];
}

function edge(a: ScreenVertex, b: ScreenVertex, x: number, y: number): number {
    return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

function readPlane(file: string, expected: number): Buffer {
    const bytes = readFileSync(file);
    if (bytes.length !== expected) throw new Error(`${file} has ${bytes.length} bytes, expected ${expected}`);
    return bytes;
}

function count(bytes: Uint8Array): number {
    return bytes.reduce((total, value) => total + Number(value !== 0), 0);
}

function main(): void {
    const { values } = parseArgs({
        options: {
            mesh: { type: "string" }, groups: { type: "string" },
            viewport: { type: "string" }, scissor: { type: "string" },
            roi: { type: "string" }, extent: { type: "string" },
            "depth-before": { type: "string" }, "stencil-before": { type: "string" },
            "depth-after": { type: "string" }, "stencil-after": { type: "string" },
            "depth-format": { type: "string" }, "stencil-ref": { type: "string" },
            "stencil-mask": { type: "string" }, "stencil-func": { type: "string" },
        },
    });
    if (!values.mesh) throw new Error("Supply --mesh and the captured native draw state");
    const groups = integer(values.groups, 0, 128, "groups");
    const viewport = numbers(values.viewport, 6, "viewport") as Viewport;
    if (!(viewport[2] > 0 && viewport[3] > 0 && viewport[4] <= viewport[5])) {
        throw new Error("Invalid viewport size or depth interval");
    }
    const scissor = numbers(values.scissor, 4, "scissor") as Rect;
    const roi = numbers(values.roi, 4, "roi") as Rect;
    const [width, height] = numbers(values.extent, 2, "extent");
    if (![...roi, ...scissor, width, height].every(Number.isInteger) || width < 1 || height < 1 ||
        roi[0] < 0 || roi[1] < 0 || roi[2] > width || roi[3] > height ||
        roi[0] >= roi[2] || roi[1] >= roi[3] || scissor[0] > scissor[2] || scissor[1] > scissor[3]) {
        throw new Error("Invalid attachment extent, ROI or scissor");
    }
    const pixels = width * height;
    const mesh = readFileSync(values.mesh);
    if (mesh.length % (lanes * recordBytes) !== 0 || groups * lanes * recordBytes > mesh.length) {
        throw new Error("Mesh capture is truncated for the native dispatch size");
    }
    const withDepth = values["depth-before"] !== undefined || values["stencil-before"] !== undefined;
    const format = values["depth-format"];
    const stencilFunction = values["stencil-func"];
    if (withDepth && (!values["depth-before"] || !values["stencil-before"] ||
        (format !== "d32float" && format !== "d24unorm") ||
        (stencilFunction !== "not-equal" && stencilFunction !== "always"))) {
        throw new Error("Supply both before planes, --depth-format and the native --stencil-func");
    }
    const depth = values["depth-before"] ? readPlane(values["depth-before"], pixels * 4) : undefined;
    const stencil = values["stencil-before"] ? readPlane(values["stencil-before"], pixels) : undefined;
    const afterDepth = values["depth-after"] ? readPlane(values["depth-after"], pixels * 4) : undefined;
    const afterStencil = values["stencil-after"] ? readPlane(values["stencil-after"], pixels) : undefined;
    if ((afterDepth && !depth) || (afterStencil && !stencil)) throw new Error("An after plane requires its before plane");
    const stencilReference = withDepth ? integer(values["stencil-ref"], 0, 255, "stencil-ref") : 0;
    const stencilMask = withDepth ? integer(values["stencil-mask"], 0, 255, "stencil-mask") : 0;
    const touched = new Uint8Array(pixels);
    const passesStencil = new Uint8Array(pixels);
    const passesBoth = new Uint8Array(pixels);
    const geometry = { outputVertices: 0, primitives: 0, repeatedIndices: 0,
        missingOrInvalidPosition: 0, clipped: 0, projectedTriangles: 0 };
    const bounds: Rect = [
        Math.max(roi[0], scissor[0]), Math.max(roi[1], scissor[1]),
        Math.min(roi[2], scissor[2]), Math.min(roi[3], scissor[3]),
    ];

    function rasterize(a: ScreenVertex, b: ScreenVertex, c: ScreenVertex): void {
        const area = edge(a, b, c[0], c[1]);
        if (!Number.isFinite(area) || Math.abs(area) < 1e-8) return;
        geometry.projectedTriangles++;
        const x0 = Math.max(bounds[0], Math.ceil(Math.min(a[0], b[0], c[0]) - 0.5));
        const y0 = Math.max(bounds[1], Math.ceil(Math.min(a[1], b[1], c[1]) - 0.5));
        const x1 = Math.min(bounds[2], 1 + Math.floor(Math.max(a[0], b[0], c[0]) - 0.5));
        const y1 = Math.min(bounds[3], 1 + Math.floor(Math.max(a[1], b[1], c[1]) - 0.5));
        for (let y = y0; y < y1; y++) {
            for (let x = x0; x < x1; x++) {
                const u = edge(b, c, x + 0.5, y + 0.5) / area;
                const v = edge(c, a, x + 0.5, y + 0.5) / area;
                const w = 1 - u - v;
                // Consider interior samples only. Fixed-point edge snapping and
                // exact top-left ties belong to the hardware result.
                if (Math.min(u, v, w) <= 1e-5) continue;
                const pixel = y * width + x;
                touched[pixel] = 1;
                if (!depth || !stencil) continue;
                if (stencilFunction === "not-equal" &&
                    (stencil[pixel] & stencilMask) === (stencilReference & stencilMask)) continue;
                passesStencil[pixel] = 1;
                const z = u * a[2] + v * b[2] + w * c[2];
                const previous = format === "d24unorm"
                    ? (depth.readUInt32LE(pixel * 4) & 0xffffff) / 0xffffff
                    : depth.readFloatLE(pixel * 4);
                if (Number.isFinite(previous) && z >= previous) passesBoth[pixel] = 1;
            }
        }
    }

    for (let group = 0; group < groups; group++) {
        const vertices: (Vertex | undefined)[] = [];
        const indexWords: number[] = [];
        for (let lane = 0; lane < lanes; lane++) {
            const offset = (group * lanes + lane) * recordBytes;
            if (mesh.readUInt32LE(offset + 56) !== group || mesh.readUInt32LE(offset + 60) !== magic) {
                throw new Error(`Missing lane record for group ${group}, lane ${lane}`);
            }
            const indices = mesh.readUInt32LE(offset + 12);
            indexWords.push(indices);
            if ((indices >>> 31) === 0) continue;
            const vertex = [16, 20, 24, 28, 32].map((relative) => mesh.readFloatLE(offset + relative)) as Vertex;
            if (!vertex.every(Number.isFinite)) continue;
            vertices[lane] = vertex;
            geometry.outputVertices++;
        }
        for (const indices of indexWords) {
            geometry.primitives++;
            const a = indices & 127;
            const b = (indices >>> 7) & 127;
            const c = (indices >>> 14) & 127;
            if (a === b || a === c || b === c) {
                geometry.repeatedIndices++;
                continue;
            }
            const v0 = vertices[a], v1 = vertices[b], v2 = vertices[c];
            if (!v0 || !v1 || !v2) {
                geometry.missingOrInvalidPosition++;
                continue;
            }
            const polygon = clipTriangle([v0, v1, v2]);
            if (polygon.length < 3 || polygon.some((vertex) => vertex[3] <= 0)) {
                geometry.clipped++;
                continue;
            }
            const screen = polygon.map((vertex) => project(vertex, viewport));
            for (let index = 2; index < screen.length; index++) rasterize(screen[0], screen[index - 1], screen[index]);
        }
    }
    const changes = { depth: 0, stencil: 0, depthAtInteriorSamples: 0, stencilAtInteriorSamples: 0 };
    for (let y = roi[1]; y < roi[3]; y++) {
        for (let x = roi[0]; x < roi[2]; x++) {
            const pixel = y * width + x;
            if (depth && afterDepth && depth.readUInt32LE(pixel * 4) !== afterDepth.readUInt32LE(pixel * 4)) {
                changes.depth++;
                changes.depthAtInteriorSamples += touched[pixel];
            }
            if (stencil && afterStencil && stencil[pixel] !== afterStencil[pixel]) {
                changes.stencil++;
                changes.stencilAtInteriorSamples += touched[pixel];
            }
        }
    }
    console.log(JSON.stringify({
        groups, roi, scissor, viewport, geometry,
        interiorPixels: count(touched),
        interiorPixelsPassingBeforeStencil: withDepth ? count(passesStencil) : null,
        interiorPixelsPassingBeforeStencilAndDepth: withDepth ? count(passesBoth) : null,
        actualDrawPlaneChanges: afterDepth || afterStencil ? changes : null,
    }, null, 2));
}

try {
    main();
} catch (error) {
    console.error(error instanceof Error ? error.message : error);
    process.exitCode = 1;
}
