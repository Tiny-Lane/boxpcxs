"""Generate numeric decoding tables from AMD's published RDNA 2 ISA XML."""
import argparse
from collections import defaultdict
from pathlib import Path
import xml.etree.ElementTree as ET
import zipfile


def encoding_layout(node):
    fields = {}
    for field in node.iter("Field"):
        ranges = sorted(field.findall("./BitLayout/Range"), key=lambda r: int(r.get("Order")))
        fields[field.findtext("FieldName")] = tuple(
            (int(r.findtext("BitOffset")), int(r.findtext("BitCount"))) for r in ranges
        )
    return fields


def encoded_value(value, ranges):
    result = 0
    for start, width in ranges:
        result |= (value & ((1 << width) - 1)) << start
        value >>= width
    return result


def generate(xml):
    isa = ET.fromstring(xml).find("ISA")
    encodings = {}
    for node in isa.find("Encodings"):
        name = node.findtext("EncodingName")
        fields = encoding_layout(node)
        mask = int(node.findtext("EncodingIdentifierMask"), 2)
        identifiers = [int(v.text, 2) for v in node.findall("./EncodingIdentifiers/EncodingIdentifier")]
        encodings[name] = fields, int(node.findtext("BitCount")) // 32, mask, identifiers

    operands = []
    operand_indices = {}
    buckets = defaultdict(list)
    for instruction in isa.find("Instructions"):
        for ins in instruction.findall("./InstructionEncodings/InstructionEncoding"):
            name = ins.findtext("EncodingName")
            fields, words, mask, identifiers = encodings[name]
            opcode = int(ins.findtext("Opcode"))
            if "OP" in fields:
                opcode_mask = encoded_value(0xffffffff, fields["OP"])
                opcode_bits = encoded_value(opcode, fields["OP"])
                keys = sorted({(v & ~opcode_mask) | opcode_bits for v in identifiers
                               if (v & mask & opcode_mask) == (opcode_bits & mask & opcode_mask)})
                mask |= opcode_mask
            else:
                keys = sorted(set(identifiers))
            if not keys:
                raise ValueError((name, opcode))
            specs = []
            for operand in sorted(ins.findall("./Operands/Operand"), key=lambda x: int(x.get("Order"))):
                field = operand.findtext("FieldName", "")
                typ = operand.findtext("OperandType").removeprefix("OPR_")
                width = int(operand.findtext("OperandSize"))
                ranges = fields.get(field, ())
                if len(ranges) > 2 or (field and not ranges):
                    raise ValueError((name, field))
                r0, r1 = (list(ranges) + [(0, 0)] * 2)[:2]
                specs.append((field, typ, width, operand.get("Input"), operand.get("Output"), *r0, *r1))
            specs = tuple(specs)
            if specs not in operand_indices:
                operand_indices[specs] = len(operands)
                operands.extend(specs)
            flags = instruction.find("InstructionFlags")
            flow = "Next"
            if flags.findtext("IsProgramTerminator") == "TRUE":
                flow = "End"
            elif flags.findtext("IsIndirectBranch") == "TRUE":
                flow = "Indirect"
            elif flags.findtext("IsConditionalBranch") == "TRUE":
                flow = "Conditional"
            elif flags.findtext("IsBranch") == "TRUE":
                flow = "Jump"
            condition = ins.findtext("EncodingCondition")
            row = (mask, name, instruction.findtext("InstructionName"), opcode, words, condition,
                   flow, operand_indices[specs], len(specs))
            for key in keys:
                for top in range(256):
                    if (top & (mask >> 24) & 255) == ((key >> 24) & 255):
                        buckets[top].append((key, *row))

    result = ["// Generated from AMD GPUOpen RDNA 2 ISA XML. See generate_isa.py.",
              "constexpr OperandSpec kOperands[] = {"]
    for field, typ, width, read, write, low, nlow, high, nhigh in operands:
        result.append(f'    {{"{field}", "{typ}", {width}, {read}, {write}, {low}, {nlow}, {high}, {nhigh}}},')
    result.append("};")
    result.append("constexpr EncodingSpec kEncodings[] = {")
    offsets = []
    row_count = 0
    for top in range(256):
        offsets.append(row_count)
        for key, mask, name, instr, op, words, cond, flow, start, count in sorted(set(buckets[top])):
            result.append(f'    {{0x{mask:x}ull, 0x{key:x}ull, "{name}", "{instr}", {op}, {words}, '
                          f'"{cond}", Flow::{flow}, {start}, {count}}},')
            row_count += 1
    result.extend(["};", "constexpr uint32_t kBucketOffsets[] = {"])
    offsets.append(row_count)
    for index in range(0, len(offsets), 16):
        result.append("    " + ", ".join(map(str, offsets[index:index + 16])) + ",")
    result.append("};")
    return "\n".join(result) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("spec", type=Path, help="AMD ISA ZIP or amdgpu_isa_rdna2.xml")
    parser.add_argument("output", type=Path, nargs="?",
                        default=Path(__file__).parent / "src" / "rdna2_tables.inc")
    args = parser.parse_args()
    if zipfile.is_zipfile(args.spec):
        with zipfile.ZipFile(args.spec) as archive:
            data = archive.read("amdgpu_isa_rdna2.xml")
    else:
        data = args.spec.read_bytes()
    args.output.write_text(generate(data), encoding="ascii", newline="\n")
